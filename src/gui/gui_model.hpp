#pragma once

#include "archiver/types.hpp"
#include "icon_pack.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver::gui {

/// 7-column WinRAR-aligned file list sort keys.
enum class SortColumn {
    Name = 0,
    Size,
    Packed,
    Type,
    Modified,
    Ratio,
    Crc32
};

/// Single row rendered in the center file-list ListView (archive mode or browser mode).
struct DisplayRow {
    bool is_parent_link{false};
    bool is_dir{false};
    bool is_archive{false};
    bool encrypted{false};
    std::string display_name{};
    std::string full_path{};
    std::uint64_t size{0};
    std::optional<std::uint64_t> packed{};
    std::string type_label{};
    std::string modified{};
    std::optional<int> ratio_percent{};
    std::optional<std::uint32_t> crc32{};
    IconId icon{IconId::FileGeneric};
};

/// Node in the left archive folder tree pane.
struct ArchiveTreeNode {
    std::string name{};
    std::string rel_path{};
    std::vector<ArchiveTreeNode> children{};
};

/// Aggregate file/folder byte totals and overall compression ratio.
struct SummaryStats {
    std::size_t file_count{0};
    std::size_t dir_count{0};
    std::uint64_t total_size{0};
    std::uint64_t total_packed{0};
    int overall_ratio_percent{0};
};

/// Builds a deduplicated, alphabetically sorted folder tree from flat archive entries.
[[nodiscard]] ArchiveTreeNode build_archive_tree(
    std::string_view root_label,
    std::span<const archiver::Entry> entries);

/// Lists rows inside an archive folder (or flat file list when flat_view is true).
/// Includes a pinned '..' parent link row when !flat_view && !current_rel_dir.empty().
/// Filters non-parent rows with archiver::select_matches when filter_mask has tokens,
/// and sorts with '..' pinned first and directories pinned before files.
[[nodiscard]] std::vector<DisplayRow> list_archive_folder(
    std::span<const archiver::Entry> entries,
    std::string_view current_rel_dir,
    bool flat_view,
    std::string_view filter_mask,
    SortColumn sort_col,
    bool ascending);

/// Lists rows inside a local filesystem directory for WinRAR browser mode.
/// Includes '..' when dir has a parent directory, filters via archiver::select_matches,
/// and sorts with '..' pinned first and directories pinned before files.
[[nodiscard]] std::vector<DisplayRow> list_filesystem_folder(
    const std::filesystem::path& dir,
    std::string_view filter_mask,
    SortColumn sort_col,
    bool ascending);

/// Summarizes all entries in an archive.
[[nodiscard]] SummaryStats compute_archive_summary(
    std::span<const archiver::Entry> entries) noexcept;

/// Summarizes rows at selected_indices (ignores out-of-bounds indices and '..' parent rows).
[[nodiscard]] SummaryStats compute_rows_summary(
    std::span<const DisplayRow> rows,
    std::span<const std::size_t> selected_indices) noexcept;

/// Formats packed/size percentage (e.g. "50%") or "" when packed size is unavailable.
[[nodiscard]] std::string format_ratio_percent(
    std::uint64_t size,
    std::optional<std::uint64_t> packed) noexcept;

/// Classifies a filename or folder into a semantic IconId.
[[nodiscard]] IconId classify_file_icon(std::string_view name, bool is_dir) noexcept;

/// Returns a Traditional Chinese file type label (e.g. "檔案資料夾", "ZIP 壓縮檔").
[[nodiscard]] std::string classify_file_type_label(std::string_view name, bool is_dir);

/// Returns the parent archive relative folder path ("" for top-level or root).
[[nodiscard]] std::string parent_archive_dir(std::string_view rel_dir);

}  // namespace archiver::gui
