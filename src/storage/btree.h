#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "storage/page.h"
#include "storage/pager.h"

namespace branchdb {

enum class PutMode {
    Upsert,     // insert or replace
    InsertOnly, // leave the tree untouched if the key exists
};

enum class PutResult {
    Inserted,  // key was new
    Replaced,  // key existed with a different value
    Unchanged, // key existed with the same value: nothing was written, no page was copied
    Exists,    // InsertOnly and the key exists: nothing was written
};

// Copy-on-write B+tree over the pager. Keys and values are byte strings, keys are ordered
// by memcmp. A tree is identified by its root PageId; kNullPage is the empty tree.
//
// Every mutation takes a root and returns the root of the new version. The old root keeps
// describing the old version as long as its pages are immutable (durable, or frozen with
// Pager::freeze()), which is what makes snapshots and branches free. Pages allocated since
// the last freeze are updated in place, so a root made of such pages is NOT a snapshot.
//
// Node layout: DESIGN.md 3.3. No sibling links (they would defeat copy-on-write).
// Balancing: nodes split when full; on delete an underfull node is merged with a sibling
// when both fit into one page, and empty nodes are removed. All leaves stay at one depth.
class BTree {
public:
    explicit BTree(Pager& pager) : pager_(pager) {}

    std::optional<std::string> get(PageId root, std::string_view key) const;

    [[nodiscard]] PageId put(PageId root, std::string_view key, std::string_view value,
                             PutMode mode = PutMode::Upsert, PutResult* result = nullptr);
    // Removes the key if present; `existed` reports whether it was.
    [[nodiscard]] PageId erase(PageId root, std::string_view key, bool* existed = nullptr);

    // ---- Verification (CHECK and tests) ----

    struct SubtreeInfo {
        uint64_t records = 0;
        uint32_t height = 0;
        std::string minKey, maxKey;
    };
    // Remembers verified pages, so that subtrees shared by many versions are checked once.
    // Its size is the number of distinct pages reachable from the verified roots.
    using VerifyMemo = std::unordered_map<PageId, SubtreeInfo>;
    using RecordVisitor = std::function<void(std::string_view key, std::string_view value)>;

    // Checks the structure: page types, record bounds, key order inside and across nodes,
    // separator keys, uniform depth. Throws Corruption. Returns the number of records.
    // `onRecord` is called for every record of every leaf seen for the first time.
    uint64_t verify(PageId root, VerifyMemo* memo = nullptr,
                    const RecordVisitor* onRecord = nullptr) const;

    Pager& pager() const { return pager_; }

private:
    struct Split {
        std::string key; // smallest key of the new right sibling
        PageId right = kNullPage;
    };
    struct PutContext {
        std::string_view key, value;
        PutMode mode;
        PutResult result;
    };

    PageId putInto(PageId id, PutContext& ctx, std::optional<Split>& split);
    PageId eraseFrom(PageId id, std::string_view key, bool& found);
    const SubtreeInfo& verifyNode(PageId id, VerifyMemo& memo, const RecordVisitor* onRecord) const;

    Pager& pager_;
};

// Forward iterator over one tree version, in key order. Keeps the path from the root as a
// stack of pinned pages, which also lets diff skip whole subtrees shared by two versions.
// The tree version must not be modified in place while a cursor is open on it.
class BTreeCursor {
public:
    BTreeCursor(const BTree& tree, PageId root) : pager_(tree.pager()), root_(root) {}

    void seekFirst();
    void seek(std::string_view key); // first record with key >= `key`
    bool valid() const { return !path_.empty(); }
    void next();

    std::string_view key() const;   // valid until the cursor moves
    std::string_view value() const;

    // --- Lazy traversal, for diff (DESIGN.md 5.3) ---
    // In lazy mode the cursor does not enter a subtree until asked to. It is either on a
    // record (atRecord) or in front of a child subtree that has not been read (pending).
    // This lets diff compare the page ids of two subtrees and step over both without
    // reading them.
    void seekFirstLazy();
    bool atRecord() const;
    bool pending() const { return valid() && !atRecord(); }
    PageId pendingPage() const;    // root page of the subtree ahead
    unsigned pendingLevel() const; // its level: 0 = leaf
    void enterPending();           // read the subtree's root and step into it
    void skipPending();            // step over the whole subtree
    void nextLazy();               // from a record to the next record or pending subtree

private:
    struct Frame {
        PageRef page;
        PageId id = kNullPage;
        uint16_t index = 0;
    };
    void descendLeft(PageId id);
    void climb();     // after popping a frame: step to the next sibling subtree and enter it
    void climbLazy(); // same, but stop in front of the next sibling subtree

    Pager& pager_;
    PageId root_;
    std::vector<Frame> path_;
};

} // namespace branchdb
