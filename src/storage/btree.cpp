#include "storage/btree.h"

#include <cstring>
#include <stdexcept>
#include <utility>

#include "common/bytes.h"
#include "common/error.h"

namespace branchdb {

namespace {

using namespace page_layout;

// Space shared by the slot array (2 bytes per record) and the records themselves.
constexpr size_t kCapacity = kPageSize - kHeaderSize;
constexpr size_t kLeafRecordHeader = 4;    // u16 klen | u16 vlen
constexpr size_t kBranchRecordHeader = 10; // u16 klen | u64 child

// A node smaller than this is merged with a sibling if the result stays below kMergeLimit.
constexpr size_t kUnderfull = kCapacity / 4;
constexpr size_t kMergeLimit = kCapacity * 3 / 4;

inline size_t leafRecordSize(std::string_view key, std::string_view value) {
    return kLeafRecordHeader + key.size() + value.size();
}
inline size_t branchRecordSize(std::string_view key) { return kBranchRecordHeader + key.size(); }

// Read-only view of a node page.
class Node {
public:
    explicit Node(const uint8_t* p) : p_(p) {}
    explicit Node(const Page& page) : p_(page.data()) {}

    bool isLeaf() const { return p_[kType] == static_cast<uint8_t>(PageType::Leaf); }
    bool isBranch() const { return p_[kType] == static_cast<uint8_t>(PageType::Branch); }
    unsigned level() const { return p_[kLevel]; }
    size_t count() const { return loadLE<uint16_t>(p_ + kCount); }
    size_t freeEnd() const { return loadLE<uint16_t>(p_ + kFreeEnd); }
    size_t live() const { return loadLE<uint16_t>(p_ + kLive); }
    size_t used() const { return 2 * count() + live(); }
    size_t slot(size_t i) const { return loadLE<uint16_t>(p_ + kHeaderSize + 2 * i); }

    std::string_view key(size_t i) const {
        const uint8_t* rec = p_ + slot(i);
        size_t header = isLeaf() ? kLeafRecordHeader : kBranchRecordHeader;
        return {reinterpret_cast<const char*>(rec + header), loadLE<uint16_t>(rec)};
    }
    std::string_view value(size_t i) const { // leaf only
        const uint8_t* rec = p_ + slot(i);
        size_t klen = loadLE<uint16_t>(rec);
        return {reinterpret_cast<const char*>(rec + kLeafRecordHeader + klen),
                loadLE<uint16_t>(rec + 2)};
    }
    PageId child(size_t i) const { return loadLE<uint64_t>(p_ + slot(i) + 2); } // branch only
    size_t recordSize(size_t i) const {
        const uint8_t* rec = p_ + slot(i);
        size_t klen = loadLE<uint16_t>(rec);
        return isLeaf() ? kLeafRecordHeader + klen + loadLE<uint16_t>(rec + 2)
                        : kBranchRecordHeader + klen;
    }

    // Leaf: index of the first record with key >= `k`.
    size_t lowerBound(std::string_view k, bool& found) const {
        size_t lo = 0, hi = count();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (key(mid) < k) lo = mid + 1;
            else hi = mid;
        }
        found = lo < count() && key(lo) == k;
        return lo;
    }
    // Branch: the child whose range contains `k` — the last record with key <= k; the key
    // of record 0 is ignored (it stands for minus infinity).
    size_t childIndex(std::string_view k) const {
        size_t lo = 1, hi = count();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (key(mid) <= k) lo = mid + 1;
            else hi = mid;
        }
        return lo - 1;
    }

private:
    const uint8_t* p_;
};

void initNode(uint8_t* p, unsigned level) {
    std::memset(p, 0, kPageSize);
    p[kType] = static_cast<uint8_t>(level == 0 ? PageType::Leaf : PageType::Branch);
    p[kLevel] = static_cast<uint8_t>(level);
    storeLE<uint16_t>(p + kFreeEnd, static_cast<uint16_t>(kPageSize));
}

// Rewrites the record area without the holes left by removed records.
void compact(uint8_t* p) {
    Page copy;
    std::memcpy(copy.data(), p, kPageSize);
    Node old(copy);
    size_t end = kPageSize;
    for (size_t i = 0; i < old.count(); ++i) {
        size_t size = old.recordSize(i);
        end -= size;
        std::memcpy(p + end, copy.data() + old.slot(i), size);
        storeLE<uint16_t>(p + kHeaderSize + 2 * i, static_cast<uint16_t>(end));
    }
    storeLE<uint16_t>(p + kFreeEnd, static_cast<uint16_t>(end));
}

bool hasRoom(const uint8_t* p, size_t recordSize) {
    return kCapacity - Node(p).used() >= recordSize + 2;
}

// Opens a slot at `index` and returns the place for a record of `size` bytes.
uint8_t* reserveRecord(uint8_t* p, size_t index, size_t size) {
    Node n(p);
    const size_t count = n.count();
    const size_t slotsEnd = kHeaderSize + 2 * count;
    if (n.freeEnd() < slotsEnd + 2 + size) compact(p);
    if (n.freeEnd() < slotsEnd + 2 + size) throw std::logic_error("btree: node overflow");
    const size_t end = n.freeEnd() - size;
    uint8_t* slots = p + kHeaderSize;
    std::memmove(slots + 2 * (index + 1), slots + 2 * index, 2 * (count - index));
    storeLE<uint16_t>(slots + 2 * index, static_cast<uint16_t>(end));
    storeLE<uint16_t>(p + kCount, static_cast<uint16_t>(count + 1));
    storeLE<uint16_t>(p + kFreeEnd, static_cast<uint16_t>(end));
    storeLE<uint16_t>(p + kLive, static_cast<uint16_t>(n.live() + size));
    return p + end;
}

void leafInsert(uint8_t* p, size_t index, std::string_view key, std::string_view value) {
    uint8_t* rec = reserveRecord(p, index, leafRecordSize(key, value));
    storeLE<uint16_t>(rec, static_cast<uint16_t>(key.size()));
    storeLE<uint16_t>(rec + 2, static_cast<uint16_t>(value.size()));
    std::memcpy(rec + kLeafRecordHeader, key.data(), key.size());
    std::memcpy(rec + kLeafRecordHeader + key.size(), value.data(), value.size());
}

void branchInsert(uint8_t* p, size_t index, std::string_view key, PageId child) {
    uint8_t* rec = reserveRecord(p, index, branchRecordSize(key));
    storeLE<uint16_t>(rec, static_cast<uint16_t>(key.size()));
    storeLE<uint64_t>(rec + 2, child);
    std::memcpy(rec + kBranchRecordHeader, key.data(), key.size());
}

void removeRecord(uint8_t* p, size_t index) {
    Node n(p);
    const size_t count = n.count();
    const size_t size = n.recordSize(index);
    uint8_t* slots = p + kHeaderSize;
    std::memmove(slots + 2 * index, slots + 2 * (index + 1), 2 * (count - index - 1));
    storeLE<uint16_t>(p + kCount, static_cast<uint16_t>(count - 1));
    storeLE<uint16_t>(p + kLive, static_cast<uint16_t>(n.live() - size));
    if (count == 1) storeLE<uint16_t>(p + kFreeEnd, static_cast<uint16_t>(kPageSize));
}

void setChild(uint8_t* p, size_t index, PageId child) {
    storeLE<uint64_t>(p + Node(p).slot(index) + 2, child);
}

// Loads a page and makes sure it is a tree node.
PageRef readNode(Pager& pager, PageId id) {
    PageRef page = pager.read(id);
    Node n(*page);
    if (!n.isLeaf() && !n.isBranch())
        throw Error(ErrorCode::Corruption, "page " + std::to_string(id) + " is not a tree node");
    return page;
}

[[noreturn]] void corrupt(PageId id, const std::string& what) {
    throw Error(ErrorCode::Corruption, "tree page " + std::to_string(id) + ": " + what);
}

// Where to cut `sizes` (record sizes, in order) into two nodes. Appending at the very end
// keeps the left node full, so sequential loads produce densely packed pages.
size_t splitPoint(const std::vector<size_t>& sizes, size_t insertedAt) {
    if (insertedAt == sizes.size() - 1) return insertedAt;
    size_t total = 0;
    for (size_t s : sizes) total += s + 2;
    size_t acc = 0, cut = 0;
    while (cut < sizes.size() - 1 && acc < total / 2) acc += sizes[cut++] + 2;
    return cut == 0 ? 1 : cut;
}

} // namespace

// ---------------------------------------------------------------- lookup

std::optional<std::string> BTree::get(PageId root, std::string_view key) const {
    PageId id = root;
    while (id != kNullPage) {
        PageRef page = readNode(pager_, id);
        Node n(*page);
        if (n.isBranch()) {
            id = n.child(n.childIndex(key));
            continue;
        }
        bool found;
        size_t i = n.lowerBound(key, found);
        if (!found) return std::nullopt;
        return std::string(n.value(i));
    }
    return std::nullopt;
}

// ---------------------------------------------------------------- insert

PageId BTree::put(PageId root, std::string_view key, std::string_view value, PutMode mode,
                  PutResult* result) {
    if (key.size() > kMaxKeySize || key.size() + value.size() > kMaxRecordSize)
        throw Error(ErrorCode::InvalidArgument, "record is too large for a tree page");

    PutContext ctx{key, value, mode, PutResult::Inserted};
    PageId newRoot;
    if (root == kNullPage) {
        newRoot = pager_.allocate();
        PagePtr page = pager_.writable(newRoot);
        initNode(page->data(), 0);
        leafInsert(page->data(), 0, key, value);
    } else {
        std::optional<Split> split;
        newRoot = putInto(root, ctx, split);
        if (split) { // the root was split: the tree grows by one level
            const unsigned level = Node(*readNode(pager_, newRoot)).level() + 1;
            PageId top = pager_.allocate();
            PagePtr page = pager_.writable(top);
            initNode(page->data(), level);
            branchInsert(page->data(), 0, {}, newRoot);
            branchInsert(page->data(), 1, split->key, split->right);
            newRoot = top;
        }
    }
    if (result) *result = ctx.result;
    return newRoot;
}

// Inserts into the subtree rooted at `id`. Returns the id of the (possibly copied) node;
// `split` is set if a new right sibling had to be created.
PageId BTree::putInto(PageId id, PutContext& ctx, std::optional<Split>& split) {
    PageRef page = readNode(pager_, id);
    Node n(*page);

    if (n.isLeaf()) {
        bool found;
        size_t i = n.lowerBound(ctx.key, found);
        if (found) {
            if (ctx.mode == PutMode::InsertOnly) {
                ctx.result = PutResult::Exists;
                return id;
            }
            if (n.value(i) == ctx.value) { // nothing to do: keep sharing the page
                ctx.result = PutResult::Unchanged;
                return id;
            }
            ctx.result = PutResult::Replaced;
        } else {
            ctx.result = PutResult::Inserted;
        }

        PageId wid = pager_.makeWritable(id);
        PagePtr w = pager_.writable(wid);
        uint8_t* p = w->data();
        if (found) removeRecord(p, i);
        if (hasRoom(p, leafRecordSize(ctx.key, ctx.value))) {
            leafInsert(p, i, ctx.key, ctx.value);
            return wid;
        }

        // Split: lay out all records including the new one, then cut.
        Node old(p);
        std::vector<std::pair<std::string, std::string>> all;
        all.reserve(old.count() + 1);
        for (size_t j = 0; j < old.count(); ++j) {
            if (j == i) all.emplace_back(ctx.key, ctx.value);
            all.emplace_back(old.key(j), old.value(j));
        }
        if (i == old.count()) all.emplace_back(ctx.key, ctx.value);
        std::vector<size_t> sizes;
        for (auto& [k, v] : all) sizes.push_back(leafRecordSize(k, v));
        const size_t cut = splitPoint(sizes, i);

        PageId rightId = pager_.allocate();
        PagePtr right = pager_.writable(rightId);
        initNode(p, 0);
        initNode(right->data(), 0);
        for (size_t j = 0; j < cut; ++j) leafInsert(p, j, all[j].first, all[j].second);
        for (size_t j = cut; j < all.size(); ++j)
            leafInsert(right->data(), j - cut, all[j].first, all[j].second);
        split = Split{all[cut].first, rightId};
        return wid;
    }

    const size_t ci = n.childIndex(ctx.key);
    const PageId child = n.child(ci);
    std::optional<Split> childSplit;
    const PageId newChild = putInto(child, ctx, childSplit);
    // The child was updated in place (or not at all): this node and everything above it
    // stay as they are.
    if (newChild == child && !childSplit) return id;

    PageId wid = pager_.makeWritable(id);
    PagePtr w = pager_.writable(wid);
    uint8_t* p = w->data();
    setChild(p, ci, newChild);
    if (!childSplit) return wid;

    const size_t at = ci + 1;
    if (hasRoom(p, branchRecordSize(childSplit->key))) {
        branchInsert(p, at, childSplit->key, childSplit->right);
        return wid;
    }

    Node old(p);
    std::vector<std::pair<std::string, PageId>> all;
    all.reserve(old.count() + 1);
    for (size_t j = 0; j < old.count(); ++j) {
        if (j == at) all.emplace_back(childSplit->key, childSplit->right);
        all.emplace_back(old.key(j), old.child(j));
    }
    if (at == old.count()) all.emplace_back(childSplit->key, childSplit->right);
    std::vector<size_t> sizes;
    for (auto& [k, c] : all) sizes.push_back(branchRecordSize(k));
    const size_t cut = splitPoint(sizes, at);

    const unsigned level = old.level();
    PageId rightId = pager_.allocate();
    PagePtr right = pager_.writable(rightId);
    initNode(p, level);
    initNode(right->data(), level);
    for (size_t j = 0; j < cut; ++j) branchInsert(p, j, all[j].first, all[j].second);
    for (size_t j = cut; j < all.size(); ++j)
        branchInsert(right->data(), j - cut, all[j].first, all[j].second);
    split = Split{all[cut].first, rightId};
    return wid;
}

// ---------------------------------------------------------------- delete

PageId BTree::erase(PageId root, std::string_view key, bool* existed) {
    bool found = false;
    PageId newRoot = root == kNullPage ? kNullPage : eraseFrom(root, key, found);
    if (existed) *existed = found;
    // A branch root with a single child is redundant: the tree shrinks by one level.
    while (found && newRoot != kNullPage) {
        PageRef page = readNode(pager_, newRoot);
        Node n(*page);
        if (!n.isBranch() || n.count() != 1) break;
        newRoot = n.child(0);
    }
    return newRoot;
}

// Removes `key` from the subtree rooted at `id`. Returns the id of the (possibly copied)
// node, or kNullPage if the node became empty and must be unlinked from its parent.
PageId BTree::eraseFrom(PageId id, std::string_view key, bool& found) {
    PageRef page = readNode(pager_, id);
    Node n(*page);

    if (n.isLeaf()) {
        size_t i = n.lowerBound(key, found);
        if (!found) return id;
        PageId wid = pager_.makeWritable(id);
        PagePtr w = pager_.writable(wid);
        removeRecord(w->data(), i);
        return Node(w->data()).count() == 0 ? kNullPage : wid;
    }

    const size_t ci = n.childIndex(key);
    const PageId child = n.child(ci);
    const PageId newChild = eraseFrom(child, key, found);
    if (!found) return id;

    if (newChild == kNullPage) { // the child is gone
        PageId wid = pager_.makeWritable(id);
        PagePtr w = pager_.writable(wid);
        removeRecord(w->data(), ci);
        return Node(w->data()).count() == 0 ? kNullPage : wid;
    }

    // Merge an underfull child with a neighbour when both fit into one page.
    if (n.count() > 1 && Node(*readNode(pager_, newChild)).used() < kUnderfull) {
        const size_t li = ci + 1 < n.count() ? ci : ci - 1; // left node of the pair
        const size_t ri = li + 1;
        const PageId leftId = li == ci ? newChild : n.child(li);
        const PageId rightId = ri == ci ? newChild : n.child(ri);
        PageRef leftPage = readNode(pager_, leftId);
        PageRef rightPage = readNode(pager_, rightId);
        Node left(*leftPage), right(*rightPage);
        // In a branch, record 0 of the right node gets a real separator: the key under
        // which the parent knows the right node.
        const std::string separator(n.key(ri));
        size_t merged = left.used() + right.used();
        if (right.isBranch()) merged += separator.size() - right.key(0).size();
        if (merged <= kMergeLimit) {
            PageId lw = pager_.makeWritable(leftId);
            PagePtr l = pager_.writable(lw);
            uint8_t* lp = l->data();
            for (size_t j = 0; j < right.count(); ++j) {
                size_t at = Node(lp).count();
                if (right.isLeaf()) leafInsert(lp, at, right.key(j), right.value(j));
                else branchInsert(lp, at, j == 0 ? std::string_view(separator) : right.key(j),
                                  right.child(j));
            }
            PageId wid = pager_.makeWritable(id);
            PagePtr w = pager_.writable(wid);
            setChild(w->data(), li, lw);
            removeRecord(w->data(), ri);
            return wid;
        }
    }

    if (newChild == child) return id; // updated in place
    PageId wid = pager_.makeWritable(id);
    PagePtr w = pager_.writable(wid);
    setChild(w->data(), ci, newChild);
    return wid;
}

// ---------------------------------------------------------------- verification

uint64_t BTree::verify(PageId root, VerifyMemo* memo, const RecordVisitor* onRecord) const {
    if (root == kNullPage) return 0;
    VerifyMemo local;
    return verifyNode(root, memo ? *memo : local, onRecord).records;
}

const BTree::SubtreeInfo& BTree::verifyNode(PageId id, VerifyMemo& memo,
                                            const RecordVisitor* onRecord) const {
    if (auto it = memo.find(id); it != memo.end()) return it->second;

    PageRef page = readNode(pager_, id);
    const uint8_t* p = page->data();
    Node n(p);
    const size_t count = n.count();
    if (count == 0) corrupt(id, "empty node");
    const size_t slotsEnd = kHeaderSize + 2 * count;
    if (slotsEnd > kPageSize || n.freeEnd() < slotsEnd || n.freeEnd() > kPageSize)
        corrupt(id, "bad header");

    const size_t recordHeader = n.isLeaf() ? kLeafRecordHeader : kBranchRecordHeader;
    size_t live = 0;
    for (size_t i = 0; i < count; ++i) {
        const size_t off = n.slot(i);
        if (off < n.freeEnd() || off + recordHeader > kPageSize) corrupt(id, "bad record offset");
        const size_t size = n.recordSize(i);
        if (off + size > kPageSize) corrupt(id, "record crosses the page end");
        live += size;
        // Record 0 of a branch stands for minus infinity; its stored key is not ordered.
        const size_t firstOrdered = n.isLeaf() ? 1 : 2;
        if (i >= firstOrdered && !(n.key(i - 1) < n.key(i))) corrupt(id, "keys out of order");
    }
    if (live != n.live()) corrupt(id, "live byte counter mismatch");

    if (n.isLeaf() != (n.level() == 0)) corrupt(id, "node level does not match its type");

    SubtreeInfo info;
    if (n.isLeaf()) {
        info.records = count;
        info.height = 1;
        info.minKey = std::string(n.key(0));
        info.maxKey = std::string(n.key(count - 1));
        if (onRecord)
            for (size_t i = 0; i < count; ++i) (*onRecord)(n.key(i), n.value(i));
    } else {
        for (size_t i = 0; i < count; ++i) {
            const SubtreeInfo& sub = verifyNode(n.child(i), memo, onRecord);
            if (sub.height != n.level()) corrupt(id, "child is not one level below");
            if (i == 0) {
                info.height = sub.height + 1;
                info.minKey = sub.minKey;
            } else {
                if (sub.height + 1 != info.height) corrupt(id, "children have different depth");
                if (sub.minKey < n.key(i)) corrupt(id, "child key below its separator");
            }
            if (i + 1 < count && !(sub.maxKey < n.key(i + 1)))
                corrupt(id, "child key not below the next separator");
            info.records += sub.records;
            if (i + 1 == count) info.maxKey = sub.maxKey;
        }
    }
    return memo.emplace(id, std::move(info)).first->second;
}

// ---------------------------------------------------------------- cursor

void BTreeCursor::descendLeft(PageId id) {
    for (;;) {
        PageRef page = readNode(pager_, id);
        Node n(*page);
        const bool leaf = n.isLeaf();
        const PageId next = leaf ? kNullPage : n.child(0);
        path_.push_back(Frame{std::move(page), id, 0});
        if (leaf) return;
        id = next;
    }
}

void BTreeCursor::climb() {
    while (!path_.empty()) {
        Frame& f = path_.back();
        Node n(*f.page);
        if (static_cast<size_t>(f.index) + 1 < n.count()) {
            ++f.index;
            descendLeft(n.child(f.index));
            return;
        }
        path_.pop_back();
    }
}

void BTreeCursor::seekFirst() {
    path_.clear();
    if (root_ != kNullPage) descendLeft(root_);
}

void BTreeCursor::seek(std::string_view key) {
    path_.clear();
    PageId id = root_;
    while (id != kNullPage) {
        PageRef page = readNode(pager_, id);
        Node n(*page);
        if (n.isBranch()) {
            size_t ci = n.childIndex(key);
            PageId next = n.child(ci);
            path_.push_back(Frame{std::move(page), id, static_cast<uint16_t>(ci)});
            id = next;
            continue;
        }
        bool found;
        size_t i = n.lowerBound(key, found);
        const size_t count = n.count();
        path_.push_back(Frame{std::move(page), id, static_cast<uint16_t>(i)});
        if (i == count) { // everything in this leaf is smaller: continue in the next one
            path_.pop_back();
            climb();
        }
        return;
    }
}

void BTreeCursor::next() {
    Frame& leaf = path_.back();
    if (static_cast<size_t>(++leaf.index) < Node(*leaf.page).count()) return;
    path_.pop_back();
    climb();
}

std::string_view BTreeCursor::key() const {
    const Frame& leaf = path_.back();
    return Node(*leaf.page).key(leaf.index);
}

std::string_view BTreeCursor::value() const {
    const Frame& leaf = path_.back();
    return Node(*leaf.page).value(leaf.index);
}

// ---- lazy traversal

void BTreeCursor::seekFirstLazy() {
    path_.clear();
    if (root_ != kNullPage) path_.push_back(Frame{readNode(pager_, root_), root_, 0});
}

bool BTreeCursor::atRecord() const { return !path_.empty() && Node(*path_.back().page).isLeaf(); }

PageId BTreeCursor::pendingPage() const {
    const Frame& f = path_.back();
    return Node(*f.page).child(f.index);
}

unsigned BTreeCursor::pendingLevel() const { return Node(*path_.back().page).level() - 1; }

void BTreeCursor::enterPending() {
    const PageId id = pendingPage();
    path_.push_back(Frame{readNode(pager_, id), id, 0});
}

void BTreeCursor::climbLazy() {
    while (!path_.empty()) {
        Frame& f = path_.back();
        if (static_cast<size_t>(f.index) + 1 < Node(*f.page).count()) {
            ++f.index;
            return;
        }
        path_.pop_back();
    }
}

void BTreeCursor::skipPending() { climbLazy(); }

void BTreeCursor::nextLazy() {
    Frame& leaf = path_.back();
    if (static_cast<size_t>(++leaf.index) < Node(*leaf.page).count()) return;
    path_.pop_back();
    climbLazy();
}

} // namespace branchdb
