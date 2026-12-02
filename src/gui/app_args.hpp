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
#endif

}  // namespace archiver::app
