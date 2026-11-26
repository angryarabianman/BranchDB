#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace branchdb {

// Minimal random-access file. The pager talks only to this interface so that tests can
// simulate crashes at every write.
class File {
public:
    virtual ~File() = default;

    // Reads exactly `size` bytes; reading past EOF is an IO error.
    virtual void readAt(uint64_t offset, void* buffer, size_t size) = 0;
    virtual void writeAt(uint64_t offset, const void* buffer, size_t size) = 0;
    virtual uint64_t size() = 0;
    virtual void truncate(uint64_t newSize) = 0;
    // Durably flushes data (F_FULLFSYNC on macOS, fsync elsewhere).
    virtual void sync() = 0;
};

class PosixFile final : public File {
public:
    // Opens the file; with `create` the file is created and must not exist yet.
    // Takes an exclusive advisory lock: a second process opening the same file fails.
    static std::unique_ptr<PosixFile> open(const std::string& path, bool create);
    // Makes a newly created directory entry durable.
    static void syncDirectory(const std::string& directory);
    ~PosixFile() override;

    void readAt(uint64_t offset, void* buffer, size_t size) override;
    void writeAt(uint64_t offset, const void* buffer, size_t size) override;
    uint64_t size() override;
    void truncate(uint64_t newSize) override;
    void sync() override;

private:
    PosixFile(int fd, std::string path) : fd_(fd), path_(std::move(path)) {}
    int fd_;
    std::string path_;
};

// Thrown by CrashSimFile when the simulated crash happens.
struct CrashInjected {};

// In-memory file that models what a crash can leave on disk.
//
// It tracks two images: `current` (everything written) and `durable` (everything written
// before the last sync()). A crash is injected on the N-th mutating operation (write,
// truncate, sync); a crashing write may be torn. After the crash a test asks for the
// possible on-disk images and reopens the database on each:
//   * allWritesImage()  — every write reached the disk (including the torn one);
//   * durableImage()    — nothing written after the last sync() survived;
//   * subsetImage(seed) — an arbitrary subset of the unsynced writes survived (the OS may
//                         flush pages in any order).
class CrashSimFile final : public File {
public:
    explicit CrashSimFile(std::string image = {}) : current_(image), durable_(std::move(image)) {}

    // Crash on the mutating operation with this 0-based index; negative disables crashing.
    // A crashing write stores only its first `tornBytes` bytes.
    void crashAt(int64_t opIndex, size_t tornBytes = 0) {
        crashAt_ = opIndex;
        tornBytes_ = tornBytes;
    }
    int64_t operationCount() const { return ops_; }

    const std::string& allWritesImage() const { return current_; }
    const std::string& durableImage() const { return durable_; }
    std::string subsetImage(uint64_t seed) const;

    void readAt(uint64_t offset, void* buffer, size_t size) override;
    void writeAt(uint64_t offset, const void* buffer, size_t size) override;
    uint64_t size() override { return current_.size(); }
    void truncate(uint64_t newSize) override;
    void sync() override;

private:
    struct Op {
        bool isTruncate;
        uint64_t offset; // or the new size
        std::string data;
    };
    static void apply(std::string& image, const Op& op);
    bool shouldCrash() { return ops_++ == crashAt_; }

    std::string current_;
    std::string durable_;
    std::vector<Op> unsynced_; // operations since the last sync()
    int64_t ops_ = 0;
    int64_t crashAt_ = -1;
    size_t tornBytes_ = 0;
};

} // namespace branchdb
