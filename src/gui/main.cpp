#include "app_args.hpp"

#include "archiver/archive_ops.hpp"
#include "archiver/utils.hpp"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    try {
#ifdef _WIN32
        (void)argc;
        (void)argv;
        const auto args = archiver::app::windows_arguments();
        if (args.size() == 2 && (args[0] == "--shell-compress" || args[0] == "--shell-extract")) {
            return archiver::app::run_explorer_action(archiver::utf8_to_path(args[1]),
                                                     args[0] == "--shell-compress");
        }
#else
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
#endif
        const auto inv = archiver::app::parse_invocation(args);
        const auto progress = archiver::Progress::none();

        switch (inv.kind) {
            case archiver::app::ActionKind::Help:
                std::cout << archiver::app::usage_text();
                return 0;

            case archiver::app::ActionKind::RegisterShell: {
#ifdef _WIN32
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
                archiver::shell::unregister_shell();
                std::cout << "Shell integration removed.\n";
                return 0;

            case archiver::app::ActionKind::ExtractHere: {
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
                const auto out = archiver::suggest_output(inv.files, *inv.compress_format);
                archiver::create(out, inv.files,
                                 archiver::CreateOptions{*inv.compress_format, std::nullopt,
                                                         std::nullopt},
                                 progress);
                std::cout << "OK   " << archiver::path_to_utf8(out) << '\n';
                return 0;
            }

            case archiver::app::ActionKind::Test: {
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
                const std::optional<std::filesystem::path> initial =
                    inv.files.empty() ? std::nullopt
                                      : std::optional<std::filesystem::path>(inv.files.front());
#if defined(_WIN32)
                return archiver::app::run_win32_gui(initial);
#else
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
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
