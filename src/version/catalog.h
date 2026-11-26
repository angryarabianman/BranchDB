#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "storage/btree.h"
#include "types/schema.h"

namespace branchdb {

// One table inside one snapshot.
struct TableInfo {
    TableSchema schema;
    PageId dataRoot = kNullPage; // tree: encodeKey(pk) -> encodeRow(row)
    uint64_t rowCount = 0;

    std::string encode() const;
    static TableInfo decode(std::string_view bytes);
};

// The catalog is a B+tree { table name -> TableInfo }. Its root PageId identifies a whole
// database snapshot: equal roots mean identical databases.
class Catalog {
public:
    explicit Catalog(BTree& tree) : tree_(tree) {}

    std::optional<TableInfo> find(PageId catalogRoot, std::string_view table) const;
    // Like find(), but throws NotFound.
    TableInfo get(PageId catalogRoot, std::string_view table) const;
    std::vector<TableInfo> list(PageId catalogRoot) const; // ordered by name

    // Adds or replaces a table entry, returns the new catalog root.
    [[nodiscard]] PageId put(PageId catalogRoot, const TableInfo& info);

private:
    BTree& tree_;
};

} // namespace branchdb
