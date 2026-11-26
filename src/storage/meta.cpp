#include "storage/meta.h"

#include <cstring>

#include "common/bytes.h"
#include "common/crc32.h"

namespace branchdb {

namespace {

constexpr char kMagic[8] = {'B', 'R', 'D', 'B', '0', '0', '0', '1'};

// Meta body layout, right after the common page header.
constexpr size_t kOffMagic = page_layout::kHeaderSize;
constexpr size_t kOffVersion = kOffMagic + 8;
constexpr size_t kOffPageSize = kOffVersion + 4;
constexpr size_t kOffTxnId = kOffPageSize + 4;
constexpr size_t kOffPageCount = kOffTxnId + 8;
constexpr size_t kOffRefsRoot = kOffPageCount + 8;
constexpr size_t kOffCommitsRoot = kOffRefsRoot + 8;
constexpr size_t kOffNextCommitId = kOffCommitsRoot + 8;

} // namespace

uint32_t computePageCrc(const Page& page) {
    return crc32c(page.data() + sizeof(uint32_t), kPageSize - sizeof(uint32_t));
}

void sealPage(Page& page) { storeLE<uint32_t>(page.data() + page_layout::kCrc, computePageCrc(page)); }

bool verifyPage(const Page& page) {
    return loadLE<uint32_t>(page.data() + page_layout::kCrc) == computePageCrc(page);
}

void encodeMeta(const Meta& meta, Page& page) {
    page.bytes.fill(0);
    uint8_t* p = page.data();
    p[page_layout::kType] = static_cast<uint8_t>(PageType::Meta);
    std::memcpy(p + kOffMagic, kMagic, sizeof kMagic);
    storeLE<uint32_t>(p + kOffVersion, kFormatVersion);
    storeLE<uint32_t>(p + kOffPageSize, static_cast<uint32_t>(kPageSize));
    storeLE<uint64_t>(p + kOffTxnId, meta.txnId);
    storeLE<uint64_t>(p + kOffPageCount, meta.pageCount);
    storeLE<uint64_t>(p + kOffRefsRoot, meta.refsRoot);
    storeLE<uint64_t>(p + kOffCommitsRoot, meta.commitsRoot);
    storeLE<uint64_t>(p + kOffNextCommitId, meta.nextCommitId);
    sealPage(page);
}

std::optional<Meta> decodeMeta(const Page& page) {
    const uint8_t* p = page.data();
    if (!verifyPage(page)) return std::nullopt;
    if (p[page_layout::kType] != static_cast<uint8_t>(PageType::Meta)) return std::nullopt;
    if (std::memcmp(p + kOffMagic, kMagic, sizeof kMagic) != 0) return std::nullopt;
    if (loadLE<uint32_t>(p + kOffVersion) != kFormatVersion) return std::nullopt;
    if (loadLE<uint32_t>(p + kOffPageSize) != kPageSize) return std::nullopt;
    Meta m;
    m.txnId = loadLE<uint64_t>(p + kOffTxnId);
    m.pageCount = loadLE<uint64_t>(p + kOffPageCount);
    m.refsRoot = loadLE<uint64_t>(p + kOffRefsRoot);
    m.commitsRoot = loadLE<uint64_t>(p + kOffCommitsRoot);
    m.nextCommitId = loadLE<uint64_t>(p + kOffNextCommitId);
    if (m.pageCount < kMetaSlots) return std::nullopt;
    return m;
}

std::optional<Meta> chooseMeta(const std::optional<Meta>& slot0, const std::optional<Meta>& slot1) {
    if (!slot0) return slot1;
    if (!slot1) return slot0;
    return slot0->txnId >= slot1->txnId ? slot0 : slot1;
}

} // namespace branchdb
