#include "version/commit.h"

#include <charconv>
#include <queue>
#include <set>

#include "common/bytes.h"
#include "common/error.h"

namespace branchdb {

std::string formatCommitId(CommitId id) { return "c" + std::to_string(id); }

std::optional<CommitId> parseCommitId(std::string_view s) {
    if (s.size() < 2 || s[0] != 'c') return std::nullopt;
    CommitId id = 0;
    auto [end, ec] = std::from_chars(s.data() + 1, s.data() + s.size(), id);
    if (ec != std::errc() || end != s.data() + s.size()) return std::nullopt;
    return id;
}

std::string Commit::encode() const {
    std::string out;
    ByteWriter w(out);
    w.u64(id);
    w.u8(static_cast<uint8_t>(parents.size()));
    for (CommitId p : parents) w.u64(p);
    w.u64(catalogRoot);
    w.i64(timestamp);
    w.str(message);
    return out;
}

Commit Commit::decode(std::string_view bytes) {
    ByteReader r(bytes);
    Commit c;
    c.id = r.u64();
    uint8_t n = r.u8();
    if (n > 2) throw Error(ErrorCode::Corruption, "commit has too many parents");
    for (uint8_t i = 0; i < n; ++i) c.parents.push_back(r.u64());
    c.catalogRoot = r.u64();
    c.timestamp = r.i64();
    c.message = r.str();
    if (!r.atEnd()) throw Error(ErrorCode::Corruption, "trailing bytes in commit");
    return c;
}

namespace {

// Big-endian, so that the tree orders commits by id.
std::string commitKey(CommitId id) {
    std::string key(8, '\0');
    for (int i = 7; i >= 0; --i, id >>= 8) key[static_cast<size_t>(i)] = static_cast<char>(id & 0xFF);
    return key;
}

} // namespace

std::optional<Commit> CommitStore::find(PageId commitsRoot, CommitId id) const {
    std::optional<std::string> bytes = tree_.get(commitsRoot, commitKey(id));
    if (!bytes) return std::nullopt;
    return Commit::decode(*bytes);
}

Commit CommitStore::get(PageId commitsRoot, CommitId id) const {
    std::optional<Commit> c = find(commitsRoot, id);
    if (!c) throw Error(ErrorCode::NotFound, "no such commit " + formatCommitId(id));
    return std::move(*c);
}

PageId CommitStore::put(PageId commitsRoot, const Commit& commit) {
    return tree_.put(commitsRoot, commitKey(commit.id), commit.encode());
}

std::vector<Commit> CommitStore::log(PageId commitsRoot, CommitId from, size_t limit) const {
    // Parents always have smaller ids, so popping the largest id first yields a
    // newest-first order in which every commit comes before its ancestors.
    std::vector<Commit> out;
    std::priority_queue<CommitId> queue;
    std::set<CommitId> seen{from};
    queue.push(from);
    while (!queue.empty() && out.size() < limit) {
        Commit c = get(commitsRoot, queue.top());
        queue.pop();
        for (CommitId p : c.parents)
            if (seen.insert(p).second) queue.push(p);
        out.push_back(std::move(c));
    }
    return out;
}

bool CommitStore::isAncestor(PageId commitsRoot, CommitId ancestor, CommitId descendant) const {
    std::priority_queue<CommitId> queue;
    std::set<CommitId> seen{descendant};
    queue.push(descendant);
    while (!queue.empty()) {
        CommitId id = queue.top();
        queue.pop();
        if (id == ancestor) return true;
        if (id < ancestor) continue; // everything below is older than the one we look for
        for (CommitId p : get(commitsRoot, id).parents)
            if (seen.insert(p).second) queue.push(p);
    }
    return false;
}

CommitId CommitStore::mergeBase(PageId commitsRoot, CommitId a, CommitId b) const {
    // All ancestors of `a` (including itself)...
    std::set<CommitId> ancestorsOfA{a};
    std::vector<CommitId> stack{a};
    while (!stack.empty()) {
        CommitId id = stack.back();
        stack.pop_back();
        for (CommitId p : get(commitsRoot, id).parents)
            if (ancestorsOfA.insert(p).second) stack.push_back(p);
    }
    // ...then the ancestors of `b` from the newest: the first hit has the largest id among
    // common ancestors, hence it cannot be an ancestor of another common ancestor.
    std::priority_queue<CommitId> queue;
    std::set<CommitId> seen{b};
    queue.push(b);
    while (!queue.empty()) {
        CommitId id = queue.top();
        queue.pop();
        if (ancestorsOfA.count(id)) return id;
        for (CommitId p : get(commitsRoot, id).parents)
            if (seen.insert(p).second) queue.push(p);
    }
    throw Error(ErrorCode::Corruption, "commits " + formatCommitId(a) + " and " +
                                           formatCommitId(b) + " have no common ancestor");
}

} // namespace branchdb
