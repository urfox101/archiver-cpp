#pragma once

#include "archiver/types.hpp"

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver::app {

enum class ActionKind {
    None,
    Open,
    ExtractHere,
    ExtractToFolder,
    ExtractTo,
    Compress,
    CompressTo,
    Test,
    RegisterShell,
    UnregisterShell,
    Help,
};

struct Invocation {
    ActionKind kind{ActionKind::None};
    bool collect{false};
    std::optional<Format> compress_format{};
    std::vector<std::filesystem::path> files{};
};

[[nodiscard]] Invocation parse_invocation(std::span<const std::string> args);
[[nodiscard]] std::string_view usage_text() noexcept;

#if defined(_WIN32)
int run_win32_gui(const std::optional<std::filesystem::path>& initial_archive);
int run_win32_gui(const Invocation& invocation);
std::vector<std::string> windows_arguments();
int run_explorer_action(const std::filesystem::path& input, bool compress);
int run_shell_extract_here(const std::filesystem::path& archive);
int run_shell_test(const std::filesystem::path& archive);
int run_shell_hash(std::string_view algorithm, const std::filesystem::path& input);
#endif

}  // namespace archiver::app
