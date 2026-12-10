#pragma once

#include "archiver/types.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <ostream>
#include <span>
#include <thread>
#include <vector>

namespace archiver::chunked_io {

// The C runtime behind file streams on Windows rejects a single read or write of more
// than INT_MAX bytes, so whole-buffer transfers go through the stream in bounded pieces.
// The stream's own state reports failure, as with a direct read() or write().
inline constexpr std::size_t kMaxCall = std::size_t{1} << 30;

inline void read(std::istream& in, char* data, std::size_t size, std::size_t max_call = kMaxCall) {
    while (size != 0 && in) {
        const std::size_t step = std::min(size, max_call);
        in.read(data, static_cast<std::streamsize>(step));
        data += step;
        size -= step;
    }
}

inline void write(std::ostream& out, const char* data, std::size_t size,
                  std::size_t max_call = kMaxCall) {
    while (size != 0 && out) {
        const std::size_t step = std::min(size, max_call);
        out.write(data, static_cast<std::streamsize>(step));
        data += step;
        size -= step;
    }
}

}  // namespace archiver::chunked_io

namespace archiver::parallel {

// Runs fn(i) for every i in [0, count) on up to max_threads threads (the caller
// included). Indices are handed out in increasing order; fn must not throw.
template <class Fn>
void for_each_index(std::size_t count, unsigned int max_threads, Fn&& fn) {
    const auto workers =
        static_cast<unsigned int>(std::min<std::size_t>(count, std::max(1U, max_threads)));
    if (workers <= 1) {
        for (std::size_t i = 0; i < count; ++i) fn(i);
        return;
    }
    std::atomic<std::size_t> next{0};
    const auto run = [&]() {
        for (;;) {
            const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= count) return;
            fn(i);
        }
    };
    std::vector<std::jthread> pool;
    try {
        pool.reserve(workers - 1);
        for (unsigned int t = 1; t < workers; ++t) pool.emplace_back(run);
    } catch (...) {
        // Fewer threads than asked for: the caller's own loop below still covers every index.
    }
    run();
}

}  // namespace archiver::parallel

namespace archiver::cpu {

// Runtime checks for x86 instruction set extensions. Always false elsewhere.
[[nodiscard]] bool has_sha_ni() noexcept;
[[nodiscard]] bool has_aes_ni() noexcept;

}  // namespace archiver::cpu

namespace archiver::fastfs {

struct WalkEntry {
    std::filesystem::path path{};  // as recursive_directory_iterator's entry.path()
    std::filesystem::path rel{};   // as std::filesystem::relative(path, root)
    std::uint64_t size{0};         // file size in bytes (0 for directories)
    bool is_dir{false};
};

// Lists the tree under `root` in recursive_directory_iterator order with one
// directory read per folder and no per-entry stat or canonicalisation.
// Returns false when the tree holds something this path does not model exactly
// (reparse points such as symlinks and junctions, unreadable folders) and on
// non-Windows hosts; callers then fall back to std::filesystem.
[[nodiscard]] bool walk_tree(const std::filesystem::path& root, std::vector<WalkEntry>& out);

}  // namespace archiver::fastfs

namespace archiver::codecs {

// Standard CRC-32 (same values as crypto::crc32), using zlib's word-at-a-time code.
[[nodiscard]] std::uint32_t crc32_fast(std::span<const std::uint8_t> data, std::uint32_t init = 0U) noexcept;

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
