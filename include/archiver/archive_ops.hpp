#pragma once

#include "archiver/types.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver {

// Worker thread count (respects ARCHIVER_THREADS env var, clamped 1..64).
[[nodiscard]] unsigned int threads() noexcept;

// Format Unix timestamp as local "YYYY-MM-DD HH:MM".
[[nodiscard]] std::optional<std::string> format_timestamp(std::int64_t unix_secs);

// Suggests output archive path for given inputs and format.
[[nodiscard]] std::filesystem::path suggest_output(
    std::span<const std::filesystem::path> inputs,
    Format fmt);

// Core archive operations
[[nodiscard]] std::vector<Entry> list(
    const std::filesystem::path& archive,
    const std::optional<std::string>& password = std::nullopt);

[[nodiscard]] std::uint64_t test(
    const std::filesystem::path& archive,
    const std::optional<std::string>& password = std::nullopt,
    const Progress& progress = Progress::none());

void extract(
    const std::filesystem::path& archive,
    const std::filesystem::path& dest,
    const std::optional<std::string>& password = std::nullopt,
    const std::optional<std::vector<std::string>>& selected = std::nullopt,
    const Progress& progress = Progress::none());

[[nodiscard]] ExtractStats extract_with(
    const std::filesystem::path& archive,
    const std::filesystem::path& dest,
    const std::optional<std::string>& password = std::nullopt,
    const std::optional<std::vector<std::string>>& selected = std::nullopt,
    const ExtractOptions& opts = ExtractOptions{},
    const Progress& progress = Progress::none());

void create(
    const std::filesystem::path& output,
    std::span<const std::filesystem::path> inputs,
    const CreateOptions& opts,
    const Progress& progress = Progress::none());

void add(
    const std::filesystem::path& archive,
    std::span<const std::filesystem::path> inputs,
    std::string_view prefix,
    const CreateOptions& opts,
    const Progress& progress = Progress::none());

void remove_entries(
    const std::filesystem::path& archive,
    std::span<const std::string> names,
    const std::optional<std::string>& password = std::nullopt,
    const Progress& progress = Progress::none());

void rename_entry(
    const std::filesystem::path& archive,
    std::string_view from_name,
    std::string_view to_name,
    const std::optional<std::string>& password = std::nullopt,
    const Progress& progress = Progress::none());

[[nodiscard]] std::optional<std::string> read_comment(const std::filesystem::path& archive);

void set_comment(
    const std::filesystem::path& archive,
    std::string_view comment,
    const Progress& progress = Progress::none());

[[nodiscard]] EntryData read_entry(
    const std::filesystem::path& archive,
    std::string_view name,
    const std::optional<std::string>& password = std::nullopt,
    std::size_t max_bytes = 256U * 1024U,
    const Progress& progress = Progress::none());

// Batch operations
[[nodiscard]] std::filesystem::path batch_dest_path(
    const std::filesystem::path& archive,
    const BatchDest& dest);

[[nodiscard]] std::vector<BatchItemResult> create_each(
    std::span<const std::filesystem::path> inputs,
    const std::optional<std::filesystem::path>& out_dir,
    const CreateOptions& opts,
    const Progress& progress = Progress::none());

[[nodiscard]] std::vector<BatchItemResult> extract_each_with(
    std::span<const std::filesystem::path> archives,
    const BatchDest& dest,
    const std::optional<std::string>& password = std::nullopt,
    const ExtractOptions& opts = ExtractOptions{},
    const Progress& progress = Progress::none());

// Format conversion
[[nodiscard]] std::filesystem::path convert_output(
    const std::filesystem::path& src,
    Format fmt);

void convert(
    const std::filesystem::path& src,
    const std::filesystem::path& dst,
    const CreateOptions& opts,
    const std::optional<std::string>& src_password = std::nullopt,
    const Progress& progress = Progress::none());

// Preview content classification
inline constexpr std::size_t kMaxTextPreviewBytes = 256U * 1024U;
inline constexpr std::size_t kMaxImagePreviewBytes = 32U * 1024U * 1024U;

enum class PreviewKind {
    Text,
    Image,
    Hex,
};

struct PreviewContent {
    PreviewKind kind{PreviewKind::Hex};
    std::string mime_or_encoding{};
    std::string display_text{};
    bool truncated{false};
};

[[nodiscard]] PreviewContent classify_preview(
    std::span<const std::uint8_t> data,
    std::string_view entry_name = {},
    bool truncated = false);

[[nodiscard]] std::string format_hex_dump(
    std::span<const std::uint8_t> data,
    std::size_t max_bytes = 16U * 1024U);

// Helpers used across overwrite/convert/edit
[[nodiscard]] std::pair<std::string, std::string> split_name_for_rename(std::string_view filename);

}  // namespace archiver
