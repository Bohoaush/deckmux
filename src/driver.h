// Access to Blackmagic's own libDeckLinkAPI.so.
#pragma once

#include <string>

namespace deckmux {

// Loads the genuine driver library, skipping copies of our own replacement.
// $DECKMUX_DRIVER overrides the search. Returns a dlopen handle or null; the
// result is cached.
void* driverLibrary();

template <typename Interface>
Interface* createFromDriver(const char* function);

}  // namespace deckmux

#include <dlfcn.h>

template <typename Interface>
Interface* deckmux::createFromDriver(const char* function) {
    void* library = driverLibrary();
    auto create = library ? reinterpret_cast<Interface* (*)()>(dlsym(library, function)) : nullptr;
    return create ? create() : nullptr;
}
