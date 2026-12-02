#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace archiver::crypto {

inline constexpr std::size_t kSha1DigestSize = 20;
inline constexpr std::size_t kSha1BlockSize = 64;
inline constexpr std::size_t kAes256KeySize = 32;
inline constexpr std::size_t kAesBlockSize = 16;
inline constexpr std::uint32_t kWinZipPbkdf2Iterations = 1000;
inline constexpr std::size_t kWinZipAes256SaltSize = 16;
inline constexpr std::size_t kWinZipPasswordVerifySize = 2;
inline constexpr std::size_t kWinZipAuthCodeSize = 10;

using Sha1Digest = std::array<std::byte, kSha1DigestSize>;
using Aes256Key = std::array<std::byte, kAes256KeySize>;
using AesBlock = std::array<std::byte, kAesBlockSize>;

class CryptoError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

void secure_zero(std::span<std::byte> buffer) noexcept;

namespace detail {

[[nodiscard]] constexpr std::array<std::uint32_t, 256> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            if ((c & 1U) != 0U) {
                c = 0xEDB88320U ^ (c >> 1U);
            } else {
                c >>= 1U;
            }
        }
        table[i] = c;
    }
    return table;
}

inline constexpr auto kCrc32Table = make_crc32_table();

}  // namespace detail

[[nodiscard]] constexpr std::uint32_t crc32(
    std::span<const std::byte> data,
    std::uint32_t init = 0U) noexcept {
    std::uint32_t crc = ~init;
    for (const std::byte b : data) {
        const auto idx =
            static_cast<std::uint8_t>((crc ^ std::to_integer<std::uint8_t>(b)) & 0xFFU);
        crc = detail::kCrc32Table[idx] ^ (crc >> 8U);
    }
    return ~crc;
}

[[nodiscard]] inline std::uint32_t crc32_u8(
    std::span<const std::uint8_t> data,
    std::uint32_t init = 0U) noexcept {
    return crc32(std::as_bytes(data), init);
}

class Sha1 final {
public:
    Sha1() noexcept;
    ~Sha1() noexcept;

    Sha1(const Sha1&) noexcept = default;
    Sha1& operator=(const Sha1&) noexcept = default;
    Sha1(Sha1&&) noexcept = default;
    Sha1& operator=(Sha1&&) noexcept = default;

    void reset() noexcept;
    void update(std::span<const std::byte> data) noexcept;
    [[nodiscard]] Sha1Digest finalize() noexcept;

private:
    void process_block(std::span<const std::byte, kSha1BlockSize> block) noexcept;

    std::array<std::uint32_t, 5> state_{};
    std::array<std::byte, kSha1BlockSize> buffer_{};
    std::size_t buffer_len_{0};
    std::uint64_t total_bytes_{0};
};

[[nodiscard]] Sha1Digest sha1(std::span<const std::byte> data) noexcept;

class HmacSha1 final {
public:
    explicit HmacSha1(std::span<const std::byte> key) noexcept;
    ~HmacSha1() noexcept;

    HmacSha1(const HmacSha1&) noexcept = default;
    HmacSha1& operator=(const HmacSha1&) noexcept = default;
    HmacSha1(HmacSha1&&) noexcept = default;
    HmacSha1& operator=(HmacSha1&&) noexcept = default;

    void update(std::span<const std::byte> data) noexcept;
    [[nodiscard]] Sha1Digest finalize() noexcept;

private:
    Sha1 inner_{};
    std::array<std::byte, kSha1BlockSize> outer_key_pad_{};
};

[[nodiscard]] Sha1Digest hmac_sha1(
    std::span<const std::byte> key,
    std::span<const std::byte> data) noexcept;

void pbkdf2_hmac_sha1(
    std::span<const std::byte> password,
    std::span<const std::byte> salt,
    std::uint32_t iterations,
    std::span<std::byte> derived_key) noexcept;

struct WinZipAes256Keys final {
    Aes256Key aes_key{};
    Aes256Key hmac_key{};
    std::array<std::byte, kWinZipPasswordVerifySize> password_verify{};

    WinZipAes256Keys() noexcept = default;
    ~WinZipAes256Keys() noexcept;

    WinZipAes256Keys(const WinZipAes256Keys&) noexcept = default;
    WinZipAes256Keys& operator=(const WinZipAes256Keys&) noexcept = default;
    WinZipAes256Keys(WinZipAes256Keys&&) noexcept = default;
    WinZipAes256Keys& operator=(WinZipAes256Keys&&) noexcept = default;
};

[[nodiscard]] WinZipAes256Keys derive_winzip_aes256_keys(
    std::span<const std::byte> password,
    std::span<const std::byte> salt) noexcept;

class Aes256Ctr final {
public:
    explicit Aes256Ctr(std::span<const std::byte, kAes256KeySize> key) noexcept;
    ~Aes256Ctr() noexcept;

    Aes256Ctr(const Aes256Ctr&) = delete;
    Aes256Ctr& operator=(const Aes256Ctr&) = delete;
    Aes256Ctr(Aes256Ctr&& other) noexcept;
    Aes256Ctr& operator=(Aes256Ctr&& other) noexcept;

    void encrypt_block(
        std::span<const std::byte, kAesBlockSize> input,
        std::span<std::byte, kAesBlockSize> output) const noexcept;

    void process(std::span<std::byte> data) noexcept;
    void process(std::span<const std::byte> input, std::span<std::byte> output) noexcept;

private:
    void expand_key(std::span<const std::byte, kAes256KeySize> key) noexcept;
    void refill_keystream() noexcept;
    void increment_counter_le() noexcept;

    static constexpr std::size_t kExpandedKeyWords = 60;

    std::array<std::uint32_t, kExpandedKeyWords> round_keys_{};
    AesBlock counter_{};
    AesBlock keystream_{};
    std::size_t keystream_offset_{kAesBlockSize};
};

[[nodiscard]] bool constant_time_equal(
    std::span<const std::byte> a,
    std::span<const std::byte> b) noexcept;

void random_bytes(std::span<std::byte> out);

}  // namespace archiver::crypto
