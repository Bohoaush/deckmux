#include "frame.h"

#include <cstdio>
#include <mutex>

namespace deckmux {

namespace {

class Timecode final : public ComObject<IDeckLinkTimecode> {
public:
    explicit Timecode(const TimecodeInfo& info) : info_(info) {}

    HRESULT QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        return offer<IDeckLinkTimecode>(this, iid, IID_IUnknown, result) ||
                       offer<IDeckLinkTimecode>(this, iid, IID_IDeckLinkTimecode, result)
                   ? S_OK
                   : E_NOINTERFACE;
    }
    BMDTimecodeBCD GetBCD() override { return info_.bcd; }
    HRESULT GetComponents(uint8_t* hours, uint8_t* minutes, uint8_t* seconds, uint8_t* frames) override {
        if (hours) *hours = decimal(24);
        if (minutes) *minutes = decimal(16);
        if (seconds) *seconds = decimal(8);
        if (frames) *frames = decimal(0);
        return S_OK;
    }
    HRESULT GetString(const char** timecode) override {
        char text[32];
        char separator = info_.flags & bmdTimecodeIsDropFrame ? ';' : ':';
        snprintf(text, sizeof text, "%02u:%02u:%02u%c%02u", decimal(24), decimal(16), decimal(8), separator, decimal(0));
        return giveString(text, timecode);
    }
    BMDTimecodeFlags GetFlags() override { return info_.flags; }
    HRESULT GetTimecodeUserBits(BMDTimecodeUserBits* bits) override { return give(info_.userBits, bits); }

private:
    unsigned decimal(int shift) const { return (info_.bcd >> (shift + 4) & 15) * 10 + (info_.bcd >> shift & 15); }

    TimecodeInfo info_;
};

class AncillaryPacket final : public ComObject<IDeckLinkAncillaryPacket, IDeckLinkAncillaryPacket_v15_2> {
public:
    AncillaryPacket(const AncillaryInfo& info, const uint8_t* data)
        : info_(info), narrow_(data, data + info.size), wide_(data, data + info.size) {}

    HRESULT QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        return offer<IDeckLinkAncillaryPacket>(this, iid, IID_IUnknown, result) ||
                       offer<IDeckLinkAncillaryPacket>(this, iid, IID_IDeckLinkAncillaryPacket, result) ||
                       offer<IDeckLinkAncillaryPacket_v15_2>(this, iid, IID_IDeckLinkAncillaryPacket_v15_2, result)
                   ? S_OK
                   : E_NOINTERFACE;
    }
    HRESULT GetBytes(BMDAncillaryPacketFormat format, const void** data, uint32_t* size) override {
        if (format != bmdAncillaryPacketFormatUInt8 && format != bmdAncillaryPacketFormatUInt16) return E_NOTIMPL;
        bool wide = format == bmdAncillaryPacketFormatUInt16;
        if (data) *data = wide ? static_cast<const void*>(wide_.data()) : narrow_.data();
        if (size) *size = info_.size * (wide ? 2 : 1);
        return S_OK;
    }
    uint8_t GetDID() override { return info_.did; }
    uint8_t GetSDID() override { return info_.sdid; }
    uint32_t GetLineNumber() override { return info_.line; }
    uint8_t GetDataStreamIndex() override { return info_.stream; }
    BMDAncillaryDataSpace GetDataSpace() override { return bmdAncillaryDataSpaceVANC; }

private:
    AncillaryInfo info_;
    std::vector<uint8_t> narrow_;
    std::vector<uint16_t> wide_;
};

std::vector<ComPtr<AncillaryPacket>> parseAncillary(const std::vector<uint8_t>& data) {
    std::vector<ComPtr<AncillaryPacket>> packets;
    AncillaryInfo info;
    for (size_t offset = 0; offset + sizeof info <= data.size(); offset += info.size) {
        memcpy(&info, data.data() + offset, sizeof info);
        offset += sizeof info;
        if (info.size > data.size() - offset) break;
        packets.push_back(ComPtr<AncillaryPacket>::adopt(new AncillaryPacket(info, data.data() + offset)));
    }
    return packets;
}

class AncillaryIterator final
    : public ComObject<IDeckLinkAncillaryPacketIterator, IDeckLinkAncillaryPacketIterator_v15_2> {
public:
    explicit AncillaryIterator(std::vector<ComPtr<AncillaryPacket>> packets) : packets_(std::move(packets)) {}

    HRESULT QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        using Current = IDeckLinkAncillaryPacketIterator;
        using Legacy = IDeckLinkAncillaryPacketIterator_v15_2;
        return offer<Current>(this, iid, IID_IUnknown, result) ||
                       offer<Current>(this, iid, IID_IDeckLinkAncillaryPacketIterator, result) ||
                       offer<Legacy>(this, iid, IID_IDeckLinkAncillaryPacketIterator_v15_2, result)
                   ? S_OK
                   : E_NOINTERFACE;
    }
    HRESULT Next(IDeckLinkAncillaryPacket** packet) override { return next(packet); }
    HRESULT Next(IDeckLinkAncillaryPacket_v15_2** packet) override { return next(packet); }

private:
    template <typename Packet>
    HRESULT next(Packet** packet) {
        if (!packet) return E_POINTER;
        *packet = nullptr;
        if (next_ == packets_.size()) return S_FALSE;
        *packet = packets_[next_++].get();
        (*packet)->AddRef();
        return S_OK;
    }

    std::vector<ComPtr<AncillaryPacket>> packets_;
    size_t next_ = 0;
};

}  // namespace

int64_t rescale(int64_t value, int64_t multiplier, int64_t divisor) {
    __int128 product = static_cast<__int128>(value) * multiplier;
    __int128 quotient = product / divisor;
    return quotient - (product % divisor < 0);
}

// ---- display modes

HRESULT DisplayMode::QueryInterface(REFIID iid, void** result) {
    if (!result) return E_POINTER;
    *result = nullptr;
    return offer<IDeckLinkDisplayMode>(this, iid, IID_IUnknown, result) ||
                   offer<IDeckLinkDisplayMode>(this, iid, IID_IDeckLinkDisplayMode, result)
               ? S_OK
               : E_NOINTERFACE;
}

HRESULT DisplayMode::GetFrameRate(BMDTimeValue* duration, BMDTimeScale* scale) {
    if (duration) *duration = info_.duration;
    if (scale) *scale = info_.scale;
    return S_OK;
}

HRESULT DisplayModeIterator::QueryInterface(REFIID iid, void** result) {
    if (!result) return E_POINTER;
    *result = nullptr;
    return offer<IDeckLinkDisplayModeIterator>(this, iid, IID_IUnknown, result) ||
                   offer<IDeckLinkDisplayModeIterator>(this, iid, IID_IDeckLinkDisplayModeIterator, result)
               ? S_OK
               : E_NOINTERFACE;
}

HRESULT DisplayModeIterator::Next(IDeckLinkDisplayMode** mode) {
    if (!mode) return E_POINTER;
    *mode = next_ < modes_.size() ? new DisplayMode(modes_[next_++]) : nullptr;
    return *mode ? S_OK : S_FALSE;
}

// ---- frame memory

namespace {

// Reuses frame memory; fresh pages for every frame would be slow.
struct HeapPool {
    std::mutex mutex;
    std::vector<void*> free;
    ~HeapPool() {
        for (void* bytes : free) ::free(bytes);
    }
};

class HeapBuffer final : public FrameBuffer {
public:
    HeapBuffer(std::shared_ptr<HeapPool> pool, void* bytes) : pool_(std::move(pool)), bytes_(bytes) {}
    ~HeapBuffer() override {
        std::lock_guard<std::mutex> lock(pool_->mutex);
        pool_->free.push_back(bytes_);
    }
    HRESULT getBytes(void** bytes) override { return give(bytes_, bytes); }

private:
    std::shared_ptr<HeapPool> pool_;
    void* bytes_;
};

class LegacyBuffer final : public FrameBuffer {
public:
    LegacyBuffer(ComPtr<IDeckLinkMemoryAllocator_v14_2_1> allocator, void* bytes)
        : allocator_(std::move(allocator)), bytes_(bytes) {}
    ~LegacyBuffer() override { allocator_->ReleaseBuffer(bytes_); }
    HRESULT getBytes(void** bytes) override { return give(bytes_, bytes); }

private:
    ComPtr<IDeckLinkMemoryAllocator_v14_2_1> allocator_;
    void* bytes_;
};

template <typename Buffer>
class CustomBuffer final : public FrameBuffer {
public:
    explicit CustomBuffer(ComPtr<Buffer> buffer) : buffer_(std::move(buffer)) {}
    HRESULT getBytes(void** bytes) override { return buffer_->GetBytes(bytes); }
    HRESULT startAccess(BMDBufferAccessFlags flags) override { return buffer_->StartAccess(flags); }
    HRESULT endAccess(BMDBufferAccessFlags flags) override { return buffer_->EndAccess(flags); }
    IUnknown* custom() override { return buffer_.get(); }

private:
    ComPtr<Buffer> buffer_;
};

template <typename Buffer, typename Allocator>
FrameAllocator makeCustomAllocator(Allocator* allocator) {
    return [allocator = ComPtr<Allocator>(allocator)]() -> std::unique_ptr<FrameBuffer> {
        ComPtr<Buffer> buffer;
        if (allocator->AllocateVideoBuffer(buffer.out()) != S_OK || !buffer) return nullptr;
        return std::make_unique<CustomBuffer<Buffer>>(std::move(buffer));
    };
}

}  // namespace

FrameAllocator heapAllocator(size_t size) {
    return [pool = std::make_shared<HeapPool>(), size]() -> std::unique_ptr<FrameBuffer> {
        void* bytes = nullptr;
        {
            std::lock_guard<std::mutex> lock(pool->mutex);
            if (!pool->free.empty()) {
                bytes = pool->free.back();
                pool->free.pop_back();
            }
        }
        if (!bytes) bytes = aligned_alloc(64, (size + 63) / 64 * 64);
        if (!bytes) return nullptr;
        return std::make_unique<HeapBuffer>(pool, bytes);
    };
}

FrameAllocator legacyAllocator(IDeckLinkMemoryAllocator_v14_2_1* allocator, size_t size) {
    return [allocator = ComPtr<IDeckLinkMemoryAllocator_v14_2_1>(allocator), size]() -> std::unique_ptr<FrameBuffer> {
        void* bytes = nullptr;
        if (allocator->AllocateBuffer(size, &bytes) != S_OK || !bytes) return nullptr;
        return std::make_unique<LegacyBuffer>(allocator, bytes);
    };
}

FrameAllocator customAllocator(IDeckLinkVideoBufferAllocator* allocator) {
    return makeCustomAllocator<IDeckLinkVideoBuffer>(allocator);
}

FrameAllocator customAllocator(IDeckLinkVideoBufferAllocator_v15_3_1* allocator) {
    return makeCustomAllocator<IDeckLinkVideoBuffer_v15_3_1>(allocator);
}

// ---- video frame

HRESULT VideoFrame::QueryInterface(REFIID iid, void** result) {
    if (!result) return E_POINTER;
    *result = nullptr;
    // An application with its own buffers expects to get them back.
    if (buffer_->custom() && buffer_->custom()->QueryInterface(iid, result) == S_OK) {
        if (same(iid, IID_IDeckLinkVideoBuffer) || same(iid, IID_IDeckLinkVideoBuffer_v15_3_1)) return S_OK;
        static_cast<IUnknown*>(*result)->Release();
        *result = nullptr;
    }
    using Metadata = IDeckLinkVideoFrameMetadataExtensions;
    using OldMetadata = IDeckLinkVideoFrameMetadataExtensions_v11_5;
    using OldPackets = IDeckLinkVideoFrameAncillaryPackets_v15_2;
    bool found =
        offer<IDeckLinkVideoInputFrame>(this, iid, IID_IUnknown, result) ||
        offer<IDeckLinkVideoInputFrame>(this, iid, IID_IDeckLinkVideoFrame, result) ||
        offer<IDeckLinkVideoInputFrame>(this, iid, IID_IDeckLinkVideoInputFrame, result) ||
        offer<IDeckLinkVideoInputFrame_v14_2_1>(this, iid, IID_IDeckLinkVideoFrame_v14_2_1, result) ||
        offer<IDeckLinkVideoInputFrame_v14_2_1>(this, iid, IID_IDeckLinkVideoInputFrame_v14_2_1, result) ||
        offer<IDeckLinkVideoBuffer>(this, iid, IID_IDeckLinkVideoBuffer, result) ||
        offer<IDeckLinkVideoBuffer_v15_3_1>(this, iid, IID_IDeckLinkVideoBuffer_v15_3_1, result) ||
        offer<IDeckLinkVideoFrameAncillaryPackets>(this, iid, IID_IDeckLinkVideoFrameAncillaryPackets, result) ||
        offer<OldPackets>(this, iid, IID_IDeckLinkVideoFrameAncillaryPackets_v15_2, result) ||
        offer<Metadata>(this, iid, IID_IDeckLinkVideoFrameMetadataExtensions, result) ||
        offer<OldMetadata>(this, iid, IID_IDeckLinkVideoFrameMetadataExtensions_v11_5, result);
    return found ? S_OK : E_NOINTERFACE;
}

HRESULT VideoFrame::GetTimecode(BMDTimecodeFormat format, IDeckLinkTimecode** timecode) {
    if (!timecode) return E_POINTER;
    *timecode = nullptr;
    for (uint32_t i = 0; i < info_.timecodeCount; i++) {
        if (info_.timecodes[i].format != format) continue;
        *timecode = new Timecode(info_.timecodes[i]);
        return S_OK;
    }
    return S_FALSE;
}

HRESULT VideoFrame::GetAncillaryData(IDeckLinkVideoFrameAncillary** ancillary) {
    if (ancillary) *ancillary = nullptr;
    return E_NOTIMPL;  // raw VANC lines; superseded by the packet interface
}

HRESULT VideoFrame::GetStreamTime(BMDTimeValue* time, BMDTimeValue* duration, BMDTimeScale scale) {
    if (scale <= 0) return E_INVALIDARG;
    if (time) *time = rescale(info_.streamTime, scale, info_.scale);
    if (duration) *duration = rescale(info_.duration, scale, info_.scale);
    return S_OK;
}

HRESULT VideoFrame::GetHardwareReferenceTimestamp(BMDTimeScale scale, BMDTimeValue* time, BMDTimeValue* duration) {
    if (scale <= 0) return E_INVALIDARG;
    if (time) *time = rescale(info_.hardwareTime, scale, 1'000'000'000);
    if (duration) *duration = rescale(info_.hardwareDuration, scale, 1'000'000'000);
    return S_OK;
}

template <typename Iterator>
HRESULT VideoFrame::packetIterator(Iterator** iterator) {
    if (!iterator) return E_POINTER;
    *iterator = new AncillaryIterator(parseAncillary(ancillary_));
    return S_OK;
}

template <typename Packet>
HRESULT VideoFrame::firstPacket(uint8_t did, uint8_t sdid, Packet** packet) {
    if (!packet) return E_POINTER;
    *packet = nullptr;
    for (const auto& candidate : parseAncillary(ancillary_)) {
        if (candidate->GetDID() != did || candidate->GetSDID() != sdid) continue;
        *packet = candidate.get();
        (*packet)->AddRef();
        return S_OK;
    }
    return E_FAIL;
}

HRESULT VideoFrame::GetPacketIterator(IDeckLinkAncillaryPacketIterator** it) { return packetIterator(it); }
HRESULT VideoFrame::GetPacketIterator(IDeckLinkAncillaryPacketIterator_v15_2** it) { return packetIterator(it); }
HRESULT VideoFrame::GetFirstPacketByID(uint8_t did, uint8_t sdid, IDeckLinkAncillaryPacket** packet) {
    return firstPacket(did, sdid, packet);
}
HRESULT VideoFrame::GetFirstPacketByID(uint8_t did, uint8_t sdid, IDeckLinkAncillaryPacket_v15_2** packet) {
    return firstPacket(did, sdid, packet);
}

HRESULT VideoFrame::GetInt(BMDDeckLinkFrameMetadataID id, int64_t* value) {
    for (uint32_t i = 0; i < info_.metadataCount; i++)
        if (info_.metadata[i].id == id && !info_.metadata[i].isFloat) return give(info_.metadata[i].integer, value);
    return E_INVALIDARG;
}

HRESULT VideoFrame::GetFloat(BMDDeckLinkFrameMetadataID id, double* value) {
    for (uint32_t i = 0; i < info_.metadataCount; i++)
        if (info_.metadata[i].id == id && info_.metadata[i].isFloat) return give(info_.metadata[i].real, value);
    return E_INVALIDARG;
}

// ---- audio packet

HRESULT AudioPacket::QueryInterface(REFIID iid, void** result) {
    if (!result) return E_POINTER;
    *result = nullptr;
    return offer<IDeckLinkAudioInputPacket>(this, iid, IID_IUnknown, result) ||
                   offer<IDeckLinkAudioInputPacket>(this, iid, IID_IDeckLinkAudioInputPacket, result)
               ? S_OK
               : E_NOINTERFACE;
}

HRESULT AudioPacket::GetPacketTime(BMDTimeValue* time, BMDTimeScale scale) {
    return scale > 0 ? give(BMDTimeValue(rescale(time_, scale, 48000)), time) : E_INVALIDARG;
}

}  // namespace deckmux
