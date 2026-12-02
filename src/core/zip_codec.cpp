#include "zip_codec.hpp"

#include "archiver/archive_ops.hpp"
#include "archiver/crypto.hpp"
#include "archiver/tar_codec.hpp"
#include "codecs.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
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

[[nodiscard]] std::vector<std::uint8_t> read_all_bytes(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) throw ArchiverError::io("cannot open file: " + path_to_utf8(p));
    const auto sz = ifs.tellg();
    if (sz < 0) throw ArchiverError::io("cannot determine file size: " + path_to_utf8(p));
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
    ifs.seekg(0);
    if (sz > 0) {
        ifs.read(reinterpret_cast<char*>(buf.data()), sz);
        if (!ifs) throw ArchiverError::io("failed reading file: " + path_to_utf8(p));
    }
    return buf;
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

struct ParsedZip {
    std::vector<std::uint8_t> raw{};
    std::vector<CdRecord> records{};
    std::string comment{};
};

ParsedZip parse_zip(const fs::path& archive) {
    ParsedZip pz;
    pz.raw = read_all_bytes(archive);
    const auto& buf = pz.raw;
    if (buf.size() < 22) {
        throw ArchiverError::format("not a valid ZIP archive (file too small)");
    }

    const std::size_t min_pos = buf.size() > 65557 ? buf.size() - 65557 : 0;
    std::optional<std::size_t> eocd_pos;
    for (std::size_t pos = buf.size() - 22;; --pos) {
        if (rd_u32(buf.data() + pos) == kSigEocd) {
            const std::uint16_t comment_len = rd_u16(buf.data() + pos + 20);
            if (pos + 22 + comment_len == buf.size()) {
                eocd_pos = pos;
                break;
            }
        }
        if (pos == min_pos) break;
    }
    if (!eocd_pos) throw ArchiverError::format("ZIP end-of-central-directory record not found");

    const std::uint8_t* eocd = buf.data() + *eocd_pos;
    const std::uint16_t entry_count = rd_u16(eocd + 10);
    const std::uint32_t cd_size = rd_u32(eocd + 12);
    const std::uint32_t cd_offset = rd_u32(eocd + 16);
    const std::uint16_t comment_len = rd_u16(eocd + 20);
    if (comment_len > 0) {
        pz.comment.assign(reinterpret_cast<const char*>(eocd + 22), comment_len);
    }
    if (static_cast<std::uint64_t>(cd_offset) + cd_size > buf.size()) {
        throw ArchiverError::format("ZIP central directory out of bounds");
    }

    std::size_t pos = cd_offset;
    const std::size_t cd_end = cd_offset + cd_size;
    pz.records.reserve(entry_count);

    while (pos < cd_end) {
        if (pos + 46 > cd_end || rd_u32(buf.data() + pos) != kSigCentralDir) {
            throw ArchiverError::format("corrupt ZIP central directory header");
        }
        const std::uint8_t* h = buf.data() + pos;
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

        if (pos + 46 + name_len + extra_len + cmt_len > cd_end) {
            throw ArchiverError::format("truncated ZIP central directory record");
        }
        rec.name.assign(reinterpret_cast<const char*>(h + 46), name_len);
        const std::uint8_t* extra_ptr = h + 46 + name_len;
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
        pz.records.push_back(std::move(rec));
        pos += 46 + name_len + extra_len + cmt_len;
    }
    return pz;
}

[[nodiscard]] std::span<const std::uint8_t> get_raw_payload(
    const std::vector<std::uint8_t>& raw,
    const CdRecord& rec) {
    if (rec.local_offset + 30 > raw.size()) {
        throw ArchiverError::format("ZIP local header offset out of bounds");
    }
    const std::uint8_t* lh = raw.data() + rec.local_offset;
    if (rd_u32(lh) != kSigLocalHeader) {
        throw ArchiverError::format("invalid ZIP local file header signature");
    }
    const std::uint16_t lname_len = rd_u16(lh + 26);
    const std::uint16_t lextra_len = rd_u16(lh + 28);
    const std::uint64_t data_off = rec.local_offset + 30 + lname_len + lextra_len;
    if (data_off + rec.comp_size > raw.size()) {
        throw ArchiverError::format("ZIP entry payload out of bounds");
    }
    return std::span<const std::uint8_t>(raw.data() + data_off,
                                         static_cast<std::size_t>(rec.comp_size));
}

[[nodiscard]] std::vector<std::uint8_t> decode_entry_payload(
    const std::vector<std::uint8_t>& raw,
    const CdRecord& rec,
    const std::optional<std::string>& password) {
    const auto payload = get_raw_payload(raw, rec);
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
        const std::uint32_t actual_crc = crypto::crc32_u8(plain);
        if (actual_crc != rec.crc32) {
            throw ArchiverError::format("ZIP CRC32 mismatch for entry: " + rec.name);
        }
    }
    return plain;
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
    e.crc32 = crypto::crc32_u8(plain);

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
    std::vector<std::uint8_t> out;
    std::vector<std::uint32_t> offsets;
    offsets.reserve(entries.size());

    for (const auto& e : entries) {
        offsets.push_back(static_cast<std::uint32_t>(out.size()));
        const std::uint16_t ver = (e.method == kMethodWinZipAes) ? 51 : 20;
        wr_u32(out, kSigLocalHeader);
        wr_u16(out, ver);
        wr_u16(out, e.flags);
        wr_u16(out, e.method);
        wr_u16(out, e.dos_time);
        wr_u16(out, e.dos_date);
        wr_u32(out, e.crc32);
        wr_u32(out, static_cast<std::uint32_t>(e.payload.size()));
        wr_u32(out, static_cast<std::uint32_t>(e.uncomp_size));
        wr_u16(out, static_cast<std::uint16_t>(e.name.size()));
        wr_u16(out, static_cast<std::uint16_t>(e.extra.size()));
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.extra.begin(), e.extra.end());
        out.insert(out.end(), e.payload.begin(), e.payload.end());
    }

    const auto cd_offset = static_cast<std::uint32_t>(out.size());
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
        wr_u32(out, static_cast<std::uint32_t>(e.payload.size()));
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
    const auto cd_size = static_cast<std::uint32_t>(out.size()) - cd_offset;

    const std::size_t cmt_len = std::min<std::size_t>(comment.size(), 65535U);
    wr_u32(out, kSigEocd);
    wr_u16(out, 0);
    wr_u16(out, 0);
    wr_u16(out, static_cast<std::uint16_t>(entries.size()));
    wr_u16(out, static_cast<std::uint16_t>(entries.size()));
    wr_u32(out, cd_size);
    wr_u32(out, cd_offset);
    wr_u16(out, static_cast<std::uint16_t>(cmt_len));
    out.insert(out.end(), comment.data(), comment.data() + cmt_len);
    return out;
}

[[nodiscard]] bool is_wanted(
    const std::optional<std::vector<std::string>>& selected,
    std::string_view name) {
    if (!selected.has_value()) return true;
    const std::string n = norm_entry_name(name);
    for (const auto& s : *selected) {
        const std::string sn = norm_entry_name(s);
        if (n == sn || n.starts_with(sn + "/")) return true;
    }
    return false;
}

void collect_inputs(
    std::span<const fs::path> inputs,
    std::string_view prefix,
    int level,
    const std::optional<std::string>& password,
    const Progress& progress,
    std::vector<RawZipEntry>& out_entries) {
    const std::string clean_prefix = norm_entry_name(prefix);
    auto join_arc = [&](const std::string& rel) {
        return clean_prefix.empty() ? rel : (clean_prefix + "/" + rel);
    };

    for (const auto& inp : inputs) {
        progress.check_cancelled();
        if (!fs::exists(inp)) {
            throw ArchiverError::not_found("input path does not exist: " + path_to_utf8(inp));
        }
        const std::string base_name = path_to_utf8(inp.filename());
        if (fs::is_directory(inp)) {
            const auto now = std::time(nullptr);
            out_entries.push_back(make_dir_entry(join_arc(base_name), now));
            for (const auto& de : fs::recursive_directory_iterator(inp)) {
                progress.check_cancelled();
                const fs::path rel = fs::relative(de.path(), inp);
                const std::string arc = join_arc(base_name + "/" + norm_entry_name(path_to_utf8(rel)));
                if (de.is_directory()) {
                    out_entries.push_back(make_dir_entry(arc, now));
                } else if (de.is_regular_file()) {
                    const auto bytes = read_all_bytes(de.path());
                    out_entries.push_back(make_file_entry(arc, bytes, now, level, password));
                }
            }
        } else {
            const auto bytes = read_all_bytes(inp);
            out_entries.push_back(
                make_file_entry(join_arc(base_name), bytes, std::time(nullptr), level, password));
        }
    }
}

}  // namespace

std::vector<Entry> zip_list(
    const fs::path& archive,
    const std::optional<std::string>& /*password*/) {
    const auto pz = parse_zip(archive);
    std::vector<Entry> result;
    result.reserve(pz.records.size());
    for (const auto& r : pz.records) {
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
    for (const auto& r : pz.records) {
        progress.check_cancelled();
        if (!r.name.empty() && r.name.back() == '/') continue;
        (void)decode_entry_payload(pz.raw, r, password);
        ++tested;
    }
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
    for (const auto& r : pz.records) total_bytes += r.uncomp_size;
    std::uint64_t done_bytes = 0;

    for (const auto& r : pz.records) {
        progress.check_cancelled();
        if (!is_wanted(selected, r.name)) continue;

        const auto safe_target = tar::safe_join(dest, r.name);
        if (!safe_target.has_value()) {
            throw ArchiverError::format("unsafe archive path blocked (Zip-Slip): " + r.name);
        }
        const bool is_dir =
            (!r.name.empty() && r.name.back() == '/') || ((r.ext_attrs & 0x10U) != 0U);
        if (is_dir) {
            fs::create_directories(*safe_target, ec);
            if (ec) throw ArchiverError::io("failed creating dir: " + ec.message());
            continue;
        }
        if (safe_target->has_parent_path()) {
            fs::create_directories(safe_target->parent_path(), ec);
            if (ec) throw ArchiverError::io("failed creating parent dir: " + ec.message());
        }
        const auto plain = decode_entry_payload(pz.raw, r, password);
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
    }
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
    merged.reserve(pz.records.size() + added.size());
    for (const auto& r : pz.records) {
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
        e.payload.assign(payload.begin(), payload.end());
        merged.push_back(std::move(e));
    }
    for (auto& a : added) merged.push_back(std::move(a));

    const auto bytes = serialize_zip(merged, pz.comment);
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
    kept.reserve(pz.records.size());
    bool removed_any = false;

    for (const auto& r : pz.records) {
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
        e.payload.assign(payload.begin(), payload.end());
        kept.push_back(std::move(e));
    }
    if (!removed_any) throw ArchiverError::not_found("no matching entries to delete in ZIP");
    const auto bytes = serialize_zip(kept, pz.comment);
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
    updated.reserve(pz.records.size());
    bool found = false;

    for (const auto& r : pz.records) {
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
        e.payload.assign(payload.begin(), payload.end());
        updated.push_back(std::move(e));
    }
    if (!found) throw ArchiverError::not_found("entry not found: " + from_norm);
    const auto bytes = serialize_zip(updated, pz.comment);
    write_all_bytes_atomic(archive, bytes);
}

std::optional<std::string> zip_read_comment(const fs::path& archive) {
    const auto pz = parse_zip(archive);
    if (pz.comment.empty()) return std::nullopt;
    return pz.comment;
}

void zip_set_comment(
    const fs::path& archive,
    std::string_view comment,
    const Progress& progress) {
    const auto pz = parse_zip(archive);
    std::vector<RawZipEntry> kept;
    kept.reserve(pz.records.size());
    for (const auto& r : pz.records) {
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
        e.payload.assign(payload.begin(), payload.end());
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
    const auto pz = parse_zip(archive);
    for (const auto& r : pz.records) {
        const bool is_dir = !r.name.empty() && r.name.back() == '/';
        if (!is_dir && norm_entry_name(r.name) == target) {
            auto plain = decode_entry_payload(pz.raw, r, password);
            const bool truncated = plain.size() > max_bytes;
            if (truncated) plain.resize(max_bytes);
            return EntryData{std::move(plain), truncated};
        }
    }
    throw ArchiverError::not_found("entry not found: " + target);
}

}  // namespace archiver::zip
