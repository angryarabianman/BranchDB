#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace branchdb {

inline constexpr size_t kPageSize = 4096;

using PageId = uint64_t;

// Page 0 is a meta slot, so it can never be a tree node: 0 doubles as "no page / empty tree".
inline constexpr PageId kNullPage = 0;
inline constexpr PageId kMetaSlots = 2;       // pages 0 and 1
inline constexpr PageId kFirstDataPage = kMetaSlots;

// Record size limits of v1 (no overflow pages): a node must hold several records.
inline constexpr size_t kMaxKeySize = 512;
inline constexpr size_t kMaxRecordSize = 1024; // key + value

enum class PageType : uint8_t { Meta = 1, Leaf = 2, Branch = 3 /*, Overflow = 4 (reserved) */ };

// Common page header, little-endian (see DESIGN.md 3.1):
//   0  u32 crc32c    over bytes [4, kPageSize)
//   4  u8  type
//   5  u8  level     tree nodes: 0 for a leaf, child level + 1 for a branch
//   6  u16 count     number of records
//   8  u16 free_end  start of the record area (grows downwards)
//   10 u16 live      total size of live records (free_end may hide holes left by deletes)
//   12 u8[4] reserved
namespace page_layout {
inline constexpr size_t kCrc = 0;
inline constexpr size_t kType = 4;
inline constexpr size_t kLevel = 5;
inline constexpr size_t kCount = 6;
inline constexpr size_t kFreeEnd = 8;
inline constexpr size_t kLive = 10;
inline constexpr size_t kHeaderSize = 16;
} // namespace page_layout

struct Page {
    std::array<uint8_t, kPageSize> bytes{};

    uint8_t* data() { return bytes.data(); }
    const uint8_t* data() const { return bytes.data(); }
};

// Checksum helpers shared by meta and tree pages.
uint32_t computePageCrc(const Page& page);
void sealPage(Page& page);              // stores the checksum into the header
bool verifyPage(const Page& page);      // true if the stored checksum matches

} // namespace branchdb
