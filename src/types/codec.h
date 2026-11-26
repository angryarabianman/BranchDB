#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "storage/page.h"
#include "types/schema.h"
#include "types/value.h"

namespace branchdb {

// --- Key codec: order-preserving, byte-wise comparison equals value comparison. ---

// Encodes the primary key taken from a full row.
std::string encodeKey(const TableSchema& schema, const Row& row);
// Encodes key values given in primary-key order. A shorter list yields a key prefix
// usable as a range bound.
std::string encodeKeyValues(const TableSchema& schema, const std::vector<Value>& keyValues);
// Decodes a full key back into values in primary-key order.
std::vector<Value> decodeKey(const TableSchema& schema, std::string_view key);

// --- Row codec: the B+tree value holds the whole row. ---

std::string encodeRow(const TableSchema& schema, const Row& row);
Row decodeRow(const TableSchema& schema, std::string_view bytes);

// Validates the row and its size limits, returns {key, value} ready for the tree.
struct EncodedRow {
    std::string key;
    std::string value;
};
EncodedRow encodeRecord(const TableSchema& schema, const Row& row);

} // namespace branchdb
