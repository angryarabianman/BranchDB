#include "version/catalog.h"

#include "common/bytes.h"
#include "common/error.h"

namespace branchdb {

std::string TableInfo::encode() const {
    std::string out;
    ByteWriter w(out);
    w.u64(dataRoot);
    w.u64(rowCount);
    w.str(schema.encode());
    return out;
}

TableInfo TableInfo::decode(std::string_view bytes) {
    ByteReader r(bytes);
    TableInfo info;
    info.dataRoot = r.u64();
    info.rowCount = r.u64();
    info.schema = TableSchema::decode(r.str());
    if (!r.atEnd()) throw Error(ErrorCode::Corruption, "trailing bytes in catalog entry");
    return info;
}

std::optional<TableInfo> Catalog::find(PageId catalogRoot, std::string_view table) const {
    std::optional<std::string> bytes = tree_.get(catalogRoot, table);
    if (!bytes) return std::nullopt;
    return TableInfo::decode(*bytes);
}

TableInfo Catalog::get(PageId catalogRoot, std::string_view table) const {
    std::optional<TableInfo> info = find(catalogRoot, table);
    if (!info) throw Error(ErrorCode::NotFound, "no such table '" + std::string(table) + "'");
    return std::move(*info);
}

std::vector<TableInfo> Catalog::list(PageId catalogRoot) const {
    std::vector<TableInfo> out;
    BTreeCursor c(tree_, catalogRoot);
    for (c.seekFirst(); c.valid(); c.next()) out.push_back(TableInfo::decode(c.value()));
    return out;
}

PageId Catalog::put(PageId catalogRoot, const TableInfo& info) {
    return tree_.put(catalogRoot, info.schema.name, info.encode());
}

} // namespace branchdb
