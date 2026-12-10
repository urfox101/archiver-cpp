#if defined(_WIN32)
// Before any header: bzlib.h pulls in <windows.h> on Windows.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "codecs.hpp"

#include "archiver/archive_ops.hpp"

#include <bzlib.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86))
#if defined(_MSC_VER)
#include <intrin.h>
#define ARCHIVER_CPUID_MSVC 1
#elif defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#define ARCHIVER_CPUID_GNU 1
#endif
#endif

namespace archiver::cpu {

namespace {

struct X86Features {
    bool sha_ni{false};
    bool aes_ni{false};
};

[[nodiscard]] X86Features detect_x86() noexcept {
    X86Features f{};
#if defined(ARCHIVER_CPUID_MSVC) || defined(ARCHIVER_CPUID_GNU)
    unsigned int max_leaf = 0;
    unsigned int ecx1 = 0;
    unsigned int ebx7 = 0;
#if defined(ARCHIVER_CPUID_MSVC)
    int r[4]{};
    __cpuid(r, 0);
    max_leaf = static_cast<unsigned int>(r[0]);
    if (max_leaf >= 1) {
        __cpuidex(r, 1, 0);
        ecx1 = static_cast<unsigned int>(r[2]);
    }
    if (max_leaf >= 7) {
        __cpuidex(r, 7, 0);
        ebx7 = static_cast<unsigned int>(r[1]);
    }
#else
    unsigned int a = 0, b = 0, c = 0, d = 0;
    max_leaf = __get_cpuid_max(0, nullptr);
    if (max_leaf >= 1) {
        __cpuid_count(1, 0, a, b, c, d);
        ecx1 = c;
    }
    if (max_leaf >= 7) {
        __cpuid_count(7, 0, a, b, c, d);
        ebx7 = b;
    }
#endif
    const bool ssse3 = (ecx1 & (1U << 9)) != 0U;
    const bool sse41 = (ecx1 & (1U << 19)) != 0U;
    const bool aes = (ecx1 & (1U << 25)) != 0U;
    const bool sha = (ebx7 & (1U << 29)) != 0U;
    f.sha_ni = sha && ssse3 && sse41;
    f.aes_ni = aes && sse41;
#endif
    return f;
}

[[nodiscard]] const X86Features& features() noexcept {
    static const X86Features f = detect_x86();
    return f;
}

}  // namespace

bool has_sha_ni() noexcept { return features().sha_ni; }
bool has_aes_ni() noexcept { return features().aes_ni; }

}  // namespace archiver::cpu

namespace archiver::fastfs {

#if defined(_WIN32)
namespace {

[[nodiscard]] bool walk_dir(
    const std::filesystem::path& dir,
    const std::filesystem::path& rel,
    std::vector<WalkEntry>& out) {
    WIN32_FIND_DATAW fd{};
    const std::wstring pattern = (dir / L"*").native();
    HANDLE h = ::FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                  nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return false;
    struct Closer {
        HANDLE h;
        ~Closer() { ::FindClose(h); }
    } closer{h};
    do {
        const std::wstring_view name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) return false;
        WalkEntry e{};
        e.path = dir / name;
        e.rel = rel.empty() ? std::filesystem::path(name) : rel / name;
        e.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U;
        e.size = e.is_dir ? 0U
                          : ((static_cast<std::uint64_t>(fd.nFileSizeHigh) << 32U) | fd.nFileSizeLow);
        out.push_back(std::move(e));
        if (out.back().is_dir) {
            // Copies: `out` may reallocate while the subtree is appended.
            const std::filesystem::path sub = out.back().path;
            const std::filesystem::path sub_rel = out.back().rel;
            if (!walk_dir(sub, sub_rel, out)) return false;
        }
    } while (::FindNextFileW(h, &fd) != 0);
    return ::GetLastError() == ERROR_NO_MORE_FILES;
}

}  // namespace

bool walk_tree(const std::filesystem::path& root, std::vector<WalkEntry>& out) {
    out.clear();
    try {
        if (walk_dir(root, {}, out)) return true;
    } catch (...) {
        // Allocation or path conversion trouble: let the std::filesystem path report it.
    }
    out.clear();
    return false;
}
#else
bool walk_tree(const std::filesystem::path& /*root*/, std::vector<WalkEntry>& out) {
    out.clear();
    return false;
}
#endif

}  // namespace archiver::fastfs

namespace archiver::codecs {

std::uint32_t crc32_fast(std::span<const std::uint8_t> data, std::uint32_t init) noexcept {
    uLong crc = init;
    while (!data.empty()) {
        const std::size_t n = std::min<std::size_t>(data.size(), 1U << 30);
        crc = ::crc32(crc, reinterpret_cast<const Bytef*>(data.data()), static_cast<uInt>(n));
        data = data.subspan(n);
    }
    return static_cast<std::uint32_t>(crc);
}

namespace {

constexpr std::size_t kChunkSize = 256U * 1024U;
constexpr std::size_t kGzBlockSize = 4U * 1024U * 1024U;

struct ZDeflateGuard {
    z_stream strm{};
    bool active{false};
    ~ZDeflateGuard() noexcept {
        if (active) deflateEnd(&strm);
    }
};

struct ZInflateGuard {
    z_stream strm{};
    bool active{false};
    ~ZInflateGuard() noexcept {
        if (active) inflateEnd(&strm);
    }
};

// Codec output goes into an uninitialised buffer that is copied once into the result.
// Every codec call still gets exactly kChunkSize (or the zstd stream size) of output
// space, as it did when a zeroed 256 KiB scratch vector was appended to the result
// after each call, so the sequence of library calls, their return codes and the bytes
// produced are unchanged; the per-call scratch zeroing and copy are gone.
class OutWindow {
public:
    explicit OutWindow(std::size_t initial)
        : buf_(std::make_unique_for_overwrite<std::uint8_t[]>(std::max<std::size_t>(initial, 1))),
          capacity_(std::max<std::size_t>(initial, 1)) {}

    // Returns space for exactly `window` more bytes after the committed ones.
    [[nodiscard]] std::uint8_t* reserve(std::size_t window) {
        const std::size_t need = used_ + window;
        if (capacity_ < need) {
            const std::size_t grown = std::max(need, capacity_ * 2);
            auto bigger = std::make_unique_for_overwrite<std::uint8_t[]>(grown);
            if (used_ > 0) std::memcpy(bigger.get(), buf_.get(), used_);
            buf_ = std::move(bigger);
            capacity_ = grown;
        }
        return buf_.get() + used_;
    }
    void commit(std::size_t n) noexcept { used_ += n; }
    [[nodiscard]] std::vector<std::uint8_t> take() const {
        return std::vector<std::uint8_t>(buf_.get(), buf_.get() + used_);
    }

private:
    std::unique_ptr<std::uint8_t[]> buf_;
    std::size_t capacity_{0};
    std::size_t used_{0};
};

[[nodiscard]] std::vector<std::uint8_t> deflate_with_window(
    std::span<const std::uint8_t> input,
    int level,
    int window_bits,
    const char* init_error,
    const char* deflate_error) {
    ZDeflateGuard g;
    const int lvl = std::clamp(level, 0, 9);
    if (deflateInit2(&g.strm, lvl, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw ArchiverError::format(init_error);
    }
    g.active = true;

    OutWindow out(std::max<std::size_t>(input.size() / 2 + 64, kChunkSize));
    std::size_t in_off = 0;
    int ret = Z_OK;
    do {
        const std::size_t avail = std::min<std::size_t>(input.size() - in_off, kChunkSize);
        g.strm.next_in =
            avail > 0 ? const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.data() + in_off))
                      : nullptr;
        g.strm.avail_in = static_cast<uInt>(avail);
        in_off += avail;
        const int flush = (in_off >= input.size()) ? Z_FINISH : Z_NO_FLUSH;

        do {
            g.strm.next_out = reinterpret_cast<Bytef*>(out.reserve(kChunkSize));
            g.strm.avail_out = static_cast<uInt>(kChunkSize);
            ret = deflate(&g.strm, flush);
            if (ret == Z_STREAM_ERROR) throw ArchiverError::format(deflate_error);
            out.commit(kChunkSize - g.strm.avail_out);
        } while (g.strm.avail_out == 0);
    } while (ret != Z_STREAM_END);

    return out.take();
}

[[nodiscard]] std::vector<std::uint8_t> compress_gzip_single(
    std::span<const std::uint8_t> input,
    int level) {
    return deflate_with_window(input, level, 15 + 16, "zlib gzip deflateInit2 failed",
                               "zlib gzip deflate error");
}

// The original single-threaded gzip reader: every member in turn, with zlib's own
// header, CRC-32 and length checks.
[[nodiscard]] std::vector<std::uint8_t> decompress_gzip_sequential(
    std::span<const std::uint8_t> compressed) {
    ZInflateGuard g;
    if (inflateInit2(&g.strm, 15 + 16) != Z_OK) {
        throw ArchiverError::format("zlib gzip inflateInit2 failed");
    }
    g.active = true;

    OutWindow out(kChunkSize);
    std::size_t in_off = 0;

    while (in_off < compressed.size()) {
        const std::size_t avail = std::min<std::size_t>(compressed.size() - in_off, kChunkSize);
        g.strm.next_in =
            const_cast<Bytef*>(reinterpret_cast<const Bytef*>(compressed.data() + in_off));
        g.strm.avail_in = static_cast<uInt>(avail);
        in_off += avail;

        while (g.strm.avail_in > 0) {
            g.strm.next_out = reinterpret_cast<Bytef*>(out.reserve(kChunkSize));
            g.strm.avail_out = static_cast<uInt>(kChunkSize);
            const int ret = inflate(&g.strm, Z_NO_FLUSH);
            out.commit(kChunkSize - g.strm.avail_out);

            if (ret == Z_STREAM_END) {
                if (g.strm.avail_in > 0 || in_off < compressed.size()) {
                    if (inflateReset(&g.strm) != Z_OK) {
                        throw ArchiverError::format("zlib gzip inflateReset failed");
                    }
                } else {
                    return out.take();
                }
            } else if (ret != Z_OK) {
                throw ArchiverError::format("corrupt gzip stream");
            }
        }
    }

    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        g.strm.next_out = reinterpret_cast<Bytef*>(out.reserve(kChunkSize));
        g.strm.avail_out = static_cast<uInt>(kChunkSize);
        ret = inflate(&g.strm, Z_FINISH);
        const std::size_t produced = kChunkSize - g.strm.avail_out;
        out.commit(produced);
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
            throw ArchiverError::format("corrupt gzip trailer");
        }
        if (ret == Z_BUF_ERROR && produced == 0) {
            throw ArchiverError::format("truncated gzip stream");
        }
    }
    return out.take();
}

// One gzip member inflated from the front of an input span.
struct GzipMember {
    std::size_t length{0};
    std::vector<std::uint8_t> data{};
};

// Returns nothing when `input` does not start with a complete, valid member.
[[nodiscard]] std::optional<GzipMember> inflate_gzip_member(std::span<const std::uint8_t> input) {
    ZInflateGuard g;
    if (inflateInit2(&g.strm, 15 + 16) != Z_OK) return std::nullopt;
    g.active = true;
    OutWindow out(kChunkSize);
    std::size_t in_off = 0;
    for (;;) {
        if (g.strm.avail_in == 0 && in_off < input.size()) {
            const std::size_t avail = std::min<std::size_t>(input.size() - in_off, 1U << 30);
            g.strm.next_in =
                const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.data() + in_off));
            g.strm.avail_in = static_cast<uInt>(avail);
            in_off += avail;
        }
        g.strm.next_out = reinterpret_cast<Bytef*>(out.reserve(kChunkSize));
        g.strm.avail_out = static_cast<uInt>(kChunkSize);
        const int ret = inflate(&g.strm, Z_NO_FLUSH);
        out.commit(kChunkSize - g.strm.avail_out);
        if (ret == Z_STREAM_END) {
            return GzipMember{in_off - g.strm.avail_in, out.take()};
        }
        if (ret != Z_OK) return std::nullopt;
    }
}

// compress_gzip_parallel writes one gzip member per 4 MiB of input, so large .gz and
// .tar.gz files made by Archiver hold many members. Each place that looks like a member
// header is inflated on its own thread; the result is used only when the members found
// this way tile the whole input exactly (each one ending where the next begins, every
// one passing zlib's CRC-32 and length checks). Anything else, including ordinary
// single-member files, is decoded by the sequential reader, which also produces the
// usual errors.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> decompress_gzip_members_parallel(
    std::span<const std::uint8_t> compressed) {
    const unsigned int workers = threads();
    if (workers <= 1 || compressed.size() < 2 * kChunkSize) return std::nullopt;

    std::vector<std::size_t> starts;
    for (std::size_t pos = 0; pos + 10 <= compressed.size();) {
        const auto* hit = static_cast<const std::uint8_t*>(
            std::memchr(compressed.data() + pos, 0x1F, compressed.size() - pos - 9));
        if (hit == nullptr) break;
        pos = static_cast<std::size_t>(hit - compressed.data());
        // ID1 ID2 CM=deflate, and a FLG byte with its reserved bits clear.
        if (hit[1] == 0x8BU && hit[2] == 0x08U && (hit[3] & 0xE0U) == 0U) starts.push_back(pos);
        ++pos;
    }
    if (starts.size() < 2 || starts.front() != 0) return std::nullopt;

    std::vector<std::optional<GzipMember>> members(starts.size());
    parallel::for_each_index(starts.size(), workers, [&](std::size_t i) {
        try {
            members[i] = inflate_gzip_member(compressed.subspan(starts[i]));
        } catch (...) {
            members[i].reset();
        }
    });

    std::size_t total = 0;
    std::vector<std::size_t> chain;
    for (std::size_t pos = 0, i = 0; pos < compressed.size();) {
        while (i < starts.size() && starts[i] < pos) ++i;
        if (i == starts.size() || starts[i] != pos || !members[i] || members[i]->length == 0) {
            return std::nullopt;
        }
        chain.push_back(i);
        total += members[i]->data.size();
        pos += members[i]->length;
    }

    std::vector<std::uint8_t> out;
    out.reserve(total);
    for (const std::size_t i : chain) {
        auto& data = members[i]->data;
        out.insert(out.end(), data.begin(), data.end());
        std::vector<std::uint8_t>().swap(data);
    }
    return out;
}

// ---------------------------------------------------------------------------
// bzip2: block-parallel compression and decompression with libbzip2's own output.
// ---------------------------------------------------------------------------

constexpr std::uint64_t kBzBlockMagic = 0x314159265359ULL;
constexpr std::uint64_t kBzEndMagic = 0x177245385090ULL;
constexpr std::uint64_t kBzMagicMask = (1ULL << 48U) - 1U;

// Reads `count` (<= 64) bits MSB-first starting at bit offset `bit`.
[[nodiscard]] std::uint64_t bz_read_bits(
    std::span<const std::uint8_t> data, std::uint64_t bit, unsigned int count) noexcept {
    std::uint64_t v = 0;
    for (unsigned int i = 0; i < count; ++i, ++bit) {
        const unsigned int byte = data[static_cast<std::size_t>(bit >> 3U)];
        v = (v << 1U) | ((byte >> (7U - static_cast<unsigned int>(bit & 7U))) & 1U);
    }
    return v;
}

// MSB-first bit writer with zero padding at the end, like libbzip2's bsW/bsFinishWrite.
class BitWriter {
public:
    void put(std::uint64_t value, unsigned int count) {
        for (unsigned int i = count; i > 0; --i) {
            put_bit(static_cast<unsigned int>((value >> (i - 1U)) & 1U));
        }
    }

    // Appends the first `count` bits of `src` (src[0]'s top bit first).
    void put_aligned_source(const std::uint8_t* src, std::uint64_t count) {
        const auto whole = static_cast<std::size_t>(count >> 3U);
        if (fill_ == 0) {
            out_.insert(out_.end(), src, src + whole);
        } else {
            const unsigned int shift = fill_;
            unsigned int carry = acc_;
            out_.reserve(out_.size() + whole + 1);
            for (std::size_t i = 0; i < whole; ++i) {
                const unsigned int b = src[i];
                out_.push_back(static_cast<std::uint8_t>(carry | (b >> shift)));
                carry = (b << (8U - shift)) & 0xFFU;
            }
            acc_ = static_cast<std::uint8_t>(carry);
        }
        const auto rest = static_cast<unsigned int>(count & 7U);
        if (rest != 0) put(static_cast<std::uint64_t>(src[whole] >> (8U - rest)), rest);
    }

    [[nodiscard]] std::vector<std::uint8_t> finish() {
        if (fill_ != 0) out_.push_back(acc_);
        fill_ = 0;
        acc_ = 0;
        return std::move(out_);
    }

private:
    void put_bit(unsigned int b) {
        acc_ = static_cast<std::uint8_t>(acc_ | (b << (7U - fill_)));
        if (++fill_ == 8) {
            out_.push_back(acc_);
            acc_ = 0;
            fill_ = 0;
        }
    }

    std::vector<std::uint8_t> out_{};
    std::uint8_t acc_{0};
    unsigned int fill_{0};
};

[[nodiscard]] std::vector<std::uint8_t> compress_bzip2_sequential(
    std::span<const std::uint8_t> input, int block_size) {
    bz_stream strm{};
    if (BZ2_bzCompressInit(&strm, block_size, 0, 30) != BZ_OK) {
        throw ArchiverError::format("bzip2 BZ2_bzCompressInit failed");
    }
    auto guard = make_scope_guard([&]() noexcept { BZ2_bzCompressEnd(&strm); });

    OutWindow out(std::max<std::size_t>(input.size() / 2 + 64, kChunkSize));
    std::size_t in_off = 0;
    int ret = BZ_RUN_OK;

    do {
        const std::size_t avail = std::min<std::size_t>(input.size() - in_off, kChunkSize);
        strm.next_in =
            avail > 0 ? const_cast<char*>(reinterpret_cast<const char*>(input.data() + in_off))
                      : nullptr;
        strm.avail_in = static_cast<unsigned int>(avail);
        in_off += avail;
        const int action = (in_off >= input.size()) ? BZ_FINISH : BZ_RUN;

        do {
            strm.next_out = reinterpret_cast<char*>(out.reserve(kChunkSize));
            strm.avail_out = static_cast<unsigned int>(kChunkSize);
            ret = BZ2_bzCompress(&strm, action);
            if (ret != BZ_RUN_OK && ret != BZ_FINISH_OK && ret != BZ_STREAM_END) {
                throw ArchiverError::format("bzip2 compression failed");
            }
            out.commit(kChunkSize - strm.avail_out);
        } while (strm.avail_out == 0);
    } while (ret != BZ_STREAM_END);

    return out.take();
}

// Input offsets where libbzip2 starts each block when the whole input goes through one
// stream. This replays its run-length front end (ADD_CHAR_TO_BLOCK, add_pair_to_block
// and the nblock >= nblockMAX test in copy_input_until_stop, bzlib.c 1.0.8): a block
// closes before the byte that finds it full, and the one-byte run then pending, which
// the next block flushes, makes that block start one byte earlier.
[[nodiscard]] std::vector<std::size_t> bzip2_block_starts(
    std::span<const std::uint8_t> input, int block_size) {
    const auto nblock_max = static_cast<std::size_t>(100000 * block_size - 19);
    std::vector<std::size_t> starts{0};
    std::size_t nblock = 0;
    unsigned int ch = 256;
    unsigned int len = 0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (nblock >= nblock_max) {
            starts.push_back(i - 1);
            nblock = 0;
        }
        const unsigned int c = input[i];
        if (c != ch && len == 1) {
            ++nblock;
            ch = c;
        } else if (c != ch || len == 255) {
            if (ch < 256) nblock += (len <= 3) ? len : 5U;
            ch = c;
            len = 1;
        } else {
            ++len;
        }
    }
    return starts;
}

// Bit length of the only block in a one-block libbzip2 stream: the stream is a 32-bit
// header, the block, the 48-bit end magic, the 32-bit CRC and zero padding.
[[nodiscard]] std::optional<std::uint64_t> bzip2_single_block_bits(
    std::span<const std::uint8_t> s) {
    if (s.size() < 4 + 6 + 4 + 6 + 4) return std::nullopt;
    if (bz_read_bits(s, 32, 48) != kBzBlockMagic) return std::nullopt;
    const std::uint64_t block_crc = bz_read_bits(s, 80, 32);
    std::optional<std::uint64_t> found;
    for (unsigned int pad = 0; pad < 8; ++pad) {
        const std::uint64_t total = static_cast<std::uint64_t>(s.size()) * 8U - pad;
        if ((s.back() & ((1U << pad) - 1U)) != 0U) continue;
        if (bz_read_bits(s, total - 80, 48) != kBzEndMagic) continue;
        if (bz_read_bits(s, total - 32, 32) != block_crc) continue;
        if (found) return std::nullopt;  // ambiguous: let the sequential path decide
        found = total - 80 - 32;
    }
    return found;
}

// Compresses each block's input as its own one-block stream on a worker thread and
// splices the block bit strings into one stream with the combined CRC. The blocks hold
// exactly the bytes the single stream would give them, so the result is byte-identical
// to compress_bzip2_sequential; anything unexpected falls back to it.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> compress_bzip2_parallel(
    std::span<const std::uint8_t> input, int block_size) {
    const unsigned int workers = threads();
    if (workers <= 1 || input.empty()) return std::nullopt;
    const auto starts = bzip2_block_starts(input, block_size);
    if (starts.size() < 2) return std::nullopt;

    struct Piece {
        std::vector<std::uint8_t> stream{};
        std::uint64_t block_bits{0};
        std::uint32_t crc{0};
        bool ok{false};
    };
    std::vector<Piece> pieces(starts.size());
    std::atomic<bool> failed{false};
    parallel::for_each_index(starts.size(), workers, [&](std::size_t i) {
        if (failed.load(std::memory_order_relaxed)) return;
        auto& p = pieces[i];
        try {
            const std::size_t end = (i + 1 < starts.size()) ? starts[i + 1] : input.size();
            p.stream = compress_bzip2_sequential(input.subspan(starts[i], end - starts[i]), block_size);
            if (const auto bits = bzip2_single_block_bits(p.stream)) {
                p.block_bits = *bits;
                p.crc = static_cast<std::uint32_t>(bz_read_bits(p.stream, 80, 32));
                p.ok = true;
            }
        } catch (...) {
            p.ok = false;
        }
        if (!p.ok) failed.store(true, std::memory_order_relaxed);
    });
    if (failed.load()) return std::nullopt;

    BitWriter w;
    std::uint32_t combined = 0;
    for (std::size_t i = 0; i < pieces.size(); ++i) {
        auto& p = pieces[i];
        if (i == 0) w.put_aligned_source(p.stream.data(), 32);  // "BZh" and the level digit
        w.put_aligned_source(p.stream.data() + 4, p.block_bits);
        combined = ((combined << 1U) | (combined >> 31U)) ^ p.crc;
        std::vector<std::uint8_t>().swap(p.stream);
    }
    w.put(kBzEndMagic, 48);
    w.put(combined, 32);
    return w.finish();
}

[[nodiscard]] std::vector<std::uint8_t> decompress_bzip2_sequential(
    std::span<const std::uint8_t> compressed) {
    bz_stream strm{};
    if (BZ2_bzDecompressInit(&strm, 0, 0) != BZ_OK) {
        throw ArchiverError::format("bzip2 BZ2_bzDecompressInit failed");
    }
    auto guard = make_scope_guard([&]() noexcept { BZ2_bzDecompressEnd(&strm); });

    OutWindow out(kChunkSize);
    std::size_t in_off = 0;
    int ret = BZ_OK;

    while (ret != BZ_STREAM_END) {
        if (strm.avail_in == 0 && in_off < compressed.size()) {
            const std::size_t avail = std::min<std::size_t>(compressed.size() - in_off, kChunkSize);
            strm.next_in =
                const_cast<char*>(reinterpret_cast<const char*>(compressed.data() + in_off));
            strm.avail_in = static_cast<unsigned int>(avail);
            in_off += avail;
        }
        strm.next_out = reinterpret_cast<char*>(out.reserve(kChunkSize));
        strm.avail_out = static_cast<unsigned int>(kChunkSize);
        ret = BZ2_bzDecompress(&strm);
        if (ret != BZ_OK && ret != BZ_STREAM_END) {
            throw ArchiverError::format("corrupt bzip2 stream");
        }
        const std::size_t produced = kChunkSize - strm.avail_out;
        out.commit(produced);
        if (ret != BZ_STREAM_END && strm.avail_in == 0 && in_off >= compressed.size() &&
            produced == 0) {
            throw ArchiverError::format("truncated bzip2 stream");
        }
    }
    return out.take();
}

// Decodes a whole stream; nothing unless it is valid and ends exactly at the input's end.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> decompress_bzip2_exact(
    std::span<const std::uint8_t> stream) {
    bz_stream strm{};
    if (BZ2_bzDecompressInit(&strm, 0, 0) != BZ_OK) return std::nullopt;
    auto guard = make_scope_guard([&]() noexcept { BZ2_bzDecompressEnd(&strm); });
    strm.next_in = const_cast<char*>(reinterpret_cast<const char*>(stream.data()));
    strm.avail_in = static_cast<unsigned int>(stream.size());
    OutWindow out(kChunkSize);
    for (;;) {
        strm.next_out = reinterpret_cast<char*>(out.reserve(kChunkSize));
        strm.avail_out = static_cast<unsigned int>(kChunkSize);
        const int ret = BZ2_bzDecompress(&strm);
        const std::size_t produced = kChunkSize - strm.avail_out;
        out.commit(produced);
        if (ret == BZ_STREAM_END) {
            if (strm.avail_in != 0) return std::nullopt;
            return out.take();
        }
        if (ret != BZ_OK || (strm.avail_in == 0 && produced == 0)) return std::nullopt;
    }
}

// Splits the first bzip2 stream at its block magics, decodes the blocks on worker
// threads (each wrapped as a one-block stream, so libbzip2 checks its CRC) and checks
// the stream's combined CRC. The sequential decoder also stops after the first stream,
// so data after it is ignored either way. Anything unexpected falls back to it.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> decompress_bzip2_parallel(
    std::span<const std::uint8_t> compressed) {
    const unsigned int workers = threads();
    if (workers <= 1 || compressed.size() < 2 * kChunkSize) return std::nullopt;
    if (compressed[0] != 'B' || compressed[1] != 'Z' || compressed[2] != 'h' ||
        compressed[3] < '1' || compressed[3] > '9') {
        return std::nullopt;
    }

    // Bit positions of every block magic and end-of-stream magic, scanned in slices.
    struct Mark {
        std::uint64_t bit;
        bool end;
    };
    const std::size_t slice =
        std::max<std::size_t>(std::size_t{1} << 20U, compressed.size() / (std::size_t{workers} * 4U) + 1);
    const std::size_t slices = (compressed.size() + slice - 1) / slice;
    std::vector<std::vector<Mark>> found(slices);
    parallel::for_each_index(slices, workers, [&](std::size_t s) {
        // After shifting in byte j, window bits k..k+47 (counted from the right) are
        // stream bits ending just before bit 8 * (j + 1) - k.
        const std::size_t first = s * slice;
        const std::size_t last = std::min(compressed.size(), first + slice);
        std::uint64_t window = 0;
        for (std::size_t j = (first >= 7) ? first - 7 : 0; j < last; ++j) {
            window = (window << 8U) | compressed[j];
            if (j < first || j < 6) continue;
            for (unsigned int k = 0; k < 8; ++k) {
                const std::uint64_t v = (window >> k) & kBzMagicMask;
                if (v == kBzBlockMagic || v == kBzEndMagic) {
                    const std::uint64_t end_bit = 8U * static_cast<std::uint64_t>(j + 1) - k;
                    if (end_bit >= 48U + 32U) found[s].push_back({end_bit - 48U, v == kBzEndMagic});
                }
            }
        }
        std::sort(found[s].begin(), found[s].end(),
                  [](const Mark& a, const Mark& b) { return a.bit < b.bit; });
    });
    std::vector<Mark> marks;
    for (const auto& f : found) marks.insert(marks.end(), f.begin(), f.end());
    if (marks.size() < 3 || marks[0].bit != 32 || marks[0].end) return std::nullopt;

    // Blocks run from one magic to the next, up to the first end-of-stream magic.
    struct Segment {
        std::uint64_t begin;
        std::uint64_t end;
    };
    std::vector<Segment> blocks;
    std::optional<std::uint64_t> eos;
    for (std::size_t i = 0; i < marks.size(); ++i) {
        if (marks[i].end) {
            eos = marks[i].bit;
            break;
        }
        if (i + 1 == marks.size()) return std::nullopt;
        blocks.push_back({marks[i].bit, marks[i + 1].bit});
    }
    if (blocks.size() < 2 || !eos) return std::nullopt;
    if (*eos + 80 > static_cast<std::uint64_t>(compressed.size()) * 8U) return std::nullopt;

    std::uint32_t combined = 0;
    for (const auto& b : blocks) {
        if (b.end - b.begin < 48U + 32U + 8U) return std::nullopt;
        const auto crc = static_cast<std::uint32_t>(bz_read_bits(compressed, b.begin + 48, 32));
        combined = ((combined << 1U) | (combined >> 31U)) ^ crc;
    }
    if (bz_read_bits(compressed, *eos + 48, 32) != combined) return std::nullopt;

    std::vector<std::optional<std::vector<std::uint8_t>>> parts(blocks.size());
    std::atomic<bool> failed{false};
    parallel::for_each_index(blocks.size(), workers, [&](std::size_t i) {
        if (failed.load(std::memory_order_relaxed)) return;
        try {
            const auto& b = blocks[i];
            BitWriter w;
            w.put_aligned_source(compressed.data(), 32);  // the stream's own header
            const auto first_byte = static_cast<std::size_t>(b.begin >> 3U);
            const auto lead = static_cast<unsigned int>((8U - (b.begin & 7U)) & 7U);
            if (lead != 0) w.put(bz_read_bits(compressed, b.begin, lead), lead);
            w.put_aligned_source(compressed.data() + first_byte + (lead != 0 ? 1 : 0),
                                 b.end - b.begin - lead);
            w.put(kBzEndMagic, 48);
            w.put(bz_read_bits(compressed, b.begin + 48, 32), 32);
            parts[i] = decompress_bzip2_exact(w.finish());
        } catch (...) {
            parts[i].reset();
        }
        if (!parts[i]) failed.store(true, std::memory_order_relaxed);
    });
    if (failed.load()) return std::nullopt;

    std::size_t total = 0;
    for (const auto& p : parts) total += p->size();
    std::vector<std::uint8_t> out;
    out.reserve(total);
    for (auto& p : parts) {
        out.insert(out.end(), p->begin(), p->end());
        std::vector<std::uint8_t>().swap(*p);
    }
    return out;
}

}  // namespace

std::vector<std::uint8_t> deflate_raw(std::span<const std::uint8_t> input, int level) {
    return deflate_with_window(input, level, -15, "zlib raw deflateInit2 failed",
                               "zlib raw deflate failed");
}

std::vector<std::uint8_t> inflate_raw(
    std::span<const std::uint8_t> compressed,
    std::uint64_t expected_size) {
    ZInflateGuard g;
    if (inflateInit2(&g.strm, -15) != Z_OK) {
        throw ArchiverError::format("zlib raw inflateInit2 failed");
    }
    g.active = true;

    // The size hint comes from the archive, so it is trusted only as far as deflate's
    // maximum ratio (about 1032:1) allows; the output still grows past it if needed.
    std::uint64_t hint = 0;
    if (expected_size > 0) {
        const std::uint64_t ratio_cap =
            static_cast<std::uint64_t>(compressed.size()) * 1032U + 64U;
        hint = std::min<std::uint64_t>({expected_size, ratio_cap, std::uint64_t{1} << 30U});
    }
    OutWindow out(static_cast<std::size_t>(hint) + kChunkSize);

    std::size_t in_off = 0;
    int ret = Z_OK;

    while (ret != Z_STREAM_END) {
        if (g.strm.avail_in == 0 && in_off < compressed.size()) {
            const std::size_t avail = std::min<std::size_t>(compressed.size() - in_off, kChunkSize);
            g.strm.next_in =
                const_cast<Bytef*>(reinterpret_cast<const Bytef*>(compressed.data() + in_off));
            g.strm.avail_in = static_cast<uInt>(avail);
            in_off += avail;
        }
        g.strm.next_out = reinterpret_cast<Bytef*>(out.reserve(kChunkSize));
        g.strm.avail_out = static_cast<uInt>(kChunkSize);
        ret = inflate(&g.strm, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            throw ArchiverError::format("corrupt deflate stream");
        }
        const std::size_t produced = kChunkSize - g.strm.avail_out;
        out.commit(produced);
        if (ret != Z_STREAM_END && g.strm.avail_in == 0 && in_off >= compressed.size() &&
            produced == 0) {
            throw ArchiverError::format("truncated deflate stream");
        }
    }
    return out.take();
}

std::vector<std::uint8_t> compress_gzip_parallel(
    std::span<const std::uint8_t> input,
    int level,
    unsigned int num_threads) {
    if (num_threads <= 1 || input.size() <= kGzBlockSize) {
        return compress_gzip_single(input, level);
    }

    const std::size_t num_blocks = (input.size() + kGzBlockSize - 1) / kGzBlockSize;
    std::vector<std::future<std::vector<std::uint8_t>>> futures;
    futures.reserve(num_blocks);

    std::size_t offset = 0;
    while (offset < input.size()) {
        const std::size_t len = std::min<std::size_t>(kGzBlockSize, input.size() - offset);
        const auto block = input.subspan(offset, len);
        futures.push_back(std::async(std::launch::async, [block, level]() {
            return compress_gzip_single(block, level);
        }));
        offset += len;
    }

    std::vector<std::uint8_t> out;
    out.reserve(input.size() / 2 + 64 * num_blocks);
    for (auto& fut : futures) {
        auto part = fut.get();
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

std::vector<std::uint8_t> decompress_gzip(std::span<const std::uint8_t> compressed) {
    if (compressed.size() < 10 || compressed[0] != 0x1FU || compressed[1] != 0x8BU) {
        throw ArchiverError::format("not a valid gzip stream");
    }
    if (auto out = decompress_gzip_members_parallel(compressed)) return std::move(*out);
    return decompress_gzip_sequential(compressed);
}

std::vector<std::uint8_t> compress_bzip2(std::span<const std::uint8_t> input, int level) {
    const int block_size = std::clamp(level, 1, 9);
    if (auto out = compress_bzip2_parallel(input, block_size)) return std::move(*out);
    return compress_bzip2_sequential(input, block_size);
}

std::vector<std::uint8_t> decompress_bzip2(std::span<const std::uint8_t> compressed) {
    if (compressed.size() < 4 || compressed[0] != 'B' || compressed[1] != 'Z') {
        throw ArchiverError::format("not a valid bzip2 stream");
    }
    if (auto out = decompress_bzip2_parallel(compressed)) return std::move(*out);
    return decompress_bzip2_sequential(compressed);
}

std::vector<std::uint8_t> compress_zstd(
    std::span<const std::uint8_t> input,
    int level,
    unsigned int num_threads) {
    ZSTD_CCtx* cctx = ZSTD_createCCtx();
    if (cctx == nullptr) throw ArchiverError::format("ZSTD_createCCtx failed");
    auto guard = make_scope_guard([&]() noexcept { ZSTD_freeCCtx(cctx); });

    const int lvl = std::clamp(level, 1, 22);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, lvl);
    if (num_threads > 1) {
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_nbWorkers, static_cast<int>(num_threads));
    }

    const std::size_t bound = ZSTD_compressBound(input.size());
    std::vector<std::uint8_t> out(bound);
    const std::size_t written = ZSTD_compress2(cctx, out.data(), out.size(), input.data(), input.size());
    if (ZSTD_isError(written) != 0U) {
        throw ArchiverError::format(std::string("zstd compression failed: ") +
                                    ZSTD_getErrorName(written));
    }
    out.resize(written);
    return out;
}

std::vector<std::uint8_t> decompress_zstd(std::span<const std::uint8_t> compressed) {
    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    if (dctx == nullptr) throw ArchiverError::format("ZSTD_createDCtx failed");
    auto guard = make_scope_guard([&]() noexcept { ZSTD_freeDCtx(dctx); });

    const std::size_t window = ZSTD_DStreamOutSize();
    OutWindow out(window);
    ZSTD_inBuffer in_buf{compressed.data(), compressed.size(), 0};

    while (in_buf.pos < in_buf.size) {
        ZSTD_outBuffer out_buf{out.reserve(window), window, 0};
        const std::size_t ret = ZSTD_decompressStream(dctx, &out_buf, &in_buf);
        if (ZSTD_isError(ret) != 0U) {
            throw ArchiverError::format(std::string("zstd decompression failed: ") +
                                        ZSTD_getErrorName(ret));
        }
        out.commit(out_buf.pos);
    }
    return out.take();
}

std::vector<std::uint8_t> compress_stream(
    Format fmt,
    std::span<const std::uint8_t> input,
    int level,
    unsigned int num_threads) {
    switch (fmt) {
        case Format::Tar:
            return std::vector<std::uint8_t>(input.begin(), input.end());
        case Format::TarGz:
        case Format::Gz:
            return compress_gzip_parallel(input, level, num_threads);
        case Format::TarBz2:
        case Format::Bz2:
            return compress_bzip2(input, level);
        case Format::TarZst:
        case Format::Zst:
            return compress_zstd(input, level, num_threads);
        default:
            throw ArchiverError::unsupported(std::string("unsupported stream format: ") +
                                             std::string(label(fmt)));
    }
}

std::vector<std::uint8_t> decompress_stream(
    Format fmt,
    std::span<const std::uint8_t> compressed) {
    switch (fmt) {
        case Format::Tar:
            return std::vector<std::uint8_t>(compressed.begin(), compressed.end());
        case Format::TarGz:
        case Format::Gz:
            return decompress_gzip(compressed);
        case Format::TarBz2:
        case Format::Bz2:
            return decompress_bzip2(compressed);
        case Format::TarZst:
        case Format::Zst:
            return decompress_zstd(compressed);
        default:
            throw ArchiverError::unsupported(std::string("unsupported stream format: ") +
                                             std::string(label(fmt)));
    }
}

}  // namespace archiver::codecs
