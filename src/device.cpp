#include "device.h"

#include "convert.h"

namespace deckmux {

namespace {

int64_t hashOf(const std::string& text) {
    uint64_t hash = 14695981039346656037ull;  // FNV-1a
    for (unsigned char c : text) hash = (hash ^ c) * 1099511628211ull;
    return hash & 0x7FFFFFFF;  // some applications keep IDs in 32 bits
}

}  // namespace

std::vector<Device::Entry> Device::enumerate() {
    std::vector<Entry> entries;
    for (const std::string& path : listRings(ringDirectory())) {
        Reader reader;
        if (!reader.open(path)) continue;
        for (uint32_t copy = 0; copy < reader.header().copies; copy++)
            entries.push_back({path + "#" + std::to_string(copy),
                               ComPtr<Device>::adopt(new Device(path, reader.header(), copy))});
    }
    return entries;
}

Device::Device(std::string path, const Header& header, uint32_t copy)
    : path_(path),
      name_(header.name),
      model_(header.model),
      videoConnection_(header.videoConnection),
      audioConnection_(header.audioConnection),
      audioChannels_(header.audioChannels),
      modes_(header.modes, header.modes + header.modeCount),
      stream_(std::make_shared<Stream>(path)) {
    if (header.copies > 1) name_ += " " + std::to_string(copy + 1);
    id_ = hashOf(name_);
    handle_ = "deckmux:" + std::to_string(id_);
}

HRESULT Device::QueryInterface(REFIID iid, void** result) {
    if (!result) return E_POINTER;
    *result = nullptr;
    bool found =
        offer<IDeckLink>(this, iid, IID_IUnknown, result) ||
        offer<IDeckLink>(this, iid, IID_IDeckLink, result) ||
        offer<IDeckLinkInput>(this, iid, IID_IDeckLinkInput, result) ||
        offer<IDeckLinkInput_v15_3_1>(this, iid, IID_IDeckLinkInput_v15_3_1, result) ||
        offer<IDeckLinkInput_v14_2_1>(this, iid, IID_IDeckLinkInput_v14_2_1, result) ||
        offer<IDeckLinkInput_v11_5_1>(this, iid, IID_IDeckLinkInput_v11_5_1, result) ||
        offer<IDeckLinkInput_v11_4>(this, iid, IID_IDeckLinkInput_v11_4, result) ||
        offer<IDeckLinkInput_v10_11>(this, iid, IID_IDeckLinkInput_v10_11, result) ||
        offer<IDeckLinkProfileAttributes>(&attributes_, iid, IID_IDeckLinkProfileAttributes, result) ||
        offer<IDeckLinkProfileAttributes_v15_3_1>(&attributes_, iid, IID_IDeckLinkProfileAttributes_v15_3_1, result) ||
        offer<IDeckLinkAttributes_v10_11>(&attributes_, iid, IID_IDeckLinkAttributes_v10_11, result) ||
        offer<IDeckLinkConfiguration>(&configuration_, iid, IID_IDeckLinkConfiguration, result) ||
        offer<IDeckLinkConfiguration_v15_3_1>(&configuration_, iid, IID_IDeckLinkConfiguration_v15_3_1, result) ||
        offer<IDeckLinkConfiguration_v10_11>(&configuration_, iid, IID_IDeckLinkConfiguration_v10_11, result) ||
        offer<IDeckLinkConfiguration_v10_9>(&configuration_, iid, IID_IDeckLinkConfiguration_v10_9, result) ||
        offer<IDeckLinkConfiguration_v10_4>(&configuration_, iid, IID_IDeckLinkConfiguration_v10_4, result) ||
        offer<IDeckLinkConfiguration_v10_2>(&configuration_, iid, IID_IDeckLinkConfiguration_v10_2, result) ||
        offer<IDeckLinkStatus>(&status_, iid, IID_IDeckLinkStatus, result) ||
        offer<IDeckLinkStatus_v15_3_1>(&status_, iid, IID_IDeckLinkStatus_v15_3_1, result);
    return found ? S_OK : E_NOINTERFACE;
}

const ModeInfo* Device::findMode(uint32_t id) const {
    for (const ModeInfo& mode : modes_)
        if (mode.id == id) return &mode;
    return nullptr;
}

template <typename Function>
bool Device::inspect(Function read) {
    std::lock_guard<std::mutex> lock(mutex_);
    if ((!reader_.isOpen() || !reader_.alive()) && !reader_.open(path_)) return false;
    read(reader_.header());
    return true;
}

// ---- display modes

HRESULT Device::DoesSupportVideoMode(BMDVideoConnection connection, BMDDisplayMode mode, BMDPixelFormat format,
                                     BMDVideoInputConversionMode conversion, BMDSupportedVideoModeFlags flags,
                                     BMDDisplayMode* actualMode, bool* supported) {
    if (!supported) return E_POINTER;
    constexpr uint32_t kUnsupported = bmdSupportedVideoModeKeying | bmdSupportedVideoModeDualStream3D;
    *supported = (connection == bmdVideoConnectionUnspecified || connection & videoConnection_) && findMode(mode) &&
                 (format == bmdFormatUnspecified || rowBytesFor(format, 1920) > 0) &&
                 (conversion == bmdNoVideoInputConversion || conversion == 0) && !(flags & kUnsupported);
    if (actualMode) *actualMode = *supported ? mode : uint32_t(bmdModeUnknown);
    return S_OK;
}

HRESULT Device::DoesSupportVideoMode(BMDVideoConnection connection, BMDDisplayMode mode, BMDPixelFormat format,
                                     BMDSupportedVideoModeFlags flags, bool* supported) {
    return DoesSupportVideoMode(connection, mode, format, bmdNoVideoInputConversion, flags, nullptr, supported);
}

HRESULT Device::DoesSupportVideoMode(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags,
                                     BMDDisplayModeSupport_v10_11* result, IDeckLinkDisplayMode** resultMode) {
    if (!result) return E_POINTER;
    bool supported = findMode(mode) && rowBytesFor(format, 1920) > 0 && !(flags & bmdVideoInputDualStream3D);
    *result = supported ? bmdDisplayModeSupported_v10_11 : bmdDisplayModeNotSupported_v10_11;
    if (resultMode) *resultMode = supported ? new DisplayMode(*findMode(mode)) : nullptr;
    return S_OK;
}

HRESULT Device::GetDisplayMode(BMDDisplayMode mode, IDeckLinkDisplayMode** result) {
    if (!result) return E_POINTER;
    const ModeInfo* info = findMode(mode);
    *result = info ? new DisplayMode(*info) : nullptr;
    return info ? S_OK : E_INVALIDARG;
}

HRESULT Device::GetDisplayModeIterator(IDeckLinkDisplayModeIterator** iterator) {
    if (!iterator) return E_POINTER;
    *iterator = new DisplayModeIterator(modes_);
    return S_OK;
}

// ---- capture

HRESULT Device::enable(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags,
                       FrameAllocator allocator) {
    const ModeInfo* info = findMode(mode);
    if (!info || rowBytesFor(format, info->width) == 0 || flags & bmdVideoInputDualStream3D) return E_INVALIDARG;
    return stream_->enableVideo({true, *info, format, flags, std::move(allocator)});
}

HRESULT Device::EnableVideoInput(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags) {
    const ModeInfo* info = findMode(mode);
    if (!info) return E_INVALIDARG;
    size_t size = rowBytesFor(format, info->width) * info->height;
    std::unique_lock<std::mutex> lock(mutex_);
    ComPtr<IDeckLinkMemoryAllocator_v14_2_1> allocator = legacyAllocator_;
    lock.unlock();
    if (!allocator) return enable(mode, format, flags, heapAllocator(size));
    allocator->Commit();
    return enable(mode, format, flags, legacyAllocator(allocator.get(), size));
}

template <typename Allocator, typename Provider>
HRESULT Device::enableWithProvider(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags,
                                   Provider* provider) {
    if (!provider) return EnableVideoInput(mode, format, flags);
    const ModeInfo* info = findMode(mode);
    long rowBytes = info ? rowBytesFor(format, info->width) : 0;
    if (!rowBytes) return E_INVALIDARG;
    ComPtr<Allocator> allocator;
    HRESULT result = provider->GetVideoBufferAllocator(rowBytes * info->height, info->width, info->height, rowBytes,
                                                       format, allocator.out());
    if (result != S_OK || !allocator) return E_OUTOFMEMORY;
    return enable(mode, format, flags, customAllocator(allocator.get()));
}

HRESULT Device::EnableVideoInputWithAllocatorProvider(BMDDisplayMode mode, BMDPixelFormat format,
                                                      BMDVideoInputFlags flags,
                                                      IDeckLinkVideoBufferAllocatorProvider* provider) {
    return enableWithProvider<IDeckLinkVideoBufferAllocator>(mode, format, flags, provider);
}

HRESULT Device::EnableVideoInputWithAllocatorProvider(BMDDisplayMode mode, BMDPixelFormat format,
                                                      BMDVideoInputFlags flags,
                                                      IDeckLinkVideoBufferAllocatorProvider_v15_3_1* provider) {
    return enableWithProvider<IDeckLinkVideoBufferAllocator_v15_3_1>(mode, format, flags, provider);
}

HRESULT Device::SetVideoInputFrameMemoryAllocator(IDeckLinkMemoryAllocator_v14_2_1* allocator) {
    ComPtr<IDeckLinkMemoryAllocator_v14_2_1> replaced(allocator);
    std::lock_guard<std::mutex> lock(mutex_);
    std::swap(legacyAllocator_, replaced);
    return S_OK;
}

HRESULT Device::EnableAudioInput(BMDAudioSampleRate rate, BMDAudioSampleType type, uint32_t channels) {
    if (rate != bmdAudioSampleRate48kHz || (type != 16 && type != 32)) return E_INVALIDARG;
    if (channels != 2 && channels != 8 && channels != 16) return E_INVALIDARG;
    return stream_->enableAudio({true, type, channels});
}

namespace {

template <typename Callback>
InputCallback wrapCallback(Callback* callback) {
    if (!callback) return {};
    ComPtr<Callback> target(callback);
    return {[target](uint32_t events, IDeckLinkDisplayMode* mode, uint32_t flags) {
                target->VideoInputFormatChanged(events, mode, flags);
            },
            [target](VideoFrame* frame, AudioPacket* audio) { target->VideoInputFrameArrived(frame, audio); }};
}

template <typename Callback>
PreviewCallback wrapPreview(Callback* callback) {
    if (!callback) return nullptr;
    return [target = ComPtr<Callback>(callback)](VideoFrame* frame) { target->DrawFrame(frame); };
}

}  // namespace

HRESULT Device::SetCallback(IDeckLinkInputCallback* callback) { return stream_->setCallback(wrapCallback(callback)); }
HRESULT Device::SetCallback(IDeckLinkInputCallback_v14_2_1* callback) {
    return stream_->setCallback(wrapCallback(callback));
}
HRESULT Device::SetCallback(IDeckLinkInputCallback_v11_5_1* callback) {
    return stream_->setCallback(wrapCallback(callback));
}
HRESULT Device::SetScreenPreviewCallback(IDeckLinkScreenPreviewCallback* callback) {
    return stream_->setPreview(wrapPreview(callback));
}
HRESULT Device::SetScreenPreviewCallback(IDeckLinkScreenPreviewCallback_v14_2_1* callback) {
    return stream_->setPreview(wrapPreview(callback));
}

HRESULT Device::GetHardwareReferenceClock(BMDTimeScale scale, BMDTimeValue* time, BMDTimeValue* timeInFrame,
                                          BMDTimeValue* ticksPerFrame) {
    if (scale <= 0) return E_INVALIDARG;
    VideoSettings video = stream_->video();
    if (!video.enabled) return E_FAIL;
    int64_t now = monotonicNs();
    inspect([&](const Header& header) { now += header.hardwareClockOffset; });
    int64_t ticks = rescale(now, scale, 1'000'000'000);
    int64_t frame = std::max<int64_t>(1, rescale(video.mode.duration, scale, video.mode.scale));
    if (time) *time = ticks;
    if (timeInFrame) *timeInFrame = ticks % frame;
    if (ticksPerFrame) *ticksPerFrame = frame;
    return S_OK;
}

// ---- attributes

HRESULT Attributes::GetFlag(BMDDeckLinkAttributeID id, bool* value) {
    switch (id) {
        case BMDDeckLinkSupportsInputFormatDetection:
        case BMDDeckLinkSupportsHDRMetadata:
        case BMDDeckLinkSupportsColorspaceMetadata: return give(true, value);
        case BMDDeckLinkSupportsInternalKeying:
        case BMDDeckLinkSupportsExternalKeying:
        case BMDDeckLinkHasReferenceInput:
        case BMDDeckLinkHasSerialPort:
        case BMDDeckLinkHasAnalogVideoOutputGain:
        case BMDDeckLinkCanOnlyAdjustOverallVideoOutputGain:
        case BMDDeckLinkHasVideoInputAntiAliasingFilter:
        case BMDDeckLinkHasBypass:
        case BMDDeckLinkSupportsClockTimingAdjustment:
        case BMDDeckLinkSupportsFullFrameReferenceInputTimingOffset:
        case BMDDeckLinkSupportsSMPTELevelAOutput:
        case BMDDeckLinkSupportsAutoSwitchingPPsFOnInput:
        case BMDDeckLinkSupportsDualLinkSDI:
        case BMDDeckLinkSupportsQuadLinkSDI:
        case BMDDeckLinkSupportsIdleOutput:
        case BMDDeckLinkVANCRequires10BitYUVVideoFrames:
        case BMDDeckLinkHasLTCTimecodeInput:
        case BMDDeckLinkSupportsHDMITimecode:
        case BMDDeckLinkSupportsHighFrameRateTimecode:
        case BMDDeckLinkSupportsSynchronizeToCaptureGroup:
        case BMDDeckLinkSupportsSynchronizeToPlaybackGroup:
        case BMDDeckLinkHasMonitorOut:
        case BMDDeckLinkSupportsExtendedDesktop:
        case BMDDeckLinkHANCRequiresInputFilterConfiguration:
        case BMDDeckLinkSupportsHANCOutput:
        case BMDDeckLinkSupportsHANCInput: return give(false, value);
        default: return E_INVALIDARG;
    }
}

HRESULT Attributes::GetInt(BMDDeckLinkAttributeID id, int64_t* value) {
    auto answer = [value](int64_t result) { return give(result, value); };
    switch (id) {
        case BMDDeckLinkMaximumAudioChannels: return answer(device_.audioChannels_);
        case BMDDeckLinkNumberOfSubDevices: return answer(1);
        case BMDDeckLinkSubDeviceIndex: return answer(0);
        case BMDDeckLinkPersistentID:
        case BMDDeckLinkDeviceGroupID:
        case BMDDeckLinkTopologicalID: return answer(device_.id_);
        case BMDDeckLinkVideoInputConnections: return answer(device_.videoConnection_);
        case BMDDeckLinkAudioInputConnections: return answer(device_.audioConnection_);
        case BMDDeckLinkVideoIOSupport: return answer(bmdDeviceSupportsCapture);
        case BMDDeckLinkDeviceInterface: return answer(bmdDeviceInterfacePCI);
        case BMDDeckLinkProfileID: return answer(bmdProfileOneSubDeviceHalfDuplex);
        case BMDDeckLinkDuplex: return answer(bmdDuplexSimplex);
        case BMDDeckLinkSupportedDynamicRange: return answer(bmdDynamicRangeHDRStaticPQ | bmdDynamicRangeHDRStaticHLG);
        case BMDDeckLinkNumberOfEthernetConnectors:
        case BMDDeckLinkMezzanineType:
        case BMDDeckLinkMaximumHDMIAudioChannels:
        case BMDDeckLinkMaximumAnalogAudioInputChannels:
        case BMDDeckLinkMaximumAnalogAudioOutputChannels:
        case BMDDeckLinkVideoOutputConnections:
        case BMDDeckLinkAudioOutputConnections:
        case BMDDeckLinkDeckControlConnections: return answer(0);
        case BMDDeckLinkDeviceBusyState_v10_5: return answer(0);
        default: return E_INVALIDARG;
    }
}

HRESULT Attributes::GetString(BMDDeckLinkAttributeID id, const char** value) {
    switch (id) {
        case BMDDeckLinkDisplayName: return giveString(device_.name_, value);
        case BMDDeckLinkModelName: return giveString(device_.model_, value);
        case BMDDeckLinkDeviceHandle: return giveString(device_.handle_, value);
        case BMDDeckLinkVendorName: return giveString("deckmux", value);
        default: return E_INVALIDARG;
    }
}

// ---- configuration

namespace {

template <typename Map, typename Value>
HRESULT lookUp(std::mutex& mutex, const Map& map, uint32_t id, Value* value) {
    std::lock_guard<std::mutex> lock(mutex);
    auto entry = map.find(id);
    return entry == map.end() ? E_INVALIDARG : give<Value>(entry->second, value);
}

template <typename Map, typename Value>
HRESULT store(std::mutex& mutex, Map& map, uint32_t id, Value value) {
    std::lock_guard<std::mutex> lock(mutex);
    map[id] = value;
    return S_OK;
}

}  // namespace

Configuration::Configuration(Device& device) : Facet(device) {
    integers_[bmdDeckLinkConfigVideoInputConnection] = device.videoConnection_;
    integers_[bmdDeckLinkConfigAudioInputConnection] = device.audioConnection_;
    integers_[bmdDeckLinkConfigVideoInputConversionMode] = bmdNoVideoInputConversion;
    strings_[bmdDeckLinkConfigDeviceInformationLabel] = device.name_;
}

HRESULT Configuration::SetFlag(BMDDeckLinkConfigurationID id, bool value) { return store(mutex_, flags_, id, value); }
HRESULT Configuration::SetInt(BMDDeckLinkConfigurationID id, int64_t value) {
    return store(mutex_, integers_, id, value);
}
HRESULT Configuration::SetFloat(BMDDeckLinkConfigurationID id, double value) {
    return store(mutex_, floats_, id, value);
}
HRESULT Configuration::SetString(BMDDeckLinkConfigurationID id, const char* value) {
    return value ? store(mutex_, strings_, id, value) : E_POINTER;
}
HRESULT Configuration::GetFlag(BMDDeckLinkConfigurationID id, bool* value) { return lookUp(mutex_, flags_, id, value); }
HRESULT Configuration::GetInt(BMDDeckLinkConfigurationID id, int64_t* value) {
    return lookUp(mutex_, integers_, id, value);
}
HRESULT Configuration::GetFloat(BMDDeckLinkConfigurationID id, double* value) {
    return lookUp(mutex_, floats_, id, value);
}
HRESULT Configuration::GetString(BMDDeckLinkConfigurationID id, const char** value) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto entry = strings_.find(id);
    return entry == strings_.end() ? E_INVALIDARG : giveString(entry->second, value);
}

// ---- status

HRESULT Status::GetFlag(BMDDeckLinkStatusID id, bool* value) {
    if (id == bmdDeckLinkStatusReferenceSignalLocked) return give(false, value);
    if (id != bmdDeckLinkStatusVideoInputSignalLocked) return E_INVALIDARG;
    bool locked = false;
    device_.inspect([&](const Header& header) { locked = header.signalLocked; });
    return give(locked, value);
}

HRESULT Status::GetInt(BMDDeckLinkStatusID id, int64_t* value) {
    VideoSettings video = device_.stream_->video();
    uint32_t mode = bmdModeUnknown, flags = 0;
    device_.inspect([&](const Header& header) {
        if (!header.signalLocked) return;
        mode = header.currentMode;
        flags = header.currentFlags;
    });
    switch (id) {
        case bmdDeckLinkStatusDetectedVideoInputMode: return give<int64_t>(mode, value);
        case bmdDeckLinkStatusDetectedVideoInputFormatFlags: return give<int64_t>(flags, value);
        case bmdDeckLinkStatusDetectedVideoInputFieldDominance: {
            const ModeInfo* info = device_.findMode(mode);
            return give<int64_t>(info ? info->dominance : uint32_t(bmdUnknownFieldDominance), value);
        }
        case bmdDeckLinkStatusCurrentVideoInputMode:
            return give<int64_t>(video.enabled ? video.mode.id : uint32_t(bmdModeUnknown), value);
        case bmdDeckLinkStatusCurrentVideoInputPixelFormat: return give<int64_t>(video.pixelFormat, value);
        case bmdDeckLinkStatusCurrentVideoInputFlags: return give<int64_t>(video.flags, value);
        case bmdDeckLinkStatusBusy:
            return give<int64_t>(device_.stream_->running() ? bmdDeviceCaptureBusy : 0, value);
        default: return E_INVALIDARG;
    }
}

}  // namespace deckmux
