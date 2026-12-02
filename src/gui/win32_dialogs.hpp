#pragma once

#if defined(_WIN32)

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include "archiver/archive_ops.hpp"
#include "archiver/types.hpp"
#include "archiver/utils.hpp"
#include "gui_model.hpp"
#include "icon_pack.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver::app {

// UTF-8 <-> UTF-16 conversion helpers
[[nodiscard]] std::wstring utf8_to_wide(std::string_view s);
[[nodiscard]] std::string wide_to_utf8(std::wstring_view w);

// Per-monitor DPI helpers and Win32 system font factories
[[nodiscard]] UINT window_dpi(HWND hwnd) noexcept;
[[nodiscard]] int scale_px(int px, UINT dpi) noexcept;
[[nodiscard]] HFONT create_ui_font(UINT dpi, bool bold = false, int extra_pt = 0);
[[nodiscard]] HFONT create_mono_font(UINT dpi);

// Writable formats natively supported by archiver_core
[[nodiscard]] std::span<const Format> supported_create_formats() noexcept;
[[nodiscard]] std::size_t format_index_clamped(std::size_t idx) noexcept;

// Standard Win32 / Shell file & folder pickers
[[nodiscard]] std::optional<std::filesystem::path> pick_open_archive(HWND owner);
[[nodiscard]] std::vector<std::filesystem::path> pick_open_files(HWND owner);
[[nodiscard]] std::optional<std::filesystem::path> pick_save_archive(
    HWND owner,
    const std::filesystem::path& initial_path,
    Format fmt);
[[nodiscard]] std::optional<std::filesystem::path> pick_save_report(
    HWND owner,
    const std::filesystem::path& archive_path);
[[nodiscard]] std::optional<std::filesystem::path> pick_folder(
    HWND owner,
    const std::wstring& title,
    const std::filesystem::path& initial_dir = {});

// Background worker modal progress dialog
struct ProgressRunResult {
    bool completed{false};
    bool cancelled{false};
    std::string error_message{};
};

[[nodiscard]] ProgressRunResult run_with_progress_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& title,
    std::function<void(const Progress&)> work);

// 1. 加入壓縮檔
struct AddArchiveDialogInput {
    std::filesystem::path default_output{};
    Format default_format{Format::Zip};
    std::string internal_prefix{};
    std::string default_password{};
    bool adding_to_existing{false};
    std::size_t input_count{0};
};

struct AddArchiveDialogResult {
    std::filesystem::path output_path{};
    Format format{Format::Zip};
    std::optional<int> level{};
    std::optional<std::string> password{};
    std::string prefix{};
};

[[nodiscard]] std::optional<AddArchiveDialogResult> show_add_archive_dialog(
    HWND owner,
    HFONT ui_font,
    const AddArchiveDialogInput& input);

// 2. 解壓縮路徑及選項
struct ExtractDialogInput {
    std::filesystem::path default_dest{};
    bool has_selection{false};
    Overwrite default_overwrite{Overwrite::Replace};
    bool default_test_after{false};
    std::string default_password{};
    bool allow_password{true};
};

struct ExtractDialogResult {
    std::filesystem::path dest_dir{};
    bool selected_only{false};
    Overwrite overwrite{Overwrite::Replace};
    std::optional<std::string> password{};
    bool test_after{false};
};

[[nodiscard]] std::optional<ExtractDialogResult> show_extract_dialog(
    HWND owner,
    HFONT ui_font,
    const ExtractDialogInput& input);

// 3. 輸入密碼
[[nodiscard]] std::optional<std::string> show_password_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& title,
    const std::wstring& prompt,
    std::string_view initial_password = {});

// 4. 壓縮檔註解
[[nodiscard]] std::optional<std::string> show_comment_dialog(
    HWND owner,
    HFONT ui_font,
    std::string_view initial_comment,
    bool read_only = false);

// 5. 尋找檔案
struct FindFilesEntry {
    std::string name{};
    std::string folder{};
    std::string full_path{};
    std::uint64_t size{0};
    bool is_dir{false};
    std::string type_label{};
};

[[nodiscard]] std::optional<std::string> show_find_files_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& scope_label,
    std::function<std::vector<FindFilesEntry>(std::string_view mask)> search_fn);

// 6. 壓縮檔資訊
struct ArchiveInfoDialogInput {
    std::filesystem::path archive_path{};
    std::string format_label{};
    archiver::gui::SummaryStats stats{};
    std::uint64_t archive_file_size{0};
    bool has_encrypted{false};
    std::string comment{};
};

void show_archive_info_dialog(
    HWND owner,
    HFONT ui_font,
    const ArchiveInfoDialogInput& info);

// 7. 轉換壓縮檔格式
struct ConvertDialogInput {
    std::filesystem::path source_path{};
    Format default_format{Format::TarZst};
    std::string default_password{};
};

struct ConvertDialogResult {
    std::filesystem::path output_path{};
    Format target_format{Format::TarZst};
    std::optional<int> level{};
    std::optional<std::string> src_password{};
    std::optional<std::string> dst_password{};
};

[[nodiscard]] std::optional<ConvertDialogResult> show_convert_dialog(
    HWND owner,
    HFONT ui_font,
    const ConvertDialogInput& input);

// 8. Archiver 精靈
enum class WizardAction {
    ExtractArchive = 0,
    CreateArchive = 1,
    AddToExisting = 2,
};

[[nodiscard]] std::optional<WizardAction> show_wizard_dialog(
    HWND owner,
    HFONT ui_font,
    WizardAction default_action);

// 9. 設定
[[nodiscard]] std::optional<Settings> show_settings_dialog(
    HWND owner,
    HFONT ui_font,
    const Settings& current);

// 10. 重新命名 / 選擇群組 / 關於 Archiver / 整理我的最愛 / 檢視檔案 / 快速鍵
[[nodiscard]] std::optional<std::string> show_text_prompt_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& title,
    const std::wstring& label_text,
    std::string_view initial_text,
    const std::wstring& cue_banner = L"");

void show_about_dialog(
    HWND owner,
    HFONT ui_font,
    const archiver::gui::IconPack& pack);

struct OrganizeFavoritesResult {
    std::vector<std::filesystem::path> updated{};
    std::optional<std::filesystem::path> open_target{};
};

[[nodiscard]] std::optional<OrganizeFavoritesResult> show_organize_favorites_dialog(
    HWND owner,
    HFONT ui_font,
    std::vector<std::filesystem::path> favorites);

void show_file_viewer_dialog(
    HWND owner,
    HFONT ui_font,
    HFONT mono_font,
    const std::wstring& title,
    const PreviewContent& preview,
    std::span<const std::uint8_t> raw_bytes);

void show_shortcuts_dialog(HWND owner, HFONT ui_font);

}  // namespace archiver::app

#endif  // _WIN32
