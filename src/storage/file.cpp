#include "storage/file.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/error.h"

namespace branchdb {

namespace {

[[noreturn]] void ioError(const std::string& what, const std::string& path) {
    throw Error(ErrorCode::IO, what + " '" + path + "': " + std::strerror(errno));
}

} // namespace

std::unique_ptr<PosixFile> PosixFile::open(const std::string& path, bool create) {
    int flags = O_RDWR | O_CLOEXEC;
    if (create) flags |= O_CREAT | O_EXCL;
    int fd = ::open(path.c_str(), flags, 0644);
    if (fd < 0) ioError(create ? "cannot create" : "cannot open", path);
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        throw Error(ErrorCode::IO, "'" + path + "' is in use by another process");
    }
    return std::unique_ptr<PosixFile>(new PosixFile(fd, path));
}

void PosixFile::syncDirectory(const std::string& directory) {
    int fd = ::open(directory.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) ioError("cannot open directory", directory);
    int rc = ::fsync(fd);
    ::close(fd);
    if (rc != 0) ioError("fsync failed", directory);
}

PosixFile::~PosixFile() { ::close(fd_); }

void PosixFile::readAt(uint64_t offset, void* buffer, size_t size) {
    char* p = static_cast<char*>(buffer);
    while (size > 0) {
        ssize_t n = ::pread(fd_, p, size, static_cast<off_t>(offset));
        if (n < 0) {
            if (errno == EINTR) continue;
            ioError("read failed", path_);
        }
        if (n == 0) throw Error(ErrorCode::IO, "unexpected end of file '" + path_ + "'");
        p += n;
        offset += static_cast<uint64_t>(n);
        size -= static_cast<size_t>(n);
    }
}

void PosixFile::writeAt(uint64_t offset, const void* buffer, size_t size) {
    const char* p = static_cast<const char*>(buffer);
    while (size > 0) {
        ssize_t n = ::pwrite(fd_, p, size, static_cast<off_t>(offset));
        if (n < 0) {
            if (errno == EINTR) continue;
            ioError("write failed", path_);
        }
        p += n;
        offset += static_cast<uint64_t>(n);
        size -= static_cast<size_t>(n);
    }
}

uint64_t PosixFile::size() {
    struct stat st {};
    if (::fstat(fd_, &st) != 0) ioError("stat failed", path_);
    return static_cast<uint64_t>(st.st_size);
}

void PosixFile::truncate(uint64_t newSize) {
    if (::ftruncate(fd_, static_cast<off_t>(newSize)) != 0) ioError("truncate failed", path_);
}

void PosixFile::sync() {
#ifdef F_FULLFSYNC
    // On macOS plain fsync does not force the drive cache to stable storage.
    if (::fcntl(fd_, F_FULLFSYNC) == 0) return;
#endif
    if (::fsync(fd_) != 0) ioError("fsync failed", path_);
}

void CrashSimFile::apply(std::string& image, const Op& op) {
    if (op.isTruncate) {
        image.resize(op.offset, '\0');
        return;
    }
    if (image.size() < op.offset + op.data.size()) image.resize(op.offset + op.data.size(), '\0');
    image.replace(op.offset, op.data.size(), op.data);
}

void CrashSimFile::readAt(uint64_t offset, void* buffer, size_t size) {
    if (offset + size > current_.size()) throw Error(ErrorCode::IO, "unexpected end of file");
    std::memcpy(buffer, current_.data() + offset, size);
}

void CrashSimFile::writeAt(uint64_t offset, const void* buffer, size_t size) {
    const bool crash = shouldCrash();
    if (crash) size = std::min(size, tornBytes_);
    if (size > 0) {
        Op op{false, offset, std::string(static_cast<const char*>(buffer), size)};
        apply(current_, op);
        unsynced_.push_back(std::move(op));
    }
    if (crash) throw CrashInjected{};
}

void CrashSimFile::truncate(uint64_t newSize) {
    if (shouldCrash()) throw CrashInjected{};
    Op op{true, newSize, {}};
    apply(current_, op);
    unsynced_.push_back(std::move(op));
}

void CrashSimFile::sync() {
    if (shouldCrash()) throw CrashInjected{};
    durable_ = current_;
    unsynced_.clear();
}

std::string CrashSimFile::subsetImage(uint64_t seed) const {
    std::string image = durable_;
    uint64_t x = seed * 0x9E3779B97F4A7C15ull + 1;
    for (const Op& op : unsynced_) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17; // xorshift
        if (x & 1) apply(image, op);
    }
    return image;
}

} // namespace branchdb
