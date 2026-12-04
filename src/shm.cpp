#include "shm.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace deckmux {

namespace {

constexpr int64_t kHeartbeatTimeoutNs = 2'000'000'000;
constexpr const char* kPrefix = "deckmux-";

uint64_t roundUp(uint64_t value, uint64_t unit) { return (value + unit - 1) / unit * unit; }

void copyString(char* target, size_t size, const std::string& source) {
    size_t length = std::min(size - 1, source.size());
    memcpy(target, source.data(), length);
    target[length] = 0;
}

std::runtime_error systemError(const std::string& what) {
    return std::runtime_error(what + ": " + strerror(errno));
}

}  // namespace

int64_t monotonicNs() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1'000'000'000LL + now.tv_nsec;
}

std::string ringDirectory() {
    const char* directory = getenv("DECKMUX_DIR");
    return directory && *directory ? directory : "/dev/shm";
}

std::vector<std::string> listRings(const std::string& directory) {
    std::vector<std::string> paths;
    if (DIR* handle = opendir(directory.c_str())) {
        while (dirent* entry = readdir(handle))
            if (strncmp(entry->d_name, kPrefix, strlen(kPrefix)) == 0)
                paths.push_back(directory + "/" + entry->d_name);
        closedir(handle);
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

Writer::Writer(const std::string& path, const SourceInfo& info) : path_(path) {
    // The largest frame is 4 bytes per pixel plus row padding. Pages are only
    // committed once a frame of that size is actually captured.
    uint64_t videoCapacity = 0;
    for (const ModeInfo& mode : info.modes)
        videoCapacity = std::max<uint64_t>(videoCapacity, (mode.width + 64) * 4ull * mode.height);

    uint64_t payloadOffset = roundUp(sizeof(Header), kPageSize);
    uint64_t stride = roundUp(kAudioBytes + kAncillaryBytes + videoCapacity, kPageSize);
    uint64_t fileSize = payloadOffset + stride * kSlots;

    // Build the ring under a temporary name so that readers never see it half
    // initialised, and never see a ring they have mapped change size.
    std::string temporary = path.substr(0, path.rfind('/') + 1) + ".tmp-" + path.substr(path.rfind('/') + 1);
    unlink(temporary.c_str());
    fd_ = ::open(temporary.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd_ < 0) throw systemError("cannot create " + temporary);
    void* memory = MAP_FAILED;
    if (ftruncate(fd_, fileSize) == 0 && posix_fallocate(fd_, 0, payloadOffset) == 0)
        memory = mmap(nullptr, fileSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (memory == MAP_FAILED) {
        auto error = systemError("cannot allocate " + temporary);
        ::close(fd_);
        unlink(temporary.c_str());
        throw error;
    }

    header_ = new (memory) Header{};
    header_->magic = kMagic;
    header_->protocol = kProtocol;
    header_->fileSize = fileSize;
    header_->payloadOffset = payloadOffset;
    header_->payloadStride = stride;
    header_->videoCapacity = videoCapacity;
    copyString(header_->name, sizeof header_->name, info.name);
    copyString(header_->model, sizeof header_->model, info.model);
    header_->copies = info.copies;
    header_->videoConnection = info.videoConnection;
    header_->audioConnection = info.audioConnection;
    header_->audioChannels = info.audioChannels;
    header_->modeCount = std::min<size_t>(info.modes.size(), kMaxModes);
    std::copy_n(info.modes.begin(), header_->modeCount, header_->modes);
    beat();
    fchmod(fd_, 0644);  // regardless of umask: other users' applications may read
    if (rename(temporary.c_str(), path.c_str()) != 0) {
        auto error = systemError("cannot create " + path);
        munmap(memory, fileSize);
        ::close(fd_);
        unlink(temporary.c_str());
        throw error;
    }
}

Writer::~Writer() {
    header_->heartbeat = 0;
    unlink(path_.c_str());
    munmap(header_, header_->fileSize);
    ::close(fd_);
}

void Writer::beat() { header_->heartbeat = monotonicNs(); }

uint8_t* Writer::payload() {
    uint64_t slot = header_->head.load(std::memory_order_relaxed) % kSlots;
    return reinterpret_cast<uint8_t*>(header_) + header_->payloadOffset + slot * header_->payloadStride;
}

FrameInfo& Writer::begin() {
    uint64_t position = header_->head.load(std::memory_order_relaxed);
    Slot& slot = header_->slots[position % kSlots];
    slot.sequence.store(position * 2 + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.info = FrameInfo{};
    return slot.info;
}

uint8_t* Writer::audio() { return payload(); }
uint8_t* Writer::ancillary() { return payload() + kAudioBytes; }

uint8_t* Writer::video(uint64_t bytes) {
    if (bytes > header_->videoCapacity) return nullptr;
    // Commit memory up front: running out later would kill us with SIGBUS.
    if (bytes > reserved_) {
        for (uint32_t i = 0; i < kSlots; i++) {
            uint64_t offset = header_->payloadOffset + i * header_->payloadStride;
            if (posix_fallocate(fd_, offset, kAudioBytes + kAncillaryBytes + bytes) != 0) return nullptr;
        }
        reserved_ = bytes;
    }
    return payload() + kAudioBytes + kAncillaryBytes;
}

void Writer::publish() {
    uint64_t position = header_->head.load(std::memory_order_relaxed);
    header_->slots[position % kSlots].sequence.store(position * 2 + 2, std::memory_order_release);
    header_->head.store(position + 1, std::memory_order_release);
    header_->futex.fetch_add(1, std::memory_order_release);
    syscall(SYS_futex, &header_->futex, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

bool Reader::open(const std::string& path) {
    close();
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat status;
    void* memory = MAP_FAILED;
    if (fstat(fd, &status) == 0 && status.st_size >= off_t(sizeof(Header)))
        memory = mmap(nullptr, status.st_size, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (memory == MAP_FAILED) return false;
    header_ = static_cast<const Header*>(memory);
    size_ = status.st_size;

    const Header& h = *header_;
    bool valid = h.magic == kMagic && h.protocol == kProtocol && h.fileSize == size_ &&
                 h.modeCount <= kMaxModes && h.payloadOffset + h.payloadStride * kSlots <= size_ &&
                 kAudioBytes + kAncillaryBytes + h.videoCapacity <= h.payloadStride;
    if (!valid || !alive()) close();
    return isOpen();
}

void Reader::close() {
    if (header_) munmap(const_cast<Header*>(header_), size_);
    header_ = nullptr;
}

bool Reader::alive() const {
    return monotonicNs() - int64_t(header_->heartbeat.load()) < kHeartbeatTimeoutNs;
}

bool Reader::wait(uint64_t position, int64_t timeoutNs) const {
    int64_t deadline = monotonicNs() + timeoutNs;
    for (;;) {
        uint32_t value = header_->futex.load(std::memory_order_acquire);
        if (head() > position) return true;
        int64_t left = deadline - monotonicNs();
        if (left <= 0) return false;
        timespec timeout{time_t(left / 1'000'000'000), long(left % 1'000'000'000)};
        syscall(SYS_futex, &header_->futex, FUTEX_WAIT, value, &timeout, nullptr, 0);
    }
}

bool Reader::read(uint64_t position, FrameInfo& info) const {
    const Slot& slot = header_->slots[position % kSlots];
    if (slot.sequence.load(std::memory_order_acquire) != position * 2 + 2) return false;
    info = slot.info;
    return intact(position) && info.audioSamples <= kMaxAudioSamples &&
           info.audioChannels <= kMaxAudioChannels && info.ancillaryBytes <= kAncillaryBytes &&
           info.timecodeCount <= 8 && info.metadataCount <= 16 &&
           (!info.hasVideo || uint64_t(info.rowBytes) * info.height <= header_->videoCapacity);
}

bool Reader::intact(uint64_t position) const {
    std::atomic_thread_fence(std::memory_order_acquire);
    return header_->slots[position % kSlots].sequence.load(std::memory_order_relaxed) == position * 2 + 2;
}

const uint8_t* Reader::payload(uint64_t position) const {
    return reinterpret_cast<const uint8_t*>(header_) + header_->payloadOffset +
           position % kSlots * header_->payloadStride;
}

const uint8_t* Reader::audio(uint64_t position) const { return payload(position); }
const uint8_t* Reader::ancillary(uint64_t position) const { return payload(position) + kAudioBytes; }
const uint8_t* Reader::video(uint64_t position) const { return payload(position) + kAudioBytes + kAncillaryBytes; }

}  // namespace deckmux
