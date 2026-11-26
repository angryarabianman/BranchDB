#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "common/error.h"

namespace branchdb {

// Fixed-width little-endian helpers over raw memory (page fields).
template <typename T>
inline T loadLE(const void* p) {
    T v;
    std::memcpy(&v, p, sizeof(T)); // all supported targets are little-endian
    return v;
}
template <typename T>
inline void storeLE(void* p, T v) {
    std::memcpy(p, &v, sizeof(T));
}

// Appends little-endian fields to a string. Used for records (rows, schemas, commits).
class ByteWriter {
public:
    explicit ByteWriter(std::string& out) : out_(out) {}

    void u8(uint8_t v) { out_.push_back(static_cast<char>(v)); }
    void u16(uint16_t v) { raw(&v, sizeof v); }
    void u32(uint32_t v) { raw(&v, sizeof v); }
    void u64(uint64_t v) { raw(&v, sizeof v); }
    void i64(int64_t v) { raw(&v, sizeof v); }
    void str(std::string_view s) { // u32 length + bytes
        u32(static_cast<uint32_t>(s.size()));
        out_.append(s);
    }
    void raw(const void* p, size_t n) { out_.append(static_cast<const char*>(p), n); }

private:
    std::string& out_;
};

// Bounds-checked reader; malformed input raises Corruption.
class ByteReader {
public:
    explicit ByteReader(std::string_view in) : in_(in) {}

    uint8_t u8() { return fixed<uint8_t>(); }
    uint16_t u16() { return fixed<uint16_t>(); }
    uint32_t u32() { return fixed<uint32_t>(); }
    uint64_t u64() { return fixed<uint64_t>(); }
    int64_t i64() { return fixed<int64_t>(); }
    std::string str() {
        uint32_t n = u32();
        return std::string(take(n));
    }
    std::string_view take(size_t n) {
        if (n > in_.size() - pos_) throw Error(ErrorCode::Corruption, "record truncated");
        std::string_view r = in_.substr(pos_, n);
        pos_ += n;
        return r;
    }
    bool atEnd() const { return pos_ == in_.size(); }
    size_t remaining() const { return in_.size() - pos_; }

private:
    template <typename T>
    T fixed() {
        return loadLE<T>(take(sizeof(T)).data());
    }

    std::string_view in_;
    size_t pos_ = 0;
};

} // namespace branchdb
