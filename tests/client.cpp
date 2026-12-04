// A DeckLink application, built with the unmodified SDK, that checks what it
// receives. Usage: client SCENARIO

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "com.h"
#include "DeckLinkAPIVideoInput_v11_5_1.h"
#include "DeckLinkAPIVideoInput_v14_2_1.h"
#include "DeckLinkAPIConfiguration_v15_3_1.h"
#include "DeckLinkAPI_v15_3_1.h"

using namespace deckmux;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "line %d: failed: %s\n", __LINE__, #condition);     \
            _exit(1);                                                           \
        }                                                                       \
    } while (0)

struct Event {
    ComPtr<IDeckLinkVideoInputFrame> video;
    ComPtr<IDeckLinkAudioInputPacket> audio;
};

class Callback : public ComObject<IDeckLinkInputCallback> {
public:
    std::function<void(IDeckLinkDisplayMode*, uint32_t)> onFormat;
    std::function<void(Event)> onFrame;

    HRESULT QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    HRESULT VideoInputFormatChanged(uint32_t, IDeckLinkDisplayMode* mode, uint32_t flags) override {
        if (onFormat) onFormat(mode, flags);
        return S_OK;
    }
    HRESULT VideoInputFrameArrived(IDeckLinkVideoInputFrame* video, IDeckLinkAudioInputPacket* audio) override {
        if (onFrame) onFrame({ComPtr<IDeckLinkVideoInputFrame>(video), ComPtr<IDeckLinkAudioInputPacket>(audio)});
        {
            std::lock_guard<std::mutex> lock(mutex_);
            frames_++;
        }
        changed_.notify_all();
        return S_OK;
    }
    void waitFor(int frames) {
        std::unique_lock<std::mutex> lock(mutex_);
        CHECK(changed_.wait_for(lock, std::chrono::seconds(15), [&] { return frames_ >= frames; }));
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    int frames_ = 0;
};

std::vector<ComPtr<IDeckLink>> devices() {
    auto iterator = ComPtr<IDeckLinkIterator>::adopt(CreateDeckLinkIteratorInstance());
    CHECK(iterator);
    std::vector<ComPtr<IDeckLink>> result;
    ComPtr<IDeckLink> device;
    while (iterator->Next(device.out()) == S_OK) result.push_back(device);
    return result;
}

ComPtr<IDeckLinkInput> firstInput() {
    auto all = devices();
    CHECK(!all.empty());
    auto input = all[0].as<IDeckLinkInput>(IID_IDeckLinkInput);
    CHECK(input);
    return input;
}

uint8_t* bytesOf(const ComPtr<IDeckLinkVideoInputFrame>& frame) {
    auto buffer = frame.as<IDeckLinkVideoBuffer>(IID_IDeckLinkVideoBuffer);
    void* bytes = nullptr;
    CHECK(buffer && buffer->StartAccess(bmdBufferAccessRead) == S_OK && buffer->GetBytes(&bytes) == S_OK);
    buffer->EndAccess(bmdBufferAccessRead);
    return static_cast<uint8_t*>(bytes);
}

bool hasSource(const Event& event) { return event.video && !(event.video->GetFlags() & bmdFrameHasNoInputSource); }

void list() {
    for (const auto& device : devices()) {
        const char* name;
        CHECK(device->GetDisplayName(&name) == S_OK);
        printf("%s\n", name);
        free(const_cast<char*>(name));
    }
}

// Continuous video, audio, timecode and ancillary data.
void capture() {
    auto input = firstInput();
    auto callback = ComPtr<Callback>::adopt(new Callback);
    int64_t nextVideo = 0, nextAudio = 0, samples = 0;
    int real = 0;
    uint32_t lastTimecode = 0;
    callback->onFrame = [&](Event event) {
        CHECK(event.video && event.audio);
        BMDTimeValue time, duration;
        CHECK(event.video->GetStreamTime(&time, &duration, 25000) == S_OK);
        CHECK(time == nextVideo && duration == 1000);
        nextVideo += duration;
        CHECK(event.audio->GetPacketTime(&time, 48000) == S_OK && time == nextAudio);
        nextAudio += event.audio->GetSampleFrameCount();
        samples += event.audio->GetSampleFrameCount();
        if (!hasSource(event)) {
            CHECK(real == 0);  // only while starting up
            return;
        }
        real++;
        ComPtr<IDeckLinkTimecode> timecode;
        CHECK(event.video->GetTimecode(bmdTimecodeRP188Any, timecode.out()) == S_OK);
        CHECK(timecode->GetBCD() != lastTimecode);
        lastTimecode = timecode->GetBCD();
        auto packets = event.video.as<IDeckLinkVideoFrameAncillaryPackets>(IID_IDeckLinkVideoFrameAncillaryPackets);
        ComPtr<IDeckLinkAncillaryPacket> packet;
        CHECK(packets && packets->GetFirstPacketByID(0x41, 0x05, packet.out()) == S_OK);
        const void* data;
        uint32_t size;
        CHECK(packet->GetBytes(bmdAncillaryPacketFormatUInt8, &data, &size) == S_OK && size == 8);
        CHECK(*static_cast<const uint8_t*>(data) == 0x44 && packet->GetLineNumber() == 11);
        void* audio;
        CHECK(event.audio->GetBytes(&audio) == S_OK);
        int peak = 0;
        for (int i = 0; i < event.audio->GetSampleFrameCount() * 8; i++) peak = std::max(peak, abs(static_cast<int16_t*>(audio)[i]));
        CHECK(peak > 3000 && peak < 3500);
    };
    CHECK(input->SetCallback(callback.get()) == S_OK);
    CHECK(input->EnableVideoInput(bmdModeHD1080p25, bmdFormat8BitYUV, bmdVideoInputFlagDefault) == S_OK);
    CHECK(input->EnableAudioInput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 8) == S_OK);
    CHECK(input->StartStreams() == S_OK);
    CHECK(input->StartStreams() == E_ACCESSDENIED);
    callback->waitFor(100);
    CHECK(input->StopStreams() == S_OK);
    CHECK(real > 90);
    CHECK(samples == nextVideo * 48000 / 25000);
}

// The grey, red and blue bars must look right in every pixel format.
void formats() {
    struct Expected {
        uint32_t format;
        std::function<std::vector<int>(const uint8_t*, int)> pixel;
        std::vector<std::vector<int>> colors;
        int tolerance;
    };
    auto word = [](const uint8_t* row, int x) { return reinterpret_cast<const uint32_t*>(row)[x]; };
    std::vector<std::vector<int>> rgb = {{191, 191, 191}, {191, 0, 0}, {0, 0, 191}};
    std::vector<std::vector<int>> rgb10 = {{720, 720, 720}, {64, 64, 64}, {64, 64, 64}};
    rgb10[1][0] = rgb10[2][2] = 720;
    std::vector<std::vector<int>> yuv = {{180, 128, 128}, {51, 109, 212}, {28, 212, 120}};
    std::vector<std::vector<int>> yuv10;
    for (auto color : yuv) yuv10.push_back({color[0] * 4, color[1] * 4, color[2] * 4});
    std::vector<Expected> cases = {
        {bmdFormat8BitYUV, [](const uint8_t* r, int x) { return std::vector<int>{r[x * 2 + 1], r[x * 2], r[x * 2 + 2]}; }, yuv, 1},
        {bmdFormat10BitYUV, [&](const uint8_t* r, int x) {
             uint32_t w = word(r, x / 6 * 4);
             return std::vector<int>{int(w >> 10 & 1023), int(w & 1023), int(w >> 20 & 1023)};
         }, yuv10, 4},
        {bmdFormat8BitBGRA, [](const uint8_t* r, int x) { return std::vector<int>{r[x * 4 + 2], r[x * 4 + 1], r[x * 4]}; }, rgb, 2},
        {bmdFormat8BitARGB, [](const uint8_t* r, int x) { return std::vector<int>{r[x * 4 + 1], r[x * 4 + 2], r[x * 4 + 3]}; }, rgb, 2},
        {bmdFormat10BitRGB, [&](const uint8_t* r, int x) {
             uint32_t w = __builtin_bswap32(word(r, x));
             return std::vector<int>{int(w >> 20 & 1023), int(w >> 10 & 1023), int(w & 1023)};
         }, rgb10, 6},
        {bmdFormat10BitRGBXLE, [&](const uint8_t* r, int x) {
             uint32_t w = word(r, x);
             return std::vector<int>{int(w >> 22 & 1023), int(w >> 12 & 1023), int(w >> 2 & 1023)};
         }, rgb10, 6},
    };
    const int positions[] = {96, 1296, 1536};  // even and divisible by six
    for (const Expected& expected : cases) {
        auto input = firstInput();
        auto callback = ComPtr<Callback>::adopt(new Callback);
        int checked = 0;
        callback->onFrame = [&](Event event) {
            if (!hasSource(event)) return;
            CHECK(event.video->GetPixelFormat() == expected.format);
            const uint8_t* row = bytesOf(event.video) + event.video->GetRowBytes() * 1079;
            for (int i = 0; i < 3; i++) {
                std::vector<int> pixel = expected.pixel(row, positions[i]);
                for (int c = 0; c < 3; c++) {
                    if (abs(pixel[c] - expected.colors[i][c]) <= expected.tolerance) continue;
                    fprintf(stderr, "format %08x bar %d component %d: %d, expected %d\n", expected.format, i, c, pixel[c], expected.colors[i][c]);
                    _exit(1);
                }
            }
            checked++;
        };
        bool supported = false;
        CHECK(input->DoesSupportVideoMode(bmdVideoConnectionSDI, bmdModeHD1080p25, expected.format, bmdNoVideoInputConversion,
                                          bmdSupportedVideoModeDefault, nullptr, &supported) == S_OK && supported);
        CHECK(input->SetCallback(callback.get()) == S_OK);
        CHECK(input->EnableVideoInput(bmdModeHD1080p25, expected.format, bmdVideoInputFlagDefault) == S_OK);
        CHECK(input->StartStreams() == S_OK);
        callback->waitFor(8);
        CHECK(input->StopStreams() == S_OK);
        CHECK(checked > 3);
    }
}

// Starts in the wrong mode and follows the signal, the way the manual describes.
void detection() {
    auto input = firstInput();
    auto callback = ComPtr<Callback>::adopt(new Callback);
    std::vector<uint32_t> modes;
    std::atomic<uint32_t> current{bmdModeNTSC};
    std::atomic<int> matching{0};
    callback->onFormat = [&](IDeckLinkDisplayMode* mode, uint32_t) {
        modes.push_back(current = mode->GetDisplayMode());
        CHECK(input->PauseStreams() == S_OK);
        CHECK(input->EnableVideoInput(current, bmdFormat8BitYUV, bmdVideoInputEnableFormatDetection) == S_OK);
        CHECK(input->FlushStreams() == S_OK);
        CHECK(input->StartStreams() == S_OK);
    };
    callback->onFrame = [&](Event event) {
        if (!hasSource(event)) return;
        CHECK(event.video->GetHeight() == (current == bmdModeHD720p50 ? 720 : 1080));
        matching++;
    };
    CHECK(input->SetCallback(callback.get()) == S_OK);
    CHECK(input->EnableVideoInput(bmdModeNTSC, bmdFormat8BitYUV, bmdVideoInputEnableFormatDetection) == S_OK);
    CHECK(input->StartStreams() == S_OK);
    std::this_thread::sleep_for(std::chrono::seconds(11));
    CHECK(input->StopStreams() == S_OK);
    CHECK(modes.size() == 3 || modes.size() == 4);
    for (size_t i = 1; i < modes.size(); i++) CHECK(modes[i] != modes[i - 1]);
    CHECK(matching > 250);
}

// An application built with an older SDK, using its own frame memory.
void legacy() {
    struct Allocator : ComObject<IDeckLinkMemoryAllocator_v14_2_1> {
        std::atomic<int> outstanding{0}, total{0};
        HRESULT QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
        HRESULT AllocateBuffer(uint32_t size, void** buffer) override {
            outstanding++, total++;
            return (*buffer = malloc(size)) ? S_OK : E_OUTOFMEMORY;
        }
        HRESULT ReleaseBuffer(void* buffer) override {
            outstanding--;
            free(buffer);
            return S_OK;
        }
        HRESULT Commit() override { return S_OK; }
        HRESULT Decommit() override { return S_OK; }
    };
    struct OldCallback : ComObject<IDeckLinkInputCallback_v11_5_1> {
        std::atomic<int> frames{0};
        HRESULT QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
        HRESULT VideoInputFormatChanged(uint32_t, IDeckLinkDisplayMode*, uint32_t) override { return S_OK; }
        HRESULT VideoInputFrameArrived(IDeckLinkVideoInputFrame_v14_2_1* video, IDeckLinkAudioInputPacket*) override {
            void* bytes = nullptr;
            CHECK(video->GetWidth() == 1920 && video->GetBytes(&bytes) == S_OK && bytes);
            frames++;
            return S_OK;
        }
    };
    auto input = devices()[0].as<IDeckLinkInput_v11_5_1>(IID_IDeckLinkInput_v11_5_1);
    CHECK(input);
    auto allocator = ComPtr<Allocator>::adopt(new Allocator);
    auto callback = ComPtr<OldCallback>::adopt(new OldCallback);
    CHECK(input->SetVideoInputFrameMemoryAllocator(allocator.get()) == S_OK);
    CHECK(input->SetCallback(callback.get()) == S_OK);
    CHECK(input->EnableVideoInput(bmdModeHD1080p25, bmdFormat8BitYUV, bmdVideoInputFlagDefault) == S_OK);
    CHECK(input->StartStreams() == S_OK);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    CHECK(input->StopStreams() == S_OK);
    CHECK(callback->frames > 15 && allocator->total >= callback->frames && allocator->outstanding == 0);
}

// The calls FFmpeg's decklink input makes, in its order: find the device by name,
// detect the format starting from NTSC, then reconfigure while paused.
void ffmpeg(const std::string& name) {
    struct FfmpegAllocator : ComObject<IDeckLinkMemoryAllocator_v14_2_1> {
        HRESULT QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
        HRESULT AllocateBuffer(uint32_t size, void** buffer) override {
            return (*buffer = malloc(size)) ? S_OK : E_OUTOFMEMORY;
        }
        HRESULT ReleaseBuffer(void* buffer) override { return free(buffer), S_OK; }
        HRESULT Commit() override { return S_OK; }
        HRESULT Decommit() override { return S_OK; }
    };
    struct FfmpegCallback : ComObject<IDeckLinkInputCallback_v14_2_1> {
        std::atomic<bool> detecting{true};
        std::atomic<uint32_t> mode{bmdModeUnknown};
        std::atomic<int> frames{0}, audio{0};
        HRESULT QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
        HRESULT VideoInputFormatChanged(uint32_t, IDeckLinkDisplayMode* changed, uint32_t) override {
            mode = changed->GetDisplayMode();
            return S_OK;
        }
        HRESULT VideoInputFrameArrived(IDeckLinkVideoInputFrame_v14_2_1* video, IDeckLinkAudioInputPacket* sound) override {
            if (detecting || !video || video->GetFlags() & bmdFrameHasNoInputSource) return S_OK;
            void* bytes = nullptr;
            CHECK(video->GetBytes(&bytes) == S_OK && bytes);
            frames++;
            if (sound) audio++;
            return S_OK;
        }
    };
    ComPtr<IDeckLink> device;
    for (const auto& candidate : devices()) {
        auto attributes = candidate.as<IDeckLinkProfileAttributes_v15_3_1>(IID_IDeckLinkProfileAttributes_v15_3_1);
        const char* text = nullptr;
        CHECK(attributes && attributes->GetString(BMDDeckLinkDisplayName, &text) == S_OK);
        if (name == text) device = candidate;
        free(const_cast<char*>(text));
    }
    if (!device) {
        fprintf(stderr, "%s: no such device\n", name.c_str());
        _exit(1);
    }
    auto attributes = device.as<IDeckLinkProfileAttributes_v15_3_1>(IID_IDeckLinkProfileAttributes_v15_3_1);
    CHECK(device.as<IDeckLinkConfiguration_v15_3_1>(IID_IDeckLinkConfiguration_v15_3_1));
    auto input = device.as<IDeckLinkInput_v14_2_1>(IID_IDeckLinkInput_v14_2_1);
    CHECK(input);
    auto callback = ComPtr<FfmpegCallback>::adopt(new FfmpegCallback);
    auto allocator = ComPtr<FfmpegAllocator>::adopt(new FfmpegAllocator);
    CHECK(input->SetCallback(callback.get()) == S_OK);
    CHECK(input->SetVideoInputFrameMemoryAllocator(allocator.get()) == S_OK);
    bool detects = false;
    CHECK(attributes->GetFlag(BMDDeckLinkSupportsInputFormatDetection, &detects) == S_OK && detects);
    CHECK(input->EnableVideoInput(bmdModeNTSC, bmdFormat8BitYUV, bmdVideoInputEnableFormatDetection) == S_OK);
    CHECK(input->StartStreams() == S_OK);
    for (int i = 0; i < 30 && callback->mode == bmdModeUnknown; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(input->PauseStreams() == S_OK);
    CHECK(input->FlushStreams() == S_OK);
    callback->detecting = false;
    uint32_t mode = callback->mode, actual = mode;
    CHECK(mode != bmdModeUnknown);
    bool supported = false;
    CHECK(input->DoesSupportVideoMode(bmdVideoConnectionUnspecified, mode, bmdFormat8BitYUV, bmdNoVideoInputConversion,
                                      bmdSupportedVideoModeDefault, &actual, &supported) == S_OK && supported && actual == mode);
    CHECK(input->EnableAudioInput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 2) == S_OK);
    CHECK(input->EnableVideoInput(mode, bmdFormat8BitYUV, bmdVideoInputFlagDefault) == S_OK);
    CHECK(input->StartStreams() == S_OK);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    CHECK(input->StopStreams() == S_OK);
    CHECK(callback->frames > 40 && callback->audio == callback->frames);
}

// Rapid reconfiguration, and dropping the device without stopping it first.
void lifecycle() {
    for (int round = 0; round < 30; round++) {
        auto input = firstInput();
        auto callback = ComPtr<Callback>::adopt(new Callback);
        input->SetCallback(callback.get());
        CHECK(input->StartStreams() == E_UNEXPECTED);
        CHECK(input->EnableVideoInput(bmdModeHD1080p25, bmdFormat8BitYUV, bmdVideoInputFlagDefault) == S_OK);
        CHECK(input->StartStreams() == S_OK);
        if (round % 3 == 0) callback->waitFor(2);
        if (round % 3 == 1) CHECK(input->PauseStreams() == S_OK);
        if (round % 2) {
            CHECK(input->StopStreams() == S_OK);
            CHECK(input->StopStreams() == E_ACCESSDENIED);
            input->SetCallback(nullptr);
        }
    }
    // The last reference may go away inside a callback.
    IDeckLinkInput* input = nullptr;
    CHECK(devices()[0]->QueryInterface(IID_IDeckLinkInput, reinterpret_cast<void**>(&input)) == S_OK);
    auto callback = ComPtr<Callback>::adopt(new Callback);
    std::atomic<bool> released{false};
    callback->onFrame = [&](Event) {
        if (!released.exchange(true)) input->Release();
    };
    input->SetCallback(callback.get());
    CHECK(input->EnableVideoInput(bmdModeHD1080p25, bmdFormat8BitYUV, bmdVideoInputFlagDefault) == S_OK);
    CHECK(input->StartStreams() == S_OK);
    callback->waitFor(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
}

// Survives the server being restarted: real frames, then blanks, then real again.
void restart() {
    auto input = firstInput();
    auto callback = ComPtr<Callback>::adopt(new Callback);
    int64_t next = 0;
    std::string history;
    callback->onFrame = [&](Event event) {
        BMDTimeValue time, duration;
        event.video->GetStreamTime(&time, &duration, 25000);
        CHECK(time >= next);
        next = time + duration;
        char state = hasSource(event) ? 'S' : '-';
        if (history.empty() || history.back() != state) history += state;
    };
    input->SetCallback(callback.get());
    CHECK(input->EnableVideoInput(bmdModeHD1080p25, bmdFormat8BitYUV, bmdVideoInputFlagDefault) == S_OK);
    CHECK(input->StartStreams() == S_OK);
    std::this_thread::sleep_for(std::chrono::seconds(7));
    CHECK(input->StopStreams() == S_OK);
    if (history != "S-S") fprintf(stderr, "history: %s\n", history.c_str());
    CHECK(history == "S-S");
}

void discovery() {
    struct Listener : ComObject<IDeckLinkDeviceNotificationCallback> {
        std::atomic<int> arrived{0};
        HRESULT QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
        HRESULT DeckLinkDeviceArrived(IDeckLink*) override { return arrived++, S_OK; }
        HRESULT DeckLinkDeviceRemoved(IDeckLink*) override { return S_OK; }
    };
    auto discovery = ComPtr<IDeckLinkDiscovery>::adopt(CreateDeckLinkDiscoveryInstance());
    auto listener = ComPtr<Listener>::adopt(new Listener);
    CHECK(discovery && discovery->InstallDeviceNotifications(listener.get()) == S_OK);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(discovery->UninstallDeviceNotifications() == S_OK);
    CHECK(listener->arrived == int(devices().size()) && listener->arrived > 0);
}

int main(int, char** argv) {
    std::string scenario = argv[1] ? argv[1] : "";
    if (scenario == "list") list();
    else if (scenario == "capture") capture();
    else if (scenario == "formats") formats();
    else if (scenario == "detection") detection();
    else if (scenario == "legacy") legacy();
    else if (scenario == "lifecycle") lifecycle();
    else if (scenario == "restart") restart();
    else if (scenario == "discovery") discovery();
    else if (scenario == "ffmpeg" && argv[2]) ffmpeg(argv[2]);
    else return 2;
}
