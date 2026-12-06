#include "app_args.hpp"

#include "archiver/archive_ops.hpp"
#include "archiver/utils.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#endif

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

#ifdef _WIN32
bool is_stream_connected(DWORD std_handle_id) noexcept {
    const HANDLE handle = ::GetStdHandle(std_handle_id);
    return handle != nullptr && handle != INVALID_HANDLE_VALUE &&
           ::GetFileType(handle) != FILE_TYPE_UNKNOWN;
}

void attach_parent_console_if_needed() noexcept {
    const bool has_stdout = is_stream_connected(STD_OUTPUT_HANDLE);
    const bool has_stderr = is_stream_connected(STD_ERROR_HANDLE);
    if (has_stdout && has_stderr) return;
    if (!::AttachConsole(ATTACH_PARENT_PROCESS)) return;

    if (!has_stdout && std::freopen("CONOUT$", "w", stdout) != nullptr) {
        std::cout.clear();
    }
    if (!has_stderr && std::freopen("CONOUT$", "w", stderr) != nullptr) {
        std::cerr.clear();
    }
}
#endif

int run_app(int argc, char** argv) {
    try {
#ifdef _WIN32
        (void)argc;
        (void)argv;
        const auto args = archiver::app::windows_arguments();
        if (args.size() == 2 && (args[0] == "--shell-compress" || args[0] == "--shell-extract")) {
            return archiver::app::run_explorer_action(archiver::utf8_to_path(args[1]),
                                                     args[0] == "--shell-compress");
        }
        if (args.size() == 2 && args[0] == "--shell-extract-here") {
            return archiver::app::run_shell_extract_here(archiver::utf8_to_path(args[1]));
        }
        if (args.size() == 2 && args[0] == "--shell-test") {
            return archiver::app::run_shell_test(archiver::utf8_to_path(args[1]));
        }
        if (args.size() == 3 && args[0] == "--shell-hash") {
            return archiver::app::run_shell_hash(args[1], archiver::utf8_to_path(args[2]));
        }
#else
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
#endif
        const auto inv = archiver::app::parse_invocation(args);
        const auto progress = archiver::Progress::none();

        switch (inv.kind) {
            case archiver::app::ActionKind::Help:
#ifdef _WIN32
                attach_parent_console_if_needed();
#endif
                std::cout << archiver::app::usage_text();
                return 0;

            case archiver::app::ActionKind::RegisterShell: {
#ifdef _WIN32
                attach_parent_console_if_needed();
                const auto self = archiver::shell::executable_path();
#else
                const std::filesystem::path self =
                    (argc > 0 && argv[0] != nullptr) ? std::filesystem::absolute(argv[0])
                                                     : std::filesystem::path("archiver");
#endif
                archiver::shell::register_shell(self);
                std::cout << "Shell integration registered.\n";
                return 0;
            }

            case archiver::app::ActionKind::UnregisterShell:
#ifdef _WIN32
                attach_parent_console_if_needed();
#endif
                archiver::shell::unregister_shell();
                std::cout << "Shell integration removed.\n";
                return 0;

            case archiver::app::ActionKind::ExtractHere: {
#ifdef _WIN32
                attach_parent_console_if_needed();
#endif
                const auto rs = archiver::extract_each_with(
                    inv.files, archiver::BatchDest::beside(), std::nullopt,
                    archiver::ExtractOptions{}, progress);
                bool any_fail = false;
                for (const auto& r : rs) {
                    if (!r.ok) {
                        any_fail = true;
                        std::cerr << "FAIL " << archiver::path_to_utf8(r.input) << ": "
                                  << r.error_message << '\n';
                    }
                }
                return any_fail ? 1 : 0;
            }

            case archiver::app::ActionKind::ExtractToFolder: {
#ifdef _WIN32
                attach_parent_console_if_needed();
#endif
                const auto rs = archiver::extract_each_with(
                    inv.files, archiver::BatchDest::beside_in_folder(), std::nullopt,
                    archiver::ExtractOptions{}, progress);
                bool any_fail = false;
                for (const auto& r : rs) {
                    if (!r.ok) {
                        any_fail = true;
                        std::cerr << "FAIL " << archiver::path_to_utf8(r.input) << ": "
                                  << r.error_message << '\n';
                    }
                }
                return any_fail ? 1 : 0;
            }

            case archiver::app::ActionKind::CompressTo: {
#ifdef _WIN32
                attach_parent_console_if_needed();
#endif
                const auto out = archiver::suggest_output(inv.files, *inv.compress_format);
                archiver::create(out, inv.files,
                                 archiver::CreateOptions{*inv.compress_format, std::nullopt,
                                                         std::nullopt},
                                 progress);
                std::cout << "OK   " << archiver::path_to_utf8(out) << '\n';
                return 0;
            }

            case archiver::app::ActionKind::Test: {
#ifdef _WIN32
                attach_parent_console_if_needed();
#endif
                bool any_fail = false;
                for (const auto& f : inv.files) {
                    try {
                        const auto n = archiver::test(f, std::nullopt, progress);
                        std::cout << "OK   " << archiver::path_to_utf8(f) << " (" << n
                                  << " files)\n";
                    } catch (const std::exception& e) {
                        any_fail = true;
                        std::cerr << "FAIL " << archiver::path_to_utf8(f) << ": " << e.what()
                                  << '\n';
                    }
                }
                return any_fail ? 1 : 0;
            }

            case archiver::app::ActionKind::None:
            case archiver::app::ActionKind::Open:
            case archiver::app::ActionKind::ExtractTo:
            case archiver::app::ActionKind::Compress: {
#if defined(_WIN32)
                return archiver::app::run_win32_gui(inv);
#else
                const std::optional<std::filesystem::path> initial =
                    inv.files.empty() ? std::nullopt
                                      : std::optional<std::filesystem::path>(inv.files.front());
                if (initial && std::filesystem::is_regular_file(*initial) &&
                    archiver::detect_format(*initial).has_value()) {
                    const auto entries = archiver::list(*initial);
                    const auto fmt = archiver::detect_format(*initial);
                    std::cout << archiver::generate_report(
                        *initial, fmt ? archiver::label(*fmt) : "Archive", entries,
                        archiver::ReportFormat::Text);
                    return 0;
                }
                std::cout << archiver::app::usage_text();
                return 0;
#endif
            }
        }
    } catch (const std::exception& e) {
#ifdef _WIN32
        attach_parent_console_if_needed();
#endif
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
    return 0;
}

}  // namespace

#ifdef _WIN32
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    return run_app(0, nullptr);
}
#else
int main(int argc, char** argv) {
    return run_app(argc, argv);
}
#endif
