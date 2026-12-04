// Captures from a physical DeckLink input.
//
// Uses the capture interface of SDK 14.2.1 on purpose: drivers from 12.0 on
// provide it natively and newer ones still do, for compatibility.

#include <algorithm>
#include <mutex>
#include <stdexcept>

#include "com.h"
#include "convert.h"
#include "driver.h"
#include "source.h"

#include "DeckLinkAPIConfiguration_v15_3_1.h"
#include "DeckLinkAPIVideoInput_v14_2_1.h"
#include "DeckLinkAPI_v15_2.h"
#include "DeckLinkAPI_v15_3_1.h"

namespace deckmux {

namespace {

constexpr int64_t kSecond = 1'000'000'000;

struct NamedConnection {
    const char* name;
    uint32_t id;
};
constexpr NamedConnection kConnections[] = {
    {"sdi", bmdVideoConnectionSDI},
    {"hdmi", bmdVideoConnectionHDMI},
    {"optical", bmdVideoConnectionOpticalSDI},
    {"component", bmdVideoConnectionComponent},
    {"composite", bmdVideoConnectionComposite},
    {"svideo", bmdVideoConnectionSVideo},
    {"ethernet", bmdVideoConnectionEthernet},
    {"optical-ethernet", bmdVideoConnectionOpticalEthernet},
};

std::string take(HRESULT result, const char* text) {
    std::string value = result == S_OK && text ? text : "";
    if (result == S_OK) free(const_cast<char*>(text));
    return value;
}

std::string displayName(IDeckLink* device) {
    const char* text = nullptr;
    HRESULT result = device->GetDisplayName(&text);
    return take(result, text);
}

std::string modelName(IDeckLink* device) {
    const char* text = nullptr;
    HRESULT result = device->GetModelName(&text);
    return take(result, text);
}

std::vector<ComPtr<IDeckLink>> devices() {
    if (!driverLibrary())
        throw std::runtime_error("Blackmagic's libDeckLinkAPI.so not found; is Desktop Video installed?");
    auto iterator = ComPtr<IDeckLinkIterator>::adopt(
        createFromDriver<IDeckLinkIterator>("CreateDeckLinkIteratorInstance_0004"));
    if (!iterator) throw std::runtime_error("the DeckLink driver is not responding");
    std::vector<ComPtr<IDeckLink>> result;
    ComPtr<IDeckLink> device;
    while (iterator->Next(device.out()) == S_OK) result.push_back(device);
    return result;
}

int64_t attribute(const ComPtr<IDeckLink>& device, BMDDeckLinkAttributeID id, int64_t fallback) {
    auto attributes = device.as<IDeckLinkProfileAttributes_v15_3_1>(IID_IDeckLinkProfileAttributes_v15_3_1);
    int64_t value;
    return attributes && attributes->GetInt(id, &value) == S_OK ? value : fallback;
}

bool detectsFormat(const ComPtr<IDeckLink>& device) {
    auto attributes = device.as<IDeckLinkProfileAttributes_v15_3_1>(IID_IDeckLinkProfileAttributes_v15_3_1);
    bool value = false;
    return attributes && attributes->GetFlag(BMDDeckLinkSupportsInputFormatDetection, &value) == S_OK && value;
}

ComPtr<IDeckLink> findDevice(const std::string& wanted) {
    std::vector<ComPtr<IDeckLink>> all = devices();
    for (const auto& device : all)
        if (displayName(device.get()) == wanted) return device;
    if (!wanted.empty() && wanted.size() < 4 && std::all_of(wanted.begin(), wanted.end(), ::isdigit)) {
        size_t index = std::stoul(wanted);
        if (index < all.size()) return all[index];
    }
    throw std::runtime_error("no such device");
}

class Card final : public Source {
public:
    Card(const InputConfig& config, const std::string& ringPath) : config_(config) {
        device_ = findDevice(config.device);
        input_ = device_.as<IDeckLinkInput_v14_2_1>(IID_IDeckLinkInput_v14_2_1);
        if (!input_) throw std::runtime_error("device cannot capture, or its driver is older than 12.0");

        SourceInfo info;
        info.name = config.name.empty() ? displayName(device_.get()) + " (deckmux)" : config.name;
        info.model = modelName(device_.get());
        info.copies = config.copies;
        info.videoConnection = selectConnection();
        info.audioConnection = bmdAudioConnectionEmbedded;
        int64_t channels = attribute(device_, BMDDeckLinkMaximumAudioChannels, 2);
        audioChannels_ = info.audioChannels = channels >= 16 ? 16 : channels >= 8 ? 8 : 2;
        info.modes = modes_ = readModes();

        detect_ = config.mode == "auto";
        if (detect_ && !detectsFormat(device_))
            throw std::runtime_error("card cannot detect the video format; set 'mode' for this input");
        const ModeInfo* mode = findMode(modes_, detect_ ? "1080i50" : config.mode);
        if (!mode && detect_ && !modes_.empty()) mode = &modes_.front();
        if (!mode) throw std::runtime_error("card does not support mode " + config.mode);
        mode_ = *mode;
        pixelFormat_ = chooseFormat(mode_, false);

        HRESULT result = enableVideo(mode_, pixelFormat_);
        if (result == E_ACCESSDENIED) throw std::runtime_error("device is in use by another application");
        if (result != S_OK) throw std::runtime_error("cannot enable video input");
        if (input_->EnableAudioInput(bmdAudioSampleRate48kHz, bmdAudioSampleType32bitInteger, audioChannels_) != S_OK) {
            input_->DisableVideoInput();
            throw std::runtime_error("cannot enable audio input");
        }

        writer_ = std::make_unique<Writer>(ringPath, info);
        lastFrame_ = monotonicNs();
        callback_ = ComPtr<Callback>::adopt(new Callback(*this));
        input_->SetCallback(callback_.get());
        if (input_->StartStreams() != S_OK) {
            shutdown();
            throw std::runtime_error("cannot start capture");
        }
        log(info.name + ": capturing from " + displayName(device_.get()));
    }

    ~Card() override { shutdown(); }

    void check() override {
        writer_->beat();
        // Cards deliver frames even without a signal; silence means trouble.
        if (monotonicNs() - lastFrame_ > 5 * kSecond) throw std::runtime_error("card stopped delivering frames");
    }

private:
    class Callback final : public ComObject<IDeckLinkInputCallback_v14_2_1> {
    public:
        explicit Callback(Card& card) : card_(&card) {}
        HRESULT QueryInterface(REFIID iid, void** result) override {
            if (!result) return E_POINTER;
            *result = nullptr;
            using Self = IDeckLinkInputCallback_v14_2_1;
            return offer<Self>(this, iid, IID_IUnknown, result) ||
                           offer<Self>(this, iid, IID_IDeckLinkInputCallback_v14_2_1, result)
                       ? S_OK
                       : E_NOINTERFACE;
        }
        HRESULT VideoInputFormatChanged(BMDVideoInputFormatChangedEvents, IDeckLinkDisplayMode* mode,
                                        BMDDetectedVideoInputFormatFlags flags) override {
            std::lock_guard<std::mutex> lock(mutex_);
            if (card_) card_->formatChanged(mode, flags);
            return S_OK;
        }
        HRESULT VideoInputFrameArrived(IDeckLinkVideoInputFrame_v14_2_1* video,
                                       IDeckLinkAudioInputPacket* audio) override {
            std::lock_guard<std::mutex> lock(mutex_);
            if (card_) card_->frameArrived(video, audio);
            return S_OK;
        }
        void disconnect() {
            std::lock_guard<std::mutex> lock(mutex_);
            card_ = nullptr;
        }

    private:
        std::mutex mutex_;
        Card* card_;
    };

    void shutdown() {
        callback_->disconnect();
        input_->StopStreams();
        input_->SetCallback(nullptr);
        input_->DisableVideoInput();
        input_->DisableAudioInput();
    }

    uint32_t selectConnection() {
        uint32_t available = attribute(device_, BMDDeckLinkVideoInputConnections, bmdVideoConnectionSDI);
        auto settings = device_.as<IDeckLinkConfiguration_v15_3_1>(IID_IDeckLinkConfiguration_v15_3_1);
        if (config_.connection.empty()) {
            int64_t current;
            bool known = settings && settings->GetInt(bmdDeckLinkConfigVideoInputConnection, &current) == S_OK;
            return known && current ? current : available;
        }
        for (const NamedConnection& connection : kConnections) {
            if (config_.connection != connection.name) continue;
            if (!(available & connection.id)) break;
            if (!settings || settings->SetInt(bmdDeckLinkConfigVideoInputConnection, connection.id) != S_OK)
                throw std::runtime_error("cannot select the " + config_.connection + " connector");
            configuration_ = settings;  // the setting lasts as long as this object
            return connection.id;
        }
        throw std::runtime_error("card has no " + config_.connection + " input");
    }

    std::vector<ModeInfo> readModes() {
        std::vector<ModeInfo> modes;
        ComPtr<IDeckLinkDisplayModeIterator> iterator;
        if (input_->GetDisplayModeIterator(iterator.out()) != S_OK) return modes;
        ComPtr<IDeckLinkDisplayMode> mode;
        while (modes.size() < kMaxModes && iterator->Next(mode.out()) == S_OK) {
            ModeInfo info{};
            info.id = mode->GetDisplayMode();
            info.width = mode->GetWidth();
            info.height = mode->GetHeight();
            BMDTimeValue duration = 0;
            BMDTimeScale scale = 0;
            mode->GetFrameRate(&duration, &scale);
            info.duration = duration;
            info.scale = scale;
            info.dominance = mode->GetFieldDominance();
            info.flags = mode->GetFlags();
            const char* name = nullptr;
            HRESULT result = mode->GetName(&name);
            take(result, name).copy(info.name, sizeof info.name - 1);
            if (duration > 0 && scale > 0) modes.push_back(info);
        }
        return modes;
    }

    bool supports(const ModeInfo& mode, uint32_t pixelFormat) {
        bool supported = false;
        return input_->DoesSupportVideoMode(bmdVideoConnectionUnspecified, mode.id, pixelFormat,
                                            bmdNoVideoInputConversion, bmdSupportedVideoModeDefault, nullptr,
                                            &supported) == S_OK &&
               supported;
    }

    uint32_t chooseFormat(const ModeInfo& mode, bool rgb) {
        uint32_t rgbFormat = config_.tenBit ? bmdFormat10BitRGB : bmdFormat8BitBGRA;
        if (rgb && supports(mode, rgbFormat)) return rgbFormat;
        return config_.tenBit && supports(mode, bmdFormat10BitYUV) ? bmdFormat10BitYUV : bmdFormat8BitYUV;
    }

    HRESULT enableVideo(const ModeInfo& mode, uint32_t pixelFormat) {
        epoch_ = monotonicNs();
        return input_->EnableVideoInput(mode.id, pixelFormat,
                                        detect_ ? bmdVideoInputEnableFormatDetection : bmdVideoInputFlagDefault);
    }

    void formatChanged(IDeckLinkDisplayMode* newMode, uint32_t flags) {
        detected_ = flags;
        auto mode = std::find_if(modes_.begin(), modes_.end(),
                                 [&](const ModeInfo& info) { return info.id == newMode->GetDisplayMode(); });
        if (mode == modes_.end()) return;
        uint32_t pixelFormat = chooseFormat(*mode, flags & bmdDetectedVideoInputRGB444);
        if (mode->id == mode_.id && pixelFormat == pixelFormat_) return;
        input_->PauseStreams();
        if (enableVideo(*mode, pixelFormat) == S_OK) {
            mode_ = *mode;
            pixelFormat_ = pixelFormat;
            log(std::string(writer_->header().name) + ": signal is " + mode_.name);
        } else {
            log(std::string(writer_->header().name) + ": cannot capture " + mode->name);
            enableVideo(mode_, pixelFormat_);
        }
        input_->FlushStreams();
        input_->StartStreams();
    }

    void frameArrived(IDeckLinkVideoInputFrame_v14_2_1* video, IDeckLinkAudioInputPacket* audio) {
        lastFrame_ = monotonicNs();
        FrameInfo& info = writer_->begin();
        info.epoch = epoch_;
        info.mode = mode_.id;
        info.scale = mode_.scale;
        info.detected = detected_;
        if (video) copyVideo(video, info);
        if (audio) copyAudio(audio, info);
        writer_->publish();
    }

    void copyVideo(IDeckLinkVideoInputFrame_v14_2_1* video, FrameInfo& info) {
        info.pixelFormat = video->GetPixelFormat();
        info.width = video->GetWidth();
        info.height = video->GetHeight();
        info.rowBytes = video->GetRowBytes();
        info.flags = video->GetFlags();
        BMDTimeValue time = 0, duration = 0;
        video->GetStreamTime(&time, &duration, mode_.scale);
        info.streamTime = time;
        info.duration = duration;
        video->GetHardwareReferenceTimestamp(kSecond, &time, &duration);
        info.hardwareTime = time;
        info.hardwareDuration = duration;

        BMDTimeValue clock, inFrame, perFrame;
        Header& header = writer_->header();
        if (input_->GetHardwareReferenceClock(kSecond, &clock, &inFrame, &perFrame) == S_OK)
            header.hardwareClockOffset = clock - monotonicNs();
        header.currentMode = mode_.id;
        header.currentFlags = detected_;
        header.signalLocked = !(info.flags & bmdFrameHasNoInputSource);

        uint64_t size = uint64_t(info.rowBytes) * info.height;
        void* bytes = nullptr;
        uint8_t* target = writer_->video(size);
        if (!target && !warned_) log(std::string(header.name) + ": not enough shared memory, dropping video");
        warned_ = !target;
        if (target && video->GetBytes(&bytes) == S_OK && bytes) {
            memcpy(target, bytes, size);
            info.hasVideo = 1;
        }
        if (info.flags & bmdFrameHasNoInputSource) return;
        copyTimecodes(video, info);
        copyMetadata(video, info);
        copyAncillary(video, info);
    }

    void copyTimecodes(IDeckLinkVideoInputFrame_v14_2_1* video, FrameInfo& info) {
        for (uint32_t format : {bmdTimecodeRP188Any, bmdTimecodeRP188VITC1, bmdTimecodeRP188VITC2, bmdTimecodeRP188LTC,
                                bmdTimecodeRP188HighFrameRate, bmdTimecodeVITC, bmdTimecodeVITCField2,
                                bmdTimecodeSerial}) {
            ComPtr<IDeckLinkTimecode> timecode;
            if (video->GetTimecode(format, timecode.out()) != S_OK || !timecode) continue;
            TimecodeInfo& entry = info.timecodes[info.timecodeCount++];
            entry = {format, timecode->GetBCD(), timecode->GetFlags(), 0};
            timecode->GetTimecodeUserBits(&entry.userBits);
        }
    }

    void copyMetadata(IDeckLinkVideoInputFrame_v14_2_1* video, FrameInfo& info) {
        // Same layout as the current interface up to GetString.
        IDeckLinkVideoFrameMetadataExtensions* raw = nullptr;
        if (video->QueryInterface(IID_IDeckLinkVideoFrameMetadataExtensions, reinterpret_cast<void**>(&raw)) != S_OK)
            return;
        auto metadata = ComPtr<IDeckLinkVideoFrameMetadataExtensions>::adopt(raw);
        for (uint32_t id : {bmdDeckLinkFrameMetadataColorspace, bmdDeckLinkFrameMetadataHDRElectroOpticalTransferFunc}) {
            int64_t value;
            if (metadata->GetInt(id, &value) == S_OK) info.metadata[info.metadataCount++] = {id, 0, value, 0};
        }
        if (!(info.flags & bmdFrameContainsHDRMetadata)) return;
        for (uint32_t id :
             {bmdDeckLinkFrameMetadataHDRDisplayPrimariesRedX, bmdDeckLinkFrameMetadataHDRDisplayPrimariesRedY,
              bmdDeckLinkFrameMetadataHDRDisplayPrimariesGreenX, bmdDeckLinkFrameMetadataHDRDisplayPrimariesGreenY,
              bmdDeckLinkFrameMetadataHDRDisplayPrimariesBlueX, bmdDeckLinkFrameMetadataHDRDisplayPrimariesBlueY,
              bmdDeckLinkFrameMetadataHDRWhitePointX, bmdDeckLinkFrameMetadataHDRWhitePointY,
              bmdDeckLinkFrameMetadataHDRMaxDisplayMasteringLuminance,
              bmdDeckLinkFrameMetadataHDRMinDisplayMasteringLuminance,
              bmdDeckLinkFrameMetadataHDRMaximumContentLightLevel,
              bmdDeckLinkFrameMetadataHDRMaximumFrameAverageLightLevel}) {
            double value;
            if (metadata->GetFloat(id, &value) == S_OK) info.metadata[info.metadataCount++] = {id, 1, 0, value};
        }
    }

    void copyAncillary(IDeckLinkVideoInputFrame_v14_2_1* video, FrameInfo& info) {
        IDeckLinkVideoFrameAncillaryPackets_v15_2* raw = nullptr;
        if (video->QueryInterface(IID_IDeckLinkVideoFrameAncillaryPackets_v15_2, reinterpret_cast<void**>(&raw)) != S_OK)
            return;
        auto packets = ComPtr<IDeckLinkVideoFrameAncillaryPackets_v15_2>::adopt(raw);
        ComPtr<IDeckLinkAncillaryPacketIterator_v15_2> iterator;
        if (packets->GetPacketIterator(iterator.out()) != S_OK) return;
        ComPtr<IDeckLinkAncillaryPacket_v15_2> packet;
        uint8_t* target = writer_->ancillary();
        while (iterator->Next(packet.out()) == S_OK) {
            const void* data = nullptr;
            AncillaryInfo entry{};
            if (packet->GetBytes(bmdAncillaryPacketFormatUInt8, &data, &entry.size) != S_OK) continue;
            if (info.ancillaryBytes + sizeof entry + entry.size > kAncillaryBytes) break;
            entry.line = packet->GetLineNumber();
            entry.did = packet->GetDID();
            entry.sdid = packet->GetSDID();
            entry.stream = packet->GetDataStreamIndex();
            memcpy(target + info.ancillaryBytes, &entry, sizeof entry);
            memcpy(target + info.ancillaryBytes + sizeof entry, data, entry.size);
            info.ancillaryBytes += sizeof entry + entry.size;
        }
    }

    void copyAudio(IDeckLinkAudioInputPacket* audio, FrameInfo& info) {
        void* bytes = nullptr;
        BMDTimeValue time = 0;
        if (audio->GetBytes(&bytes) != S_OK || !bytes) return;
        audio->GetPacketTime(&time, 48000);
        info.audioTime = time;
        info.audioSamples = std::min<uint32_t>(audio->GetSampleFrameCount(), kMaxAudioSamples);
        info.audioChannels = audioChannels_;
        memcpy(writer_->audio(), bytes, size_t(info.audioSamples) * audioChannels_ * 4);
    }

    const InputConfig config_;
    ComPtr<IDeckLink> device_;
    ComPtr<IDeckLinkInput_v14_2_1> input_;
    ComPtr<IDeckLinkConfiguration_v15_3_1> configuration_;
    ComPtr<Callback> callback_;
    std::unique_ptr<Writer> writer_;
    std::vector<ModeInfo> modes_;
    ModeInfo mode_{};
    uint32_t pixelFormat_ = 0, audioChannels_ = 2, detected_ = 0;
    bool detect_ = false, warned_ = false;
    std::atomic<uint64_t> epoch_{0};
    std::atomic<int64_t> lastFrame_{0};
};

}  // namespace

std::unique_ptr<Source> openCard(const InputConfig& config, const std::string& ringPath) {
    return std::make_unique<Card>(config, ringPath);
}

std::vector<CardInfo> listCards() {
    std::vector<CardInfo> cards;
    for (const auto& device : devices()) {
        CardInfo card{displayName(device.get()), modelName(device.get()), false, ""};
        card.capture = attribute(device, BMDDeckLinkVideoIOSupport, 0) & bmdDeviceSupportsCapture;
        int64_t available = attribute(device, BMDDeckLinkVideoInputConnections, 0);
        for (const NamedConnection& connection : kConnections)
            if (available & connection.id) card.connections += (card.connections.empty() ? "" : ", ") + std::string(connection.name);
        cards.push_back(card);
    }
    return cards;
}

}  // namespace deckmux
