#include "archiver/crypto.hpp"

#include "codecs.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <limits>
#include <string>

#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#include <immintrin.h>
#define ARCHIVER_X86_CRYPTO 1
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

namespace archiver::crypto {

namespace {

[[nodiscard]] constexpr std::uint32_t load_be32(std::span<const std::byte, 4> p) noexcept {
    return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0])) << 24U) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 16U) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2])) << 8U) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[3]));
}

constexpr void store_be32(std::uint32_t v, std::span<std::byte, 4> out) noexcept {
    out[0] = static_cast<std::byte>((v >> 24U) & 0xFFU);
    out[1] = static_cast<std::byte>((v >> 16U) & 0xFFU);
    out[2] = static_cast<std::byte>((v >> 8U) & 0xFFU);
    out[3] = static_cast<std::byte>(v & 0xFFU);
}

constexpr void store_be64(std::uint64_t v, std::span<std::byte, 8> out) noexcept {
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<std::byte>((v >> (56U - i * 8U)) & 0xFFU);
    }
}

inline constexpr std::array<std::uint8_t, 256> kAesSbox = {
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
    0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
    0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
    0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
    0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
    0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
    0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
    0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
    0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
    0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
    0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
    0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
    0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
    0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
    0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
    0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16,
};

inline constexpr std::array<std::uint32_t, 8> kAesRcon = {
    0x00000000U, 0x01000000U, 0x02000000U, 0x04000000U,
    0x08000000U, 0x10000000U, 0x20000000U, 0x40000000U,
};

[[nodiscard]] constexpr std::uint32_t sub_word(std::uint32_t w) noexcept {
    return (static_cast<std::uint32_t>(kAesSbox[(w >> 24U) & 0xFFU]) << 24U) |
           (static_cast<std::uint32_t>(kAesSbox[(w >> 16U) & 0xFFU]) << 16U) |
           (static_cast<std::uint32_t>(kAesSbox[(w >> 8U) & 0xFFU]) << 8U) |
           static_cast<std::uint32_t>(kAesSbox[w & 0xFFU]);
}

[[nodiscard]] constexpr std::uint32_t rot_word(std::uint32_t w) noexcept {
    return std::rotl(w, 8);
}

[[nodiscard]] constexpr std::uint8_t xtime(std::uint8_t x) noexcept {
    return static_cast<std::uint8_t>((x << 1U) ^ (((x >> 7U) & 1U) * 0x1BU));
}

#if defined(ARCHIVER_X86_CRYPTO)
// SHA-1 compression with the x86 SHA extensions (Intel SHA-NI, AMD Zen and later),
// for `blocks` consecutive 64-byte blocks.
__attribute__((target("sha,sse4.1,ssse3"))) void sha1_compress_ni(
    std::array<std::uint32_t, 5>& state, const std::byte* data, std::size_t blocks) noexcept {
    const __m128i mask = _mm_set_epi64x(0x0001020304050607LL, 0x08090a0b0c0d0e0fLL);
    __m128i abcd = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(state.data())), 0x1B);
    __m128i e0 = _mm_set_epi32(static_cast<int>(state[4]), 0, 0, 0);
    __m128i e1;
    __m128i m0;
    __m128i m1;
    __m128i m2;
    __m128i m3;
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    for (; blocks > 0; --blocks, p += kSha1BlockSize) {
        const __m128i abcd_save = abcd;
        const __m128i e0_save = e0;
        // Rounds 0-79, four at a time: message schedule interleaved with the rounds.
        m0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0)), mask);
        e0 = _mm_add_epi32(e0, m0);
        e1 = abcd;
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
        m1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)), mask);
        e1 = _mm_sha1nexte_epu32(e1, m1);
        e0 = abcd;
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 0);
        m0 = _mm_sha1msg1_epu32(m0, m1);
        m2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)), mask);
        e0 = _mm_sha1nexte_epu32(e0, m2);
        e1 = abcd;
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
        m1 = _mm_sha1msg1_epu32(m1, m2);
        m0 = _mm_xor_si128(m0, m2);
        m3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)), mask);
        e1 = _mm_sha1nexte_epu32(e1, m3);
        e0 = abcd;
        m0 = _mm_sha1msg2_epu32(m0, m3);
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 0);
        m2 = _mm_sha1msg1_epu32(m2, m3);
        m1 = _mm_xor_si128(m1, m3);
        e0 = _mm_sha1nexte_epu32(e0, m0);
        e1 = abcd;
        m1 = _mm_sha1msg2_epu32(m1, m0);
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
        m3 = _mm_sha1msg1_epu32(m3, m0);
        m2 = _mm_xor_si128(m2, m0);
        e1 = _mm_sha1nexte_epu32(e1, m1);
        e0 = abcd;
        m2 = _mm_sha1msg2_epu32(m2, m1);
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
        m0 = _mm_sha1msg1_epu32(m0, m1);
        m3 = _mm_xor_si128(m3, m1);
        e0 = _mm_sha1nexte_epu32(e0, m2);
        e1 = abcd;
        m3 = _mm_sha1msg2_epu32(m3, m2);
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 1);
        m1 = _mm_sha1msg1_epu32(m1, m2);
        m0 = _mm_xor_si128(m0, m2);
        e1 = _mm_sha1nexte_epu32(e1, m3);
        e0 = abcd;
        m0 = _mm_sha1msg2_epu32(m0, m3);
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
        m2 = _mm_sha1msg1_epu32(m2, m3);
        m1 = _mm_xor_si128(m1, m3);
        e0 = _mm_sha1nexte_epu32(e0, m0);
        e1 = abcd;
        m1 = _mm_sha1msg2_epu32(m1, m0);
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 1);
        m3 = _mm_sha1msg1_epu32(m3, m0);
        m2 = _mm_xor_si128(m2, m0);
        e1 = _mm_sha1nexte_epu32(e1, m1);
        e0 = abcd;
        m2 = _mm_sha1msg2_epu32(m2, m1);
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
        m0 = _mm_sha1msg1_epu32(m0, m1);
        m3 = _mm_xor_si128(m3, m1);
        e0 = _mm_sha1nexte_epu32(e0, m2);
        e1 = abcd;
        m3 = _mm_sha1msg2_epu32(m3, m2);
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
        m1 = _mm_sha1msg1_epu32(m1, m2);
        m0 = _mm_xor_si128(m0, m2);
        e1 = _mm_sha1nexte_epu32(e1, m3);
        e0 = abcd;
        m0 = _mm_sha1msg2_epu32(m0, m3);
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 2);
        m2 = _mm_sha1msg1_epu32(m2, m3);
        m1 = _mm_xor_si128(m1, m3);
        e0 = _mm_sha1nexte_epu32(e0, m0);
        e1 = abcd;
        m1 = _mm_sha1msg2_epu32(m1, m0);
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
        m3 = _mm_sha1msg1_epu32(m3, m0);
        m2 = _mm_xor_si128(m2, m0);
        e1 = _mm_sha1nexte_epu32(e1, m1);
        e0 = abcd;
        m2 = _mm_sha1msg2_epu32(m2, m1);
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 2);
        m0 = _mm_sha1msg1_epu32(m0, m1);
        m3 = _mm_xor_si128(m3, m1);
        e0 = _mm_sha1nexte_epu32(e0, m2);
        e1 = abcd;
        m3 = _mm_sha1msg2_epu32(m3, m2);
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
        m1 = _mm_sha1msg1_epu32(m1, m2);
        m0 = _mm_xor_si128(m0, m2);
        e1 = _mm_sha1nexte_epu32(e1, m3);
        e0 = abcd;
        m0 = _mm_sha1msg2_epu32(m0, m3);
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
        m2 = _mm_sha1msg1_epu32(m2, m3);
        m1 = _mm_xor_si128(m1, m3);
        e0 = _mm_sha1nexte_epu32(e0, m0);
        e1 = abcd;
        m1 = _mm_sha1msg2_epu32(m1, m0);
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 3);
        m3 = _mm_sha1msg1_epu32(m3, m0);
        m2 = _mm_xor_si128(m2, m0);
        e1 = _mm_sha1nexte_epu32(e1, m1);
        e0 = abcd;
        m2 = _mm_sha1msg2_epu32(m2, m1);
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
        m3 = _mm_xor_si128(m3, m1);
        e0 = _mm_sha1nexte_epu32(e0, m2);
        e1 = abcd;
        m3 = _mm_sha1msg2_epu32(m3, m2);
        abcd = _mm_sha1rnds4_epu32(abcd, e0, 3);
        e1 = _mm_sha1nexte_epu32(e1, m3);
        e0 = abcd;
        abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
        e0 = _mm_sha1nexte_epu32(e0, e0_save);
        abcd = _mm_add_epi32(abcd, abcd_save);
    }
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state.data()), _mm_shuffle_epi32(abcd, 0x1B));
    state[4] = static_cast<std::uint32_t>(_mm_extract_epi32(e0, 3));
}

// AES-256 in WinZip's CTR mode (128-bit little-endian counter) for `blocks` whole
// blocks, eight at a time, with the AES-NI instructions. Advances `counter`.
__attribute__((target("aes,sse4.1"))) void aes256_ctr_ni(
    const std::array<std::uint32_t, 60>& round_keys,
    std::span<std::byte, kAesBlockSize> counter,
    const std::byte* in,
    std::byte* out,
    std::size_t blocks) noexcept {
    // FIPS-197 round key words hold their bytes big-endian; AES-NI takes them in order.
    alignas(16) std::array<std::uint8_t, 15 * 16> key_bytes{};
    for (std::size_t w = 0; w < 60; ++w) {
        key_bytes[w * 4 + 0] = static_cast<std::uint8_t>(round_keys[w] >> 24U);
        key_bytes[w * 4 + 1] = static_cast<std::uint8_t>(round_keys[w] >> 16U);
        key_bytes[w * 4 + 2] = static_cast<std::uint8_t>(round_keys[w] >> 8U);
        key_bytes[w * 4 + 3] = static_cast<std::uint8_t>(round_keys[w]);
    }
    __m128i rk[15];
    for (std::size_t r = 0; r < 15; ++r) {
        rk[r] = _mm_load_si128(reinterpret_cast<const __m128i*>(key_bytes.data() + r * 16));
    }
    secure_zero(std::as_writable_bytes(std::span{key_bytes}));

    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
    std::memcpy(&lo, counter.data(), 8);
    std::memcpy(&hi, counter.data() + 8, 8);
    while (blocks > 0) {
        const std::size_t n = std::min<std::size_t>(blocks, 8);
        __m128i x[8];
        for (std::size_t j = 0; j < n; ++j) {
            x[j] = _mm_xor_si128(_mm_set_epi64x(static_cast<long long>(hi), static_cast<long long>(lo)), rk[0]);
            if (++lo == 0) ++hi;
        }
        for (std::size_t r = 1; r < 14; ++r) {
            for (std::size_t j = 0; j < n; ++j) x[j] = _mm_aesenc_si128(x[j], rk[r]);
        }
        for (std::size_t j = 0; j < n; ++j) {
            const __m128i ks = _mm_aesenclast_si128(x[j], rk[14]);
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + j * 16));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + j * 16), _mm_xor_si128(v, ks));
        }
        in += n * 16;
        out += n * 16;
        blocks -= n;
    }
    std::memcpy(counter.data(), &lo, 8);
    std::memcpy(counter.data() + 8, &hi, 8);
    for (auto& r : rk) r = _mm_setzero_si128();
}
#endif

#if !defined(_WIN32)
class ScopedFd final {
public:
    explicit ScopedFd(int fd) noexcept : fd_{fd} {}
    ~ScopedFd() noexcept {
        if (fd_ >= 0) ::close(fd_);
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

private:
    int fd_{-1};
};
#endif

}  // namespace

void secure_zero(std::span<std::byte> buffer) noexcept {
    if (buffer.empty()) return;
#if defined(_WIN32)
    ::SecureZeroMemory(buffer.data(), buffer.size());
#else
    volatile std::byte* p = buffer.data();
    for (std::size_t i = 0; i < buffer.size(); ++i) {
        p[i] = std::byte{0};
    }
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : : "r"(buffer.data()) : "memory");
#endif
#endif
}

Sha1::Sha1() noexcept { reset(); }

Sha1::~Sha1() noexcept {
    secure_zero(std::as_writable_bytes(std::span{state_}));
    secure_zero(std::span{buffer_});
}

void Sha1::reset() noexcept {
    state_ = {0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U};
    buffer_.fill(std::byte{0});
    buffer_len_ = 0;
    total_bytes_ = 0;
}

void Sha1::process_block(std::span<const std::byte, kSha1BlockSize> block) noexcept {
#if defined(ARCHIVER_X86_CRYPTO)
    if (cpu::has_sha_ni()) {
        sha1_compress_ni(state_, block.data(), 1);
        return;
    }
#endif
    std::array<std::uint32_t, 80> w{};
    for (std::size_t i = 0; i < 16; ++i) {
        w[i] = load_be32(block.subspan(i * 4, 4).first<4>());
    }
    for (std::size_t i = 16; i < 80; ++i) {
        w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];

    for (std::size_t i = 0; i < 80; ++i) {
        std::uint32_t f = 0;
        std::uint32_t k = 0;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999U;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1U;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCU;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6U;
        }
        const std::uint32_t temp = std::rotl(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = std::rotl(b, 30);
        b = a;
        a = temp;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    secure_zero(std::as_writable_bytes(std::span{w}));
}

void Sha1::update(std::span<const std::byte> data) noexcept {
    if (data.empty()) return;
    total_bytes_ += static_cast<std::uint64_t>(data.size());

    std::size_t offset = 0;
    if (buffer_len_ > 0) {
        const std::size_t to_copy = std::min(kSha1BlockSize - buffer_len_, data.size());
        std::copy_n(data.data(), to_copy, buffer_.data() + buffer_len_);
        buffer_len_ += to_copy;
        offset += to_copy;
        if (buffer_len_ == kSha1BlockSize) {
            process_block(std::span<const std::byte, kSha1BlockSize>{buffer_});
            buffer_len_ = 0;
        }
    }

#if defined(ARCHIVER_X86_CRYPTO)
    if (cpu::has_sha_ni() && offset + kSha1BlockSize <= data.size()) {
        const std::size_t blocks = (data.size() - offset) / kSha1BlockSize;
        sha1_compress_ni(state_, data.data() + offset, blocks);
        offset += blocks * kSha1BlockSize;
    }
#endif
    while (offset + kSha1BlockSize <= data.size()) {
        process_block(data.subspan(offset, kSha1BlockSize).first<kSha1BlockSize>());
        offset += kSha1BlockSize;
    }

    if (offset < data.size()) {
        const std::size_t remaining = data.size() - offset;
        std::copy_n(data.data() + offset, remaining, buffer_.data());
        buffer_len_ = remaining;
    }
}

Sha1Digest Sha1::finalize() noexcept {
    const std::uint64_t bit_len = total_bytes_ * 8U;
    buffer_[buffer_len_++] = std::byte{0x80};
    if (buffer_len_ > 56) {
        std::fill(buffer_.begin() + static_cast<std::ptrdiff_t>(buffer_len_), buffer_.end(),
                  std::byte{0});
        process_block(std::span<const std::byte, kSha1BlockSize>{buffer_});
        buffer_len_ = 0;
    }
    std::fill(buffer_.begin() + static_cast<std::ptrdiff_t>(buffer_len_), buffer_.begin() + 56,
              std::byte{0});
    store_be64(bit_len, std::span<std::byte, 8>{buffer_.data() + 56, 8});
    process_block(std::span<const std::byte, kSha1BlockSize>{buffer_});

    Sha1Digest digest{};
    for (std::size_t i = 0; i < 5; ++i) {
        store_be32(state_[i], std::span<std::byte, 4>{digest.data() + i * 4, 4});
    }
    reset();
    return digest;
}

Sha1Digest sha1(std::span<const std::byte> data) noexcept {
    Sha1 hasher;
    hasher.update(data);
    return hasher.finalize();
}

HmacSha1::HmacSha1(std::span<const std::byte> key) noexcept {
    std::array<std::byte, kSha1BlockSize> key_block{};
    if (key.size() > kSha1BlockSize) {
        const Sha1Digest hashed = sha1(key);
        std::copy(hashed.begin(), hashed.end(), key_block.begin());
    } else {
        std::copy(key.begin(), key.end(), key_block.begin());
    }

    std::array<std::byte, kSha1BlockSize> inner_key_pad{};
    for (std::size_t i = 0; i < kSha1BlockSize; ++i) {
        inner_key_pad[i] = key_block[i] ^ std::byte{0x36};
        outer_key_pad_[i] = key_block[i] ^ std::byte{0x5C};
    }
    inner_.update(inner_key_pad);
    secure_zero(std::span{key_block});
    secure_zero(std::span{inner_key_pad});
}

HmacSha1::~HmacSha1() noexcept { secure_zero(std::span{outer_key_pad_}); }

void HmacSha1::update(std::span<const std::byte> data) noexcept { inner_.update(data); }

Sha1Digest HmacSha1::finalize() noexcept {
    Sha1Digest inner_digest = inner_.finalize();
    Sha1 outer;
    outer.update(outer_key_pad_);
    outer.update(inner_digest);
    const Sha1Digest result = outer.finalize();
    secure_zero(std::span{inner_digest});
    secure_zero(std::span{outer_key_pad_});
    return result;
}

Sha1Digest hmac_sha1(
    std::span<const std::byte> key,
    std::span<const std::byte> data) noexcept {
    HmacSha1 mac{key};
    mac.update(data);
    return mac.finalize();
}

void pbkdf2_hmac_sha1(
    std::span<const std::byte> password,
    std::span<const std::byte> salt,
    std::uint32_t iterations,
    std::span<std::byte> derived_key) noexcept {
    if (derived_key.empty()) return;
    if (iterations == 0U) {
        std::fill(derived_key.begin(), derived_key.end(), std::byte{0});
        return;
    }

    std::array<std::byte, kSha1BlockSize> key_block{};
    if (password.size() > kSha1BlockSize) {
        const Sha1Digest hashed = sha1(password);
        std::copy(hashed.begin(), hashed.end(), key_block.begin());
    } else {
        std::copy(password.begin(), password.end(), key_block.begin());
    }

    std::array<std::byte, kSha1BlockSize> ipad{};
    std::array<std::byte, kSha1BlockSize> opad{};
    for (std::size_t i = 0; i < kSha1BlockSize; ++i) {
        ipad[i] = key_block[i] ^ std::byte{0x36};
        opad[i] = key_block[i] ^ std::byte{0x5C};
    }

    Sha1 inner_base;
    inner_base.update(ipad);
    Sha1 outer_base;
    outer_base.update(opad);
    secure_zero(std::span{key_block});
    secure_zero(std::span{ipad});
    secure_zero(std::span{opad});

    const auto prf = [&inner_base, &outer_base](std::span<const std::byte> msg) noexcept {
        Sha1 inner = inner_base;
        inner.update(msg);
        Sha1Digest inner_digest = inner.finalize();
        Sha1 outer = outer_base;
        outer.update(inner_digest);
        const Sha1Digest res = outer.finalize();
        secure_zero(std::span{inner_digest});
        return res;
    };

    std::size_t offset = 0;
    std::uint32_t block_index = 1;
    Sha1Digest u{};
    Sha1Digest t{};

    while (offset < derived_key.size()) {
        std::array<std::byte, 4> be_index{};
        store_be32(block_index, be_index);
        {
            Sha1 inner = inner_base;
            inner.update(salt);
            inner.update(be_index);
            Sha1Digest inner_digest = inner.finalize();
            Sha1 outer = outer_base;
            outer.update(inner_digest);
            u = outer.finalize();
            secure_zero(std::span{inner_digest});
        }
        t = u;
        for (std::uint32_t iter = 1; iter < iterations; ++iter) {
            u = prf(u);
            for (std::size_t j = 0; j < kSha1DigestSize; ++j) {
                t[j] ^= u[j];
            }
        }
        const std::size_t to_copy = std::min(kSha1DigestSize, derived_key.size() - offset);
        std::copy_n(t.data(), to_copy, derived_key.data() + offset);
        offset += to_copy;
        ++block_index;
    }

    secure_zero(std::span{u});
    secure_zero(std::span{t});
}

WinZipAes256Keys::~WinZipAes256Keys() noexcept {
    secure_zero(std::span{aes_key});
    secure_zero(std::span{hmac_key});
    secure_zero(std::span{password_verify});
}

WinZipAes256Keys derive_winzip_aes256_keys(
    std::span<const std::byte> password,
    std::span<const std::byte> salt) noexcept {
    constexpr std::size_t kTotalKeyMaterial =
        kAes256KeySize + kAes256KeySize + kWinZipPasswordVerifySize;
    std::array<std::byte, kTotalKeyMaterial> material{};
    pbkdf2_hmac_sha1(password, salt, kWinZipPbkdf2Iterations, material);

    WinZipAes256Keys keys;
    std::copy_n(material.data(), kAes256KeySize, keys.aes_key.data());
    std::copy_n(material.data() + kAes256KeySize, kAes256KeySize, keys.hmac_key.data());
    std::copy_n(material.data() + 2 * kAes256KeySize, kWinZipPasswordVerifySize,
                keys.password_verify.data());
    secure_zero(std::span{material});
    return keys;
}

Aes256Ctr::Aes256Ctr(std::span<const std::byte, kAes256KeySize> key) noexcept {
    expand_key(key);
    counter_.fill(std::byte{0});
    counter_[0] = std::byte{1};
    keystream_.fill(std::byte{0});
    keystream_offset_ = kAesBlockSize;
}

Aes256Ctr::~Aes256Ctr() noexcept {
    secure_zero(std::as_writable_bytes(std::span{round_keys_}));
    secure_zero(std::span{counter_});
    secure_zero(std::span{keystream_});
}

Aes256Ctr::Aes256Ctr(Aes256Ctr&& other) noexcept
    : round_keys_{other.round_keys_},
      counter_{other.counter_},
      keystream_{other.keystream_},
      keystream_offset_{other.keystream_offset_} {
    secure_zero(std::as_writable_bytes(std::span{other.round_keys_}));
    secure_zero(std::span{other.counter_});
    secure_zero(std::span{other.keystream_});
    other.keystream_offset_ = kAesBlockSize;
}

Aes256Ctr& Aes256Ctr::operator=(Aes256Ctr&& other) noexcept {
    if (this != &other) {
        round_keys_ = other.round_keys_;
        counter_ = other.counter_;
        keystream_ = other.keystream_;
        keystream_offset_ = other.keystream_offset_;
        secure_zero(std::as_writable_bytes(std::span{other.round_keys_}));
        secure_zero(std::span{other.counter_});
        secure_zero(std::span{other.keystream_});
        other.keystream_offset_ = kAesBlockSize;
    }
    return *this;
}

void Aes256Ctr::expand_key(std::span<const std::byte, kAes256KeySize> key) noexcept {
    constexpr std::size_t kNk = 8;
    for (std::size_t i = 0; i < kNk; ++i) {
        round_keys_[i] = load_be32(key.subspan(i * 4, 4).first<4>());
    }
    for (std::size_t i = kNk; i < kExpandedKeyWords; ++i) {
        std::uint32_t temp = round_keys_[i - 1];
        if ((i % kNk) == 0) {
            temp = sub_word(rot_word(temp)) ^ kAesRcon[i / kNk];
        } else if ((i % kNk) == 4) {
            temp = sub_word(temp);
        }
        round_keys_[i] = round_keys_[i - kNk] ^ temp;
    }
}

void Aes256Ctr::encrypt_block(
    std::span<const std::byte, kAesBlockSize> input,
    std::span<std::byte, kAesBlockSize> output) const noexcept {
    constexpr std::size_t kNr = 14;
    std::array<std::uint8_t, kAesBlockSize> s{};
    for (std::size_t i = 0; i < kAesBlockSize; ++i) {
        s[i] = std::to_integer<std::uint8_t>(input[i]);
    }

    const auto add_round_key = [&s, this](std::size_t round) noexcept {
        for (std::size_t col = 0; col < 4; ++col) {
            const std::uint32_t rk = round_keys_[round * 4 + col];
            s[col * 4 + 0] ^= static_cast<std::uint8_t>((rk >> 24U) & 0xFFU);
            s[col * 4 + 1] ^= static_cast<std::uint8_t>((rk >> 16U) & 0xFFU);
            s[col * 4 + 2] ^= static_cast<std::uint8_t>((rk >> 8U) & 0xFFU);
            s[col * 4 + 3] ^= static_cast<std::uint8_t>(rk & 0xFFU);
        }
    };

    const auto sub_bytes_and_shift_rows = [&s]() noexcept {
        for (std::uint8_t& byte : s) {
            byte = kAesSbox[byte];
        }
        std::uint8_t t = s[1];
        s[1] = s[5];
        s[5] = s[9];
        s[9] = s[13];
        s[13] = t;

        std::swap(s[2], s[10]);
        std::swap(s[6], s[14]);

        t = s[15];
        s[15] = s[11];
        s[11] = s[7];
        s[7] = s[3];
        s[3] = t;
    };

    const auto mix_columns = [&s]() noexcept {
        for (std::size_t col = 0; col < 4; ++col) {
            const std::size_t idx = col * 4;
            const std::uint8_t a0 = s[idx + 0];
            const std::uint8_t a1 = s[idx + 1];
            const std::uint8_t a2 = s[idx + 2];
            const std::uint8_t a3 = s[idx + 3];
            const std::uint8_t tmp = static_cast<std::uint8_t>(a0 ^ a1 ^ a2 ^ a3);

            s[idx + 0] ^= static_cast<std::uint8_t>(tmp ^ xtime(static_cast<std::uint8_t>(a0 ^ a1)));
            s[idx + 1] ^= static_cast<std::uint8_t>(tmp ^ xtime(static_cast<std::uint8_t>(a1 ^ a2)));
            s[idx + 2] ^= static_cast<std::uint8_t>(tmp ^ xtime(static_cast<std::uint8_t>(a2 ^ a3)));
            s[idx + 3] ^= static_cast<std::uint8_t>(tmp ^ xtime(static_cast<std::uint8_t>(a3 ^ a0)));
        }
    };

    add_round_key(0);
    for (std::size_t round = 1; round < kNr; ++round) {
        sub_bytes_and_shift_rows();
        mix_columns();
        add_round_key(round);
    }
    sub_bytes_and_shift_rows();
    add_round_key(kNr);

    for (std::size_t i = 0; i < kAesBlockSize; ++i) {
        output[i] = static_cast<std::byte>(s[i]);
    }
    secure_zero(std::as_writable_bytes(std::span{s}));
}

void Aes256Ctr::increment_counter_le() noexcept {
    for (std::size_t i = 0; i < kAesBlockSize; ++i) {
        const auto v = static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(counter_[i]) + 1U);
        counter_[i] = static_cast<std::byte>(v);
        if (v != 0U) break;
    }
}

void Aes256Ctr::refill_keystream() noexcept {
    encrypt_block(counter_, keystream_);
    increment_counter_le();
    keystream_offset_ = 0;
}

void Aes256Ctr::process(std::span<std::byte> data) noexcept {
    process(data, data);
}

void Aes256Ctr::process(std::span<const std::byte> input, std::span<std::byte> output) noexcept {
    assert(input.size() == output.size());
    std::size_t i = 0;
#if defined(ARCHIVER_X86_CRYPTO)
    if (cpu::has_aes_ni()) {
        // Use up the keystream left from the last call, then whole blocks with AES-NI.
        // The keystream and counter sequence is the one the byte loop below produces.
        for (; i < input.size() && keystream_offset_ < kAesBlockSize; ++i) {
            output[i] = input[i] ^ keystream_[keystream_offset_++];
        }
        const std::size_t blocks = (input.size() - i) / kAesBlockSize;
        if (blocks > 0) {
            aes256_ctr_ni(round_keys_, counter_, input.data() + i, output.data() + i, blocks);
            i += blocks * kAesBlockSize;
        }
    }
#endif
    for (; i < input.size(); ++i) {
        if (keystream_offset_ == kAesBlockSize) {
            refill_keystream();
        }
        output[i] = input[i] ^ keystream_[keystream_offset_++];
    }
}

bool constant_time_equal(std::span<const std::byte> a, std::span<const std::byte> b) noexcept {
    if (a.size() != b.size()) return false;
    volatile std::uint8_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<std::uint8_t>(
            diff | static_cast<std::uint8_t>(a[i] ^ b[i]));
    }
    return diff == 0U;
}

void random_bytes(std::span<std::byte> out) {
    if (out.empty()) return;
#if defined(_WIN32)
    const NTSTATUS st = ::BCryptGenRandom(
        nullptr,
        reinterpret_cast<PUCHAR>(out.data()),
        static_cast<ULONG>(out.size()),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (st != 0) {
        throw CryptoError("BCryptGenRandom failed");
    }
#else
    std::size_t offset = 0;
#if defined(__linux__)
    while (offset < out.size()) {
        const ssize_t n = ::getrandom(out.data() + offset, out.size() - offset, 0);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (offset == out.size()) return;
#endif
    ScopedFd fd{::open("/dev/urandom", O_RDONLY)};
    if (!fd.valid()) {
        throw CryptoError("failed to open /dev/urandom");
    }
    while (offset < out.size()) {
        const ssize_t n = ::read(fd.get(), out.data() + offset, out.size() - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            throw CryptoError("failed to read from /dev/urandom");
        }
    }
#endif
}

}  // namespace archiver::crypto
