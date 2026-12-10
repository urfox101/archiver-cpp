#include "gui_model.hpp"

#include "archiver/archive_ops.hpp"
#include "archiver/utils.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <deque>
#include <unordered_map>

namespace archiver::gui {

namespace {

namespace fs = std::filesystem;

[[nodiscard]] std::string_view basename_sv(std::string_view name) noexcept {
    const std::size_t slash = name.find_last_of("/\\");
    return (slash == std::string_view::npos) ? name : name.substr(slash + 1);
}

[[nodiscard]] bool has_ext_ci(std::string_view base, std::string_view dot_ext) noexcept {
    if (base.size() <= dot_ext.size()) return false;
    const std::size_t offset = base.size() - dot_ext.size();
    for (std::size_t i = 0; i < dot_ext.size(); ++i) {
        char a = base[offset + i];
        char b = dot_ext[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

[[nodiscard]] int compare_ascii_ci(std::string_view a, std::string_view b) noexcept {
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca < cb) return -1;
        if (ca > cb) return 1;
    }
    if (a.size() < b.size()) return -1;
    if (a.size() > b.size()) return 1;
    return 0;
}

[[nodiscard]] bool has_filter_tokens(std::string_view masks) noexcept {
    for (const char ch : masks) {
        if (ch != ';' && ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] int compute_ratio_int(
    std::uint64_t total_size,
    std::uint64_t total_packed) noexcept {
    if (total_size == 0) return 0;
    const double pct =
        (100.0 * static_cast<double>(total_packed)) / static_cast<double>(total_size);
    return static_cast<int>(std::llround(pct));
}

[[nodiscard]] std::optional<int> compute_entry_ratio(
    std::uint64_t size,
    std::optional<std::uint64_t> packed) noexcept {
    if (!packed.has_value()) return std::nullopt;
    if (size == 0) {
        return (*packed == 0) ? 0 : 100;
    }
    return compute_ratio_int(size, *packed);
}

[[nodiscard]] std::optional<Format> detect_archive_ext_sv(std::string_view name) noexcept {
    const std::string_view base = basename_sv(name);
    if (base.empty()) return std::nullopt;
    for (const auto& mapping : detail::kExtMappings) {
        if (has_ext_ci(base, mapping.ext)) {
            return mapping.format;
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool is_image_ext(std::string_view base) noexcept {
    static constexpr std::array<std::string_view, 11> kImageExts = {
        ".png", ".jpg", ".jpeg", ".gif", ".bmp", ".webp", ".ico", ".svg", ".tif", ".tiff", ".avif",
    };
    for (const auto ext : kImageExts) {
        if (has_ext_ci(base, ext)) return true;
    }
    return false;
}

[[nodiscard]] bool is_text_ext(std::string_view base) noexcept {
    static constexpr std::array<std::string_view, 37> kTextExts = {
        ".txt", ".md",   ".markdown", ".log",  ".csv",  ".tsv",  ".json", ".xml",
        ".yaml", ".yml", ".toml",     ".ini",  ".cfg",  ".conf", ".c",    ".cc",
        ".cpp", ".cxx",  ".h",        ".hh",   ".hpp",  ".hxx",  ".py",   ".js",
        ".ts",  ".jsx",  ".tsx",      ".html", ".htm",  ".css",  ".scss", ".rs",
        ".go",  ".java", ".sh",       ".ps1",  ".cmake",
    };
    for (const auto ext : kTextExts) {
        if (has_ext_ci(base, ext)) return true;
    }
    return false;
}

void sort_tree_children(ArchiveTreeNode& node) {
    std::sort(node.children.begin(), node.children.end(),
              [](const ArchiveTreeNode& a, const ArchiveTreeNode& b) {
                  const int ci = compare_ascii_ci(a.name, b.name);
                  if (ci != 0) return ci < 0;
                  return a.name < b.name;
              });
}

[[nodiscard]] int compare_rows_by_column(
    const DisplayRow& a,
    const DisplayRow& b,
    SortColumn col) noexcept {
    switch (col) {
        case SortColumn::Name:
            return compare_ascii_ci(a.display_name, b.display_name);
        case SortColumn::Size:
            if (a.size != b.size) return (a.size < b.size) ? -1 : 1;
            return 0;
        case SortColumn::Packed: {
            const bool ah = a.packed.has_value();
            const bool bh = b.packed.has_value();
            if (ah != bh) return ah ? 1 : -1;
            if (ah && *a.packed != *b.packed) return (*a.packed < *b.packed) ? -1 : 1;
            return 0;
        }
        case SortColumn::Type:
            return compare_ascii_ci(a.type_label, b.type_label);
        case SortColumn::Modified:
            if (a.modified != b.modified) return (a.modified < b.modified) ? -1 : 1;
            return 0;
        case SortColumn::Ratio: {
            const bool ah = a.ratio_percent.has_value();
            const bool bh = b.ratio_percent.has_value();
            if (ah != bh) return ah ? 1 : -1;
            if (ah && *a.ratio_percent != *b.ratio_percent) {
                return (*a.ratio_percent < *b.ratio_percent) ? -1 : 1;
            }
            return 0;
        }
        case SortColumn::Crc32: {
            const bool ah = a.crc32.has_value();
            const bool bh = b.crc32.has_value();
            if (ah != bh) return ah ? 1 : -1;
            if (ah && *a.crc32 != *b.crc32) return (*a.crc32 < *b.crc32) ? -1 : 1;
            return 0;
        }
    }
    return 0;
}

void sort_display_rows(std::vector<DisplayRow>& rows, SortColumn sort_col, bool ascending) {
    // Sorting indices makes std::sort perform exactly the comparisons and moves it would
    // on the rows themselves, so the order (ties included) is unchanged, but each move is
    // one integer instead of a row with five strings.
    // ASCII-lowercased names, made once: comparing them bytewise gives the same sign as
    // compare_ascii_ci, which used to fold case again on every comparison.
    std::vector<std::string> folded(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        folded[i] = rows[i].display_name;
        for (char& c : folded[i]) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
    }
    const auto sign = [](int v) noexcept { return (v > 0) - (v < 0); };
    const auto less = [&](std::size_t ia, std::size_t ib) {
        const DisplayRow& a = rows[ia];
        const DisplayRow& b = rows[ib];
        if (a.is_parent_link != b.is_parent_link) {
            return a.is_parent_link;
        }
        if (a.is_dir != b.is_dir) {
            return a.is_dir;
        }
        const int name_ci = sign(folded[ia].compare(folded[ib]));
        const int cmp = (sort_col == SortColumn::Name) ? name_ci : compare_rows_by_column(a, b, sort_col);
        if (cmp != 0) {
            return ascending ? (cmp < 0) : (cmp > 0);
        }
        if (name_ci != 0) {
            return (sort_col == SortColumn::Name && !ascending) ? (name_ci > 0) : (name_ci < 0);
        }
        if (a.display_name != b.display_name) {
            return (sort_col == SortColumn::Name && !ascending)
                       ? (a.display_name > b.display_name)
                       : (a.display_name < b.display_name);
        }
        return a.full_path < b.full_path;
    };
    std::vector<std::size_t> order(rows.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&](std::size_t a, std::size_t b) { return less(a, b); });
    std::vector<DisplayRow> sorted;
    sorted.reserve(rows.size());
    for (const std::size_t i : order) sorted.push_back(std::move(rows[i]));
    rows = std::move(sorted);
}

// What a file name's extension says about it, worked out once per row.
struct FileKind {
    std::optional<Format> archive{};
    bool jar{false};
    bool image{false};
    bool text{false};
};

[[nodiscard]] FileKind classify_name(std::string_view name) noexcept {
    const std::string_view base = basename_sv(name);
    FileKind k{};
    k.archive = detect_archive_ext_sv(base);
    if (k.archive) k.jar = has_ext_ci(base, ".jar");
    k.image = is_image_ext(base);
    if (!k.image) k.text = is_text_ext(base);
    return k;
}

[[nodiscard]] IconId icon_for(const FileKind& k) noexcept {
    if (k.archive) return IconId::Archive;
    if (k.image) return IconId::FileImage;
    if (k.text) return IconId::FileText;
    return IconId::FileGeneric;
}

[[nodiscard]] std::string type_label_for(const FileKind& k) {
    if (k.archive) {
        if (k.jar) return "JAR 封存檔";
        switch (*k.archive) {
            case Format::Zip:    return "ZIP 壓縮檔";
            case Format::SevenZ: return "7z 壓縮檔";
            case Format::Rar:    return "RAR 壓縮檔";
            case Format::Tar:    return "TAR 封存檔";
            case Format::TarGz:  return "TAR.GZ 壓縮檔";
            case Format::TarBz2: return "TAR.BZ2 壓縮檔";
            case Format::TarXz:  return "TAR.XZ 壓縮檔";
            case Format::TarZst: return "TAR.ZST 壓縮檔";
            case Format::Gz:     return "GZ 壓縮檔";
            case Format::Bz2:    return "BZ2 壓縮檔";
            case Format::Xz:     return "XZ 壓縮檔";
            case Format::Zst:    return "ZST 壓縮檔";
        }
    }
    if (k.image) return "圖片檔案";
    if (k.text) return "文字檔案";
    return "檔案";
}

void set_file_kind(DisplayRow& row, std::string_view name) {
    const FileKind k = classify_name(name);
    row.is_archive = k.archive.has_value();
    row.type_label = type_label_for(k);
    row.icon = icon_for(k);
}

[[nodiscard]] DisplayRow make_parent_row(std::string target_path) {
    DisplayRow row{};
    row.is_parent_link = true;
    row.is_dir = true;
    row.display_name = "..";
    row.full_path = std::move(target_path);
    row.type_label = "上層資料夾";
    row.icon = IconId::Up;
    return row;
}

}  // namespace

std::string parent_archive_dir(std::string_view rel_dir) {
    const std::string norm = norm_entry_name(rel_dir);
    if (norm.empty()) return {};
    const std::size_t slash = norm.rfind('/');
    if (slash == std::string::npos) return {};
    return norm.substr(0, slash);
}

ArchiveTreeNode build_archive_tree(
    std::string_view root_label,
    std::span<const archiver::Entry> entries) {
    struct PendingFolder {
        std::size_t parent;
        ArchiveTreeNode node;
    };
    struct FolderKey {
        std::size_t parent;
        std::string_view name;
        bool operator==(const FolderKey&) const = default;
    };
    struct FolderKeyHash {
        std::size_t operator()(const FolderKey& key) const noexcept {
            return std::hash<std::string_view>{}(key.name) ^ key.parent;
        }
    };
    // Appending to a deque keeps the folder names backing the index stable.
    std::deque<PendingFolder> folders;
    folders.push_back({0, {std::string(root_label), {}, {}}});
    {
        std::unordered_map<FolderKey, std::size_t, FolderKeyHash> index;
        std::vector<std::string_view> parts;
        for (const auto& entry : entries) {
            const std::string norm = norm_entry_name(entry.name);
            if (norm.empty() || norm == "." || norm == "..") continue;

            parts.clear();
            std::size_t start = 0;
            while (start < norm.size()) {
                const std::size_t end = std::min(norm.find('/', start), norm.size());
                const auto part = std::string_view(norm).substr(start, end - start);
                if (!part.empty() && part != ".") {
                    parts.push_back(part);
                }
                if (end == norm.size()) break;
                start = end + 1;
            }
            if (parts.empty()) continue;

            const std::size_t folder_depth = entry.is_dir ? parts.size() : (parts.size() - 1);
            std::size_t parent = 0;
            for (const auto name : std::span{parts}.first(folder_depth)) {
                if (const auto child = index.find({parent, name}); child != index.end()) {
                    parent = child->second;
                    continue;
                }
                std::string path = folders[parent].node.rel_path;
                if (!path.empty()) path.push_back('/');
                path.append(name);
                const std::size_t child_index = folders.size();
                folders.push_back({parent, {std::string(name), std::move(path), {}}});
                index.emplace(FolderKey{parent, folders.back().node.name}, child_index);
                parent = child_index;
            }
        }
    }

    // A parent always precedes its descendants, so reverse order assembles each
    // completed subtree before moving its parent into the next level.
    for (std::size_t i = folders.size() - 1; i > 0; --i) {
        auto& folder = folders[i];
        sort_tree_children(folder.node);
        folders[folder.parent].node.children.push_back(std::move(folder.node));
    }
    sort_tree_children(folders.front().node);
    return std::move(folders.front().node);
}

std::vector<DisplayRow> list_archive_folder(
    std::span<const archiver::Entry> entries,
    std::string_view current_rel_dir,
    bool flat_view,
    std::string_view filter_mask,
    SortColumn sort_col,
    bool ascending) {
    const std::string cur_dir = norm_entry_name(current_rel_dir);
    const std::string prefix = cur_dir.empty() ? std::string{} : (cur_dir + "/");
    const bool apply_filter = has_filter_tokens(filter_mask);

    std::vector<DisplayRow> rows;
    if (flat_view) {
        rows.reserve(entries.size());
        for (const auto& e : entries) {
            if (e.is_dir) continue;
            const std::string norm = norm_entry_name(e.name);
            if (norm.empty()) continue;
            if (!prefix.empty() && !norm.starts_with(prefix)) continue;

            const std::string display =
                prefix.empty() ? norm : norm.substr(prefix.size());
            if (apply_filter &&
                !select_matches(filter_mask, basename_sv(display)) &&
                !select_matches(filter_mask, display)) {
                continue;
            }

            DisplayRow row{};
            row.is_dir = false;
            set_file_kind(row, display);
            row.encrypted = e.encrypted;
            row.display_name = display;
            row.full_path = norm;
            row.size = e.size;
            row.packed = e.compressed;
            row.modified = e.modified.value_or("");
            row.ratio_percent = compute_entry_ratio(e.size, e.compressed);
            row.crc32 = e.crc32;
            rows.push_back(std::move(row));
        }
        sort_display_rows(rows, sort_col, ascending);
        return rows;
    }

    if (!cur_dir.empty()) {
        rows.push_back(make_parent_row(parent_archive_dir(cur_dir)));
    }

    std::unordered_map<std::string, std::size_t> dir_index;
    auto ensure_dir_row = [&](std::string_view dir_name, const std::string& full_dir_path) -> DisplayRow& {
        const std::string key(dir_name);
        if (const auto it = dir_index.find(key); it != dir_index.end()) {
            return rows[it->second];
        }
        DisplayRow row{};
        row.is_dir = true;
        row.display_name = key;
        row.full_path = full_dir_path;
        row.type_label = classify_file_type_label(dir_name, true);
        row.icon = IconId::FolderClosed;
        dir_index.emplace(key, rows.size());
        rows.push_back(std::move(row));
        return rows.back();
    };

    for (const auto& e : entries) {
        const std::string norm = norm_entry_name(e.name);
        if (norm.empty()) continue;

        std::string_view rel = norm;
        if (!prefix.empty()) {
            if (!norm.starts_with(prefix)) continue;
            rel = std::string_view(norm).substr(prefix.size());
        }
        if (rel.empty()) continue;

        const std::size_t slash = rel.find('/');
        if (slash != std::string_view::npos) {
            const std::string_view child_dir = rel.substr(0, slash);
            if (child_dir.empty() || child_dir == ".") continue;
            if (apply_filter && !select_matches(filter_mask, child_dir)) continue;
            const std::string full_dir =
                prefix.empty() ? std::string(child_dir) : (prefix + std::string(child_dir));
            (void)ensure_dir_row(child_dir, full_dir);
            continue;
        }

        if (apply_filter && !select_matches(filter_mask, rel)) continue;

        if (e.is_dir) {
            DisplayRow& dir_row = ensure_dir_row(rel, norm);
            if (dir_row.modified.empty() && e.modified) {
                dir_row.modified = *e.modified;
            }
            dir_row.encrypted = dir_row.encrypted || e.encrypted;
        } else {
            DisplayRow row{};
            row.is_dir = false;
            set_file_kind(row, rel);
            row.encrypted = e.encrypted;
            row.display_name = std::string(rel);
            row.full_path = norm;
            row.size = e.size;
            row.packed = e.compressed;
            row.modified = e.modified.value_or("");
            row.ratio_percent = compute_entry_ratio(e.size, e.compressed);
            row.crc32 = e.crc32;
            rows.push_back(std::move(row));
        }
    }

    sort_display_rows(rows, sort_col, ascending);
    return rows;
}

std::vector<DisplayRow> list_filesystem_folder(
    const fs::path& dir,
    std::string_view filter_mask,
    SortColumn sort_col,
    bool ascending) {
    std::vector<DisplayRow> rows;
    std::error_code ec;
    if (dir.empty() || !fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
        return rows;
    }

    fs::path clean_dir = dir.lexically_normal();
    if (clean_dir != clean_dir.root_path() && !clean_dir.has_filename()) {
        clean_dir = clean_dir.parent_path();
    }
    if (clean_dir != clean_dir.root_path() && clean_dir.has_parent_path()) {
        const fs::path parent = clean_dir.parent_path();
        if (!parent.empty() && parent != clean_dir) {
            rows.push_back(make_parent_row(path_to_utf8(parent)));
        }
    }

    const bool apply_filter = has_filter_tokens(filter_mask);
    const auto file_now = fs::file_time_type::clock::now();
    const auto sys_now = std::chrono::system_clock::now();

    for (fs::directory_iterator it(clean_dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        const fs::path entry_path = it->path();
        const std::string name = path_to_utf8(entry_path.filename());
        if (name.empty()) continue;

        if (apply_filter && !select_matches(filter_mask, name)) {
            continue;
        }

        std::error_code item_ec;
        const bool is_d = it->is_directory(item_ec);
        std::uint64_t fsize = 0;
        if (!is_d) {
            const auto sz = it->file_size(item_ec);
            if (!item_ec) fsize = sz;
        }

        std::string mod_str;
        std::error_code time_ec;
        const auto ftime = it->last_write_time(time_ec);
        if (!time_ec) {
            const auto sys_tp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                ftime - file_now + sys_now);
            const auto t = std::chrono::system_clock::to_time_t(sys_tp);
            if (auto formatted = format_timestamp(static_cast<std::int64_t>(t))) {
                mod_str = std::move(*formatted);
            }
        }

        DisplayRow row{};
        row.is_dir = is_d;
        row.is_archive = !is_d && detect_archive_ext_sv(name).has_value();
        row.display_name = name;
        row.full_path = path_to_utf8(entry_path);
        row.size = fsize;
        row.type_label = classify_file_type_label(name, is_d);
        row.modified = std::move(mod_str);
        row.icon = classify_file_icon(name, is_d);
        rows.push_back(std::move(row));
    }

    sort_display_rows(rows, sort_col, ascending);
    return rows;
}

SummaryStats compute_archive_summary(std::span<const archiver::Entry> entries) noexcept {
    SummaryStats stats{};
    for (const auto& e : entries) {
        if (e.is_dir) {
            ++stats.dir_count;
        } else {
            ++stats.file_count;
            stats.total_size += e.size;
            if (e.compressed) {
                stats.total_packed += *e.compressed;
            }
        }
    }
    stats.overall_ratio_percent = compute_ratio_int(stats.total_size, stats.total_packed);
    return stats;
}

SummaryStats compute_rows_summary(
    std::span<const DisplayRow> rows,
    std::span<const std::size_t> selected_indices) noexcept {
    SummaryStats stats{};
    for (const std::size_t idx : selected_indices) {
        if (idx >= rows.size()) continue;
        const auto& row = rows[idx];
        if (row.is_parent_link) continue;
        if (row.is_dir) {
            ++stats.dir_count;
        } else {
            ++stats.file_count;
            stats.total_size += row.size;
            if (row.packed) {
                stats.total_packed += *row.packed;
            }
        }
    }
    stats.overall_ratio_percent = compute_ratio_int(stats.total_size, stats.total_packed);
    return stats;
}

std::string format_ratio_percent(
    std::uint64_t size,
    std::optional<std::uint64_t> packed) noexcept {
    const auto pct = compute_entry_ratio(size, packed);
    if (!pct.has_value()) return {};
    return std::to_string(*pct) + "%";
}

IconId classify_file_icon(std::string_view name, bool is_dir) noexcept {
    if (is_dir) return IconId::FolderClosed;
    return icon_for(classify_name(name));
}

std::string classify_file_type_label(std::string_view name, bool is_dir) {
    if (is_dir) return "檔案資料夾";
    return type_label_for(classify_name(name));
}

}  // namespace archiver::gui
