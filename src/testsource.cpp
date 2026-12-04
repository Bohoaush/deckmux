// Colour bars and a tone, for trying things out without a card. A frame counter
// is embedded as timecode and as a moving marker.

#include <atomic>
#include <cmath>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "com.h"
#include "convert.h"
#include "source.h"

namespace deckmux {

namespace {

constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kSwitchNs = 5 * kSecond;

std::vector<ModeInfo> testModes() {
    constexpr uint32_t sd = bmdDisplayModeColorspaceRec601, hd = bmdDisplayModeColorspaceRec709;
    constexpr uint32_t upper = bmdUpperFieldFirst, lower = bmdLowerFieldFirst, full = bmdProgressiveFrame;
    return {
        {bmdModeNTSC, 720, 486, 1001, 30000, lower, sd, "NTSC"},
        {bmdModePAL, 720, 576, 1000, 25000, upper, sd, "PAL"},
        {bmdModeHD1080p2398, 1920, 1080, 1001, 24000, full, hd, "1080p23.98"},
        {bmdModeHD1080p24, 1920, 1080, 1000, 24000, full, hd, "1080p24"},
        {bmdModeHD1080p25, 1920, 1080, 1000, 25000, full, hd, "1080p25"},
        {bmdModeHD1080p2997, 1920, 1080, 1001, 30000, full, hd, "1080p29.97"},
        {bmdModeHD1080p30, 1920, 1080, 1000, 30000, full, hd, "1080p30"},
        {bmdModeHD1080i50, 1920, 1080, 1000, 25000, upper, hd, "1080i50"},
        {bmdModeHD1080i5994, 1920, 1080, 1001, 30000, upper, hd, "1080i59.94"},
        {bmdModeHD1080p50, 1920, 1080, 1000, 50000, full, hd, "1080p50"},
        {bmdModeHD1080p5994, 1920, 1080, 1001, 60000, full, hd, "1080p59.94"},
        {bmdModeHD1080p6000, 1920, 1080, 1000, 60000, full, hd, "1080p60"},
        {bmdModeHD720p50, 1280, 720, 1000, 50000, full, hd, "720p50"},
        {bmdModeHD720p5994, 1280, 720, 1001, 60000, full, hd, "720p59.94"},
        {bmdModeHD720p60, 1280, 720, 1000, 60000, full, hd, "720p60"},
        {bmdMode4K2160p25, 3840, 2160, 1000, 25000, full, hd, "2160p25"},
        {bmdMode4K2160p50, 3840, 2160, 1000, 50000, full, hd, "2160p50"},
        {bmdMode4K2160p5994, 3840, 2160, 1001, 60000, full, hd, "2160p59.94"},
        {bmdMode4K2160p60, 3840, 2160, 1000, 60000, full, hd, "2160p60"},
    };
}

class TestSource final : public Source {
public:
    TestSource(const InputConfig& config, const std::string& ringPath) : tenBit_(config.tenBit) {
        SourceInfo info;
        info.name = config.name.empty() ? "deckmux test" : config.name;
        info.model = "deckmux test";
        info.copies = config.copies;
        info.videoConnection = bmdVideoConnectionSDI;
        info.audioConnection = bmdAudioConnectionEmbedded;
        info.audioChannels = 16;
        info.modes = testModes();
        // Several modes, separated by commas, take turns.
        std::stringstream names(config.mode == "auto" ? "1080p25" : config.mode);
        for (std::string name; std::getline(names, name, ',');) {
            const ModeInfo* mode = findMode(info.modes, name);
            if (!mode) throw std::runtime_error("unknown mode " + name);
            modes_.push_back(*mode);
        }
        writer_ = std::make_unique<Writer>(ringPath, info);
        thread_ = std::thread([this] { run(); });
        log(info.name + ": generating test pattern");
    }

    ~TestSource() override {
        quit_ = true;
        thread_.join();
    }

    void check() override { writer_->beat(); }

private:
    void run() {
        for (size_t index = 0; !quit_; index = (index + 1) % modes_.size()) play(modes_[index]);
    }

    void play(const ModeInfo& mode) {
        uint32_t format = tenBit_ ? bmdFormat10BitYUV : bmdFormat8BitYUV;
        long rowBytes = rowBytesFor(format, mode.width);
        std::vector<uint8_t> bars = renderBars(mode, format, rowBytes);
        std::vector<uint8_t> white(rowBytes);
        fillWhite(format, white.data(), rowBytes);

        int64_t start = monotonicNs();
        for (int64_t frame = 0; !quit_; frame++) {
            int64_t due = start + frame * mode.duration * kSecond / mode.scale;
            if (modes_.size() > 1 && due - start > kSwitchNs) return;
            int64_t left = due - monotonicNs();
            if (left > 0) std::this_thread::sleep_for(std::chrono::nanoseconds(left));

            FrameInfo& info = writer_->begin();
            info.epoch = start;
            info.mode = mode.id;
            info.pixelFormat = format;
            info.width = mode.width;
            info.height = mode.height;
            info.rowBytes = rowBytes;
            info.detected = bmdDetectedVideoInputYCbCr422 |
                            (tenBit_ ? bmdDetectedVideoInput10BitDepth : bmdDetectedVideoInput8BitDepth);
            info.streamTime = frame * mode.duration;
            info.duration = mode.duration;
            info.scale = mode.scale;
            info.hardwareTime = due;
            info.hardwareDuration = mode.duration * kSecond / mode.scale;
            if (uint8_t* video = writer_->video(uint64_t(rowBytes) * mode.height)) {
                for (int line = 0; line < mode.height; line++) memcpy(video + line * rowBytes, bars.data(), rowBytes);
                long marker = frame * 4 % (mode.height - 16);
                for (long line = marker; line < marker + 16; line++)
                    memcpy(video + line * rowBytes, white.data(), rowBytes);
                info.hasVideo = 1;
            }
            addAudio(info, frame, mode);
            addTimecode(info, frame, mode);
            addAncillary(info);

            Header& header = writer_->header();
            header.currentMode = mode.id;
            header.currentFlags = info.detected;
            header.signalLocked = 1;
            writer_->publish();
        }
    }

    static std::vector<uint8_t> renderBars(const ModeInfo& mode, uint32_t format, long rowBytes) {
        static const uint32_t colors[] = {0xBFBFBF, 0xBFBF00, 0x00BFBF, 0x00BF00, 0xBF00BF, 0xBF0000, 0x0000BF, 0x000000};
        std::vector<uint32_t> rgb(mode.width);
        for (int x = 0; x < mode.width; x++) rgb[x] = 0xFF000000 | colors[x * 8 / mode.width];
        std::vector<uint8_t> row(rowBytes);
        convertFrame(bmdFormat8BitBGRA, reinterpret_cast<uint8_t*>(rgb.data()), mode.width * 4, format, row.data(),
                     rowBytes, mode.width, 1, mode.width <= 720 ? Matrix::Rec601 : Matrix::Rec709);
        return row;
    }

    static void fillWhite(uint32_t format, uint8_t* row, long rowBytes) {
        long width = format == bmdFormat8BitYUV ? rowBytes / 2 : rowBytes / 128 * 48;
        std::vector<uint32_t> rgb(width, 0xFFFFFFFF);
        convertFrame(bmdFormat8BitBGRA, reinterpret_cast<uint8_t*>(rgb.data()), width * 4, format, row, rowBytes,
                     width, 1, Matrix::Rec709);
    }

    // Channel n carries a tone of n * 250 Hz.
    void addAudio(FrameInfo& info, int64_t frame, const ModeInfo& mode) {
        int64_t begin = frame * mode.duration * 48000 / mode.scale;
        int64_t end = (frame + 1) * mode.duration * 48000 / mode.scale;
        info.audioTime = begin;
        info.audioSamples = end - begin;
        info.audioChannels = 16;
        int32_t* samples = reinterpret_cast<int32_t*>(writer_->audio());
        for (int64_t i = begin; i < end; i++)
            for (int channel = 1; channel <= 16; channel++)
                *samples++ = sineTable()[i * channel * 250 % 48000];
    }

    static const std::vector<int32_t>& sineTable() {
        static const std::vector<int32_t> table = [] {
            std::vector<int32_t> values(48000);
            for (int i = 0; i < 48000; i++) values[i] = std::sin(i * 2 * M_PI / 48000) * 0.1 * INT32_MAX;
            return values;
        }();
        return table;
    }

    static void addTimecode(FrameInfo& info, int64_t frame, const ModeInfo& mode) {
        int64_t rate = (mode.scale + mode.duration / 2) / mode.duration;
        int64_t seconds = frame / rate;
        auto bcd = [](int64_t value) { return uint32_t(value / 10 << 4 | value % 10); };
        uint32_t code = bcd(seconds / 3600 % 24) << 24 | bcd(seconds / 60 % 60) << 16 | bcd(seconds % 60) << 8 |
                        bcd(frame % rate);
        for (uint32_t format : {bmdTimecodeRP188Any, bmdTimecodeRP188VITC1})
            info.timecodes[info.timecodeCount++] = {format, code, 0, 0};
    }

    // An active format description, as a sample of ancillary data.
    void addAncillary(FrameInfo& info) {
        const uint8_t data[8] = {0x44, 0, 0, 0, 0, 0, 0, 0};
        AncillaryInfo entry{11, sizeof data, 0x41, 0x05, 0, 0};
        memcpy(writer_->ancillary(), &entry, sizeof entry);
        memcpy(writer_->ancillary() + sizeof entry, data, sizeof data);
        info.ancillaryBytes = sizeof entry + sizeof data;
    }

    const bool tenBit_;
    std::vector<ModeInfo> modes_;
    std::unique_ptr<Writer> writer_;
    std::atomic<bool> quit_{false};
    std::thread thread_;
};

}  // namespace

std::unique_ptr<Source> openTestSource(const InputConfig& config, const std::string& ringPath) {
    return std::make_unique<TestSource>(config, ringPath);
}

}  // namespace deckmux
