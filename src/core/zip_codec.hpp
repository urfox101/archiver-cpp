#pragma once

#include "archiver/types.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver::zip {

[[nodiscard]] std::vector<Entry> zip_list(
    const std::filesystem::path& archive,
    const std::optional<std::string>& password);

[[nodiscard]] std::uint64_t zip_test(
    const std::filesystem::path& archive,
    const std::optional<std::string>& password,
    const Progress& progress);

void zip_extract(
    const std::filesystem::path& archive,
    const std::filesystem::path& dest,
    const std::optional<std::string>& password,
    const std::optional<std::vector<std::string>>& selected,
    const Progress& progress);

void zip_create(
    const std::filesystem::path& output,
    std::span<const std::filesystem::path> inputs,
    int level,
    const std::optional<std::string>& password,
    const Progress& progress);

void zip_add(
    const std::filesystem::path& archive,
    std::span<const std::filesystem::path> inputs,
    std::string_view prefix,
    int level,
    const std::optional<std::string>& password,
    const Progress& progress);

void zip_delete(
    const std::filesystem::path& archive,
    std::span<const std::string> names,
    const Progress& progress);

void zip_rename(
    const std::filesystem::path& archive,
    std::string_view from_name,
    std::string_view to_name,
    const Progress& progress);

[[nodiscard]] std::optional<std::string> zip_read_comment(const std::filesystem::path& archive);

void zip_set_comment(
    const std::filesystem::path& archive,
    std::string_view comment,
    const Progress& progress);

[[nodiscard]] EntryData zip_read_entry(
    const std::filesystem::path& archive,
    std::string_view name,
    const std::optional<std::string>& password,
    std::size_t max_bytes,
    const Progress& progress);

}  // namespace archiver::zip
