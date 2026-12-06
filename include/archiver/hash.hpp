#pragma once

// File checksums in the style of 7-Zip's "CRC SHA" menu and `7z h` command.

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver::hash {

enum class Algorithm {
    Crc32,
    Sha1,
    Sha256,
};

inline constexpr std::size_t kSha256DigestSize = 32;
inline constexpr std::size_t kSha256BlockSize = 64;
using Sha256Digest = std::array<std::byte, kSha256DigestSize>;

// FIPS 180-4 SHA-256 (streaming).
class Sha256 final {
public:
    Sha256() noexcept;
    void update(std::span<const std::byte> data) noexcept;
    [[nodiscard]] Sha256Digest finalize() noexcept;

private:
    void process_block(std::span<const std::byte, kSha256BlockSize> block) noexcept;

    std::array<std::uint32_t, 8> state_{};
    std::array<std::byte, kSha256BlockSize> buffer_{};
    std::size_t buffered_{0};
    std::uint64_t total_bytes_{0};
};

[[nodiscard]] Sha256Digest sha256(std::span<const std::byte> data) noexcept;

// "crc32" / "crc", "sha1" / "sha-1", "sha256" / "sha-256" (case-insensitive).
[[nodiscard]] std::optional<Algorithm> parse_algorithm(std::string_view name) noexcept;
[[nodiscard]] std::string_view algorithm_label(Algorithm algo) noexcept;  // "CRC32", "SHA1", "SHA256"

// Lower-case hex digest of a byte span or of a whole file (streamed).
[[nodiscard]] std::string digest_hex(Algorithm algo, std::span<const std::byte> data);
[[nodiscard]] std::string file_digest_hex(Algorithm algo, const std::filesystem::path& file);

struct FileDigest {
    std::filesystem::path path{};
    std::uint64_t size{0};
    std::string hex{};
};

// Hashes regular files; directories are walked recursively in sorted order.
[[nodiscard]] std::vector<FileDigest> digest_paths(
    Algorithm algo, std::span<const std::filesystem::path> inputs);

}  // namespace archiver::hash
