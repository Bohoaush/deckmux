// A virtual DeckLink device: capture only, fed by one ring.
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "stream.h"

#include "DeckLinkAPI_v10_5.h"

#include "DeckLinkAPIConfiguration_v10_11.h"
#include "DeckLinkAPIConfiguration_v10_2.h"
#include "DeckLinkAPIConfiguration_v10_4.h"
#include "DeckLinkAPIConfiguration_v10_9.h"
#include "DeckLinkAPIConfiguration_v15_3_1.h"
#include "DeckLinkAPIVideoInput_v10_11.h"
#include "DeckLinkAPIVideoInput_v11_4.h"
#include "DeckLinkAPIVideoInput_v11_5_1.h"
#include "DeckLinkAPIVideoInput_v15_3_1.h"

namespace deckmux {

class Device;

// Attributes, configuration and status have clashing method signatures, so they
// are members of the device that share its identity and reference count.
template <typename... Interfaces>
class Facet : public Interfaces... {
public:
    explicit Facet(Device& device) : device_(device) {}
    HRESULT QueryInterface(REFIID iid, void** result) override;
    ULONG AddRef() override;
    ULONG Release() override;

protected:
    Device& device_;
};

class Attributes final
    : public Facet<IDeckLinkProfileAttributes, IDeckLinkProfileAttributes_v15_3_1, IDeckLinkAttributes_v10_11> {
public:
    using Facet::Facet;
    HRESULT GetFlag(BMDDeckLinkAttributeID id, bool* value) override;
    HRESULT GetInt(BMDDeckLinkAttributeID id, int64_t* value) override;
    HRESULT GetFloat(BMDDeckLinkAttributeID, double*) override { return E_INVALIDARG; }
    HRESULT GetString(BMDDeckLinkAttributeID id, const char** value) override;
    HRESULT GetStringWithParam(BMDDeckLinkAttributeID, uint64_t, const char**) override { return E_INVALIDARG; }
};

// Settings are accepted and remembered but have no effect: the physical input
// is configured by the server, on behalf of all applications.
class Configuration final
    : public Facet<IDeckLinkConfiguration, IDeckLinkConfiguration_v15_3_1, IDeckLinkConfiguration_v10_11,
                   IDeckLinkConfiguration_v10_9, IDeckLinkConfiguration_v10_4, IDeckLinkConfiguration_v10_2> {
public:
    explicit Configuration(Device& device);
    HRESULT SetFlag(BMDDeckLinkConfigurationID id, bool value) override;
    HRESULT GetFlag(BMDDeckLinkConfigurationID id, bool* value) override;
    HRESULT SetInt(BMDDeckLinkConfigurationID id, int64_t value) override;
    HRESULT GetInt(BMDDeckLinkConfigurationID id, int64_t* value) override;
    HRESULT SetFloat(BMDDeckLinkConfigurationID id, double value) override;
    HRESULT GetFloat(BMDDeckLinkConfigurationID id, double* value) override;
    HRESULT SetString(BMDDeckLinkConfigurationID id, const char* value) override;
    HRESULT GetString(BMDDeckLinkConfigurationID id, const char** value) override;
    HRESULT SetFlagWithParam(BMDDeckLinkConfigurationID, uint64_t, bool) override { return E_NOTIMPL; }
    HRESULT GetFlagWithParam(BMDDeckLinkConfigurationID, uint64_t, bool*) override { return E_NOTIMPL; }
    HRESULT SetIntWithParam(BMDDeckLinkConfigurationID, uint64_t, int64_t) override { return E_NOTIMPL; }
    HRESULT GetIntWithParam(BMDDeckLinkConfigurationID, uint64_t, int64_t*) override { return E_NOTIMPL; }
    HRESULT SetFloatWithParam(BMDDeckLinkConfigurationID, uint64_t, double) override { return E_NOTIMPL; }
    HRESULT GetFloatWithParam(BMDDeckLinkConfigurationID, uint64_t, double*) override { return E_NOTIMPL; }
    HRESULT SetStringWithParam(BMDDeckLinkConfigurationID, uint64_t, const char*) override { return E_NOTIMPL; }
    HRESULT GetStringWithParam(BMDDeckLinkConfigurationID, uint64_t, const char**) override { return E_NOTIMPL; }
    HRESULT WriteConfigurationToPreferences() override { return S_OK; }

private:
    std::mutex mutex_;
    std::map<uint32_t, bool> flags_;
    std::map<uint32_t, int64_t> integers_;
    std::map<uint32_t, double> floats_;
    std::map<uint32_t, std::string> strings_;
};

class Status final : public Facet<IDeckLinkStatus, IDeckLinkStatus_v15_3_1> {
public:
    using Facet::Facet;
    HRESULT GetFlag(BMDDeckLinkStatusID id, bool* value) override;
    HRESULT GetInt(BMDDeckLinkStatusID id, int64_t* value) override;
    HRESULT GetFloat(BMDDeckLinkStatusID, double*) override { return E_INVALIDARG; }
    HRESULT GetString(BMDDeckLinkStatusID, const char**) override { return E_INVALIDARG; }
    HRESULT GetBytes(BMDDeckLinkStatusID, void*, uint32_t*) override { return E_INVALIDARG; }
    HRESULT GetInterface(BMDDeckLinkStatusID, void**) override { return E_INVALIDARG; }
    HRESULT GetFlagWithParam(BMDDeckLinkStatusID, uint64_t, bool*) override { return E_INVALIDARG; }
    HRESULT GetIntWithParam(BMDDeckLinkStatusID, uint64_t, int64_t*) override { return E_INVALIDARG; }
    HRESULT GetFloatWithParam(BMDDeckLinkStatusID, uint64_t, double*) override { return E_INVALIDARG; }
    HRESULT GetStringWithParam(BMDDeckLinkStatusID, uint64_t, const char**) override { return E_INVALIDARG; }
    HRESULT GetBytesWithParam(BMDDeckLinkStatusID, uint64_t, void*, uint32_t*) override { return E_INVALIDARG; }
};

// Implements the input interface of every supported SDK generation at once.
class Device final : public ComObject<IDeckLink, IDeckLinkInput, IDeckLinkInput_v15_3_1, IDeckLinkInput_v14_2_1,
                                      IDeckLinkInput_v11_5_1, IDeckLinkInput_v11_4, IDeckLinkInput_v10_11> {
public:
    // One device per available virtual input. `key` identifies it across calls.
    struct Entry {
        std::string key;
        ComPtr<Device> device;
    };
    static std::vector<Entry> enumerate();

    Device(std::string path, const Header& header, uint32_t copy);

    HRESULT QueryInterface(REFIID iid, void** result) override;

    HRESULT GetModelName(const char** name) override { return giveString(model_, name); }
    HRESULT GetDisplayName(const char** name) override { return giveString(name_, name); }

    HRESULT DoesSupportVideoMode(BMDVideoConnection connection, BMDDisplayMode mode, BMDPixelFormat format,
                                 BMDVideoInputConversionMode conversion, BMDSupportedVideoModeFlags flags,
                                 BMDDisplayMode* actualMode, bool* supported) override;
    HRESULT DoesSupportVideoMode(BMDVideoConnection connection, BMDDisplayMode mode, BMDPixelFormat format,
                                 BMDSupportedVideoModeFlags flags, bool* supported) override;
    HRESULT DoesSupportVideoMode(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags,
                                 BMDDisplayModeSupport_v10_11* result, IDeckLinkDisplayMode** resultMode) override;
    HRESULT GetDisplayMode(BMDDisplayMode mode, IDeckLinkDisplayMode** result) override;
    HRESULT GetDisplayModeIterator(IDeckLinkDisplayModeIterator** iterator) override;
    HRESULT SetScreenPreviewCallback(IDeckLinkScreenPreviewCallback* callback) override;
    HRESULT SetScreenPreviewCallback(IDeckLinkScreenPreviewCallback_v14_2_1* callback) override;

    HRESULT EnableVideoInput(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags) override;
    HRESULT EnableVideoInputWithAllocatorProvider(BMDDisplayMode mode, BMDPixelFormat format,
                                                  BMDVideoInputFlags flags,
                                                  IDeckLinkVideoBufferAllocatorProvider* provider) override;
    HRESULT EnableVideoInputWithAllocatorProvider(BMDDisplayMode mode, BMDPixelFormat format,
                                                  BMDVideoInputFlags flags,
                                                  IDeckLinkVideoBufferAllocatorProvider_v15_3_1* provider) override;
    HRESULT SetVideoInputFrameMemoryAllocator(IDeckLinkMemoryAllocator_v14_2_1* allocator) override;
    HRESULT DisableVideoInput() override { return stream_->disableVideo(); }
    HRESULT GetAvailableVideoFrameCount(uint32_t* count) override { return give(0u, count); }

    HRESULT EnableAudioInput(BMDAudioSampleRate rate, BMDAudioSampleType type, uint32_t channels) override;
    HRESULT DisableAudioInput() override { return stream_->disableAudio(); }
    HRESULT GetAvailableAudioSampleFrameCount(uint32_t* count) override { return give(0u, count); }

    HRESULT StartStreams() override { return stream_->start(); }
    HRESULT StopStreams() override { return stream_->stop(); }
    HRESULT PauseStreams() override { return stream_->pause(); }
    HRESULT FlushStreams() override { return S_OK; }  // frames are never queued
    HRESULT SetCallback(IDeckLinkInputCallback* callback) override;
    HRESULT SetCallback(IDeckLinkInputCallback_v14_2_1* callback) override;
    HRESULT SetCallback(IDeckLinkInputCallback_v11_5_1* callback) override;
    HRESULT GetHardwareReferenceClock(BMDTimeScale scale, BMDTimeValue* time, BMDTimeValue* timeInFrame,
                                      BMDTimeValue* ticksPerFrame) override;

private:
    friend class Attributes;
    friend class Configuration;
    friend class Status;

    ~Device() override { stream_->shutdown(); }

    const ModeInfo* findMode(uint32_t id) const;
    HRESULT enable(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags, FrameAllocator allocator);
    template <typename Allocator, typename Provider>
    HRESULT enableWithProvider(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags,
                               Provider* provider);
    // Runs `read` on the live ring, if the server is up.
    template <typename Function>
    bool inspect(Function read);

    const std::string path_;
    std::string name_, model_, handle_;
    int64_t id_;
    uint32_t videoConnection_, audioConnection_, audioChannels_;
    std::vector<ModeInfo> modes_;

    std::shared_ptr<Stream> stream_;
    std::mutex mutex_;
    Reader reader_;
    ComPtr<IDeckLinkMemoryAllocator_v14_2_1> legacyAllocator_;

    Attributes attributes_{*this};
    Configuration configuration_{*this};
    Status status_{*this};
};

template <typename... Interfaces>
HRESULT Facet<Interfaces...>::QueryInterface(REFIID iid, void** result) { return device_.QueryInterface(iid, result); }
template <typename... Interfaces>
ULONG Facet<Interfaces...>::AddRef() { return device_.AddRef(); }
template <typename... Interfaces>
ULONG Facet<Interfaces...>::Release() { return device_.Release(); }

}  // namespace deckmux
