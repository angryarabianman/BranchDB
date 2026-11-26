#pragma once

#include <cstddef>
#include <cstdint>

namespace branchdb {

// CRC-32C (Castagnoli). crc32c("123456789") == 0xE3069283.
uint32_t crc32c(const void* data, size_t size);

} // namespace branchdb
