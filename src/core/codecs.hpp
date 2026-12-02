#pragma once

#include "archiver/types.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace archiver::codecs {

[[nodiscard]] std::vector<std::uint8_t> deflate_raw(
    std::span<const std::uint8_t> input,
    int level);

[[nodiscard]] std::vector<std::uint8_t> inflate_raw(
    std::span<const std::uint8_t> compressed,
    std::uint64_t expected_size);

[[nodiscard]] std::vector<std::uint8_t> compress_gzip_parallel(
    std::span<const std::uint8_t> input,
    int level,
    unsigned int num_threads);

[[nodiscard]] std::vector<std::uint8_t> decompress_gzip(
    std::span<const std::uint8_t> compressed);

[[nodiscard]] std::vector<std::uint8_t> compress_bzip2(
    std::span<const std::uint8_t> input,
    int level);

[[nodiscard]] std::vector<std::uint8_t> decompress_bzip2(
    std::span<const std::uint8_t> compressed);

[[nodiscard]] std::vector<std::uint8_t> compress_zstd(
    std::span<const std::uint8_t> input,
    int level,
    unsigned int num_threads);

[[nodiscard]] std::vector<std::uint8_t> decompress_zstd(
    std::span<const std::uint8_t> compressed);

[[nodiscard]] std::vector<std::uint8_t> compress_stream(
    Format fmt,
    std::span<const std::uint8_t> input,
    int level,
    unsigned int num_threads);

[[nodiscard]] std::vector<std::uint8_t> decompress_stream(
    Format fmt,
    std::span<const std::uint8_t> compressed);

}  // namespace archiver::codecs
