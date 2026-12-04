#include "stream.h"

#include <algorithm>
#include <chrono>

#include "convert.h"

namespace deckmux {

namespace {

constexpr int64_t kMaxWaitNs = 20'000'000;  // keeps stopping responsive
constexpr int64_t kReopenNs = 250'000'000;

int64_t frameNs(const ModeInfo& mode) { return rescale(1'000'000'000, mode.duration, mode.scale); }

Matrix matrixFor(const FrameInfo& info, const ModeInfo& mode) {
    for (uint32_t i = 0; i < info.metadataCount; i++) {
        if (info.metadata[i].id != bmdDeckLinkFrameMetadataColorspace) continue;
        if (info.metadata[i].integer == bmdColorspaceRec601) return Matrix::Rec601;
        if (info.metadata[i].integer == bmdColorspaceRec709) return Matrix::Rec709;
        if (info.metadata[i].integer == bmdColorspaceRec2020) return Matrix::Rec2020;
    }
    return mode.flags & bmdDisplayModeColorspaceRec601 ? Matrix::Rec601 : Matrix::Rec709;
}

// Does the frame fit the mode the application asked for (and allocated for)?
bool usable(const FrameInfo& info, const ModeInfo& mode) {
    long needed = rowBytesFor(info.pixelFormat, info.width);
    return info.mode == mode.id && info.width == mode.width && info.height == mode.height && needed > 0 &&
           needed <= info.rowBytes;
}

}  // namespace

// ---- called by the application

HRESULT Stream::enableVideo(VideoSettings settings) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (running_ && !paused_) return E_ACCESSDENIED;
    std::swap(session_.video, settings);
    session_.revision++;
    lock.unlock();  // the old allocator is released outside the lock
    return S_OK;
}

HRESULT Stream::disableVideo() { return enableVideo({}); }

HRESULT Stream::enableAudio(AudioSettings settings) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_ && !paused_) return E_ACCESSDENIED;
    session_.audio = settings;
    session_.revision++;
    return S_OK;
}

HRESULT Stream::disableAudio() { return enableAudio({}); }

HRESULT Stream::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_.video.enabled) return E_UNEXPECTED;
    if (running_ && !paused_) return E_ACCESSDENIED;
    session_.generation++;
    session_.revision++;
    running_ = true;
    paused_ = false;
    if (!thread_.joinable()) thread_ = std::thread([self = shared_from_this()] { self->run(); });
    changed_.notify_all();
    return S_OK;
}

HRESULT Stream::stop() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!running_) return E_ACCESSDENIED;
    running_ = paused_ = false;
    session_.revision++;
    waitUntilIdle(lock);
    return S_OK;
}

HRESULT Stream::pause() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return E_FAIL;
    paused_ = !paused_;
    changed_.notify_all();
    return S_OK;
}

HRESULT Stream::setCallback(InputCallback callback) {
    std::unique_lock<std::mutex> lock(mutex_);
    std::swap(session_.callback, callback);
    session_.revision++;
    waitUntilIdle(lock);
    lock.unlock();
    return S_OK;
}

HRESULT Stream::setPreview(PreviewCallback callback) {
    std::unique_lock<std::mutex> lock(mutex_);
    std::swap(session_.preview, callback);
    session_.revision++;
    waitUntilIdle(lock);
    lock.unlock();
    return S_OK;
}

VideoSettings Stream::video() {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_.video;
}

bool Stream::running() {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

void Stream::shutdown() {
    std::unique_lock<std::mutex> lock(mutex_);
    quit_ = true;
    running_ = false;
    changed_.notify_all();
    if (!thread_.joinable()) return;
    std::thread thread = std::move(thread_);
    lock.unlock();
    if (thread.get_id() == std::this_thread::get_id()) thread.detach();
    else thread.join();
}

// Makes sure the worker has let go of the application's callbacks and buffers
// before the caller goes on to free them. The limit avoids a deadlock with
// applications that hold a lock here which their callback is waiting for.
void Stream::waitUntilIdle(std::unique_lock<std::mutex>& lock) {
    if (thread_.get_id() == std::this_thread::get_id()) return;
    uint64_t before = steps_;
    changed_.wait_for(lock, std::chrono::seconds(1), [&] { return !busy_ || steps_ != before; });
}

// ---- worker thread

template <typename Function>
void Stream::call(const Session& session, Function function) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || paused_ || session_.revision != session.revision) return;
    }
    function();
}

void Stream::run() {
    for (;;) {
        {
            Session session;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                bool waited = false;
                while (!quit_ && (!running_ || paused_)) {
                    changed_.wait(lock);
                    waited = true;
                }
                if (quit_) break;
                session = session_;
                busy_ = true;
                if (waited && reader_.isOpen()) position_ = reader_.head();  // skip what we slept through
            }
            if (generation_ != session.generation) {
                generation_ = session.generation;
                if (reader_.isOpen()) position_ = reader_.head();
                epoch_ = 0;
                nextTime_ = 0;
                blankDeadline_ = monotonicNs() + 3 * frameNs(session.video.mode);
                announcedMode_ = 0;
            }
            step(session);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        busy_ = false;
        steps_++;
        changed_.notify_all();
    }
    reader_.close();
}

void Stream::step(const Session& session) {
    int64_t now = monotonicNs();
    int64_t interval = frameNs(session.video.mode);

    // The server may be restarted at any time; carry on with the new ring.
    if ((!reader_.isOpen() || !reader_.alive()) && now >= reopenAt_) {
        reopenAt_ = now + kReopenNs;
        if (reader_.open(path_)) position_ = reader_.head();
        epoch_ = 0;
    }

    // A card keeps delivering frames, marked as lacking a source, when there is
    // no usable signal. Applications rely on that.
    if (now >= blankDeadline_) {
        deliverBlank(session);
        blankDeadline_ = std::max(blankDeadline_ + interval, now);
        return;
    }

    int64_t timeout = std::min(blankDeadline_ - now, kMaxWaitNs);
    if (!reader_.isOpen()) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(timeout));
        return;
    }
    if (!reader_.wait(position_, timeout)) return;
    // An application that is too slow loses frames, but no more than necessary.
    if (reader_.head() - position_ > kSlots - 2) position_ = reader_.head() - kSlots / 2;

    FrameInfo info;
    uint64_t position = position_++;
    if (!reader_.read(position, info)) return;
    if (info.hasVideo && !(info.flags & bmdFrameHasNoInputSource)) announceFormat(session, info);
    if (info.hasVideo && !usable(info, session.video.mode)) return;
    if (!info.hasVideo && epoch_ != info.epoch) return;
    deliver(session, info, position);
    blankDeadline_ = monotonicNs() + 3 * interval;
}

void Stream::announceFormat(const Session& session, const FrameInfo& info) {
    if (!(session.video.flags & bmdVideoInputEnableFormatDetection)) return;
    bool rgb = info.detected & bmdDetectedVideoInputRGB444;
    uint32_t events = 0;
    if (info.mode == session.video.mode.id) announcedMode_ = 0;
    if (info.mode != session.video.mode.id && info.mode != announcedMode_) events |= bmdVideoInputDisplayModeChanged;
    // Reported once per change rather than per restart: an application is free
    // to keep its pixel format, since frames are converted.
    if (rgb != announcedRgb_ && rgb != isRgb(session.video.pixelFormat)) events |= bmdVideoInputColorspaceChanged;
    announcedRgb_ = rgb;
    if (!events) return;
    announcedMode_ = info.mode;

    const Header& header = reader_.header();
    for (uint32_t i = 0; i < header.modeCount; i++) {
        const ModeInfo& mode = header.modes[i];
        if (mode.id != info.mode) continue;
        if (mode.dominance != session.video.mode.dominance) events |= bmdVideoInputFieldDominanceChanged;
        auto object = ComPtr<DisplayMode>::adopt(new DisplayMode(mode));
        uint32_t detected = info.detected ? info.detected : uint32_t(bmdDetectedVideoInputYCbCr422);
        call(session, [&] {
            if (session.callback.formatChanged) session.callback.formatChanged(events, object.get(), detected);
        });
        return;
    }
}

void Stream::deliver(const Session& session, const FrameInfo& source, uint64_t position) {
    const VideoSettings& video = session.video;
    FrameInfo info = source;
    ComPtr<VideoFrame> frame;
    if (source.hasVideo) {
        info.pixelFormat = video.pixelFormat;
        info.rowBytes = rowBytesFor(video.pixelFormat, source.width);
        std::unique_ptr<FrameBuffer> buffer = video.allocator();
        void* bytes = nullptr;
        if (!buffer) return;  // the application is out of buffers: drop, as a card would
        buffer->startAccess(bmdBufferAccessWrite);
        if (buffer->getBytes(&bytes) == S_OK && bytes)
            convertFrame(source.pixelFormat, reader_.video(position), source.rowBytes, info.pixelFormat,
                         static_cast<uint8_t*>(bytes), info.rowBytes, source.width, source.height,
                         matrixFor(source, video.mode));
        buffer->endAccess(bmdBufferAccessWrite);
        if (!bytes) return;

        // Our time starts at zero and stays continuous when the source restarts.
        if (epoch_ != source.epoch) {
            epoch_ = source.epoch;
            offset_ = nextTime_ - source.streamTime;
        }
        info.streamTime += offset_;
        nextTime_ = info.streamTime + info.duration;

        const uint8_t* ancillary = reader_.ancillary(position);
        frame = ComPtr<VideoFrame>::adopt(
            new VideoFrame(info, std::move(buffer), {ancillary, ancillary + source.ancillaryBytes}));
    }

    ComPtr<AudioPacket> audio;
    if (session.audio.enabled && source.audioSamples) {
        const AudioSettings& wanted = session.audio;
        std::vector<uint8_t> data(size_t(source.audioSamples) * wanted.channels * wanted.bits / 8);
        convertAudio(reinterpret_cast<const int32_t*>(reader_.audio(position)), source.audioChannels, data.data(),
                     wanted.bits, wanted.channels, source.audioSamples);
        int64_t time = source.audioTime + rescale(offset_, 48000, video.mode.scale);
        audio = ComPtr<AudioPacket>::adopt(new AudioPacket(std::move(data), source.audioSamples, time));
    }
    if (reader_.intact(position)) deliverObjects(session, frame.get(), audio.get());
    else position_ = reader_.head() - 1;  // overwritten meanwhile; the newest frame leaves the most time
}

void Stream::deliverBlank(const Session& session) {
    const ModeInfo& mode = session.video.mode;
    FrameInfo info{};
    info.mode = mode.id;
    info.pixelFormat = session.video.pixelFormat;
    info.width = mode.width;
    info.height = mode.height;
    info.rowBytes = rowBytesFor(info.pixelFormat, mode.width);
    info.flags = bmdFrameHasNoInputSource;
    info.streamTime = nextTime_;
    info.duration = mode.duration;
    info.scale = mode.scale;
    info.hardwareTime = monotonicNs() + (reader_.isOpen() ? reader_.header().hardwareClockOffset.load() : 0);
    info.hardwareDuration = frameNs(mode);
    nextTime_ += mode.duration;
    epoch_ = 0;  // realign when real frames return

    std::unique_ptr<FrameBuffer> buffer = session.video.allocator();
    void* bytes = nullptr;
    if (!buffer) return;
    buffer->startAccess(bmdBufferAccessWrite);
    if (buffer->getBytes(&bytes) == S_OK && bytes)
        fillBlack(info.pixelFormat, static_cast<uint8_t*>(bytes), info.rowBytes, info.width, info.height);
    buffer->endAccess(bmdBufferAccessWrite);
    if (!bytes) return;
    auto frame = ComPtr<VideoFrame>::adopt(new VideoFrame(info, std::move(buffer), {}));

    ComPtr<AudioPacket> audio;
    if (session.audio.enabled) {
        int64_t begin = rescale(info.streamTime, 48000, mode.scale), end = rescale(nextTime_, 48000, mode.scale);
        std::vector<uint8_t> silence((end - begin) * session.audio.channels * session.audio.bits / 8);
        audio = ComPtr<AudioPacket>::adopt(new AudioPacket(std::move(silence), end - begin, begin));
    }
    deliverObjects(session, frame.get(), audio.get());
}

void Stream::deliverObjects(const Session& session, VideoFrame* frame, AudioPacket* audio) {
    if (!frame && !audio) return;
    call(session, [&] {
        if (frame && session.preview) session.preview(frame);
        if (session.callback.frameArrived) session.callback.frameArrived(frame, audio);
    });
}

}  // namespace deckmux
