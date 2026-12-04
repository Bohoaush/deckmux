// Delivers the frames of one ring to an application's callback, behaving like
// the capture side of a DeckLink card.
#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "frame.h"

namespace deckmux {

// The application's callbacks, whichever interface generation they belong to.
struct InputCallback {
    std::function<void(uint32_t events, IDeckLinkDisplayMode*, uint32_t flags)> formatChanged;
    std::function<void(VideoFrame*, AudioPacket*)> frameArrived;
};
using PreviewCallback = std::function<void(VideoFrame*)>;

struct VideoSettings {
    bool enabled = false;
    ModeInfo mode{};
    uint32_t pixelFormat = 0, flags = 0;
    FrameAllocator allocator;
};

struct AudioSettings {
    bool enabled = false;
    uint32_t bits = 16, channels = 2;
};

// Owned jointly by the device and the worker thread: an application may drop
// its last reference to the device from inside a callback.
class Stream : public std::enable_shared_from_this<Stream> {
public:
    explicit Stream(std::string path) : path_(std::move(path)) {}

    HRESULT enableVideo(VideoSettings settings);
    HRESULT disableVideo();
    HRESULT enableAudio(AudioSettings settings);
    HRESULT disableAudio();
    HRESULT start();
    HRESULT stop();
    HRESULT pause();
    HRESULT setCallback(InputCallback callback);
    HRESULT setPreview(PreviewCallback callback);
    VideoSettings video();
    bool running();
    // Ends the worker thread. The stream cannot be used afterwards.
    void shutdown();

private:
    struct Session {
        uint64_t generation = 0;  // changes when capture time restarts
        uint64_t revision = 0;    // changes with every setting
        VideoSettings video;
        AudioSettings audio;
        InputCallback callback;
        PreviewCallback preview;
    };

    void waitUntilIdle(std::unique_lock<std::mutex>& lock);
    template <typename Function>
    void call(const Session& session, Function function);

    // Worker thread only.
    void run();
    void step(const Session& session);
    void deliver(const Session& session, const FrameInfo& info, uint64_t position);
    void deliverBlank(const Session& session);
    void deliverObjects(const Session& session, VideoFrame* frame, AudioPacket* audio);
    void announceFormat(const Session& session, const FrameInfo& info);

    const std::string path_;

    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread thread_;
    Session session_;
    bool running_ = false, paused_ = false, quit_ = false;
    bool busy_ = false;   // the worker may be using the application's objects
    uint64_t steps_ = 0;  // times it has let go of them

    Reader reader_;
    uint64_t generation_ = 0;      // of the session these fields belong to
    uint64_t position_ = 0;        // next frame in the ring
    uint64_t epoch_ = 0;           // stream clock that offset_ refers to
    int64_t offset_ = 0;           // from the source's stream time to ours
    int64_t nextTime_ = 0;         // stream time after the last delivered frame
    int64_t blankDeadline_ = 0;    // when to make up a frame if none has arrived
    int64_t reopenAt_ = 0;
    uint32_t announcedMode_ = 0;
    bool announcedRgb_ = false;
};

}  // namespace deckmux
