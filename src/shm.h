// Shared-memory ring that carries captured frames from `deckmux serve` to the
// virtual DeckLink inputs inside other applications.
//
// One writer, any number of readers. Readers map the file read-only and never
// signal back, so a slow or crashed application cannot disturb the capture or
// the other applications. Every slot is guarded by a sequence lock.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace deckmux {

constexpr uint32_t kMagic = 0x58554D44;  // "DMUX"
constexpr uint32_t kProtocol = 1;
constexpr uint32_t kSlots = 8;
constexpr uint32_t kMaxModes = 192;
constexpr uint32_t kMaxAudioChannels = 16;
constexpr uint32_t kMaxAudioSamples = 4096;  // per frame, 48 kHz
constexpr uint32_t kAudioBytes = kMaxAudioChannels * kMaxAudioSamples * 4;
constexpr uint32_t kAncillaryBytes = 128 * 1024;
constexpr uint32_t kPageSize = 4096;

struct ModeInfo {
    uint32_t id;  // BMDDisplayMode
    int32_t width, height;
    int64_t duration, scale;  // frame rate = scale / duration
    uint32_t dominance, flags;
    char name[32];
};

struct TimecodeInfo {
    uint32_t format, bcd, flags, userBits;
};

struct MetadataInfo {
    uint32_t id, isFloat;
    int64_t integer;
    double real;
};

// Header of one ancillary packet, followed by `size` data bytes.
struct AncillaryInfo {
    uint32_t line, size;
    uint8_t did, sdid, stream, reserved;
};

struct FrameInfo {
    uint64_t epoch;  // changes whenever the stream clock restarts
    uint32_t mode, pixelFormat;
    int32_t width, height, rowBytes;
    uint32_t hasVideo, flags, detected;
    int64_t streamTime, duration, scale;
    int64_t hardwareTime, hardwareDuration;  // nanoseconds
    int64_t audioTime;                       // in 48 kHz samples
    uint32_t audioSamples, audioChannels;    // 32-bit interleaved
    uint32_t ancillaryBytes;
    uint32_t timecodeCount, metadataCount;
    TimecodeInfo timecodes[8];
    MetadataInfo metadata[16];
};

struct alignas(64) Slot {
    std::atomic<uint64_t> sequence;  // 2n+1 while frame n is written, 2n+2 when complete
    FrameInfo info;
};

struct Header {
    uint32_t magic, protocol;
    uint64_t fileSize, payloadOffset, payloadStride, videoCapacity;
    char name[128];
    char model[128];
    uint32_t copies;  // number of virtual inputs to present
    uint32_t videoConnection, audioConnection;
    uint32_t audioChannels;
    uint32_t modeCount;
    ModeInfo modes[kMaxModes];

    std::atomic<uint64_t> heartbeat;  // monotonic ns, 0 once the server has shut down
    std::atomic<int64_t> hardwareClockOffset;
    std::atomic<uint32_t> currentMode, currentFlags, signalLocked;

    alignas(64) std::atomic<uint64_t> head;  // number of frames published so far
    std::atomic<uint32_t> futex;             // bumped on every publish
    Slot slots[kSlots];
};

int64_t monotonicNs();

// Directory that holds the rings: $DECKMUX_DIR or /dev/shm.
std::string ringDirectory();
std::vector<std::string> listRings(const std::string& directory);

// What a source offers; fixed for the lifetime of a ring.
struct SourceInfo {
    std::string name, model;
    uint32_t copies = 1;
    uint32_t videoConnection = 1, audioConnection = 1, audioChannels = 2;
    std::vector<ModeInfo> modes;
};

class Writer {
public:
    Writer(const std::string& path, const SourceInfo& info);
    ~Writer();
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    // begin() hands out the slot for the next frame; fill it, then publish().
    FrameInfo& begin();
    uint8_t* audio();
    uint8_t* ancillary();
    // Null if the frame is too large or shared memory is exhausted.
    uint8_t* video(uint64_t bytes);
    void publish();

    void beat();
    Header& header() { return *header_; }

private:
    uint8_t* payload();

    std::string path_;
    int fd_ = -1;
    Header* header_ = nullptr;
    uint64_t reserved_ = 0;
};

class Reader {
public:
    ~Reader() { close(); }
    Reader() = default;
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    bool open(const std::string& path);
    void close();
    bool isOpen() const { return header_ != nullptr; }
    bool alive() const;  // the server is still running

    uint64_t head() const { return header_->head.load(std::memory_order_acquire); }
    // Waits until frame `position` exists or the timeout expires.
    bool wait(uint64_t position, int64_t timeoutNs) const;
    // Copies the frame's description. False if it has already been overwritten.
    bool read(uint64_t position, FrameInfo& info) const;
    // Check after copying payload: was it stable the whole time?
    bool intact(uint64_t position) const;

    const uint8_t* audio(uint64_t position) const;
    const uint8_t* ancillary(uint64_t position) const;
    const uint8_t* video(uint64_t position) const;
    const Header& header() const { return *header_; }

private:
    const uint8_t* payload(uint64_t position) const;

    const Header* header_ = nullptr;
    uint64_t size_ = 0;
};

}  // namespace deckmux
