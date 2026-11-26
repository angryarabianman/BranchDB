#pragma once

#include <cstdint>
#include <optional>

#include "storage/page.h"

namespace branchdb {

inline constexpr uint32_t kFormatVersion = 1;

// The root of everything durable. Exactly one meta is "current" at any time; replacing it
// is the only way any change becomes durable (DESIGN.md 4.2).
struct Meta {
    uint64_t txnId = 0;        // increments on every meta switch; slot = txnId % 2
    uint64_t pageCount = kMetaSlots; // durable file size in pages; pages below are immutable
    PageId refsRoot = kNullPage;     // tree: branch name -> CommitId, "\0HEAD" -> branch name
    PageId commitsRoot = kNullPage;  // tree: CommitId (big-endian) -> commit record
    uint64_t nextCommitId = 0;

    bool operator==(const Meta&) const = default;
};

// Serializes a meta into a sealed page.
void encodeMeta(const Meta& meta, Page& page);
// Returns nullopt if the page is not a valid meta (bad checksum, magic, version or page size).
std::optional<Meta> decodeMeta(const Page& page);

// Picks the current meta out of the two slots: the valid one with the larger txnId.
std::optional<Meta> chooseMeta(const std::optional<Meta>& slot0, const std::optional<Meta>& slot1);

} // namespace branchdb
