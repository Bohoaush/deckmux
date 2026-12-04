// Entry points of our libDeckLinkAPI.so. Applications load the library by name
// and look these up (see DeckLinkAPIDispatch.cpp in the SDK). Everything is
// forwarded to Blackmagic's library, if installed; the virtual inputs are added
// to whatever it finds.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <thread>

#include "device.h"
#include "driver.h"

#include "DeckLinkAPIVersion.h"

#define EXPORT extern "C" __attribute__((visibility("default")))

namespace deckmux {
namespace {

class Iterator final : public ComObject<IDeckLinkIterator> {
public:
    explicit Iterator(IDeckLinkIterator* driver)
        : driver_(ComPtr<IDeckLinkIterator>::adopt(driver)), virtual_(Device::enumerate()) {}

    HRESULT QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        return offer<IDeckLinkIterator>(this, iid, IID_IUnknown, result) ||
                       offer<IDeckLinkIterator>(this, iid, IID_IDeckLinkIterator, result)
                   ? S_OK
                   : E_NOINTERFACE;
    }

    // Real devices first, so that their indices do not change.
    HRESULT Next(IDeckLink** device) override {
        if (!device) return E_POINTER;
        *device = nullptr;
        if (driver_ && driver_->Next(device) == S_OK) return S_OK;
        driver_ = {};
        if (next_ == virtual_.size()) return S_FALSE;
        *device = virtual_[next_++].device.get();
        (*device)->AddRef();
        return S_OK;
    }

private:
    ComPtr<IDeckLinkIterator> driver_;
    std::vector<Device::Entry> virtual_;
    size_t next_ = 0;
};

// Serialises notifications from the driver with ours.
class Notifier final : public ComObject<IDeckLinkDeviceNotificationCallback> {
public:
    explicit Notifier(IDeckLinkDeviceNotificationCallback* target) : target_(target) {}

    HRESULT QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        using Callback = IDeckLinkDeviceNotificationCallback;
        return offer<Callback>(this, iid, IID_IUnknown, result) ||
                       offer<Callback>(this, iid, IID_IDeckLinkDeviceNotificationCallback, result)
                   ? S_OK
                   : E_NOINTERFACE;
    }
    HRESULT DeckLinkDeviceArrived(IDeckLink* device) override {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return target_->DeckLinkDeviceArrived(device);
    }
    HRESULT DeckLinkDeviceRemoved(IDeckLink* device) override {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return target_->DeckLinkDeviceRemoved(device);
    }

private:
    std::recursive_mutex mutex_;
    ComPtr<IDeckLinkDeviceNotificationCallback> target_;
};

class Discovery final : public ComObject<IDeckLinkDiscovery> {
public:
    explicit Discovery(IDeckLinkDiscovery* driver) : driver_(ComPtr<IDeckLinkDiscovery>::adopt(driver)) {}

    HRESULT QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        return offer<IDeckLinkDiscovery>(this, iid, IID_IUnknown, result) ||
                       offer<IDeckLinkDiscovery>(this, iid, IID_IDeckLinkDiscovery, result)
                   ? S_OK
                   : E_NOINTERFACE;
    }

    HRESULT InstallDeviceNotifications(IDeckLinkDeviceNotificationCallback* callback) override {
        if (!callback) return E_INVALIDARG;
        if (watch_) return E_FAIL;
        auto notifier = ComPtr<Notifier>::adopt(new Notifier(callback));
        if (driver_) driver_->InstallDeviceNotifications(notifier.get());
        watch_ = std::make_shared<Watch>();
        thread_ = std::thread(watch, watch_, notifier);
        return S_OK;
    }

    HRESULT UninstallDeviceNotifications() override {
        if (!watch_) return S_OK;
        if (driver_) driver_->UninstallDeviceNotifications();
        {
            std::lock_guard<std::mutex> lock(watch_->mutex);
            watch_->quit = true;
        }
        watch_->changed.notify_all();
        if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();
        else thread_.join();
        watch_.reset();
        return S_OK;
    }

private:
    struct Watch {
        std::mutex mutex;
        std::condition_variable changed;
        bool quit = false;
    };
    struct Known {
        ComPtr<Device> device;
        int missing = 0;
    };

    ~Discovery() override { UninstallDeviceNotifications(); }

    static void watch(std::shared_ptr<Watch> watch, ComPtr<Notifier> notifier) {
        constexpr int kRemoveAfter = 10;  // seconds; rides out a restart of the server
        std::map<std::string, Known> known;
        std::unique_lock<std::mutex> lock(watch->mutex);
        while (!watch->quit) {
            lock.unlock();
            for (auto& entry : known) entry.second.missing++;
            for (Device::Entry& entry : Device::enumerate()) {
                auto [position, added] = known.try_emplace(entry.key);
                position->second.missing = 0;
                if (!added) continue;
                position->second.device = entry.device;
                notifier->DeckLinkDeviceArrived(entry.device.get());
            }
            for (auto entry = known.begin(); entry != known.end();) {
                if (entry->second.missing < kRemoveAfter) {
                    ++entry;
                    continue;
                }
                notifier->DeckLinkDeviceRemoved(entry->second.device.get());
                entry = known.erase(entry);
            }
            lock.lock();
            watch->changed.wait_for(lock, std::chrono::seconds(1), [&] { return watch->quit; });
        }
    }

    ComPtr<IDeckLinkDiscovery> driver_;
    std::shared_ptr<Watch> watch_;
    std::thread thread_;
};

// Only used when Blackmagic's software is not installed.
class Information final : public ComObject<IDeckLinkAPIInformation> {
public:
    HRESULT QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        return offer<IDeckLinkAPIInformation>(this, iid, IID_IUnknown, result) ||
                       offer<IDeckLinkAPIInformation>(this, iid, IID_IDeckLinkAPIInformation, result)
                   ? S_OK
                   : E_NOINTERFACE;
    }
    HRESULT GetFlag(BMDDeckLinkAPIInformationID, bool*) override { return E_INVALIDARG; }
    HRESULT GetFloat(BMDDeckLinkAPIInformationID, double*) override { return E_INVALIDARG; }
    HRESULT GetInt(BMDDeckLinkAPIInformationID id, int64_t* value) override {
        return id == BMDDeckLinkAPIVersion ? give<int64_t>(BLACKMAGIC_DECKLINK_API_VERSION, value) : E_INVALIDARG;
    }
    HRESULT GetString(BMDDeckLinkAPIInformationID id, const char** value) override {
        return id == BMDDeckLinkAPIVersion ? giveString(BLACKMAGIC_DECKLINK_API_VERSION_STRING, value) : E_INVALIDARG;
    }
};

}  // namespace
}  // namespace deckmux

using namespace deckmux;

EXPORT const int deckmux_library = kProtocol;

// The numbered variants return the same interface but tell the driver which SDK
// the application was built with, so each is passed on as is.

#define ITERATOR(name) \
    EXPORT IDeckLinkIterator* name() { return new Iterator(createFromDriver<IDeckLinkIterator>(#name)); }
ITERATOR(CreateDeckLinkIteratorInstance_0001)
ITERATOR(CreateDeckLinkIteratorInstance_0002)
ITERATOR(CreateDeckLinkIteratorInstance_0003)
ITERATOR(CreateDeckLinkIteratorInstance_0004)

#define DISCOVERY(name) \
    EXPORT IDeckLinkDiscovery* name() { return new Discovery(createFromDriver<IDeckLinkDiscovery>(#name)); }
DISCOVERY(CreateDeckLinkDiscoveryInstance_0001)
DISCOVERY(CreateDeckLinkDiscoveryInstance_0002)
DISCOVERY(CreateDeckLinkDiscoveryInstance_0003)

EXPORT IDeckLinkAPIInformation* CreateDeckLinkAPIInformationInstance_0001() {
    auto* information = createFromDriver<IDeckLinkAPIInformation>("CreateDeckLinkAPIInformationInstance_0001");
    return information ? information : new Information;
}

#define FORWARD(name) \
    EXPORT IUnknown* name() { return createFromDriver<IUnknown>(#name); }
FORWARD(CreateVideoConversionInstance_0001)
FORWARD(CreateVideoConversionInstance_0002)
FORWARD(CreateVideoConversionInstance_0003)
FORWARD(CreateVideoFrameAncillaryPacketsInstance_0001)
FORWARD(CreateVideoFrameAncillaryPacketsInstance_0002)
