#pragma once

#include <memory>
#include <string>

#include "storage/file.h"

// Non-owning File adapter: lets a test keep the CrashSimFile alive after the pager or the
// database that used it has been destroyed by a simulated crash.
class FileRef final : public branchdb::File {
public:
    explicit FileRef(branchdb::File& file) : file_(file) {}
    void readAt(uint64_t offset, void* buffer, size_t size) override { file_.readAt(offset, buffer, size); }
    void writeAt(uint64_t offset, const void* buffer, size_t size) override { file_.writeAt(offset, buffer, size); }
    uint64_t size() override { return file_.size(); }
    void truncate(uint64_t newSize) override { file_.truncate(newSize); }
    void sync() override { file_.sync(); }

private:
    branchdb::File& file_;
};

inline std::unique_ptr<branchdb::File> ref(branchdb::File& file) {
    return std::make_unique<FileRef>(file);
}

// Small deterministic generator for tests.
struct Rng {
    uint64_t state;
    explicit Rng(uint64_t seed) : state(seed * 0x9E3779B97F4A7C15ull + 0x1234567) {}
    uint64_t next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
    uint64_t below(uint64_t n) { return next() % n; }
};
