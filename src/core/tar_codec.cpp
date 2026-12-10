#include "archiver/tar_codec.hpp"

#include "codecs.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace archiver::tar {

namespace {

constexpr std::size_t kBlockSize = 512;
// Largest value an 11-digit ustar octal field (size, mtime) can hold: 8^11 - 1.
constexpr std::uint64_t kMaxUstarOctal11 = 077777777777ULL;

// Writes `value` as width-1 octal digits plus NUL. Callers pass only values below
// 8^(width-1); every call site clamps or masks first (size, mtime, mode, checksum).
void write_octal(char* dst, std::size_t width, std::uint64_t value) noexcept {
    std::memset(dst, '0', width - 1);
    dst[width - 1] = '\0';
    std::size_t pos = width - 1;
    while (pos > 0 && value > 0) {
        --pos;
        dst[pos] = static_cast<char>('0' + (value & 7U));
        value >>= 3U;
    }
}

// Parses an octal or GNU base-256 numeric field. Returns nullopt when a base-256
// value does not fit in 64 bits, instead of silently keeping its low 64 bits.
[[nodiscard]] std::optional<std::uint64_t> parse_octal(const char* src, std::size_t width) noexcept {
    if (width > 0 && (static_cast<unsigned char>(src[0]) & 0x80U) != 0U) {
        std::uint64_t val = static_cast<unsigned char>(src[0]) & 0x7FU;
        for (std::size_t i = 1; i < width; ++i) {
            if (val > (std::numeric_limits<std::uint64_t>::max() >> 8U)) return std::nullopt;
            val = (val << 8U) | static_cast<unsigned char>(src[i]);
        }
        return val;
    }
    std::uint64_t val = 0;
    std::size_t i = 0;
    while (i < width && (src[i] == ' ' || src[i] == '\0')) ++i;
    while (i < width && src[i] >= '0' && src[i] <= '7') {
        val = (val << 3U) | static_cast<std::uint64_t>(src[i] - '0');
        ++i;
    }
    return val;
}

[[nodiscard]] std::string read_cstr(const char* src, std::size_t max_len) {
    std::size_t len = 0;
    while (len < max_len && src[len] != '\0') ++len;
    return std::string(src, len);
}

[[nodiscard]] bool is_zero_block(const std::array<char, kBlockSize>& blk) noexcept {
    for (char c : blk) {
        if (c != '\0') return false;
    }
    return true;
}

[[nodiscard]] bool verify_checksum(const std::array<char, kBlockSize>& blk) noexcept {
    const std::optional<std::uint64_t> parsed = parse_octal(blk.data() + 148, 8);
    if (!parsed.has_value()) return false;
    const std::uint64_t stored = *parsed;
    std::uint64_t unsigned_sum = 0;
    std::int64_t signed_sum = 0;
    for (std::size_t i = 0; i < kBlockSize; ++i) {
        const unsigned char b = (i >= 148 && i < 156) ? static_cast<unsigned char>(' ')
                                                      : static_cast<unsigned char>(blk[i]);
        unsigned_sum += b;
        signed_sum += static_cast<signed char>(b);
    }
    return stored == unsigned_sum ||
           (signed_sum >= 0 && stored == static_cast<std::uint64_t>(signed_sum));
}

[[nodiscard]] std::string make_pax_record(std::string_view key, std::string_view value) {
    const std::size_t body_len = 1 + key.size() + 1 + value.size() + 1;
    std::size_t total_len = body_len + 1;
    for (;;) {
        const std::string len_str = std::to_string(total_len);
        const std::size_t candidate = len_str.size() + body_len;
        if (candidate == total_len) {
            std::string rec;
            rec.reserve(total_len);
            rec.append(len_str);
            rec.push_back(' ');
            rec.append(key);
            rec.push_back('=');
            rec.append(value);
            rec.push_back('\n');
            return rec;
        }
        total_len = candidate;
    }
}

void parse_pax_records(
    std::string_view payload,
    std::optional<std::string>& out_path,
    std::optional<std::uint64_t>& out_size,
    std::optional<std::int64_t>& out_mtime) {
    // Record framing: "<len> <key>=<value>\n", where <len> counts the whole record.
    // Every accepted record satisfies prefix < len <= size - pos, so pos strictly
    // increases and never passes size: the loop terminates without wrapping.
    std::size_t pos = 0;
    while (pos < payload.size()) {
        const std::size_t sp = payload.find(' ', pos);
        if (sp == std::string_view::npos) break;
        std::size_t rec_len = 0;
        const auto [ptr, ec] = std::from_chars(payload.data() + pos, payload.data() + sp, rec_len);
        const std::size_t prefix = sp + 1 - pos;  // length digits plus the space; sp >= pos
        if (ec != std::errc{} || ptr != payload.data() + sp || rec_len <= prefix ||
            rec_len > payload.size() - pos || payload[pos + rec_len - 1] != '\n') {
            break;
        }

        const std::string_view rec = payload.substr(sp + 1, rec_len - prefix - 1);
        const std::size_t eq = rec.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view key = rec.substr(0, eq);
            const std::string_view val = rec.substr(eq + 1);
            if (key == "path") {
                out_path = std::string(val);
            } else if (key == "size") {
                std::uint64_t sz = 0;
                const auto [p2, ec2] = std::from_chars(val.data(), val.data() + val.size(), sz);
                if (ec2 == std::errc{} && p2 == val.data() + val.size()) out_size = sz;
            } else if (key == "mtime") {
                const std::size_t dot = val.find('.');
                const std::string_view secs_sv =
                    (dot == std::string_view::npos) ? val : val.substr(0, dot);
                std::int64_t mt = 0;
                const auto [p3, ec3] =
                    std::from_chars(secs_sv.data(), secs_sv.data() + secs_sv.size(), mt);
                if (ec3 == std::errc{}) out_mtime = mt;
            }
        }
        pos += rec_len;
    }
}

void write_zero_padding(std::ostream& out, std::uint64_t size) {
    const std::size_t rem = static_cast<std::size_t>(size % kBlockSize);
    if (rem != 0) {
        std::array<char, kBlockSize> zeros{};
        out.write(zeros.data(), static_cast<std::streamsize>(kBlockSize - rem));
    }
}

}  // namespace

LinkProbe probe_link(const std::filesystem::path& p) noexcept {
#if defined(_WIN32)
    const DWORD attrs = ::GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return LinkProbe::Missing;
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0U) return LinkProbe::Plain;
    // Symlinks, junctions and other name surrogates redirect the path; cloud-file
    // placeholders and dedup reparse points do not.
    WIN32_FIND_DATAW fd{};
    const HANDLE h = ::FindFirstFileW(p.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return LinkProbe::Link;
    ::FindClose(h);
    return IsReparseTagNameSurrogate(fd.dwReserved0) ? LinkProbe::Link : LinkProbe::Plain;
#else
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (ec || !std::filesystem::exists(st)) return LinkProbe::Missing;
    return std::filesystem::is_symlink(st) ? LinkProbe::Link : LinkProbe::Plain;
#endif
}

std::optional<std::filesystem::path> safe_join(
    const std::filesystem::path& dest_dir,
    std::string_view raw_entry_name) {
    if (raw_entry_name.empty()) return std::nullopt;
    if (raw_entry_name.find('\0') != std::string_view::npos) return std::nullopt;

    std::string normalized(raw_entry_name);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');

    if (normalized.front() == '/') return std::nullopt;
    if (normalized.size() >= 2 && normalized[1] == ':' &&
        ((normalized[0] >= 'A' && normalized[0] <= 'Z') ||
         (normalized[0] >= 'a' && normalized[0] <= 'z'))) {
        return std::nullopt;
    }

    std::filesystem::path out = dest_dir;
    std::size_t start = 0;
    bool has_component = false;
    bool probing = true;  // a missing prefix has no existing descendants to probe
    while (start <= normalized.size()) {
        const std::size_t slash = normalized.find('/', start);
        const std::string_view comp =
            (slash == std::string_view::npos)
                ? std::string_view(normalized).substr(start)
                : std::string_view(normalized).substr(start, slash - start);

        if (comp == "..") return std::nullopt;
        if (!comp.empty() && comp != ".") {
            if (comp.find(':') != std::string_view::npos) return std::nullopt;
            out /= utf8_to_path(comp);
            has_component = true;
            if (probing) {
                // An existing link below dest_dir would redirect the write elsewhere.
                const LinkProbe probe = probe_link(out);
                if (probe == LinkProbe::Link) return std::nullopt;
                probing = probe == LinkProbe::Plain;
            }
        }
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }

    if (!has_component) return std::nullopt;
    return out;
}

void TarWriter::write_ustar_block(
    std::string_view name,
    char typeflag,
    std::uint64_t size,
    std::int64_t mtime,
    std::uint32_t mode) {
    std::array<char, kBlockSize> hdr{};
    const std::size_t copy_len = std::min<std::size_t>(name.size(), 100);
    std::memcpy(hdr.data(), name.data(), copy_len);

    write_octal(hdr.data() + 100, 8, mode & 07777U);
    write_octal(hdr.data() + 108, 8, 0);
    write_octal(hdr.data() + 116, 8, 0);
    write_octal(hdr.data() + 124, 12, (size <= kMaxUstarOctal11) ? size : 0ULL);
    // Out-of-range values go to the PAX record (write_pax_header); never truncate digits.
    const bool mtime_fits =
        mtime >= 0 && static_cast<std::uint64_t>(mtime) <= kMaxUstarOctal11;
    write_octal(hdr.data() + 136, 12, mtime_fits ? static_cast<std::uint64_t>(mtime) : 0ULL);
    std::memset(hdr.data() + 148, ' ', 8);
    hdr[156] = typeflag;
    std::memcpy(hdr.data() + 257, "ustar", 6);
    hdr[263] = '0';
    hdr[264] = '0';

    std::uint64_t sum = 0;
    for (char c : hdr) sum += static_cast<unsigned char>(c);
    write_octal(hdr.data() + 148, 7, sum);
    hdr[155] = ' ';

    out_.write(hdr.data(), static_cast<std::streamsize>(kBlockSize));
    if (!out_) throw ArchiverError::io("failed to write TAR header");
}

void TarWriter::write_pax_header(std::string_view name, std::uint64_t size, std::int64_t mtime) {
    bool need_pax = (name.size() > 99) || (size > kMaxUstarOctal11) ||
                    (mtime > 0 && static_cast<std::uint64_t>(mtime) > kMaxUstarOctal11);
    if (!need_pax) {
        for (unsigned char c : name) {
            if (c >= 0x80U) {
                need_pax = true;
                break;
            }
        }
    }
    if (!need_pax) return;

    std::string pax;
    pax += make_pax_record("path", name);
    if (size > kMaxUstarOctal11) pax += make_pax_record("size", std::to_string(size));
    if (mtime > 0) pax += make_pax_record("mtime", std::to_string(mtime));

    write_ustar_block("PaxHeaders/entry", 'x', pax.size(), mtime, 0644);
    out_.write(pax.data(), static_cast<std::streamsize>(pax.size()));
    write_zero_padding(out_, pax.size());
    if (!out_) throw ArchiverError::io("failed to write PAX header");
}

void TarWriter::write_dir(std::string_view name, std::int64_t mtime, std::uint32_t mode) {
    std::string dir_name(name);
    if (!dir_name.empty() && dir_name.back() != '/') dir_name.push_back('/');
    write_pax_header(dir_name, 0, mtime);
    write_ustar_block(dir_name, '5', 0, mtime, mode);
}

void TarWriter::write_file(
    std::string_view name,
    std::span<const std::uint8_t> data,
    std::int64_t mtime,
    std::uint32_t mode) {
    write_pax_header(name, data.size(), mtime);
    write_ustar_block(name, '0', data.size(), mtime, mode);
    if (!data.empty()) {
        chunked_io::write(out_, reinterpret_cast<const char*>(data.data()), data.size());
        write_zero_padding(out_, data.size());
    }
    if (!out_) throw ArchiverError::io("failed to write TAR file data");
}

void TarWriter::write_file_stream(
    std::string_view name,
    std::istream& data_in,
    std::uint64_t size,
    std::int64_t mtime,
    std::uint32_t mode) {
    write_pax_header(name, size, mtime);
    write_ustar_block(name, '0', size, mtime, mode);

    std::vector<char> buf(64U * 1024U);
    std::uint64_t remaining = size;
    while (remaining > 0) {
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buf.size()));
        data_in.read(buf.data(), static_cast<std::streamsize>(chunk));
        const auto got = static_cast<std::size_t>(data_in.gcount());
        if (got == 0) throw ArchiverError::io("unexpected EOF while reading source file for TAR");
        out_.write(buf.data(), static_cast<std::streamsize>(got));
        if (!out_) throw ArchiverError::io("failed to write TAR stream data");
        remaining -= got;
    }
    write_zero_padding(out_, size);
}

void TarWriter::finish() {
    if (finished_) return;
    finished_ = true;
    std::array<char, kBlockSize * 2> trailer{};
    out_.write(trailer.data(), static_cast<std::streamsize>(trailer.size()));
    out_.flush();
    if (!out_) throw ArchiverError::io("failed to write TAR trailer");
}

void read_tar_stream(std::istream& in, const TarEntryCallback& on_entry, const Progress& p) {
    std::optional<std::string> pax_path;
    std::optional<std::uint64_t> pax_size;
    // Kept as a value and a flag: GCC 11 reports -Wmaybe-uninitialized for an optional
    // that is reset and read across iterations of the loop below.
    std::int64_t pax_mtime = 0;
    bool has_pax_mtime = false;
    std::optional<std::string> gnu_longname;

    std::array<char, kBlockSize> hdr{};
    std::vector<std::uint8_t> io_buf(64U * 1024U);

    while (true) {
        p.check_cancelled();
        in.read(hdr.data(), static_cast<std::streamsize>(kBlockSize));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got == 0) break;
        if (got < kBlockSize) throw ArchiverError::format("truncated TAR header");
        if (is_zero_block(hdr)) break;
        if (!verify_checksum(hdr)) throw ArchiverError::format("invalid TAR header checksum");

        const char typeflag = hdr[156];
        const std::optional<std::uint64_t> raw_size = parse_octal(hdr.data() + 124, 12);
        if (!raw_size.has_value()) throw ArchiverError::format("TAR size field out of range");
        // A PAX size describes the next file entry; extended and GNU long-name headers
        // always use their own ustar size field.
        const bool metadata = typeflag == 'x' || typeflag == 'g' || typeflag == 'L' ||
                              typeflag == 'K';
        const std::uint64_t entry_size = metadata ? *raw_size : pax_size.value_or(*raw_size);
        const std::uint64_t pad = (kBlockSize - (entry_size % kBlockSize)) % kBlockSize;

        auto skip_bytes = [&](std::uint64_t n) {
            while (n > 0) {
                const std::size_t chunk =
                    static_cast<std::size_t>(std::min<std::uint64_t>(n, io_buf.size()));
                in.read(reinterpret_cast<char*>(io_buf.data()),
                        static_cast<std::streamsize>(chunk));
                const auto r = static_cast<std::size_t>(in.gcount());
                if (r == 0) throw ArchiverError::format("unexpected EOF inside TAR entry");
                n -= r;
            }
        };

        if (typeflag == 'x' || typeflag == 'g') {
            if (entry_size > 16U * 1024U * 1024U) {
                throw ArchiverError::format("PAX header exceeds 16 MiB safety limit");
            }
            std::string pax_data(static_cast<std::size_t>(entry_size), '\0');
            if (entry_size > 0) {
                in.read(pax_data.data(), static_cast<std::streamsize>(entry_size));
                if (static_cast<std::size_t>(in.gcount()) != entry_size) {
                    throw ArchiverError::format("truncated PAX header");
                }
            }
            skip_bytes(pad);
            if (typeflag == 'x') {
                std::optional<std::int64_t> parsed_mtime;
                parse_pax_records(pax_data, pax_path, pax_size, parsed_mtime);
                if (parsed_mtime.has_value()) {
                    pax_mtime = parsed_mtime.value();
                    has_pax_mtime = true;
                }
            }
            continue;
        }

        if (typeflag == 'K') {  // GNU long link name: links are not materialized
            skip_bytes(entry_size);
            skip_bytes(pad);
            continue;
        }

        if (typeflag == 'L') {
            if (entry_size > 1024U * 1024U) {
                throw ArchiverError::format("GNU longname exceeds 1 MiB safety limit");
            }
            std::string longname(static_cast<std::size_t>(entry_size), '\0');
            if (entry_size > 0) {
                in.read(longname.data(), static_cast<std::streamsize>(entry_size));
                if (static_cast<std::size_t>(in.gcount()) != entry_size) {
                    throw ArchiverError::format("truncated GNU longname");
                }
            }
            skip_bytes(pad);
            while (!longname.empty() && longname.back() == '\0') longname.pop_back();
            gnu_longname = std::move(longname);
            continue;
        }

        std::string name;
        if (pax_path.has_value()) {
            name = *pax_path;
        } else if (gnu_longname.has_value()) {
            name = *gnu_longname;
        } else {
            const std::string base = read_cstr(hdr.data(), 100);
            const std::string prefix = read_cstr(hdr.data() + 345, 155);
            name = prefix.empty() ? base : (prefix + "/" + base);
        }

        TarHeader th{};
        th.name = std::move(name);
        th.size = entry_size;
        const std::uint64_t raw_mtime = parse_octal(hdr.data() + 136, 12).value_or(0);
        th.mtime = raw_mtime <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                       ? static_cast<std::int64_t>(raw_mtime)
                       : 0;
        if (has_pax_mtime) th.mtime = pax_mtime;
        // Only the permission bits survive TarWriter (mode & 07777), so narrowing is benign.
        th.mode = static_cast<std::uint32_t>(parse_octal(hdr.data() + 100, 8).value_or(0644));
        th.is_dir = (typeflag == '5') || (!th.name.empty() && th.name.back() == '/');

        pax_path.reset();
        pax_size.reset();
        has_pax_mtime = false;
        gnu_longname.reset();

        bool consumed = false;
        const auto read_data = [&](const std::function<void(std::span<const std::uint8_t>)>& sink) {
            consumed = true;
            std::uint64_t rem = entry_size;
            while (rem > 0) {
                p.check_cancelled();
                const std::size_t chunk =
                    static_cast<std::size_t>(std::min<std::uint64_t>(rem, io_buf.size()));
                in.read(reinterpret_cast<char*>(io_buf.data()),
                        static_cast<std::streamsize>(chunk));
                const auto r = static_cast<std::size_t>(in.gcount());
                if (r == 0) throw ArchiverError::format("truncated TAR entry payload");
                sink(std::span<const std::uint8_t>(io_buf.data(), r));
                rem -= r;
            }
            skip_bytes(pad);
        };

        const bool keep_going = on_entry(th, read_data);
        if (!consumed) {
            // Two calls: entry_size + pad can exceed UINT64_MAX (entry_size = 2^64 - 1).
            skip_bytes(entry_size);
            skip_bytes(pad);
        }
        if (!keep_going) break;
    }
}

}  // namespace archiver::tar
