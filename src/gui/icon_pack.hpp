#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver::gui {

/// Logical icon identifiers matching the Win32 embedded resource IDs (201..223).
enum class IconId : int {
    App = 0,
    Add,
    ExtractTo,
    Test,
    View,
    Delete,
    Find,
    Wizard,
    Info,
    Comment,
    Convert,
    Password,
    Report,
    Up,
    FolderClosed,
    FolderOpen,
    Archive,
    FileGeneric,
    FileText,
    FileImage,
    Lock,
    Drive,
    Favorites,
    Count
};

/// Static metadata describing a single icon slot in a theme pack.
struct IconSpec {
    IconId id;
    std::string_view key;
    std::string_view filename;
    int resource_id;
};

/// Complete set of validated SVG documents and metadata for a theme pack.
struct IconPack {
    std::string name{};
    std::string version{};
    std::string description{};
    std::filesystem::path source_dir{};
    std::array<std::string, static_cast<std::size_t>(IconId::Count)> svgs{};
};

/// Returns the ordered catalog of all 23 icons.
[[nodiscard]] std::span<const IconSpec> icon_catalog() noexcept;

/// Returns catalog metadata for a specific IconId (falls back safely if out of range).
[[nodiscard]] const IconSpec& icon_spec(IconId id) noexcept;

/// Validates that svg_text is non-empty, < 1 MiB, and has a well-formed <svg> root element.
[[nodiscard]] bool validate_svg_document(std::string_view svg_text) noexcept;

/// Loads and validates a full 23-icon SVG pack from a directory.
/// Reads pack.json when present via archiver::json::parse and falls back to catalog filenames.
/// Throws ArchiverError if the directory, manifest, or any SVG file is missing or invalid.
[[nodiscard]] IconPack load_icon_pack_from_dir(const std::filesystem::path& dir);

/// Lists subdirectories under themes_root that contain pack.json or at least one .svg file.
[[nodiscard]] std::vector<std::filesystem::path> discover_icon_packs(
    const std::filesystem::path& themes_root);

/// Exports pack.json and all 23 SVG files cleanly into dest_dir.
/// Throws ArchiverError on invalid SVG content or filesystem I/O failure.
void export_icon_pack(const IconPack& pack, const std::filesystem::path& dest_dir);

#ifdef _WIN32
/// Loads the default SVG icon pack embedded as RCDATA resources in the current executable.
[[nodiscard]] IconPack load_embedded_icon_pack();
#endif

}  // namespace archiver::gui
