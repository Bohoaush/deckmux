#include "driver.h"

#include <cstdlib>

namespace deckmux {

namespace {

// Exported by our library only; see api.cpp.
constexpr const char* kMarker = "deckmux_library";

void* load() {
    // An explicit path may even name another copy of our own library (the tests
    // use that to simulate hardware), just never the copy that is running now.
    if (const char* path = getenv("DECKMUX_DRIVER"); path && *path) {
        void* library = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        void* marker = library ? dlsym(library, kMarker) : nullptr;
        Dl_info theirs, ours;
        if (marker && dladdr(marker, &theirs) && dladdr(reinterpret_cast<void*>(&load), &ours) &&
            theirs.dli_fbase == ours.dli_fbase)
            return nullptr;
        return library;
    }
    for (const char* path : {"/usr/lib/libDeckLinkAPI.so", "/usr/lib64/libDeckLinkAPI.so",
                             "/usr/lib/x86_64-linux-gnu/libDeckLinkAPI.so",
                             "/usr/lib/aarch64-linux-gnu/libDeckLinkAPI.so"}) {
        void* library = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        if (library && !dlsym(library, kMarker)) return library;
        if (library) dlclose(library);
    }
    return nullptr;
}

}  // namespace

void* driverLibrary() {
    static void* library = load();
    return library;
}

}  // namespace deckmux
