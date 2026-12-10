#include "archiver/hash.hpp"

#include "archiver/archive_ops.hpp"
#include "archiver/crypto.hpp"
#include "archiver/types.hpp"
#include "archiver/utils.hpp"
#include "codecs.hpp"

#include <algorithm>
#include <bit>
#include <exception>
#include <fstream>
#include <memory>

#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#include <immintrin.h>
#define ARCHIVER_SHA256_NI 1
#endif

namespace archiver::hash {
namespace {

namespace fs = std::filesystem;

constexpr std::array<std::uint32_t, 64> kRoundConstants{
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
    0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
    0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
    0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
    0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
    0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
    0xc67178f2U};

constexpr std::array<std::uint32_t, 8> kInitialState{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U,
                                                     0xa54ff53aU, 0x510e527fU, 0x9b05688cU,
                                                     0x1f83d9abU, 0x5be0cd19U};

constexpr std::size_t kFileChunk = 1U << 20;

std::string to_hex(std::span<const std::byte> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::byte b : bytes) {
        const auto v = std::to_integer<unsigned>(b);
        out += digits[v >> 4U];
        out += digits[v & 0x0FU];
    }
    return out;
}

std::string crc_hex(std::uint32_t crc) {
    const std::array<std::byte, 4> be{std::byte(crc >> 24U), std::byte(crc >> 16U),
                                      std::byte(crc >> 8U), std::byte(crc)};
    return to_hex(be);
}

// One SHA-256 compression of a 64-byte block (FIPS 180-4, portable).
void sha256_compress_scalar(std::array<std::uint32_t, 8>& state, const std::byte* block) noexcept {
    std::array<std::uint32_t, 64> w{};
    for (std::size_t i = 0; i < 16; ++i) {
        w[i] = (std::to_integer<std::uint32_t>(block[i * 4]) << 24U) |
               (std::to_integer<std::uint32_t>(block[i * 4 + 1]) << 16U) |
               (std::to_integer<std::uint32_t>(block[i * 4 + 2]) << 8U) |
               std::to_integer<std::uint32_t>(block[i * 4 + 3]);
    }
    for (std::size_t i = 16; i < 64; ++i) {
        const std::uint32_t s0 =
            std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3U);
        const std::uint32_t s1 =
            std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10U);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = state;
    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint32_t s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ (~e & g);
        const std::uint32_t t1 = h + s1 + ch + kRoundConstants[i] + w[i];
        const std::uint32_t s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

#if defined(ARCHIVER_SHA256_NI)
// The same compression with the x86 SHA extensions (Intel SHA-NI, AMD Zen and later).
__attribute__((target("sha,sse4.1,ssse3"))) void sha256_compress_ni(
    std::array<std::uint32_t, 8>& state, const std::byte* data, std::size_t blocks) noexcept {
    const __m128i mask = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
    __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state.data()));
    __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state.data() + 4));
    tmp = _mm_shuffle_epi32(tmp, 0xB1);
    state1 = _mm_shuffle_epi32(state1, 0x1B);
    __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);
    state1 = _mm_blend_epi16(state1, tmp, 0xF0);

#define ARCHIVER_SHA256_ROUNDS4(m, k)                                                        \
    do {                                                                                     \
        const __m128i msg = _mm_add_epi32(                                                   \
            (m), _mm_loadu_si128(reinterpret_cast<const __m128i*>(kRoundConstants.data() + (k)))); \
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);                                 \
        state0 = _mm_sha256rnds2_epu32(state0, state1, _mm_shuffle_epi32(msg, 0x0E));       \
    } while (false)
#define ARCHIVER_SHA256_SCHEDULE(a, b, c, d) \
    (a) = _mm_sha256msg2_epu32(              \
        _mm_add_epi32(_mm_sha256msg1_epu32((a), (b)), _mm_alignr_epi8((d), (c), 4)), (d))

    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    for (; blocks > 0; --blocks, p += kSha256BlockSize) {
        const __m128i abef_save = state0;
        const __m128i cdgh_save = state1;
        __m128i m0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), mask);
        __m128i m1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)), mask);
        __m128i m2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)), mask);
        __m128i m3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)), mask);
        ARCHIVER_SHA256_ROUNDS4(m0, 0);
        ARCHIVER_SHA256_ROUNDS4(m1, 4);
        ARCHIVER_SHA256_ROUNDS4(m2, 8);
        ARCHIVER_SHA256_ROUNDS4(m3, 12);
        for (std::size_t k = 16; k < 64; k += 16) {
            ARCHIVER_SHA256_SCHEDULE(m0, m1, m2, m3);
            ARCHIVER_SHA256_ROUNDS4(m0, k);
            ARCHIVER_SHA256_SCHEDULE(m1, m2, m3, m0);
            ARCHIVER_SHA256_ROUNDS4(m1, k + 4);
            ARCHIVER_SHA256_SCHEDULE(m2, m3, m0, m1);
            ARCHIVER_SHA256_ROUNDS4(m2, k + 8);
            ARCHIVER_SHA256_SCHEDULE(m3, m0, m1, m2);
            ARCHIVER_SHA256_ROUNDS4(m3, k + 12);
        }
        state0 = _mm_add_epi32(state0, abef_save);
        state1 = _mm_add_epi32(state1, cdgh_save);
    }
#undef ARCHIVER_SHA256_SCHEDULE
#undef ARCHIVER_SHA256_ROUNDS4

    tmp = _mm_shuffle_epi32(state0, 0x1B);
    state1 = _mm_shuffle_epi32(state1, 0xB1);
    state0 = _mm_blend_epi16(tmp, state1, 0xF0);
    state1 = _mm_alignr_epi8(state1, tmp, 8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state.data()), state0);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state.data() + 4), state1);
}
#endif

void sha256_compress(
    std::array<std::uint32_t, 8>& state, const std::byte* data, std::size_t blocks) noexcept {
#if defined(ARCHIVER_SHA256_NI)
    if (cpu::has_sha_ni()) {
        sha256_compress_ni(state, data, blocks);
        return;
    }
#endif
    for (; blocks > 0; --blocks, data += kSha256BlockSize) sha256_compress_scalar(state, data);
}

// Feeds a stream of chunks to the selected algorithm.
class Hasher final {
public:
    explicit Hasher(Algorithm algo) noexcept : algo_(algo) {}

    void update(std::span<const std::byte> data) noexcept {
        switch (algo_) {
            case Algorithm::Crc32:
                crc_ = codecs::crc32_fast(
                    {reinterpret_cast<const std::uint8_t*>(data.data()), data.size()}, crc_);
                break;
            case Algorithm::Sha1: sha1_.update(data); break;
            case Algorithm::Sha256: sha256_.update(data); break;
        }
    }

    [[nodiscard]] std::string finish() {
        switch (algo_) {
            case Algorithm::Crc32: return crc_hex(crc_);
            case Algorithm::Sha1: {
                const auto d = sha1_.finalize();
                return to_hex(d);
            }
            case Algorithm::Sha256: {
                const auto d = sha256_.finalize();
                return to_hex(d);
            }
        }
        return {};
    }

private:
    Algorithm algo_;
    std::uint32_t crc_{0};
    crypto::Sha1 sha1_{};
    Sha256 sha256_{};
};

void collect(const fs::path& input, std::vector<fs::path>& files) {
    if (fs::is_directory(input)) {
        std::vector<fs::path> found;
        std::vector<fastfs::WalkEntry> tree;
        if (fastfs::walk_tree(input, tree)) {
            for (auto& entry : tree) {
                if (!entry.is_dir) found.push_back(std::move(entry.path));
            }
        } else {
            for (const auto& entry : fs::recursive_directory_iterator(input)) {
                if (entry.is_regular_file()) found.push_back(entry.path());
            }
        }
        std::sort(found.begin(), found.end());
        files.insert(files.end(), found.begin(), found.end());
    } else if (fs::is_regular_file(input)) {
        files.push_back(input);
    } else {
        throw ArchiverError::io("Not a file or folder: " + path_to_utf8(input));
    }
}

}  // namespace

Sha256::Sha256() noexcept : state_(kInitialState) {}

void Sha256::process_block(std::span<const std::byte, kSha256BlockSize> block) noexcept {
    sha256_compress(state_, block.data(), 1);
}

void Sha256::update(std::span<const std::byte> data) noexcept {
    total_bytes_ += data.size();
    if (buffered_ > 0) {
        const std::size_t take = std::min(kSha256BlockSize - buffered_, data.size());
        std::copy_n(data.begin(), take, buffer_.begin() + static_cast<std::ptrdiff_t>(buffered_));
        buffered_ += take;
        data = data.subspan(take);
        if (buffered_ < kSha256BlockSize) return;
        process_block(buffer_);
        buffered_ = 0;
    }
    // Whole blocks are compressed straight from the caller's buffer.
    const std::size_t blocks = data.size() / kSha256BlockSize;
    if (blocks > 0) {
        sha256_compress(state_, data.data(), blocks);
        data = data.subspan(blocks * kSha256BlockSize);
    }
    std::copy_n(data.begin(), data.size(), buffer_.begin());
    buffered_ = data.size();
}

Sha256Digest Sha256::finalize() noexcept {
    const std::uint64_t bit_len = total_bytes_ * 8U;
    constexpr std::array<std::byte, 1> pad_start{std::byte{0x80}};
    update(pad_start);
    constexpr std::array<std::byte, kSha256BlockSize> zeros{};
    const std::size_t pad = (buffered_ <= 56) ? 56 - buffered_ : 120 - buffered_;
    update(std::span<const std::byte>(zeros.data(), pad));
    std::array<std::byte, 8> len{};
    for (std::size_t i = 0; i < 8; ++i) len[i] = std::byte(bit_len >> (56U - 8U * i));
    update(len);

    Sha256Digest out{};
    for (std::size_t i = 0; i < 8; ++i) {
        for (std::size_t j = 0; j < 4; ++j) out[i * 4 + j] = std::byte(state_[i] >> (24U - 8U * j));
    }
    *this = Sha256{};
    return out;
}

Sha256Digest sha256(std::span<const std::byte> data) noexcept {
    Sha256 h;
    h.update(data);
    return h.finalize();
}

std::optional<Algorithm> parse_algorithm(std::string_view name) noexcept {
    std::string lower;
    for (const char c : name) {
        if (c == '-' || c == '_') continue;
        lower += static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
    }
    if (lower == "crc32" || lower == "crc") return Algorithm::Crc32;
    if (lower == "sha1") return Algorithm::Sha1;
    if (lower == "sha256") return Algorithm::Sha256;
    return std::nullopt;
}

std::string_view algorithm_label(Algorithm algo) noexcept {
    switch (algo) {
        case Algorithm::Crc32: return "CRC32";
        case Algorithm::Sha1: return "SHA1";
        case Algorithm::Sha256: return "SHA256";
    }
    return "";
}

std::string digest_hex(Algorithm algo, std::span<const std::byte> data) {
    Hasher h(algo);
    h.update(data);
    return h.finish();
}

std::string file_digest_hex(Algorithm algo, const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw ArchiverError::io("Cannot open " + path_to_utf8(file));
    Hasher h(algo);
    // One uninitialised read buffer per thread: allocating and zeroing 1 MiB for
    // every file used to cost more than hashing a small file.
    thread_local const std::unique_ptr<char[]> buf = std::make_unique_for_overwrite<char[]>(kFileChunk);
    while (in) {
        in.read(buf.get(), static_cast<std::streamsize>(kFileChunk));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got == 0) break;
        h.update(std::as_bytes(std::span<const char>(buf.get(), got)));
    }
    if (in.bad()) throw ArchiverError::io("Read failed: " + path_to_utf8(file));
    return h.finish();
}

std::vector<FileDigest> digest_paths(Algorithm algo, std::span<const fs::path> inputs) {
    std::vector<fs::path> files;
    for (const auto& input : inputs) collect(input, files);

    // Files are hashed concurrently; results keep the sorted order and the first
    // failure in that order is rethrown, exactly as the sequential loop did.
    std::vector<FileDigest> out(files.size());
    std::vector<std::exception_ptr> errors(files.size());
    std::atomic<std::size_t> first_error{files.size()};
    parallel::for_each_index(files.size(), threads(), [&](std::size_t i) {
        if (i > first_error.load(std::memory_order_relaxed)) return;
        try {
            const auto& f = files[i];
            out[i] = FileDigest{f, fs::file_size(f), file_digest_hex(algo, f)};
        } catch (...) {
            errors[i] = std::current_exception();
            std::size_t seen = first_error.load(std::memory_order_relaxed);
            while (i < seen && !first_error.compare_exchange_weak(seen, i)) {
            }
        }
    });
    for (const auto& e : errors) {
        if (e) std::rethrow_exception(e);
    }
    return out;
}

}  // namespace archiver::hash
