#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace archiver {

// -----------------------------------------------------------------------------
// UTF-8 <-> std::filesystem::path helpers (safe on both Linux and MinGW-w64)
// -----------------------------------------------------------------------------

[[nodiscard]] inline std::string path_to_utf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

[[nodiscard]] inline std::filesystem::path utf8_to_path(std::string_view utf8) {
    std::u8string u8;
    u8.resize(utf8.size());
    std::transform(utf8.begin(), utf8.end(), u8.begin(), [](char ch) noexcept {
        return static_cast<char8_t>(static_cast<unsigned char>(ch));
    });
    return std::filesystem::path(std::move(u8));
}

// -----------------------------------------------------------------------------
// Errors
// -----------------------------------------------------------------------------

enum class ErrorKind {
    Io,
    Format,
    Password,
    Unsupported,
    Cancelled,
    NotFound,
};

[[nodiscard]] constexpr std::string_view error_kind_key(ErrorKind kind) noexcept {
    switch (kind) {
        case ErrorKind::Io:          return "io";
        case ErrorKind::Format:      return "format";
        case ErrorKind::Password:    return "password";
        case ErrorKind::Unsupported: return "unsupported";
        case ErrorKind::Cancelled:   return "cancelled";
        case ErrorKind::NotFound:    return "not_found";
    }
    return "format";
}

class ArchiverError : public std::runtime_error {
public:
    explicit ArchiverError(ErrorKind kind, const std::string& message)
        : std::runtime_error(message), kind_(kind) {}

    explicit ArchiverError(ErrorKind kind, std::string_view message)
        : std::runtime_error(std::string(message)), kind_(kind) {}

    [[nodiscard]] ErrorKind kind() const noexcept { return kind_; }

    [[nodiscard]] static ArchiverError io(std::string_view message) {
        return ArchiverError{ErrorKind::Io, message};
    }
    [[nodiscard]] static ArchiverError format(std::string_view message) {
        return ArchiverError{ErrorKind::Format, message};
    }
    [[nodiscard]] static ArchiverError password(std::string_view message) {
        return ArchiverError{ErrorKind::Password, message};
    }
    [[nodiscard]] static ArchiverError unsupported(std::string_view message) {
        return ArchiverError{ErrorKind::Unsupported, message};
    }
    [[nodiscard]] static ArchiverError cancelled(std::string_view message = "operation cancelled") {
        return ArchiverError{ErrorKind::Cancelled, message};
    }
    [[nodiscard]] static ArchiverError not_found(std::string_view message) {
        return ArchiverError{ErrorKind::NotFound, message};
    }

private:
    ErrorKind kind_;
};

// -----------------------------------------------------------------------------
// Archive Formats
// -----------------------------------------------------------------------------

enum class Format {
    Zip,
    SevenZ,
    Tar,
    TarGz,
    TarBz2,
    TarXz,
    TarZst,
    Gz,
    Bz2,
    Xz,
    Zst,
    Rar,
};

struct LevelRange {
    int min_level{0};
    int max_level{0};
    int default_level{0};
};

[[nodiscard]] constexpr std::string_view extension(Format fmt) noexcept {
    switch (fmt) {
        case Format::Zip:    return "zip";
        case Format::SevenZ: return "7z";
        case Format::Tar:    return "tar";
        case Format::TarGz:  return "tar.gz";
        case Format::TarBz2: return "tar.bz2";
        case Format::TarXz:  return "tar.xz";
        case Format::TarZst: return "tar.zst";
        case Format::Gz:     return "gz";
        case Format::Bz2:    return "bz2";
        case Format::Xz:     return "xz";
        case Format::Zst:    return "zst";
        case Format::Rar:    return "rar";
    }
    return "";
}

[[nodiscard]] constexpr std::string_view label(Format fmt) noexcept {
    switch (fmt) {
        case Format::Zip:    return "ZIP";
        case Format::SevenZ: return "7z";
        case Format::Tar:    return "TAR";
        case Format::TarGz:  return "TAR.GZ";
        case Format::TarBz2: return "TAR.BZ2";
        case Format::TarXz:  return "TAR.XZ";
        case Format::TarZst: return "TAR.ZST";
        case Format::Gz:     return "GZ (single file)";
        case Format::Bz2:    return "BZ2 (single file)";
        case Format::Xz:     return "XZ (single file)";
        case Format::Zst:    return "ZST (single file)";
        case Format::Rar:    return "RAR (extract only)";
    }
    return "Unknown";
}

// True exactly when create() has a built-in encoder for the format: ZIP, plain TAR,
// the gzip/bzip2/zstd single-file streams and their TAR wrappers. 7z, XZ and RAR are
// read-side formats only in this build.
[[nodiscard]] constexpr bool can_create(Format fmt) noexcept {
    switch (fmt) {
        case Format::Zip:
        case Format::Tar:
        case Format::TarGz:
        case Format::TarBz2:
        case Format::TarZst:
        case Format::Gz:
        case Format::Bz2:
        case Format::Zst:
            return true;
        case Format::SevenZ:
        case Format::TarXz:
        case Format::Xz:
        case Format::Rar:
            return false;
    }
    return false;
}

[[nodiscard]] constexpr bool supports_password(Format fmt) noexcept {
    return fmt == Format::Zip || fmt == Format::SevenZ || fmt == Format::Rar;
}

[[nodiscard]] constexpr bool is_single_file(Format fmt) noexcept {
    return fmt == Format::Gz || fmt == Format::Bz2 || fmt == Format::Xz || fmt == Format::Zst;
}

[[nodiscard]] constexpr std::optional<LevelRange> level_range(Format fmt) noexcept {
    switch (fmt) {
        case Format::Tar:
        case Format::Rar:
            return std::nullopt;
        case Format::TarZst:
        case Format::Zst:
            return LevelRange{1, 22, 3};
        default:
            return LevelRange{0, 9, 6};
    }
}

namespace detail {

inline constexpr std::array<std::string_view, 19> kArchiveExtensions = {
    "tar.gz", "tgz", "tar.bz2", "tbz2", "tbz", "tar.xz", "txz", "tar.zst", "tzst",
    "tar",    "zip", "jar",     "7z",   "rar", "gz",     "bz2", "xz",      "zst", "zstd",
};

// Output format names accepted on the command line (`-t`, `-f`, `--compress-to`). A
// name here is not a promise: create() and convert() still require can_create(), and
// every creatable format is listed (checked below).
inline constexpr std::array<Format, 11> kWritableFormats = {
    Format::Zip,    Format::SevenZ, Format::Tar, Format::TarGz, Format::TarBz2, Format::TarXz,
    Format::TarZst, Format::Gz,     Format::Bz2, Format::Xz,    Format::Zst,
};

[[nodiscard]] constexpr bool every_creatable_format_is_writable() noexcept {
    constexpr std::array<Format, 12> kAll = {
        Format::Zip, Format::SevenZ, Format::Tar, Format::TarGz, Format::TarBz2, Format::TarXz,
        Format::TarZst, Format::Gz, Format::Bz2, Format::Xz, Format::Zst, Format::Rar,
    };
    for (const Format fmt : kAll) {
        bool listed = false;
        for (const Format w : kWritableFormats) listed = listed || w == fmt;
        if (can_create(fmt) && !listed) return false;
    }
    return true;
}
static_assert(every_creatable_format_is_writable(),
              "every format can_create() accepts must be nameable as an output format");

[[nodiscard]] inline std::string ascii_lower(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (char ch : input) {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch >= 'A' && uch <= 'Z') {
            out.push_back(static_cast<char>(uch - 'A' + 'a'));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

struct ExtMapping {
    std::string_view ext;
    Format format;
};

// Compound extensions MUST precede single extensions.
inline constexpr std::array<ExtMapping, 20> kExtMappings = {{
    {".tar.zstd", Format::TarZst},
    {".tar.bz2",  Format::TarBz2},
    {".tar.zst",  Format::TarZst},
    {".tar.gz",   Format::TarGz},
    {".tar.xz",   Format::TarXz},
    {".tbz2",     Format::TarBz2},
    {".tzst",     Format::TarZst},
    {".tgz",      Format::TarGz},
    {".tbz",      Format::TarBz2},
    {".txz",      Format::TarXz},
    {".zip",      Format::Zip},
    {".jar",      Format::Zip},
    {".tar",      Format::Tar},
    {".bz2",      Format::Bz2},
    {".zst",      Format::Zst},
    {".zstd",     Format::Zst},
    {".rar",      Format::Rar},
    {".7z",       Format::SevenZ},
    {".gz",       Format::Gz},
    {".xz",       Format::Xz},
}};

}  // namespace detail

[[nodiscard]] constexpr std::span<const std::string_view> archive_extensions() noexcept {
    return detail::kArchiveExtensions;
}

[[nodiscard]] constexpr std::span<const Format> writable_formats() noexcept {
    return detail::kWritableFormats;
}

[[nodiscard]] inline std::optional<Format> detect_format(const std::filesystem::path& path) {
    const std::string filename = path_to_utf8(path.filename());
    if (filename.empty()) {
        return std::nullopt;
    }
    const std::string lowered = detail::ascii_lower(filename);
    for (const auto& mapping : detail::kExtMappings) {
        if (lowered.size() > mapping.ext.size() && lowered.ends_with(mapping.ext)) {
            return mapping.format;
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<Format> parse_writable_format(std::string_view text) {
    while (!text.empty() && text.front() == '.') {
        text.remove_prefix(1);
    }
    const std::string lower = detail::ascii_lower(text);
    if (lower == "tgz") return Format::TarGz;
    if (lower == "tbz2" || lower == "tbz") return Format::TarBz2;
    if (lower == "txz") return Format::TarXz;
    if (lower == "tzst" || lower == "tar.zstd") return Format::TarZst;
    if (lower == "zstd") return Format::Zst;
    for (Format fmt : detail::kWritableFormats) {
        if (extension(fmt) == lower) {
            return fmt;
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline std::string archive_stem(const std::filesystem::path& path) {
    const std::string filename = path_to_utf8(path.filename());
    if (filename.empty()) {
        return {};
    }
    const std::string lowered = detail::ascii_lower(filename);
    for (const auto& mapping : detail::kExtMappings) {
        if (lowered.size() > mapping.ext.size() && lowered.ends_with(mapping.ext)) {
            return filename.substr(0, filename.size() - mapping.ext.size());
        }
    }
    return filename;
}

// Canonical archive name: '/' separators, no leading run of "./" or "/" tokens,
// no trailing '/'. Idempotent: norm_entry_name(norm_entry_name(x)) == norm_entry_name(x).
// The leading tokens are removed in one loop because removing a "/" can expose a
// "./" ("/./a") and removing a "./" can expose a "/" ("./ /a" aside, ".//a").
[[nodiscard]] inline std::string norm_entry_name(std::string_view name) {
    std::string out(name);
    std::replace(out.begin(), out.end(), '\\', '/');
    std::size_t lead = 0;
    for (;;) {
        if (out.compare(lead, 2, "./") == 0) {
            lead += 2;
        } else if (lead < out.size() && out[lead] == '/') {
            lead += 1;
        } else {
            break;
        }
    }
    out.erase(0, lead);
    while (!out.empty() && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

// -----------------------------------------------------------------------------
// Entries, Progress, Options & Results
// -----------------------------------------------------------------------------

struct Entry {
    std::string name{};
    std::uint64_t size{0};
    std::optional<std::uint64_t> compressed{};
    std::optional<std::string> modified{};
    bool is_dir{false};
    std::optional<std::uint32_t> crc32{};
    bool encrypted{false};
};

struct Progress {
    std::function<void(std::uint64_t, std::uint64_t, std::string_view)> callback{};
    std::shared_ptr<std::atomic<bool>> cancel{std::make_shared<std::atomic<bool>>(false)};

    [[nodiscard]] static Progress none() {
        return Progress{};
    }

    [[nodiscard]] bool is_cancelled() const noexcept {
        return cancel != nullptr && cancel->load(std::memory_order_relaxed);
    }

    void check_cancelled() const {
        if (is_cancelled()) {
            throw ArchiverError::cancelled();
        }
    }

    void report(std::uint64_t done, std::uint64_t total, std::string_view current) const {
        if (callback) {
            callback(done, total, current);
        }
    }
};

enum class Overwrite {
    Replace,
    Skip,
    Rename,
};

[[nodiscard]] constexpr std::string_view overwrite_key(Overwrite o) noexcept {
    switch (o) {
        case Overwrite::Replace: return "replace";
        case Overwrite::Skip:    return "skip";
        case Overwrite::Rename:  return "rename";
    }
    return "replace";
}

[[nodiscard]] inline std::optional<Overwrite> parse_overwrite(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    const std::string lower = detail::ascii_lower(s);
    if (lower == "replace") return Overwrite::Replace;
    if (lower == "skip") return Overwrite::Skip;
    if (lower == "rename") return Overwrite::Rename;
    return std::nullopt;
}

struct ExtractOptions {
    Overwrite overwrite{Overwrite::Replace};
    // 7-Zip/WinRAR `e`: drop stored directories and write every file into dest.
    bool flatten{false};
    // 7-Zip `-i!mask` / `-x!mask` file masks. A mask without '/' matches the
    // entry's file name at any depth; a mask with '/' matches the whole path.
    std::vector<std::string> include{};
    std::vector<std::string> exclude{};

    [[nodiscard]] bool needs_filter() const noexcept {
        return flatten || !include.empty() || !exclude.empty();
    }
};

// True when `entry_name` (archive path, '/' separated) matches `mask`.
[[nodiscard]] bool entry_matches_mask(std::string_view mask, std::string_view entry_name);
// Applies ExtractOptions::include / exclude to an archive entry path.
[[nodiscard]] bool entry_passes_filters(const ExtractOptions& opts, std::string_view entry_name);

struct ExtractStats {
    std::uint64_t skipped{0};
    std::uint64_t renamed{0};
};

struct CreateOptions {
    Format format{Format::Zip};
    std::optional<int> level{};
    std::optional<std::string> password{};
};

struct BatchDest {
    enum class Mode {
        Beside,
        BesideInFolder,
        IntoFolders,
    };
    Mode mode{Mode::BesideInFolder};
    std::filesystem::path dir{};

    [[nodiscard]] static BatchDest beside() { return BatchDest{Mode::Beside, {}}; }
    [[nodiscard]] static BatchDest beside_in_folder() { return BatchDest{Mode::BesideInFolder, {}}; }
    [[nodiscard]] static BatchDest into_folders(std::filesystem::path d) {
        return BatchDest{Mode::IntoFolders, std::move(d)};
    }
};

struct BatchItemResult {
    std::filesystem::path input{};
    std::filesystem::path output{};
    bool ok{true};
    std::optional<ErrorKind> error_kind{};
    std::string error_message{};
};

struct EntryData {
    std::vector<std::uint8_t> bytes{};
    bool truncated{false};
};

// -----------------------------------------------------------------------------
// Generic RAII Scope Guard
// -----------------------------------------------------------------------------

template <typename Fn>
class ScopeGuard {
public:
    explicit ScopeGuard(Fn fn) noexcept(std::is_nothrow_move_constructible_v<Fn>)
        : fn_(std::move(fn)), active_(true) {}

    ~ScopeGuard() noexcept {
        if (active_) {
            try {
                fn_();
            } catch (...) {
            }
        }
    }

    ScopeGuard(const ScopeGuard&) = delete;
    ScopeGuard& operator=(const ScopeGuard&) = delete;

    ScopeGuard(ScopeGuard&& other) noexcept(std::is_nothrow_move_constructible_v<Fn>)
        : fn_(std::move(other.fn_)), active_(std::exchange(other.active_, false)) {}

    ScopeGuard& operator=(ScopeGuard&& other) noexcept(std::is_nothrow_move_assignable_v<Fn>) {
        if (this != &other) {
            if (active_) {
                try {
                    fn_();
                } catch (...) {
                }
            }
            fn_ = std::move(other.fn_);
            active_ = std::exchange(other.active_, false);
        }
        return *this;
    }

    void dismiss() noexcept { active_ = false; }

private:
    Fn fn_;
    bool active_;
};

template <typename Fn>
[[nodiscard]] ScopeGuard<std::decay_t<Fn>> make_scope_guard(Fn&& fn) {
    return ScopeGuard<std::decay_t<Fn>>(std::forward<Fn>(fn));
}

}  // namespace archiver
