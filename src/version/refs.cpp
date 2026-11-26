#include "version/refs.h"

#include <cctype>

#include "common/bytes.h"
#include "common/error.h"

namespace branchdb {

bool isValidBranchName(std::string_view name) {
    if (name.empty() || name.size() > 100) return false;
    if (name == "HEAD" || parseCommitId(name)) return false;
    auto isAlpha = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; };
    if (!isAlpha(name[0])) return false;
    for (char c : name)
        if (!isAlpha(c) && !std::isdigit(static_cast<unsigned char>(c))) return false;
    return true;
}

namespace {

const std::string kHeadKey("\0HEAD", 5);

} // namespace

std::optional<CommitId> RefStore::findBranch(PageId refsRoot, std::string_view name) const {
    std::optional<std::string> bytes = tree_.get(refsRoot, name);
    if (!bytes) return std::nullopt;
    if (bytes->size() != sizeof(CommitId)) throw Error(ErrorCode::Corruption, "malformed branch record");
    return loadLE<CommitId>(bytes->data());
}

std::vector<std::pair<std::string, CommitId>> RefStore::listBranches(PageId refsRoot) const {
    std::vector<std::pair<std::string, CommitId>> out;
    BTreeCursor c(tree_, refsRoot);
    for (c.seekFirst(); c.valid(); c.next()) {
        if (c.key().empty() || c.key()[0] == '\0') continue; // HEAD and other internal keys
        if (c.value().size() != sizeof(CommitId))
            throw Error(ErrorCode::Corruption, "malformed branch record");
        out.emplace_back(std::string(c.key()), loadLE<CommitId>(c.value().data()));
    }
    return out;
}

PageId RefStore::setBranch(PageId refsRoot, std::string_view name, CommitId commit) {
    char bytes[sizeof(CommitId)];
    storeLE<CommitId>(bytes, commit);
    return tree_.put(refsRoot, name, std::string_view(bytes, sizeof bytes));
}

std::string RefStore::headBranch(PageId refsRoot) const {
    std::optional<std::string> name = tree_.get(refsRoot, kHeadKey);
    if (!name) throw Error(ErrorCode::Corruption, "database has no current branch");
    return std::move(*name);
}

PageId RefStore::setHeadBranch(PageId refsRoot, std::string_view name) {
    return tree_.put(refsRoot, kHeadKey, name);
}

} // namespace branchdb
