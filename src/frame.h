// The objects a virtual input hands to an application: video frames, audio
// packets, timecodes, ancillary packets and display modes.
#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "com.h"
#include "shm.h"

#include "DeckLinkAPIVideoInput_v14_2_1.h"
#include "DeckLinkAPI_v11_5.h"
#include "DeckLinkAPI_v15_2.h"
#include "DeckLinkAPI_v15_3_1.h"

namespace deckmux {

// value * multiplier / divisor without overflow, rounded down.
int64_t rescale(int64_t value, int64_t multiplier, int64_t divisor);

class DisplayMode final : public ComObject<IDeckLinkDisplayMode> {
public:
    explicit DisplayMode(const ModeInfo& info) : info_(info) {}

    HRESULT QueryInterface(REFIID iid, void** result) override;
    HRESULT GetName(const char** name) override { return giveString(info_.name, name); }
    BMDDisplayMode GetDisplayMode() override { return info_.id; }
    long GetWidth() override { return info_.width; }
    long GetHeight() override { return info_.height; }
    HRESULT GetFrameRate(BMDTimeValue* duration, BMDTimeScale* scale) override;
    BMDFieldDominance GetFieldDominance() override { return info_.dominance; }
    BMDDisplayModeFlags GetFlags() override { return info_.flags; }

private:
    ModeInfo info_;
};

class DisplayModeIterator final : public ComObject<IDeckLinkDisplayModeIterator> {
public:
    explicit DisplayModeIterator(std::vector<ModeInfo> modes) : modes_(std::move(modes)) {}

    HRESULT QueryInterface(REFIID iid, void** result) override;
    HRESULT Next(IDeckLinkDisplayMode** mode) override;

private:
    std::vector<ModeInfo> modes_;
    size_t next_ = 0;
};

// Memory behind one video frame. Applications may supply their own.
class FrameBuffer {
public:
    virtual ~FrameBuffer() = default;
    virtual HRESULT getBytes(void** bytes) = 0;
    virtual HRESULT startAccess(BMDBufferAccessFlags) { return S_OK; }
    virtual HRESULT endAccess(BMDBufferAccessFlags) { return S_OK; }
    // The application's own buffer object, if it has one.
    virtual IUnknown* custom() { return nullptr; }
};

// Returns null when no memory is available.
using FrameAllocator = std::function<std::unique_ptr<FrameBuffer>()>;

FrameAllocator heapAllocator(size_t size);
FrameAllocator legacyAllocator(IDeckLinkMemoryAllocator_v14_2_1* allocator, size_t size);
FrameAllocator customAllocator(IDeckLinkVideoBufferAllocator* allocator);
FrameAllocator customAllocator(IDeckLinkVideoBufferAllocator_v15_3_1* allocator);

// Implements the frame interfaces of every supported SDK generation at once.
class VideoFrame final
    : public ComObject<IDeckLinkVideoInputFrame, IDeckLinkVideoInputFrame_v14_2_1, IDeckLinkVideoBuffer,
                       IDeckLinkVideoBuffer_v15_3_1, IDeckLinkVideoFrameAncillaryPackets,
                       IDeckLinkVideoFrameAncillaryPackets_v15_2, IDeckLinkVideoFrameMetadataExtensions,
                       IDeckLinkVideoFrameMetadataExtensions_v11_5> {
public:
    // `info` describes the frame as delivered, after any conversion.
    VideoFrame(const FrameInfo& info, std::unique_ptr<FrameBuffer> buffer, std::vector<uint8_t> ancillary)
        : info_(info), buffer_(std::move(buffer)), ancillary_(std::move(ancillary)) {}

    HRESULT QueryInterface(REFIID iid, void** result) override;

    long GetWidth() override { return info_.width; }
    long GetHeight() override { return info_.height; }
    long GetRowBytes() override { return info_.rowBytes; }
    BMDPixelFormat GetPixelFormat() override { return info_.pixelFormat; }
    BMDFrameFlags GetFlags() override { return info_.flags; }
    HRESULT GetTimecode(BMDTimecodeFormat format, IDeckLinkTimecode** timecode) override;
    HRESULT GetAncillaryData(IDeckLinkVideoFrameAncillary** ancillary) override;
    HRESULT GetStreamTime(BMDTimeValue* time, BMDTimeValue* duration, BMDTimeScale scale) override;
    HRESULT GetHardwareReferenceTimestamp(BMDTimeScale scale, BMDTimeValue* time, BMDTimeValue* duration) override;

    HRESULT GetBytes(void** bytes) override { return bytes ? buffer_->getBytes(bytes) : E_POINTER; }
    HRESULT GetSize(uint64_t* size) override { return give(uint64_t(info_.rowBytes) * info_.height, size); }
    HRESULT StartAccess(BMDBufferAccessFlags flags) override { return buffer_->startAccess(flags); }
    HRESULT EndAccess(BMDBufferAccessFlags flags) override { return buffer_->endAccess(flags); }

    HRESULT GetPacketIterator(IDeckLinkAncillaryPacketIterator** iterator) override;
    HRESULT GetPacketIterator(IDeckLinkAncillaryPacketIterator_v15_2** iterator) override;
    HRESULT GetFirstPacketByID(uint8_t did, uint8_t sdid, IDeckLinkAncillaryPacket** packet) override;
    HRESULT GetFirstPacketByID(uint8_t did, uint8_t sdid, IDeckLinkAncillaryPacket_v15_2** packet) override;
    HRESULT AttachPacket(IDeckLinkAncillaryPacket*) override { return E_NOTIMPL; }
    HRESULT AttachPacket(IDeckLinkAncillaryPacket_v15_2*) override { return E_NOTIMPL; }
    HRESULT DetachPacket(IDeckLinkAncillaryPacket*) override { return E_NOTIMPL; }
    HRESULT DetachPacket(IDeckLinkAncillaryPacket_v15_2*) override { return E_NOTIMPL; }
    HRESULT DetachAllPackets() override { return E_NOTIMPL; }

    HRESULT GetInt(BMDDeckLinkFrameMetadataID id, int64_t* value) override;
    HRESULT GetFloat(BMDDeckLinkFrameMetadataID id, double* value) override;
    HRESULT GetFlag(BMDDeckLinkFrameMetadataID, bool*) override { return E_INVALIDARG; }
    HRESULT GetString(BMDDeckLinkFrameMetadataID, const char**) override { return E_INVALIDARG; }
    HRESULT GetBytes(BMDDeckLinkFrameMetadataID, void*, uint32_t*) override { return E_INVALIDARG; }

private:
    template <typename Iterator>
    HRESULT packetIterator(Iterator** iterator);
    template <typename Packet>
    HRESULT firstPacket(uint8_t did, uint8_t sdid, Packet** packet);

    FrameInfo info_;
    std::unique_ptr<FrameBuffer> buffer_;
    std::vector<uint8_t> ancillary_;
};

class AudioPacket final : public ComObject<IDeckLinkAudioInputPacket> {
public:
    // `time` is in samples at 48 kHz.
    AudioPacket(std::vector<uint8_t> data, long samples, int64_t time)
        : data_(std::move(data)), samples_(samples), time_(time) {}

    HRESULT QueryInterface(REFIID iid, void** result) override;
    long GetSampleFrameCount() override { return samples_; }
    HRESULT GetBytes(void** buffer) override { return give<void*>(data_.data(), buffer); }
    HRESULT GetPacketTime(BMDTimeValue* time, BMDTimeScale scale) override;

private:
    std::vector<uint8_t> data_;
    long samples_;
    int64_t time_;
};

}  // namespace deckmux
