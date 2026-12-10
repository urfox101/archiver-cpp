#include "archiver/archive_ops.hpp"
#include "archiver/tar_codec.hpp"
#include "archiver/utils.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace archiver {

namespace {

namespace fs = std::filesystem;

[[nodiscard]] std::uint64_t current_pid() noexcept {
#if defined(_WIN32)
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

[[nodiscard]] std::string unique_token() {
    static std::atomic<std::uint64_t> seq{0};
    const auto n = seq.fetch_add(1, std::memory_order_relaxed);
    const auto now = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    std::random_device rd;
    const std::uint64_t r = (static_cast<std::uint64_t>(rd()) << 32U) ^ static_cast<std::uint64_t>(rd());
    std::ostringstream oss;
    oss << std::hex << current_pid() << '-' << n << '-' << (now ^ r);
    return oss.str();
}

[[nodiscard]] bool exists_no_follow(const fs::path& p) noexcept {
    std::error_code ec;
    const auto st = fs::symlink_status(p, ec);
    return (!ec && fs::exists(st)) || tar::probe_link(p) == tar::LinkProbe::Link;
}

// A junction reports itself as a directory through symlink_status on MinGW, so a
// link probe comes first: merging into a link would write outside the destination.
[[nodiscard]] bool is_dir_no_follow(const fs::path& p) noexcept {
    if (tar::probe_link(p) == tar::LinkProbe::Link) return false;
    std::error_code ec;
    const auto st = fs::symlink_status(p, ec);
    return !ec && fs::is_directory(st);
}

[[nodiscard]] std::uint64_t count_files(const fs::path& dir) {
    std::uint64_t count = 0;
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (!e.is_directory(ec)) ++count;
    }
    return std::max<std::uint64_t>(1, count);
}

bool put_file_if_absent(const fs::path& from, const fs::path& to) {
    if (exists_no_follow(to)) return false;
    std::error_code ec;
    fs::rename(from, to, ec);
    if (!ec) return true;
    if (ec == std::errc::cross_device_link) {
        ec.clear();
        fs::copy_file(from, to, fs::copy_options::none, ec);
        if (ec) {
            if (exists_no_follow(to)) return false;
            throw ArchiverError::io("failed copying staged file: " + ec.message());
        }
        fs::remove(from, ec);
        return true;
    }
    if (exists_no_follow(to)) return false;
    throw ArchiverError::io("failed moving staged file: " + ec.message());
}

void merge_dir(
    const fs::path& src,
    const fs::path& dst,
    bool do_rename,
    ExtractStats& stats,
    const Progress& progress);

bool put_dir_if_absent(
    const fs::path& from,
    const fs::path& to,
    bool do_rename,
    ExtractStats& stats,
    const Progress& progress) {
    if (exists_no_follow(to)) return false;
    std::error_code ec;
    fs::rename(from, to, ec);
    if (!ec) return true;
    ec.clear();
    if (fs::create_directory(to, ec)) {
        merge_dir(from, to, do_rename, stats, progress);
        return true;
    }
    if (exists_no_follow(to)) return false;
    throw ArchiverError::io("failed moving staged directory: " + ec.message());
}

void merge_dir(
    const fs::path& src,
    const fs::path& dst,
    bool do_rename,
    ExtractStats& stats,
    const Progress& progress) {
    std::error_code ec;
    std::vector<fs::directory_entry> entries;
    for (const auto& e : fs::directory_iterator(src, ec)) {
        entries.push_back(e);
    }
    if (ec) throw ArchiverError::io("failed reading staging directory: " + ec.message());
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return path_to_utf8(a.path().filename()) < path_to_utf8(b.path().filename());
    });

    for (const auto& e : entries) {
        progress.check_cancelled();
        const fs::path from = e.path();
        const fs::path to = dst / from.filename();
        const bool src_dir = is_dir_no_follow(from);

        if (src_dir) {
            if (is_dir_no_follow(to)) {
                merge_dir(from, to, do_rename, stats, progress);
                continue;
            }
            if (put_dir_if_absent(from, to, do_rename, stats, progress)) {
                continue;
            }
        } else if (put_file_if_absent(from, to)) {
            continue;
        }

        // Conflict: `to` already exists
        const std::uint64_t n = src_dir ? count_files(from) : 1;
        if (!do_rename) {
            stats.skipped += n;
            continue;
        }
        const std::string fname = path_to_utf8(from.filename());
        const auto [stem, ext] =
            src_dir ? std::pair<std::string, std::string>{fname, ""} : split_name_for_rename(fname);
        bool placed = false;
        for (std::uint32_t k = 2; k < 100000U; ++k) {
            const fs::path cand = dst / utf8_to_path(stem + " (" + std::to_string(k) + ")" + ext);
            placed = src_dir ? put_dir_if_absent(from, cand, do_rename, stats, progress)
                             : put_file_if_absent(from, cand);
            if (placed) break;
        }
        if (!placed) {
            throw ArchiverError::io("no free rename slot for " + fname);
        }
        stats.renamed += n;
    }
}

void merge_replace(const fs::path& src, const fs::path& dst, const Progress& progress) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(src, ec)) {
        progress.check_cancelled();
        const fs::path from = e.path();
        const fs::path to = dst / from.filename();
        if (is_dir_no_follow(from)) {
            if (exists_no_follow(to) && !is_dir_no_follow(to)) {
                throw ArchiverError::io("a file blocks the folder " + path_to_utf8(to));
            }
            fs::create_directories(to, ec);
            if (ec) throw ArchiverError::io("failed creating directory: " + ec.message());
            merge_replace(from, to, progress);
            continue;
        }
        if (is_dir_no_follow(to)) {
            throw ArchiverError::io("a folder blocks the file " + path_to_utf8(to));
        }
        fs::remove(to, ec);
        ec.clear();
        if (!put_file_if_absent(from, to)) {
            throw ArchiverError::io("failed replacing " + path_to_utf8(to));
        }
    }
    if (ec) throw ArchiverError::io("failed reading staging directory: " + ec.message());
}

[[nodiscard]] fs::path free_name(const fs::path& dir, const fs::path& wanted) {
    if (!exists_no_follow(dir / wanted)) return dir / wanted;
    const auto [stem, ext] = split_name_for_rename(path_to_utf8(wanted));
    for (std::uint32_t k = 2; k < 100000U; ++k) {
        const fs::path cand = dir / utf8_to_path(stem + " (" + std::to_string(k) + ")" + ext);
        if (!exists_no_follow(cand)) return cand;
    }
    throw ArchiverError::io("no free rename slot for " + path_to_utf8(wanted));
}

// Moves the filtered (and optionally flattened) files of `extracted` into `layout`.
void build_layout(
    const fs::path& extracted,
    const fs::path& layout,
    const ExtractOptions& opts,
    ExtractStats& stats,
    const Progress& progress) {
    std::error_code ec;
    std::vector<fs::path> items;
    for (const auto& e : fs::recursive_directory_iterator(extracted, ec)) items.push_back(e.path());
    if (ec) throw ArchiverError::io("failed reading staging directory: " + ec.message());
    std::sort(items.begin(), items.end());

    for (const auto& item : items) {
        progress.check_cancelled();
        const fs::path rel = item.lexically_relative(extracted);
        const std::string name = path_to_utf8(fs::path(rel.generic_string<wchar_t>()));
        const bool dir = is_dir_no_follow(item);
        if (dir) {
            // Directories only matter when paths are kept and nothing filters them out.
            if (!opts.flatten && opts.include.empty() && entry_passes_filters(opts, name)) {
                fs::create_directories(layout / rel, ec);
                if (ec) throw ArchiverError::io("failed creating directory: " + ec.message());
            }
            continue;
        }
        if (!entry_passes_filters(opts, name)) continue;
        fs::path target = opts.flatten ? layout / rel.filename() : layout / rel;
        fs::create_directories(target.parent_path(), ec);
        if (ec) throw ArchiverError::io("failed creating directory: " + ec.message());
        if (exists_no_follow(target)) {
            // Two archive entries share a file name after flattening.
            if (opts.overwrite == Overwrite::Skip) {
                ++stats.skipped;
                continue;
            }
            if (opts.overwrite == Overwrite::Rename) {
                target = free_name(target.parent_path(), target.filename());
                ++stats.renamed;
            } else {
                fs::remove(target, ec);
                ec.clear();
            }
        }
        if (!put_file_if_absent(item, target)) {
            throw ArchiverError::io("failed staging " + path_to_utf8(target));
        }
    }
}

[[nodiscard]] fs::path make_staging(const fs::path& parent) {
    std::error_code ec;
    for (int attempt = 0; attempt < 64; ++attempt) {
        fs::path cand = parent / utf8_to_path(".archiver-extract-" + unique_token());
        if (fs::create_directory(cand, ec)) return cand;
        ec.clear();
    }
    throw ArchiverError::io("failed creating staging directory");
}

}  // namespace

bool entry_matches_mask(std::string_view mask, std::string_view entry_name) {
    // Match against the path extraction produces (safe_join drops empty and "."
    // components), so `l --include` selects the same entries that `x --include` writes.
    std::string name;
    {
        std::size_t start = 0;
        while (start <= entry_name.size()) {
            const std::size_t end = entry_name.find_first_of("/\\", start);
            const std::string_view part = entry_name.substr(
                start, end == std::string_view::npos ? std::string_view::npos : end - start);
            if (!part.empty() && part != ".") {
                if (!name.empty()) name.push_back('/');
                name.append(part);
            }
            if (end == std::string_view::npos) break;
            start = end + 1;
        }
    }
    std::string m(mask);
    for (auto& c : m) if (c == '\\') c = '/';
    while (m.starts_with("./")) m.erase(0, 2);
    while (m.ends_with('/')) m.pop_back();
    if (m.empty()) return false;

    const auto glob = [](std::string_view pattern, std::string_view text) {
        if (pattern == "*" || pattern == "*.*") return true;
        return select_matches(pattern, text);
    };
    if (m.find('/') == std::string::npos) {
        // Name mask: any path component matches (so `-x!.git` drops the whole folder).
        std::size_t start = 0;
        while (start <= name.size()) {
            const std::size_t end = name.find('/', start);
            const std::string_view part =
                std::string_view(name).substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!part.empty() && glob(m, part)) return true;
            if (end == std::string::npos) break;
            start = end + 1;
        }
        return false;
    }
    // Path mask: the whole path or one of its parent folders matches.
    std::string_view prefix(name);
    while (!prefix.empty()) {
        if (glob(m, prefix)) return true;
        const std::size_t slash = prefix.rfind('/');
        if (slash == std::string_view::npos) break;
        prefix = prefix.substr(0, slash);
    }
    return false;
}

bool entry_passes_filters(const ExtractOptions& opts, std::string_view entry_name) {
    const auto any = [&](const std::vector<std::string>& masks) {
        return std::any_of(masks.begin(), masks.end(),
                           [&](const std::string& m) { return entry_matches_mask(m, entry_name); });
    };
    if (!opts.include.empty() && !any(opts.include)) return false;
    return !any(opts.exclude);
}

std::pair<std::string, std::string> split_name_for_rename(std::string_view filename) {
    const std::string lowered = detail::ascii_lower(filename);
    for (const auto& mapping : detail::kExtMappings) {
        if (lowered.size() > mapping.ext.size() && lowered.ends_with(mapping.ext)) {
            const std::size_t stem_len = filename.size() - mapping.ext.size();
            return {std::string(filename.substr(0, stem_len)),
                    std::string(filename.substr(stem_len))};
        }
    }
    const std::size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return {std::string(filename), {}};
    }
    return {std::string(filename.substr(0, dot)), std::string(filename.substr(dot))};
}

ExtractStats extract_with(
    const fs::path& archive,
    const fs::path& dest,
    const std::optional<std::string>& password,
    const std::optional<std::vector<std::string>>& selected,
    const ExtractOptions& opts,
    const Progress& progress) {
    if (opts.needs_filter()) {
        if (!detect_format(archive).has_value()) {
            throw ArchiverError::unsupported("unsupported archive format: " + path_to_utf8(archive));
        }
        std::error_code ec;
        fs::create_directories(dest, ec);
        if (ec) throw ArchiverError::io("failed creating destination directory: " + ec.message());
        const fs::path extracted = make_staging(dest);
        auto cleanup_extracted = make_scope_guard([&]() noexcept {
            std::error_code rem_ec;
            fs::remove_all(extracted, rem_ec);
        });
        const fs::path layout = make_staging(dest);
        auto cleanup_layout = make_scope_guard([&]() noexcept {
            std::error_code rem_ec;
            fs::remove_all(layout, rem_ec);
        });
        extract(archive, extracted, password, selected, progress);
        ExtractStats stats{};
        build_layout(extracted, layout, opts, stats, progress);
        if (opts.overwrite == Overwrite::Replace) {
            merge_replace(layout, dest, progress);
        } else {
            merge_dir(layout, dest, opts.overwrite == Overwrite::Rename, stats, progress);
        }
        return stats;
    }
    if (opts.overwrite == Overwrite::Replace) {
        extract(archive, dest, password, selected, progress);
        return ExtractStats{};
    }
    if (!detect_format(archive).has_value()) {
        throw ArchiverError::unsupported("unsupported archive format: " + path_to_utf8(archive));
    }

    std::error_code ec;
    fs::create_directories(dest, ec);
    if (ec) throw ArchiverError::io("failed creating destination directory: " + ec.message());

    fs::path staging;
    for (int attempt = 0; attempt < 64; ++attempt) {
        fs::path cand = dest / utf8_to_path(".archiver-extract-" + unique_token());
        if (fs::create_directory(cand, ec)) {
            staging = std::move(cand);
            break;
        }
        ec.clear();
    }
    if (staging.empty()) {
        throw ArchiverError::io("failed creating staging directory");
    }
    auto cleanup = make_scope_guard([&]() noexcept {
        std::error_code rem_ec;
        fs::remove_all(staging, rem_ec);
    });

    extract(archive, staging, password, selected, progress);
    ExtractStats stats{};
    merge_dir(staging, dest, opts.overwrite == Overwrite::Rename, stats, progress);
    return stats;
}

}  // namespace archiver
