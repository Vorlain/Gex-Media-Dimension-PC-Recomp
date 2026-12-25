#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace n64 {
bool inflate_zlib_stream(const uint8_t* src, size_t src_len,
                         std::vector<uint8_t>& dst, size_t& bytes_consumed,
                         size_t max_out = 8 * 1024 * 1024);
} // namespace n64
