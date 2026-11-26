#pragma once

#include <cstdint>
#include <list>
#include <memory>
#include <unordered_map>

#include "storage/file.h"
#include "storage/meta.h"
#include "storage/page.h"

namespace branchdb {

// Pages are handed out as shared pointers: a page stays in memory (is "pinned") for as long
// as somebody holds a reference, and is never evicted or reused under the holder.
using PageRef = std::shared_ptr<const Page>;
using PagePtr = std::shared_ptr<Page>;

// Owns the page file: page cache, allocation, the copy-on-write rule, the atomic meta
// switch and crash recovery. Knows nothing about what the pages contain.
//
// Invariants (DESIGN.md 4):
//   * pages with id <  meta().pageCount are durable and immutable;
//   * pages with id >= meta().pageCount belong to the current, uncommitted transaction;
//     they vanish on rollback() or on a crash;
//   * of those, only pages with id >= the freeze mark may be modified in place. freeze()
//     moves the mark to the end, turning everything written so far into an immutable
//     in-transaction snapshot that rollbackTo() can return to (statement atomicity, merge);
//   * the durable state changes only inside commit(), by one meta page write.
//
// Memory: the cache is bounded (LRU). Dirty pages that do not fit are written to the file
// tail beyond meta().pageCount ahead of time; that region is garbage until a commit.
class Pager {
public:
    struct Options {
        size_t cachePages = 65536; // 256 MiB
    };

    struct Stats {
        uint64_t pagesRead = 0;      // from the file (cache misses)
        uint64_t pagesWritten = 0;
        uint64_t pagesAllocated = 0; // since open
        uint64_t syncs = 0;
        uint64_t commits = 0;
    };

    // Creates an empty database in a zero-length file.
    static std::unique_ptr<Pager> create(std::unique_ptr<File> file, Options options);
    static std::unique_ptr<Pager> create(std::unique_ptr<File> file) {
        return create(std::move(file), Options());
    }
    // Opens an existing database and runs recovery: picks the newest valid meta and
    // truncates everything beyond its pageCount.
    static std::unique_ptr<Pager> open(std::unique_ptr<File> file, Options options);
    static std::unique_ptr<Pager> open(std::unique_ptr<File> file) {
        return open(std::move(file), Options());
    }

    Pager(const Pager&) = delete;
    Pager& operator=(const Pager&) = delete;

    // Current durable meta.
    const Meta& meta() const { return meta_; }

    // Read access. The checksum is verified whenever a page is loaded from the file.
    PageRef read(PageId id);

    // True if the page may be modified in place (allocated after the last freeze()).
    bool isWritable(PageId id) const { return id >= writableFrom_; }

    // Allocates a zeroed page in the current transaction.
    PageId allocate();
    // Mutable access to a page; `id` must be writable.
    PagePtr writable(PageId id);
    // Copy-on-write entry point: returns `id` itself if it is already writable, otherwise
    // allocates a copy and returns the new id. Callers must re-link the parent.
    PageId makeWritable(PageId id);

    // Savepoints inside a transaction. freeze() makes all current pages immutable and
    // returns a mark; roots obtained before it stay valid snapshots. rollbackTo(mark)
    // discards every page allocated after that freeze(). Cost: the next change after a
    // freeze copies its root-to-leaf path again.
    using Savepoint = PageId;
    Savepoint freeze();
    void rollbackTo(Savepoint mark);

    // Number of pages the file will have if the transaction commits now.
    uint64_t pendingPageCount() const { return nextPageId_; }
    bool hasPendingPages() const { return nextPageId_ != meta_.pageCount; }

    // Atomic meta switch: flush dirty pages, sync, write the meta slot, sync.
    // `next.txnId` and `next.pageCount` are filled in by the pager.
    // If this throws, it is unknown whether the new meta reached the disk. The pager then
    // refuses all further work (State error): reusing page ids that a possibly durable meta
    // points to would corrupt the file. Reopen the database; recovery sorts it out.
    void commit(Meta next);
    // Drops all pages of the current transaction.
    void rollback() { rollbackTo(meta_.pageCount); }
    bool failed() const { return failed_; }

    const Stats& stats() const { return stats_; }
    uint64_t fileSize() const { return nextPageId_ * kPageSize; }

private:
    struct Entry {
        PagePtr page;
        bool dirty = false;
        std::list<PageId>::iterator lru;
    };

    Pager(std::unique_ptr<File> file, Meta meta, Options options);

    Entry& load(PageId id);          // cache lookup or file read; marks most recently used
    Entry& insert(PageId id, PagePtr page, bool dirty);
    void makeRoom();                 // evicts unpinned pages while the cache is full
    void writePage(PageId id, Page& page);
    void requireUsable() const;

    std::unique_ptr<File> file_;
    Options options_;
    Meta meta_;
    PageId nextPageId_;
    PageId writableFrom_; // freeze mark; meta_.pageCount <= writableFrom_ <= nextPageId_
    std::unordered_map<PageId, Entry> cache_;
    std::list<PageId> lru_; // front = most recently used
    Stats stats_;
    bool failed_ = false; // a commit failed halfway
};

} // namespace branchdb
