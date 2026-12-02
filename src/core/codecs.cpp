#include "codecs.hpp"

#include <bzlib.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cstring>
#include <future>
#include <thread>
#include <vector>

namespace archiver::codecs {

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

[[nodiscard]] std::vector<std::uint8_t> compress_gzip_single(
    std::span<const std::uint8_t> input,
    int level) {
    ZDeflateGuard g;
    const int lvl = std::clamp(level, 0, 9);
    if (deflateInit2(&g.strm, lvl, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw ArchiverError::format("zlib gzip deflateInit2 failed");
    }
    g.active = true;

    std::vector<std::uint8_t> out;
    out.reserve(input.size() / 2 + 64);

    std::size_t in_off = 0;
    std::vector<std::uint8_t> tmp(kChunkSize);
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
            g.strm.next_out = reinterpret_cast<Bytef*>(tmp.data());
            g.strm.avail_out = static_cast<uInt>(tmp.size());
            ret = deflate(&g.strm, flush);
            if (ret == Z_STREAM_ERROR) throw ArchiverError::format("zlib gzip deflate error");
            const std::size_t produced = tmp.size() - g.strm.avail_out;
            out.insert(out.end(), tmp.data(), tmp.data() + produced);
        } while (g.strm.avail_out == 0);
    } while (ret != Z_STREAM_END);

    return out;
}

}  // namespace

std::vector<std::uint8_t> deflate_raw(std::span<const std::uint8_t> input, int level) {
    ZDeflateGuard g;
    const int lvl = std::clamp(level, 0, 9);
    if (deflateInit2(&g.strm, lvl, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw ArchiverError::format("zlib raw deflateInit2 failed");
    }
    g.active = true;

    std::vector<std::uint8_t> out;
    out.reserve(input.size() / 2 + 32);
    std::size_t in_off = 0;
    std::vector<std::uint8_t> tmp(kChunkSize);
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
            g.strm.next_out = reinterpret_cast<Bytef*>(tmp.data());
            g.strm.avail_out = static_cast<uInt>(tmp.size());
            ret = deflate(&g.strm, flush);
            if (ret == Z_STREAM_ERROR) throw ArchiverError::format("zlib raw deflate failed");
            const std::size_t produced = tmp.size() - g.strm.avail_out;
            out.insert(out.end(), tmp.data(), tmp.data() + produced);
        } while (g.strm.avail_out == 0);
    } while (ret != Z_STREAM_END);

    return out;
}

std::vector<std::uint8_t> inflate_raw(
    std::span<const std::uint8_t> compressed,
    std::uint64_t expected_size) {
    ZInflateGuard g;
    if (inflateInit2(&g.strm, -15) != Z_OK) {
        throw ArchiverError::format("zlib raw inflateInit2 failed");
    }
    g.active = true;

    std::vector<std::uint8_t> out;
    if (expected_size > 0 && expected_size <= 64U * 1024U * 1024U) {
        out.reserve(static_cast<std::size_t>(expected_size));
    }

    std::size_t in_off = 0;
    std::vector<std::uint8_t> tmp(kChunkSize);
    int ret = Z_OK;

    while (ret != Z_STREAM_END) {
        if (g.strm.avail_in == 0 && in_off < compressed.size()) {
            const std::size_t avail = std::min<std::size_t>(compressed.size() - in_off, kChunkSize);
            g.strm.next_in =
                const_cast<Bytef*>(reinterpret_cast<const Bytef*>(compressed.data() + in_off));
            g.strm.avail_in = static_cast<uInt>(avail);
            in_off += avail;
        }
        g.strm.next_out = reinterpret_cast<Bytef*>(tmp.data());
        g.strm.avail_out = static_cast<uInt>(tmp.size());
        ret = inflate(&g.strm, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            throw ArchiverError::format("corrupt deflate stream");
        }
        const std::size_t produced = tmp.size() - g.strm.avail_out;
        out.insert(out.end(), tmp.data(), tmp.data() + produced);
        if (ret != Z_STREAM_END && g.strm.avail_in == 0 && in_off >= compressed.size() &&
            produced == 0) {
            throw ArchiverError::format("truncated deflate stream");
        }
    }
    return out;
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

    ZInflateGuard g;
    if (inflateInit2(&g.strm, 15 + 16) != Z_OK) {
        throw ArchiverError::format("zlib gzip inflateInit2 failed");
    }
    g.active = true;

    std::vector<std::uint8_t> out;
    std::vector<std::uint8_t> tmp(kChunkSize);
    std::size_t in_off = 0;

    while (in_off < compressed.size()) {
        const std::size_t avail = std::min<std::size_t>(compressed.size() - in_off, kChunkSize);
        g.strm.next_in =
            const_cast<Bytef*>(reinterpret_cast<const Bytef*>(compressed.data() + in_off));
        g.strm.avail_in = static_cast<uInt>(avail);
        in_off += avail;

        while (g.strm.avail_in > 0) {
            g.strm.next_out = reinterpret_cast<Bytef*>(tmp.data());
            g.strm.avail_out = static_cast<uInt>(tmp.size());
            const int ret = inflate(&g.strm, Z_NO_FLUSH);
            const std::size_t produced = tmp.size() - g.strm.avail_out;
            out.insert(out.end(), tmp.data(), tmp.data() + produced);

            if (ret == Z_STREAM_END) {
                if (g.strm.avail_in > 0 || in_off < compressed.size()) {
                    if (inflateReset(&g.strm) != Z_OK) {
                        throw ArchiverError::format("zlib gzip inflateReset failed");
                    }
                } else {
                    return out;
                }
            } else if (ret != Z_OK) {
                throw ArchiverError::format("corrupt gzip stream");
            }
        }
    }

    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        g.strm.next_out = reinterpret_cast<Bytef*>(tmp.data());
        g.strm.avail_out = static_cast<uInt>(tmp.size());
        ret = inflate(&g.strm, Z_FINISH);
        const std::size_t produced = tmp.size() - g.strm.avail_out;
        out.insert(out.end(), tmp.data(), tmp.data() + produced);
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
            throw ArchiverError::format("corrupt gzip trailer");
        }
        if (ret == Z_BUF_ERROR && produced == 0) {
            throw ArchiverError::format("truncated gzip stream");
        }
    }
    return out;
}

std::vector<std::uint8_t> compress_bzip2(std::span<const std::uint8_t> input, int level) {
    bz_stream strm{};
    const int block_size = std::clamp(level, 1, 9);
    if (BZ2_bzCompressInit(&strm, block_size, 0, 30) != BZ_OK) {
        throw ArchiverError::format("bzip2 BZ2_bzCompressInit failed");
    }
    auto guard = make_scope_guard([&]() noexcept { BZ2_bzCompressEnd(&strm); });

    std::vector<std::uint8_t> out;
    out.reserve(input.size() / 2 + 64);
    std::vector<char> tmp(kChunkSize);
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
            strm.next_out = tmp.data();
            strm.avail_out = static_cast<unsigned int>(tmp.size());
            ret = BZ2_bzCompress(&strm, action);
            if (ret != BZ_RUN_OK && ret != BZ_FINISH_OK && ret != BZ_STREAM_END) {
                throw ArchiverError::format("bzip2 compression failed");
            }
            const std::size_t produced = tmp.size() - strm.avail_out;
            out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(tmp.data()),
                       reinterpret_cast<const std::uint8_t*>(tmp.data()) + produced);
        } while (strm.avail_out == 0);
    } while (ret != BZ_STREAM_END);

    return out;
}

std::vector<std::uint8_t> decompress_bzip2(std::span<const std::uint8_t> compressed) {
    if (compressed.size() < 4 || compressed[0] != 'B' || compressed[1] != 'Z') {
        throw ArchiverError::format("not a valid bzip2 stream");
    }
    bz_stream strm{};
    if (BZ2_bzDecompressInit(&strm, 0, 0) != BZ_OK) {
        throw ArchiverError::format("bzip2 BZ2_bzDecompressInit failed");
    }
    auto guard = make_scope_guard([&]() noexcept { BZ2_bzDecompressEnd(&strm); });

    std::vector<std::uint8_t> out;
    std::vector<char> tmp(kChunkSize);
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
        strm.next_out = tmp.data();
        strm.avail_out = static_cast<unsigned int>(tmp.size());
        ret = BZ2_bzDecompress(&strm);
        if (ret != BZ_OK && ret != BZ_STREAM_END) {
            throw ArchiverError::format("corrupt bzip2 stream");
        }
        const std::size_t produced = tmp.size() - strm.avail_out;
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(tmp.data()),
                   reinterpret_cast<const std::uint8_t*>(tmp.data()) + produced);
        if (ret != BZ_STREAM_END && strm.avail_in == 0 && in_off >= compressed.size() &&
            produced == 0) {
            throw ArchiverError::format("truncated bzip2 stream");
        }
    }
    return out;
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

    std::vector<std::uint8_t> out;
    std::vector<std::uint8_t> tmp(ZSTD_DStreamOutSize());
    ZSTD_inBuffer in_buf{compressed.data(), compressed.size(), 0};

    while (in_buf.pos < in_buf.size) {
        ZSTD_outBuffer out_buf{tmp.data(), tmp.size(), 0};
        const std::size_t ret = ZSTD_decompressStream(dctx, &out_buf, &in_buf);
        if (ZSTD_isError(ret) != 0U) {
            throw ArchiverError::format(std::string("zstd decompression failed: ") +
                                        ZSTD_getErrorName(ret));
        }
        out.insert(out.end(), tmp.data(), tmp.data() + out_buf.pos);
    }
    return out;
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
