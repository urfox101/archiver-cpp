#include "zip_codec.hpp"

#include "archiver/archive_ops.hpp"
#include "archiver/crypto.hpp"
#include "archiver/tar_codec.hpp"
#include "codecs.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <limits>
#include <unordered_set>

namespace archiver::zip {

namespace {

namespace fs = std::filesystem;

constexpr std::uint32_t kSigLocalHeader = 0x04034B50U;
constexpr std::uint32_t kSigCentralDir = 0x02014B50U;
constexpr std::uint32_t kSigEocd = 0x06054B50U;
constexpr std::uint16_t kMethodStore = 0;
constexpr std::uint16_t kMethodDeflate = 8;
constexpr std::uint16_t kMethodWinZipAes = 99;
constexpr std::uint16_t kFlagEncrypted = 0x0001U;
constexpr std::uint16_t kFlagUtf8 = 0x0800U;
constexpr std::uint16_t kExtraWinZipAes = 0x9901U;
constexpr std::uint16_t kExtraZip64 = 0x0001U;
constexpr std::uint32_t kSigZip64End = 0x06064B50U;
constexpr std::uint32_t kSigZip64EndLocator = 0x07064B50U;
constexpr std::size_t kZip64EndRecordsSize = 56 + 20;
constexpr std::size_t kEocdSize = 22;
constexpr std::size_t kMaxZipCommentSize = 65535;
constexpr std::size_t kCentralHeaderSize = 46;
constexpr std::size_t kLocalHeaderSize = 30;

[[nodiscard]] constexpr bool contains_range(
    std::uint64_t file_size, std::uint64_t offset, std::uint64_t length) noexcept {
    return offset <= file_size && length <= file_size - offset;
}

[[nodiscard]] std::uint16_t rd_u16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8U);
}

[[nodiscard]] std::uint32_t rd_u32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
           (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

[[nodiscard]] std::uint64_t rd_u64(const std::uint8_t* p) noexcept {
    return static_cast<std::uint64_t>(rd_u32(p)) |
           (static_cast<std::uint64_t>(rd_u32(p + 4)) << 32U);
}

void wr_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
}

void wr_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
}

void wr_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    wr_u32(out, static_cast<std::uint32_t>(v & 0xFFFFFFFFU));
    wr_u32(out, static_cast<std::uint32_t>(v >> 32));
}

[[nodiscard]] std::pair<std::uint16_t, std::uint16_t> unix_to_dos_time(std::time_t t) noexcept {
    std::tm tm_val{};
#if defined(_WIN32)
    localtime_s(&tm_val, &t);
#else
    localtime_r(&t, &tm_val);
#endif
    const int year = std::clamp(tm_val.tm_year + 1900, 1980, 2107);
    const auto dos_date = static_cast<std::uint16_t>(((year - 1980) << 9) |
                                                     ((tm_val.tm_mon + 1) << 5) | tm_val.tm_mday);
    const auto dos_time = static_cast<std::uint16_t>((tm_val.tm_hour << 11) |
                                                     (tm_val.tm_min << 5) | (tm_val.tm_sec / 2));
    return {dos_time, dos_date};
}

[[nodiscard]] std::int64_t dos_to_unix_time(std::uint16_t dos_time, std::uint16_t dos_date) noexcept {
    if (dos_date == 0 && dos_time == 0) return 0;
    std::tm tm_val{};
    tm_val.tm_year = ((dos_date >> 9U) & 0x7FU) + 80;
    tm_val.tm_mon = static_cast<int>((dos_date >> 5U) & 0x0FU) - 1;
    tm_val.tm_mday = static_cast<int>(dos_date & 0x1FU);
    tm_val.tm_hour = static_cast<int>((dos_time >> 11U) & 0x1FU);
    tm_val.tm_min = static_cast<int>((dos_time >> 5U) & 0x3FU);
    tm_val.tm_sec = static_cast<int>((dos_time & 0x1FU) * 2U);
    tm_val.tm_isdst = -1;
    const std::time_t tt = std::mktime(&tm_val);
    return tt == static_cast<std::time_t>(-1) ? 0 : static_cast<std::int64_t>(tt);
}

[[nodiscard]] std::ifstream open_binary_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw ArchiverError::io("cannot open file: " + path_to_utf8(path));
    return input;
}

[[nodiscard]] std::uint64_t binary_file_size(std::ifstream& input, const fs::path& path) {
    const std::streamoff size = input.tellg();
    if (size < 0) throw ArchiverError::io("cannot determine file size: " + path_to_utf8(path));
    return static_cast<std::uint64_t>(size);
}

[[nodiscard]] std::vector<std::uint8_t> read_file_range(
    std::ifstream& input, const fs::path& path, std::uint64_t offset, std::size_t length) {
    std::vector<std::uint8_t> buf(length);
    if (!buf.empty()) {
        input.seekg(static_cast<std::streamoff>(offset));
        input.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(length));
        if (!input) throw ArchiverError::io("failed reading file: " + path_to_utf8(path));
    }
    return buf;
}

[[nodiscard]] std::vector<std::uint8_t> read_all_bytes(const fs::path& path) {
    auto input = open_binary_file(path);
    const auto size = binary_file_size(input, path);
    if (size > std::numeric_limits<std::size_t>::max()) {
        throw ArchiverError::io("file too large to load: " + path_to_utf8(path));
    }
    return read_file_range(input, path, 0, static_cast<std::size_t>(size));
}

void write_all_bytes_atomic(const fs::path& dst, std::span<const std::uint8_t> data) {
    const fs::path parent = dst.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        fs::create_directories(parent, ec);
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp =
        dst.parent_path() / utf8_to_path(".archiver-zip-" + std::to_string(now) + ".tmp");
    auto cleanup = make_scope_guard([&]() noexcept {
        std::error_code ec;
        fs::remove(tmp, ec);
    });
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) throw ArchiverError::io("cannot create temp file: " + path_to_utf8(tmp));
        if (!data.empty()) {
            ofs.write(reinterpret_cast<const char*>(data.data()),
                      static_cast<std::streamsize>(data.size()));
        }
        ofs.flush();
        if (!ofs) throw ArchiverError::io("failed writing temp file: " + path_to_utf8(tmp));
    }
    std::error_code ec;
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(dst, ec);
        ec.clear();
        fs::rename(tmp, dst, ec);
        if (ec) throw ArchiverError::io("failed replacing archive: " + ec.message());
    }
    cleanup.dismiss();
}

struct CdRecord {
    std::string name{};
    std::uint16_t flags{0};
    std::uint16_t method{0};
    std::uint16_t dos_time{0};
    std::uint16_t dos_date{0};
    std::uint32_t crc32{0};
    std::uint64_t comp_size{0};
    std::uint64_t uncomp_size{0};
    std::uint64_t local_offset{0};
    std::uint32_t ext_attrs{0};
    std::vector<std::uint8_t> extra{};
    bool is_aes{false};
    std::uint16_t aes_actual_method{0};
    std::uint8_t aes_strength{3};
    std::uint16_t aes_version{2};
};

struct ZipDirectory {
    std::vector<CdRecord> records{};
    std::string comment{};
};

struct ParsedZip {
    std::vector<std::uint8_t> raw{};
    ZipDirectory directory{};
};

[[nodiscard]] std::size_t find_eocd(std::span<const std::uint8_t> tail) {
    for (std::size_t pos = tail.size() - kEocdSize;; --pos) {
        if (rd_u32(tail.data() + pos) == kSigEocd &&
            rd_u16(tail.data() + pos + 20) == tail.size() - pos - kEocdSize) {
            return pos;
        }
        if (pos == 0) break;
    }
    throw ArchiverError::format("ZIP end-of-central-directory record not found");
}

[[nodiscard]] std::vector<CdRecord> parse_central_records(
    std::span<const std::uint8_t> directory, std::uint16_t entry_count) {
    std::vector<CdRecord> records;
    records.reserve(std::min<std::size_t>(entry_count, directory.size() / kCentralHeaderSize));
    std::size_t pos = 0;
    while (pos < directory.size()) {
        const std::size_t remaining = directory.size() - pos;
        if (remaining < kCentralHeaderSize || rd_u32(directory.data() + pos) != kSigCentralDir) {
            throw ArchiverError::format("corrupt ZIP central directory header");
        }
        const std::uint8_t* h = directory.data() + pos;
        CdRecord rec{};
        rec.flags = rd_u16(h + 8);
        rec.method = rd_u16(h + 10);
        rec.dos_time = rd_u16(h + 12);
        rec.dos_date = rd_u16(h + 14);
        rec.crc32 = rd_u32(h + 16);
        rec.comp_size = rd_u32(h + 20);
        rec.uncomp_size = rd_u32(h + 24);
        const std::uint16_t name_len = rd_u16(h + 28);
        const std::uint16_t extra_len = rd_u16(h + 30);
        const std::uint16_t cmt_len = rd_u16(h + 32);
        rec.ext_attrs = rd_u32(h + 38);
        rec.local_offset = rd_u32(h + 42);

        const std::size_t record_size = kCentralHeaderSize + name_len + extra_len + cmt_len;
        if (record_size > remaining) {
            throw ArchiverError::format("truncated ZIP central directory record");
        }
        rec.name.assign(reinterpret_cast<const char*>(h + kCentralHeaderSize), name_len);
        const std::uint8_t* extra_ptr = h + kCentralHeaderSize + name_len;
        rec.extra.assign(extra_ptr, extra_ptr + extra_len);

        std::size_t epos = 0;
        while (epos + 4 <= extra_len) {
            const std::uint16_t eid = rd_u16(extra_ptr + epos);
            const std::uint16_t esz = rd_u16(extra_ptr + epos + 2);
            epos += 4;
            if (epos + esz > extra_len) break;
            if (eid == kExtraZip64) {
                std::size_t zoff = 0;
                if (rec.uncomp_size == 0xFFFFFFFFU && zoff + 8 <= esz) {
                    rec.uncomp_size = rd_u64(extra_ptr + epos + zoff);
                    zoff += 8;
                }
                if (rec.comp_size == 0xFFFFFFFFU && zoff + 8 <= esz) {
                    rec.comp_size = rd_u64(extra_ptr + epos + zoff);
                    zoff += 8;
                }
                if (rec.local_offset == 0xFFFFFFFFU && zoff + 8 <= esz) {
                    rec.local_offset = rd_u64(extra_ptr + epos + zoff);
                }
            } else if (eid == kExtraWinZipAes && esz >= 7) {
                rec.is_aes = true;
                rec.aes_version = rd_u16(extra_ptr + epos);
                rec.aes_strength = extra_ptr[epos + 4];
                rec.aes_actual_method = rd_u16(extra_ptr + epos + 5);
            }
            epos += esz;
        }
        records.push_back(std::move(rec));
        pos += record_size;
    }
    return records;
}

template <class ReadAt>
[[nodiscard]] ZipDirectory parse_zip_directory(std::uint64_t file_size, const ReadAt& read_at) {
    if (file_size < kEocdSize) {
        throw ArchiverError::format("not a valid ZIP archive (file too small)");
    }
    const auto tail_size = static_cast<std::size_t>(
        std::min<std::uint64_t>(file_size, kEocdSize + kMaxZipCommentSize));
    const std::uint64_t tail_offset = file_size - tail_size;
    const auto tail_bytes = read_at(tail_offset, tail_size);
    const std::span<const std::uint8_t> tail{tail_bytes};
    const std::uint8_t* eocd = tail.data() + find_eocd(tail);
    const std::uint16_t entry_count = rd_u16(eocd + 10);
    const std::uint32_t cd_size = rd_u32(eocd + 12);
    const std::uint32_t cd_offset = rd_u32(eocd + 16);
    if (!contains_range(file_size, cd_offset, cd_size)) {
        throw ArchiverError::format("ZIP central directory out of bounds");
    }

    // Data written in front of an archive without rewriting its offsets (a self-extractor
    // stub, for instance) leaves every stored offset short by the same amount. The central
    // directory normally ends where the end record starts, so a gap there is that amount,
    // provided the directory signature is found at the shifted position and not at the
    // stored one (a ZIP64 end record also sits in that gap, with the directory in place).
    const std::uint64_t eocd_offset = tail_offset + static_cast<std::uint64_t>(eocd - tail.data());
    const std::uint64_t cd_end = static_cast<std::uint64_t>(cd_offset) + cd_size;
    std::uint64_t base = 0;
    if (cd_size >= 4 && cd_end < eocd_offset) {
        const auto directory_starts_at = [&](std::uint64_t offset) {
            if (!contains_range(file_size, offset, 4)) return false;
            const auto signature = read_at(offset, 4);
            return rd_u32(signature.data()) == kSigCentralDir;
        };
        const std::uint64_t shift = eocd_offset - cd_end;
        if (!directory_starts_at(cd_offset) && directory_starts_at(cd_offset + shift)) base = shift;
    }
    const std::uint64_t cd_start = cd_offset + base;

    ZipDirectory result;
    result.comment.assign(reinterpret_cast<const char*>(eocd + kEocdSize), rd_u16(eocd + 20));
    if (cd_start >= tail_offset) {
        result.records = parse_central_records(
            tail.subspan(static_cast<std::size_t>(cd_start - tail_offset), cd_size), entry_count);
    } else {
        result.records = parse_central_records(read_at(cd_start, cd_size), entry_count);
    }
    if (base != 0) {
        for (auto& rec : result.records) {
            if (rec.local_offset > file_size) {
                throw ArchiverError::format("ZIP local header offset out of bounds");
            }
            rec.local_offset += base;
        }
    }
    return result;
}

[[nodiscard]] ZipDirectory read_zip_directory(const fs::path& archive) {
    auto input = open_binary_file(archive);
    return parse_zip_directory(
        binary_file_size(input, archive),
        [&](std::uint64_t offset, std::size_t length) {
            return read_file_range(input, archive, offset, length);
        });
}

[[nodiscard]] ParsedZip parse_zip(const fs::path& archive) {
    auto raw = read_all_bytes(archive);
    const std::span<const std::uint8_t> bytes{raw};
    auto directory = parse_zip_directory(
        bytes.size(), [bytes](std::uint64_t offset, std::size_t length) {
            return bytes.subspan(static_cast<std::size_t>(offset), length);
        });
    return {std::move(raw), std::move(directory)};
}

// Offset and length of an entry's stored bytes, after the same checks whether the
// archive is in memory or read piecewise from disk.
template <class ReadAt>
[[nodiscard]] std::pair<std::uint64_t, std::uint64_t> locate_payload(
    std::uint64_t file_size, const ReadAt& read_at, const CdRecord& rec) {
    if (!contains_range(file_size, rec.local_offset, kLocalHeaderSize)) {
        throw ArchiverError::format("ZIP local header offset out of bounds");
    }
    const auto header = read_at(rec.local_offset, kLocalHeaderSize);
    const std::uint8_t* lh = header.data();
    if (rd_u32(lh) != kSigLocalHeader) {
        throw ArchiverError::format("invalid ZIP local file header signature");
    }
    const std::uint16_t lname_len = rd_u16(lh + 26);
    const std::uint16_t lextra_len = rd_u16(lh + 28);
    const std::uint64_t fields_offset = rec.local_offset + kLocalHeaderSize;
    const std::uint64_t fields_size = static_cast<std::uint64_t>(lname_len) + lextra_len;
    if (!contains_range(file_size, fields_offset, fields_size) ||
        !contains_range(file_size, fields_offset + fields_size, rec.comp_size)) {
        throw ArchiverError::format("ZIP entry payload out of bounds");
    }
    return {fields_offset + fields_size, rec.comp_size};
}

[[nodiscard]] std::span<const std::uint8_t> get_raw_payload(
    const std::vector<std::uint8_t>& raw,
    const CdRecord& rec) {
    const std::span<const std::uint8_t> bytes{raw};
    const auto [offset, length] = locate_payload(
        raw.size(),
        [bytes](std::uint64_t o, std::size_t n) { return bytes.subspan(static_cast<std::size_t>(o), n); },
        rec);
    return bytes.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(length));
}

[[nodiscard]] std::vector<std::uint8_t> decode_payload(
    std::span<const std::uint8_t> payload,
    const CdRecord& rec,
    const std::optional<std::string>& password) {
    const bool encrypted = (rec.flags & kFlagEncrypted) != 0U || rec.method == kMethodWinZipAes;

    std::vector<std::uint8_t> compressed_buf;
    std::span<const std::uint8_t> compressed_view = payload;
    std::uint16_t actual_method = rec.method;

    if (encrypted) {
        if (!password.has_value() || password->empty()) {
            throw ArchiverError::password("password required for encrypted ZIP entry: " + rec.name);
        }
        if (rec.method != kMethodWinZipAes || !rec.is_aes || rec.aes_strength != 3) {
            throw ArchiverError::unsupported(
                "only WinZip AES-256 encryption is supported for ZIP entry: " + rec.name);
        }
        constexpr std::size_t kMinAesSize =
            crypto::kWinZipAes256SaltSize + crypto::kWinZipPasswordVerifySize +
            crypto::kWinZipAuthCodeSize;
        if (payload.size() < kMinAesSize) {
            throw ArchiverError::format("truncated WinZip AES-256 payload");
        }
        const auto salt_span = std::as_bytes(payload.subspan(0, crypto::kWinZipAes256SaltSize));
        const auto pv_span = std::as_bytes(
            payload.subspan(crypto::kWinZipAes256SaltSize, crypto::kWinZipPasswordVerifySize));
        const std::size_t cipher_off =
            crypto::kWinZipAes256SaltSize + crypto::kWinZipPasswordVerifySize;
        const std::size_t cipher_len = payload.size() - kMinAesSize;
        const auto cipher_span = std::as_bytes(payload.subspan(cipher_off, cipher_len));
        const auto mac_span =
            std::as_bytes(payload.subspan(cipher_off + cipher_len, crypto::kWinZipAuthCodeSize));

        const std::span<const std::byte> pw_bytes(
            reinterpret_cast<const std::byte*>(password->data()), password->size());
        const auto keys = crypto::derive_winzip_aes256_keys(pw_bytes, salt_span);

        if (!crypto::constant_time_equal(keys.password_verify, pv_span)) {
            throw ArchiverError::password("wrong password for ZIP entry: " + rec.name);
        }

        const auto full_mac = crypto::hmac_sha1(keys.hmac_key, cipher_span);
        if (!crypto::constant_time_equal(
                std::span<const std::byte>(full_mac).first<crypto::kWinZipAuthCodeSize>(),
                mac_span)) {
            throw ArchiverError::format("WinZip AES-256 authentication tag mismatch");
        }

        compressed_buf.resize(cipher_len);
        if (cipher_len > 0) {
            crypto::Aes256Ctr ctr(keys.aes_key);
            ctr.process(cipher_span, std::as_writable_bytes(std::span{compressed_buf}));
        }
        compressed_view = compressed_buf;
        actual_method = rec.aes_actual_method;
    }

    std::vector<std::uint8_t> plain;
    if (actual_method == kMethodStore) {
        plain.assign(compressed_view.begin(), compressed_view.end());
    } else if (actual_method == kMethodDeflate) {
        plain = codecs::inflate_raw(compressed_view, rec.uncomp_size);
    } else {
        throw ArchiverError::unsupported("unsupported ZIP compression method: " +
                                         std::to_string(actual_method));
    }

    if (!(encrypted && rec.is_aes && rec.aes_version == 2)) {
        const std::uint32_t actual_crc = codecs::crc32_fast(plain);
        if (actual_crc != rec.crc32) {
            throw ArchiverError::format("ZIP CRC32 mismatch for entry: " + rec.name);
        }
    }
    return plain;
}

[[nodiscard]] std::vector<std::uint8_t> decode_entry_payload(
    const std::vector<std::uint8_t>& raw,
    const CdRecord& rec,
    const std::optional<std::string>& password) {
    return decode_payload(get_raw_payload(raw, rec), rec, password);
}

struct RawZipEntry {
    std::string name{};
    std::uint16_t flags{kFlagUtf8};
    std::uint16_t method{kMethodDeflate};
    std::uint16_t dos_time{0};
    std::uint16_t dos_date{0};
    std::uint32_t crc32{0};
    std::uint64_t uncomp_size{0};
    std::uint32_t ext_attrs{0};
    std::vector<std::uint8_t> extra{};
    std::vector<std::uint8_t> payload{};
    // Set for entries carried over from the archive being rewritten: their compressed
    // bytes are written straight from the loaded archive instead of being copied first.
    std::optional<std::span<const std::uint8_t>> borrowed_payload{};

    [[nodiscard]] std::span<const std::uint8_t> payload_bytes() const noexcept {
        return borrowed_payload ? *borrowed_payload : std::span<const std::uint8_t>(payload);
    }
};

[[nodiscard]] RawZipEntry make_file_entry(
    const std::string& arc_name,
    std::span<const std::uint8_t> plain,
    std::time_t mtime,
    int level,
    const std::optional<std::string>& password) {
    RawZipEntry e{};
    e.name = arc_name;
    const auto [dt, dd] = unix_to_dos_time(mtime);
    e.dos_time = dt;
    e.dos_date = dd;
    e.uncomp_size = plain.size();
    e.crc32 = codecs::crc32_fast(plain);

    std::uint16_t inner_method = (level == 0 || plain.empty()) ? kMethodStore : kMethodDeflate;
    std::vector<std::uint8_t> compressed =
        (inner_method == kMethodStore)
            ? std::vector<std::uint8_t>(plain.begin(), plain.end())
            : codecs::deflate_raw(plain, level);

    if (inner_method == kMethodDeflate && compressed.size() >= plain.size()) {
        inner_method = kMethodStore;
        compressed.assign(plain.begin(), plain.end());
    }

    if (password.has_value() && !password->empty()) {
        e.flags = kFlagUtf8 | kFlagEncrypted;
        e.method = kMethodWinZipAes;
        e.crc32 = 0;

        wr_u16(e.extra, kExtraWinZipAes);
        wr_u16(e.extra, 7);
        wr_u16(e.extra, 2);
        e.extra.push_back('A');
        e.extra.push_back('E');
        e.extra.push_back(3);
        wr_u16(e.extra, inner_method);

        std::array<std::byte, crypto::kWinZipAes256SaltSize> salt{};
        crypto::random_bytes(salt);
        const std::span<const std::byte> pw_bytes(
            reinterpret_cast<const std::byte*>(password->data()), password->size());
        const auto keys = crypto::derive_winzip_aes256_keys(pw_bytes, salt);

        std::vector<std::uint8_t> cipher(compressed.size());
        if (!compressed.empty()) {
            crypto::Aes256Ctr ctr(keys.aes_key);
            ctr.process(std::as_bytes(std::span{compressed}),
                        std::as_writable_bytes(std::span{cipher}));
        }
        const auto mac = crypto::hmac_sha1(keys.hmac_key, std::as_bytes(std::span{cipher}));

        e.payload.reserve(salt.size() + keys.password_verify.size() + cipher.size() +
                          crypto::kWinZipAuthCodeSize);
        for (std::byte b : salt) e.payload.push_back(std::to_integer<std::uint8_t>(b));
        for (std::byte b : keys.password_verify) e.payload.push_back(std::to_integer<std::uint8_t>(b));
        e.payload.insert(e.payload.end(), cipher.begin(), cipher.end());
        for (std::size_t i = 0; i < crypto::kWinZipAuthCodeSize; ++i) {
            e.payload.push_back(std::to_integer<std::uint8_t>(mac[i]));
        }
    } else {
        e.flags = kFlagUtf8;
        e.method = inner_method;
        e.payload = std::move(compressed);
    }
    return e;
}

[[nodiscard]] RawZipEntry make_dir_entry(std::string arc_name, std::time_t mtime) {
    if (!arc_name.empty() && arc_name.back() != '/') arc_name.push_back('/');
    RawZipEntry e{};
    e.name = std::move(arc_name);
    e.flags = kFlagUtf8;
    e.method = kMethodStore;
    const auto [dt, dd] = unix_to_dos_time(mtime);
    e.dos_time = dt;
    e.dos_date = dd;
    e.ext_attrs = 0x10U;
    return e;
}

[[nodiscard]] std::vector<std::uint8_t> serialize_zip(
    const std::vector<RawZipEntry>& entries,
    std::string_view comment) {
    // Sizes and offsets are written as 32-bit fields and lengths as 16-bit ones; refuse
    // what does not fit instead of writing a truncated value.
    constexpr std::uint64_t kMax32 = 0xFFFFFFFFULL;
    const auto fits32 = [](std::uint64_t value) {
        if (value > kMax32) {
            throw ArchiverError::unsupported(
                "ZIP archives or entries over 4 GiB need ZIP64 sizes, which this build cannot write");
        }
        return static_cast<std::uint32_t>(value);
    };
    for (const auto& e : entries) {
        if (e.name.size() > 0xFFFFU || e.extra.size() > 0xFFFFU) {
            throw ArchiverError::unsupported("ZIP entry name is too long: " + e.name.substr(0, 80));
        }
    }
    const bool zip64_count = entries.size() > 0xFFFFU;

    std::vector<std::uint8_t> out;
    std::vector<std::uint32_t> offsets;
    offsets.reserve(entries.size());
    {
        std::size_t total = kEocdSize + std::min(comment.size(), kMaxZipCommentSize) +
                            (zip64_count ? kZip64EndRecordsSize : 0);
        for (const auto& e : entries) {
            total += kLocalHeaderSize + kCentralHeaderSize + 2 * (e.name.size() + e.extra.size()) +
                     e.payload_bytes().size();
        }
        out.reserve(total);
    }

    for (const auto& e : entries) {
        const auto payload = e.payload_bytes();
        offsets.push_back(fits32(out.size()));
        const std::uint16_t ver = (e.method == kMethodWinZipAes) ? 51 : 20;
        wr_u32(out, kSigLocalHeader);
        wr_u16(out, ver);
        wr_u16(out, e.flags);
        wr_u16(out, e.method);
        wr_u16(out, e.dos_time);
        wr_u16(out, e.dos_date);
        wr_u32(out, e.crc32);
        wr_u32(out, fits32(payload.size()));
        wr_u32(out, fits32(e.uncomp_size));
        wr_u16(out, static_cast<std::uint16_t>(e.name.size()));
        wr_u16(out, static_cast<std::uint16_t>(e.extra.size()));
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.extra.begin(), e.extra.end());
        out.insert(out.end(), payload.begin(), payload.end());
    }

    const std::uint32_t cd_offset = fits32(out.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const std::uint16_t ver = (e.method == kMethodWinZipAes) ? 51 : 20;
        wr_u32(out, kSigCentralDir);
        wr_u16(out, ver);
        wr_u16(out, ver);
        wr_u16(out, e.flags);
        wr_u16(out, e.method);
        wr_u16(out, e.dos_time);
        wr_u16(out, e.dos_date);
        wr_u32(out, e.crc32);
        wr_u32(out, static_cast<std::uint32_t>(e.payload_bytes().size()));
        wr_u32(out, static_cast<std::uint32_t>(e.uncomp_size));
        wr_u16(out, static_cast<std::uint16_t>(e.name.size()));
        wr_u16(out, static_cast<std::uint16_t>(e.extra.size()));
        wr_u16(out, 0);
        wr_u16(out, 0);
        wr_u16(out, 0);
        wr_u32(out, e.ext_attrs);
        wr_u32(out, offsets[i]);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.extra.begin(), e.extra.end());
    }
    const std::uint32_t cd_size = fits32(out.size() - cd_offset);

    // More than 65,535 entries do not fit the end record's 16-bit counts: write the
    // ZIP64 end record and its locator, and mark the 16-bit counts as overflowed.
    if (zip64_count) {
        const std::uint64_t zip64_end_offset = out.size();
        (void)fits32(zip64_end_offset + kZip64EndRecordsSize);
        wr_u32(out, kSigZip64End);
        wr_u64(out, 44);  // size of the rest of this record
        wr_u16(out, 45);
        wr_u16(out, 45);
        wr_u32(out, 0);
        wr_u32(out, 0);
        wr_u64(out, entries.size());
        wr_u64(out, entries.size());
        wr_u64(out, cd_size);
        wr_u64(out, cd_offset);
        wr_u32(out, kSigZip64EndLocator);
        wr_u32(out, 0);
        wr_u64(out, zip64_end_offset);
        wr_u32(out, 1);
    }
    const auto count16 = static_cast<std::uint16_t>(zip64_count ? 0xFFFFU : entries.size());

    const std::size_t cmt_len = std::min(comment.size(), kMaxZipCommentSize);
    wr_u32(out, kSigEocd);
    wr_u16(out, 0);
    wr_u16(out, 0);
    wr_u16(out, count16);
    wr_u16(out, count16);
    wr_u32(out, cd_size);
    wr_u32(out, cd_offset);
    wr_u16(out, static_cast<std::uint16_t>(cmt_len));
    out.insert(out.end(), comment.data(), comment.data() + cmt_len);
    return out;
}

// One archive entry to produce, in the order the sequential walk produced them.
struct InputJob {
    enum class Kind { Dir, File, Error };
    Kind kind{Kind::Dir};
    std::string arc_name{};
    fs::path source{};
    std::uint64_t size_hint{0};
    std::time_t mtime{0};
    std::exception_ptr error{};  // Kind::Error: what the walk threw at this point
};

void walk_inputs(
    std::span<const fs::path> inputs,
    std::string_view prefix,
    const Progress& progress,
    std::vector<InputJob>& jobs) {
    const std::string clean_prefix = norm_entry_name(prefix);
    auto join_arc = [&](const std::string& rel) {
        return clean_prefix.empty() ? rel : (clean_prefix + "/" + rel);
    };
    const auto file_job = [](std::string arc, fs::path src, std::uint64_t size, std::time_t t) {
        InputJob j{};
        j.kind = InputJob::Kind::File;
        j.arc_name = std::move(arc);
        j.source = std::move(src);
        j.size_hint = size;
        j.mtime = t;
        return j;
    };
    const auto dir_job = [](std::string arc, std::time_t t) {
        InputJob j{};
        j.kind = InputJob::Kind::Dir;
        j.arc_name = std::move(arc);
        j.mtime = t;
        return j;
    };

    try {
        std::vector<fastfs::WalkEntry> tree;
        for (const auto& inp : inputs) {
            progress.check_cancelled();
            if (!fs::exists(inp)) {
                throw ArchiverError::not_found("input path does not exist: " + path_to_utf8(inp));
            }
            const std::string base_name = path_to_utf8(inp.filename());
            if (fs::is_directory(inp)) {
                const auto now = std::time(nullptr);
                jobs.push_back(dir_job(join_arc(base_name), now));
                if (fastfs::walk_tree(inp, tree)) {
                    for (auto& w : tree) {
                        progress.check_cancelled();
                        std::string arc =
                            join_arc(base_name + "/" + norm_entry_name(path_to_utf8(w.rel)));
                        if (w.is_dir) {
                            jobs.push_back(dir_job(std::move(arc), now));
                        } else {
                            jobs.push_back(file_job(std::move(arc), std::move(w.path), w.size, now));
                        }
                    }
                    continue;
                }
                for (const auto& de : fs::recursive_directory_iterator(inp)) {
                    progress.check_cancelled();
                    const fs::path rel = fs::relative(de.path(), inp);
                    std::string arc = join_arc(base_name + "/" + norm_entry_name(path_to_utf8(rel)));
                    if (de.is_directory()) {
                        jobs.push_back(dir_job(std::move(arc), now));
                    } else if (de.is_regular_file()) {
                        std::error_code size_ec;
                        const auto size = de.file_size(size_ec);
                        jobs.push_back(file_job(std::move(arc), de.path(), size_ec ? 0 : size, now));
                    }
                }
            } else {
                std::error_code size_ec;
                const auto size = fs::file_size(inp, size_ec);
                jobs.push_back(file_job(join_arc(base_name), inp, size_ec ? 0 : size, std::time(nullptr)));
            }
        }
    } catch (...) {
        InputJob j{};
        j.kind = InputJob::Kind::Error;
        j.error = std::current_exception();
        jobs.push_back(std::move(j));
    }
}

void collect_inputs(
    std::span<const fs::path> inputs,
    std::string_view prefix,
    int level,
    const std::optional<std::string>& password,
    const Progress& progress,
    std::vector<RawZipEntry>& out_entries) {
    std::vector<InputJob> jobs;
    walk_inputs(inputs, prefix, progress, jobs);

    // Files are read and compressed on worker threads in windows of about 256 MiB of
    // input, then appended in walk order. Each entry depends only on its own file, so
    // the bytes are the same as before, and the first failure in walk order is the
    // one reported.
    constexpr std::uint64_t kWindowBytes = 256ULL << 20U;
    const std::size_t window_jobs = 4096;
    std::size_t begin = 0;
    while (begin < jobs.size()) {
        std::size_t end = begin;
        std::uint64_t bytes = 0;
        while (end < jobs.size() && (end == begin || (bytes < kWindowBytes && end - begin < window_jobs))) {
            bytes += jobs[end].size_hint;
            ++end;
        }

        std::vector<std::optional<RawZipEntry>> built(end - begin);
        std::vector<std::exception_ptr> errors(end - begin);
        std::atomic<std::size_t> first_error{end - begin};
        parallel::for_each_index(end - begin, threads(), [&](std::size_t k) {
            const auto& job = jobs[begin + k];
            if (job.kind != InputJob::Kind::File || k > first_error.load(std::memory_order_relaxed)) {
                return;
            }
            try {
                if (progress.is_cancelled()) throw ArchiverError::cancelled();
                const auto bytes_in = read_all_bytes(job.source);
                built[k] = make_file_entry(job.arc_name, bytes_in, job.mtime, level, password);
            } catch (...) {
                errors[k] = std::current_exception();
                std::size_t seen = first_error.load(std::memory_order_relaxed);
                while (k < seen && !first_error.compare_exchange_weak(seen, k)) {
                }
            }
        });

        for (std::size_t k = 0; k < end - begin; ++k) {
            auto& job = jobs[begin + k];
            switch (job.kind) {
                case InputJob::Kind::Error:
                    std::rethrow_exception(job.error);
                case InputJob::Kind::Dir:
                    out_entries.push_back(make_dir_entry(std::move(job.arc_name), job.mtime));
                    break;
                case InputJob::Kind::File:
                    if (errors[k]) std::rethrow_exception(errors[k]);
                    out_entries.push_back(std::move(*built[k]));
                    break;
            }
        }
        begin = end;
    }
}

// Decodes the wanted file entries of `records` on worker threads, a window at a time,
// and hands each result to `consume` in archive order on the calling thread. Results
// carry the exception a sequential decode would have thrown, so the caller rethrows it
// at the same point; entries after a failure are not decoded.
struct DecodedEntry {
    std::vector<std::uint8_t> plain{};
    std::exception_ptr error{};
};

template <class Wanted, class Consume>
void decode_in_order(
    const ParsedZip& pz,
    const std::optional<std::string>& password,
    const Progress& progress,
    const Wanted& wanted,
    const Consume& consume) {
    const auto& records = pz.directory.records;
    constexpr std::uint64_t kWindowBytes = 256ULL << 20U;
    const std::size_t window_entries = 4096;
    std::size_t begin = 0;
    while (begin < records.size()) {
        std::size_t end = begin;
        std::uint64_t bytes = 0;
        while (end < records.size() &&
               (end == begin || (bytes < kWindowBytes && end - begin < window_entries))) {
            const auto& r = records[end];
            // Sizes come from the archive: count at most what deflate could expand to.
            bytes += std::min<std::uint64_t>(r.uncomp_size, r.comp_size * 1032U + 64U);
            ++end;
        }

        std::vector<DecodedEntry> results(end - begin);
        std::vector<char> wanted_flags(end - begin);
        for (std::size_t k = 0; k < end - begin; ++k) wanted_flags[k] = wanted(records[begin + k]) ? 1 : 0;
        std::atomic<std::size_t> first_error{end - begin};
        parallel::for_each_index(end - begin, threads(), [&](std::size_t k) {
            if (wanted_flags[k] == 0 || k > first_error.load(std::memory_order_relaxed)) return;
            try {
                if (progress.is_cancelled()) throw ArchiverError::cancelled();
                results[k].plain = decode_entry_payload(pz.raw, records[begin + k], password);
            } catch (...) {
                results[k].error = std::current_exception();
                std::size_t seen = first_error.load(std::memory_order_relaxed);
                while (k < seen && !first_error.compare_exchange_weak(seen, k)) {
                }
            }
        });

        for (std::size_t k = 0; k < end - begin; ++k) consume(records[begin + k], results[k]);
        begin = end;
    }
}

}  // namespace

std::vector<Entry> zip_list(
    const fs::path& archive,
    const std::optional<std::string>& /*password*/) {
    const auto directory = read_zip_directory(archive);
    std::vector<Entry> result;
    result.reserve(directory.records.size());
    for (const auto& r : directory.records) {
        Entry e{};
        e.name = r.name;
        e.size = r.uncomp_size;
        e.compressed = r.comp_size;
        e.is_dir = (!r.name.empty() && r.name.back() == '/') || ((r.ext_attrs & 0x10U) != 0U);
        const auto ts = dos_to_unix_time(r.dos_time, r.dos_date);
        if (ts > 0) e.modified = format_timestamp(ts);
        if (!e.is_dir && !(r.is_aes && r.aes_version == 2)) e.crc32 = r.crc32;
        e.encrypted = (r.flags & kFlagEncrypted) != 0U || r.method == kMethodWinZipAes;
        result.push_back(std::move(e));
    }
    return result;
}

std::uint64_t zip_test(
    const fs::path& archive,
    const std::optional<std::string>& password,
    const Progress& progress) {
    const auto pz = parse_zip(archive);
    std::uint64_t tested = 0;
    // Same directory test as list and extract: a trailing slash or the DOS directory attribute.
    const auto is_file = [](const CdRecord& r) {
        return (r.name.empty() || r.name.back() != '/') && (r.ext_attrs & 0x10U) == 0U;
    };
    decode_in_order(pz, password, progress, is_file, [&](const CdRecord& r, DecodedEntry& d) {
        progress.check_cancelled();
        if (!is_file(r)) return;
        if (d.error) std::rethrow_exception(d.error);
        std::vector<std::uint8_t>().swap(d.plain);
        ++tested;
    });
    return tested;
}

void zip_extract(
    const fs::path& archive,
    const fs::path& dest,
    const std::optional<std::string>& password,
    const std::optional<std::vector<std::string>>& selected,
    const Progress& progress) {
    const auto pz = parse_zip(archive);
    std::error_code ec;
    fs::create_directories(dest, ec);
    if (ec) throw ArchiverError::io("cannot create destination directory: " + ec.message());

    std::uint64_t total_bytes = 0;
    for (const auto& r : pz.directory.records) total_bytes += r.uncomp_size;
    std::uint64_t done_bytes = 0;

    // Selection masks are normalised once instead of once per entry.
    std::optional<std::vector<std::string>> selected_norm;
    if (selected.has_value()) {
        selected_norm.emplace();
        for (const auto& s : *selected) selected_norm->push_back(norm_entry_name(s) + "/");
    }
    const auto wanted = [&](const CdRecord& r) {
        if (!selected_norm.has_value()) return true;
        const std::string n = norm_entry_name(r.name);
        for (const auto& sn : *selected_norm) {
            const std::string_view exact(sn.data(), sn.size() - 1);
            if (n == exact || n.starts_with(sn)) return true;
        }
        return false;
    };
    const auto is_dir_record = [](const CdRecord& r) {
        return (!r.name.empty() && r.name.back() == '/') || ((r.ext_attrs & 0x10U) != 0U);
    };
    const auto decode_wanted = [&](const CdRecord& r) {
        return !is_dir_record(r) && wanted(r);
    };
    fs::path last_parent;  // the parent folder most recently created or confirmed

    decode_in_order(pz, password, progress, decode_wanted, [&](const CdRecord& r, DecodedEntry& decoded) {
        progress.check_cancelled();
        if (!wanted(r)) return;

        const auto safe_target = tar::safe_join(dest, r.name);
        if (!safe_target.has_value()) {
            throw ArchiverError::format("unsafe archive path blocked (Zip-Slip): " + r.name);
        }
        const bool is_dir =
            (!r.name.empty() && r.name.back() == '/') || ((r.ext_attrs & 0x10U) != 0U);
        if (is_dir) {
            fs::create_directories(*safe_target, ec);
            if (ec) throw ArchiverError::io("failed creating dir: " + ec.message());
            return;
        }
        if (safe_target->has_parent_path()) {
            auto parent = safe_target->parent_path();
            if (parent != last_parent) {
                fs::create_directories(parent, ec);
                if (ec) throw ArchiverError::io("failed creating parent dir: " + ec.message());
                last_parent = std::move(parent);
            }
        }
        if (decoded.error) std::rethrow_exception(decoded.error);
        const auto plain = std::move(decoded.plain);
        std::ofstream ofs(*safe_target, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            throw ArchiverError::io("cannot write extracted file: " + path_to_utf8(*safe_target));
        }
        if (!plain.empty()) {
            ofs.write(reinterpret_cast<const char*>(plain.data()),
                      static_cast<std::streamsize>(plain.size()));
        }
        ofs.flush();
        if (!ofs) {
            throw ArchiverError::io("failed writing extracted file: " + path_to_utf8(*safe_target));
        }
        done_bytes += r.uncomp_size;
        progress.report(done_bytes, total_bytes, r.name);
    });
}

void zip_create(
    const fs::path& output,
    std::span<const fs::path> inputs,
    int level,
    const std::optional<std::string>& password,
    const Progress& progress) {
    std::vector<RawZipEntry> entries;
    collect_inputs(inputs, {}, level, password, progress, entries);
    const auto bytes = serialize_zip(entries, {});
    write_all_bytes_atomic(output, bytes);
}

void zip_add(
    const fs::path& archive,
    std::span<const fs::path> inputs,
    std::string_view prefix,
    int level,
    const std::optional<std::string>& password,
    const Progress& progress) {
    const auto pz = parse_zip(archive);
    std::vector<RawZipEntry> added;
    collect_inputs(inputs, prefix, level, password, progress, added);

    std::unordered_set<std::string> replaced_names;
    for (const auto& a : added) replaced_names.insert(norm_entry_name(a.name));

    std::vector<RawZipEntry> merged;
    merged.reserve(pz.directory.records.size() + added.size());
    for (const auto& r : pz.directory.records) {
        if (replaced_names.contains(norm_entry_name(r.name))) continue;
        const auto payload = get_raw_payload(pz.raw, r);
        RawZipEntry e{};
        e.name = r.name;
        e.flags = r.flags;
        e.method = r.method;
        e.dos_time = r.dos_time;
        e.dos_date = r.dos_date;
        e.crc32 = r.crc32;
        e.uncomp_size = r.uncomp_size;
        e.ext_attrs = r.ext_attrs;
        e.extra = r.extra;
        e.borrowed_payload = payload;
        merged.push_back(std::move(e));
    }
    for (auto& a : added) merged.push_back(std::move(a));

    const auto bytes = serialize_zip(merged, pz.directory.comment);
    write_all_bytes_atomic(archive, bytes);
}

void zip_delete(
    const fs::path& archive,
    std::span<const std::string> names,
    const Progress& progress) {
    const auto pz = parse_zip(archive);
    std::vector<std::string> targets;
    targets.reserve(names.size());
    for (const auto& n : names) targets.push_back(norm_entry_name(n));

    std::vector<RawZipEntry> kept;
    kept.reserve(pz.directory.records.size());
    bool removed_any = false;

    for (const auto& r : pz.directory.records) {
        progress.check_cancelled();
        const std::string rn = norm_entry_name(r.name);
        const bool match = std::any_of(targets.begin(), targets.end(), [&](const std::string& t) {
            return rn == t || rn.starts_with(t + "/");
        });
        if (match) {
            removed_any = true;
            continue;
        }
        const auto payload = get_raw_payload(pz.raw, r);
        RawZipEntry e{};
        e.name = r.name;
        e.flags = r.flags;
        e.method = r.method;
        e.dos_time = r.dos_time;
        e.dos_date = r.dos_date;
        e.crc32 = r.crc32;
        e.uncomp_size = r.uncomp_size;
        e.ext_attrs = r.ext_attrs;
        e.extra = r.extra;
        e.borrowed_payload = payload;
        kept.push_back(std::move(e));
    }
    if (!removed_any) throw ArchiverError::not_found("no matching entries to delete in ZIP");
    const auto bytes = serialize_zip(kept, pz.directory.comment);
    write_all_bytes_atomic(archive, bytes);
}

void zip_rename(
    const fs::path& archive,
    std::string_view from_name,
    std::string_view to_name,
    const Progress& progress) {
    const std::string from_norm = norm_entry_name(from_name);
    const std::string to_norm = norm_entry_name(to_name);
    if (from_norm.empty() || to_norm.empty()) {
        throw ArchiverError::unsupported("rename source and target must not be empty");
    }
    if (from_norm == to_norm) return;

    const auto pz = parse_zip(archive);
    std::vector<RawZipEntry> updated;
    updated.reserve(pz.directory.records.size());
    bool found = false;

    for (const auto& r : pz.directory.records) {
        progress.check_cancelled();
        const std::string rn = norm_entry_name(r.name);
        const bool is_dir = !r.name.empty() && r.name.back() == '/';
        std::string new_name = r.name;
        if (rn == from_norm) {
            new_name = is_dir ? (to_norm + "/") : to_norm;
            found = true;
        } else if (rn.starts_with(from_norm + "/")) {
            const std::string suffix = rn.substr(from_norm.size());
            new_name = to_norm + suffix + (is_dir ? "/" : "");
            found = true;
        }
        const auto payload = get_raw_payload(pz.raw, r);
        RawZipEntry e{};
        e.name = std::move(new_name);
        e.flags = r.flags;
        e.method = r.method;
        e.dos_time = r.dos_time;
        e.dos_date = r.dos_date;
        e.crc32 = r.crc32;
        e.uncomp_size = r.uncomp_size;
        e.ext_attrs = r.ext_attrs;
        e.extra = r.extra;
        e.borrowed_payload = payload;
        updated.push_back(std::move(e));
    }
    if (!found) throw ArchiverError::not_found("entry not found: " + from_norm);
    const auto bytes = serialize_zip(updated, pz.directory.comment);
    write_all_bytes_atomic(archive, bytes);
}

std::optional<std::string> zip_read_comment(const fs::path& archive) {
    auto directory = read_zip_directory(archive);
    if (directory.comment.empty()) return std::nullopt;
    return std::move(directory.comment);
}

void zip_set_comment(
    const fs::path& archive,
    std::string_view comment,
    const Progress& progress) {
    const auto pz = parse_zip(archive);
    std::vector<RawZipEntry> kept;
    kept.reserve(pz.directory.records.size());
    for (const auto& r : pz.directory.records) {
        progress.check_cancelled();
        const auto payload = get_raw_payload(pz.raw, r);
        RawZipEntry e{};
        e.name = r.name;
        e.flags = r.flags;
        e.method = r.method;
        e.dos_time = r.dos_time;
        e.dos_date = r.dos_date;
        e.crc32 = r.crc32;
        e.uncomp_size = r.uncomp_size;
        e.ext_attrs = r.ext_attrs;
        e.extra = r.extra;
        e.borrowed_payload = payload;
        kept.push_back(std::move(e));
    }
    const auto bytes = serialize_zip(kept, comment);
    write_all_bytes_atomic(archive, bytes);
}

EntryData zip_read_entry(
    const fs::path& archive,
    std::string_view name,
    const std::optional<std::string>& password,
    std::size_t max_bytes,
    const Progress& progress) {
    progress.check_cancelled();
    const std::string target = norm_entry_name(name);
    // Only the tail, the central directory and the wanted entry are read, instead of
    // loading the whole archive to preview one file.
    auto input = open_binary_file(archive);
    const std::uint64_t file_size = binary_file_size(input, archive);
    const auto read_at = [&](std::uint64_t offset, std::size_t length) {
        return read_file_range(input, archive, offset, length);
    };
    const auto directory = parse_zip_directory(file_size, read_at);
    for (const auto& r : directory.records) {
        const bool is_dir =
            (!r.name.empty() && r.name.back() == '/') || ((r.ext_attrs & 0x10U) != 0U);
        if (!is_dir && norm_entry_name(r.name) == target) {
            const auto [offset, length] = locate_payload(file_size, read_at, r);
            const auto payload = read_file_range(input, archive, offset, static_cast<std::size_t>(length));
            auto plain = decode_payload(payload, r, password);
            const bool truncated = plain.size() > max_bytes;
            if (truncated) plain.resize(max_bytes);
            return EntryData{std::move(plain), truncated};
        }
    }
    throw ArchiverError::not_found("entry not found: " + target);
}

}  // namespace archiver::zip
