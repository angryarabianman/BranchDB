#include "storage/pager.h"

#include <algorithm>
#include <stdexcept>
#include <vector>

#include "common/error.h"

namespace branchdb {

Pager::Pager(std::unique_ptr<File> file, Meta meta, Options options)
    : file_(std::move(file)),
      options_(options),
      meta_(meta),
      nextPageId_(meta.pageCount),
      writableFrom_(meta.pageCount) {
    if (options_.cachePages < 16) options_.cachePages = 16;
}

std::unique_ptr<Pager> Pager::create(std::unique_ptr<File> file, Options options) {
    if (file->size() != 0) throw Error(ErrorCode::AlreadyExists, "database file is not empty");
    Meta meta; // txn 0, two meta slots, no trees
    Page slots[2];
    encodeMeta(meta, slots[0]); // slot 1 stays zeroed, i.e. invalid
    file->writeAt(0, slots[0].data(), kPageSize);
    file->writeAt(kPageSize, slots[1].data(), kPageSize);
    file->sync();
    return std::unique_ptr<Pager>(new Pager(std::move(file), meta, options));
}

std::unique_ptr<Pager> Pager::open(std::unique_ptr<File> file, Options options) {
    const uint64_t size = file->size();
    std::optional<Meta> slots[2];
    for (uint64_t i = 0; i < 2; ++i) {
        if (size < (i + 1) * kPageSize) continue;
        Page page;
        file->readAt(i * kPageSize, page.data(), kPageSize);
        slots[i] = decodeMeta(page);
    }
    std::optional<Meta> meta = chooseMeta(slots[0], slots[1]);
    if (!meta)
        throw Error(ErrorCode::Corruption,
                    "not a BranchDB database, or both meta pages are damaged");
    const uint64_t committedSize = meta->pageCount * kPageSize;
    if (size < committedSize)
        throw Error(ErrorCode::Corruption, "database file is shorter than its committed state");
    // Everything beyond the committed size is the debris of an interrupted transaction.
    if (size > committedSize) file->truncate(committedSize);
    return std::unique_ptr<Pager>(new Pager(std::move(file), *meta, options));
}

void Pager::requireUsable() const {
    if (failed_)
        throw Error(ErrorCode::State,
                    "a previous commit failed while writing; close and reopen the database");
}

void Pager::writePage(PageId id, Page& page) {
    sealPage(page);
    file_->writeAt(id * kPageSize, page.data(), kPageSize);
    ++stats_.pagesWritten;
}

void Pager::makeRoom() {
    if (cache_.size() < options_.cachePages) return;
    // Walk from the least recently used end, skipping pinned pages.
    auto it = lru_.end();
    while (cache_.size() >= options_.cachePages && it != lru_.begin()) {
        --it;
        auto found = cache_.find(*it);
        Entry& entry = found->second;
        if (entry.page.use_count() > 1) continue; // pinned by a reader/writer
        if (entry.dirty) writePage(*it, *entry.page); // spill to the file tail
        it = lru_.erase(it);
        cache_.erase(found);
    }
}

Pager::Entry& Pager::insert(PageId id, PagePtr page, bool dirty) {
    lru_.push_front(id);
    Entry& entry = cache_[id];
    entry.page = std::move(page);
    entry.dirty = dirty;
    entry.lru = lru_.begin();
    return entry;
}

Pager::Entry& Pager::load(PageId id) {
    auto found = cache_.find(id);
    if (found != cache_.end()) {
        lru_.splice(lru_.begin(), lru_, found->second.lru);
        return found->second;
    }
    if (id < kFirstDataPage || id >= nextPageId_)
        throw Error(ErrorCode::Corruption, "reference to page " + std::to_string(id) +
                                               " outside of the file (" +
                                               std::to_string(nextPageId_) + " pages)");
    makeRoom();
    auto page = std::make_shared<Page>();
    file_->readAt(id * kPageSize, page->data(), kPageSize);
    ++stats_.pagesRead;
    if (!verifyPage(*page))
        throw Error(ErrorCode::Corruption, "checksum mismatch on page " + std::to_string(id));
    return insert(id, std::move(page), false);
}

PageRef Pager::read(PageId id) {
    requireUsable();
    return load(id).page;
}

PageId Pager::allocate() {
    requireUsable();
    makeRoom();
    PageId id = nextPageId_++;
    insert(id, std::make_shared<Page>(), true);
    ++stats_.pagesAllocated;
    return id;
}

PagePtr Pager::writable(PageId id) {
    if (!isWritable(id))
        throw std::logic_error("Pager::writable: page " + std::to_string(id) + " is immutable");
    Entry& entry = load(id);
    entry.dirty = true;
    return entry.page;
}

PageId Pager::makeWritable(PageId id) {
    if (isWritable(id)) return id;
    PageRef source = read(id); // pinned while the copy is made
    PageId copy = allocate();
    writable(copy)->bytes = source->bytes;
    return copy;
}

Pager::Savepoint Pager::freeze() {
    writableFrom_ = nextPageId_;
    return writableFrom_;
}

void Pager::rollbackTo(Savepoint mark) {
    if (mark < meta_.pageCount || mark > nextPageId_)
        throw std::logic_error("Pager::rollbackTo: invalid savepoint");
    for (auto it = cache_.begin(); it != cache_.end();) {
        if (it->first >= mark) {
            lru_.erase(it->second.lru);
            it = cache_.erase(it);
        } else {
            ++it;
        }
    }
    // Spilled pages beyond the mark stay in the file as garbage; they are overwritten when
    // the ids are allocated again and cut off by recovery otherwise.
    nextPageId_ = mark;
    writableFrom_ = mark;
}

void Pager::commit(Meta next) {
    requireUsable();
    next.txnId = meta_.txnId + 1;
    next.pageCount = nextPageId_;
    failed_ = true; // until proven otherwise; cleared at the very end

    // 1. All pages of the transaction reach the file (in id order: mostly sequential IO).
    std::vector<PageId> dirty;
    for (auto& [id, entry] : cache_)
        if (entry.dirty) dirty.push_back(id);
    std::sort(dirty.begin(), dirty.end());
    for (PageId id : dirty) {
        Entry& entry = cache_[id];
        writePage(id, *entry.page);
        entry.dirty = false;
    }
    // 2. They are durable before anything points at them.
    file_->sync();
    ++stats_.syncs;

    // 3. One page write switches the database to the new state...
    Page metaPage;
    encodeMeta(next, metaPage);
    file_->writeAt((next.txnId % kMetaSlots) * kPageSize, metaPage.data(), kPageSize);
    // 4. ...and it is durable when commit() returns.
    file_->sync();
    ++stats_.syncs;
    ++stats_.commits;

    meta_ = next;
    writableFrom_ = nextPageId_;
    failed_ = false;
}

} // namespace branchdb
