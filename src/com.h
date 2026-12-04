// Small helpers for the COM-style interfaces of the DeckLink SDK.
#pragma once

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "DeckLinkAPI.h"

namespace deckmux {

inline bool same(const REFIID& a, const REFIID& b) { return memcmp(&a, &b, sizeof a) == 0; }

// The API hands out strings that the caller releases with free().
inline HRESULT giveString(const std::string& value, const char** target) {
    if (!target) return E_POINTER;
    *target = strdup(value.c_str());
    return *target ? S_OK : E_OUTOFMEMORY;
}

template <typename T>
HRESULT give(T value, T* target) {
    if (!target) return E_POINTER;
    *target = value;
    return S_OK;
}

// Reference counting for an object that implements one or more interfaces.
template <typename... Interfaces>
class ComObject : public Interfaces... {
public:
    ULONG AddRef() override { return ++references_; }
    ULONG Release() override {
        ULONG left = --references_;
        if (left == 0) delete this;
        return left;
    }

protected:
    virtual ~ComObject() = default;

    // Answers a QueryInterface for one interface.
    template <typename Interface, typename Self>
    static bool offer(Self* self, const REFIID& wanted, const REFIID& iid, void** result) {
        if (!same(wanted, iid)) return false;
        Interface* interface = self;
        interface->AddRef();
        *result = interface;
        return true;
    }

private:
    std::atomic<ULONG> references_{1};
};

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    explicit ComPtr(T* pointer) : pointer_(pointer) { if (pointer_) pointer_->AddRef(); }
    ComPtr(const ComPtr& other) : ComPtr(other.pointer_) {}
    ComPtr(ComPtr&& other) noexcept : pointer_(std::exchange(other.pointer_, nullptr)) {}
    ~ComPtr() { if (pointer_) pointer_->Release(); }
    ComPtr& operator=(ComPtr other) noexcept {
        std::swap(pointer_, other.pointer_);
        return *this;
    }

    // Takes over a reference, e.g. from a function that returned one.
    static ComPtr adopt(T* pointer) {
        ComPtr result;
        result.pointer_ = pointer;
        return result;
    }
    // For output parameters.
    T** out() {
        *this = ComPtr();
        return &pointer_;
    }
    template <typename Other>
    ComPtr<Other> as(const REFIID& iid) const {
        Other* other = nullptr;
        if (pointer_) pointer_->QueryInterface(iid, reinterpret_cast<void**>(&other));
        return ComPtr<Other>::adopt(other);
    }

    T* get() const { return pointer_; }
    T* operator->() const { return pointer_; }
    explicit operator bool() const { return pointer_; }

private:
    T* pointer_ = nullptr;
};

}  // namespace deckmux
