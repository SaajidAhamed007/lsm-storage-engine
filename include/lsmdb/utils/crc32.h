#pragma once

#include <cstdint>
#include <string_view>

namespace lsmdb {

// CRC-32 (ISO 3309 / ITU-T V.42 polynomial 0xEDB88320).
[[nodiscard]] uint32_t Crc32(std::string_view data);
[[nodiscard]] uint32_t Crc32(const void* data, std::size_t n);

}  // namespace lsmdb
