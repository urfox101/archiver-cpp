#include "app_args.hpp"
#include "archiver/archive_ops.hpp"

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// shellapi.h requires Win32 types from windows.h.
#include <shellapi.h>

#include <array>
#include <iostream>

namespace archiver::app {
namespace {
namespace fs = std::filesystem;

fs::path staging_directory(const fs::path& parent) {
    const std::wstring prefix = L".archiver-" + std::to_wstring(GetCurrentProcessId()) + L"-";
    for (unsigned i = 0; i < 1024; ++i) {
        const auto dir = parent / (prefix + std::to_wstring(i));
        if (CreateDirectoryW(dir.c_str(), nullptr)) return dir;
        const DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS)
            throw std::system_error(static_cast<int>(error), std::system_category(),
                                    "Create staging directory");
    }
    throw ArchiverError::io("No free staging directory in " + path_to_utf8(parent));
}

fs::path publish(const fs::path& staged, const fs::path& parent, std::wstring stem, bool compress) {
    // Windows normalizes trailing dots and spaces, including "." and "..".
    const auto last = stem.find_last_not_of(L". ");
    stem = last == std::wstring::npos ? L"archive" : stem.substr(0, last + 1);
    for (unsigned index = 1; index <= 100000; ++index) {
        auto name = stem;
        if (index > 1) name += L" (" + std::to_wstring(index) + L")";
        if (compress) name += L".zip";
        const auto output = parent / name;
        // Same-volume rename without MOVEFILE_REPLACE_EXISTING is atomic even if
        // two Explorer processes have chosen the same output name.
        if (MoveFileExW(staged.c_str(), output.c_str(), 0)) return output;
        const DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS &&
            GetFileAttributesW(output.c_str()) == INVALID_FILE_ATTRIBUTES)
            throw std::system_error(static_cast<int>(error), std::system_category(),
                                    "Publish " + path_to_utf8(output));
    }
    throw ArchiverError::io("No free output name in " + path_to_utf8(parent));
}
}  // namespace

std::vector<std::string> windows_arguments() {
    int count{};
    auto* argv = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!argv) throw ArchiverError::io("Cannot read the Windows command line");
    auto release = make_scope_guard([&]() noexcept { LocalFree(argv); });
    std::vector<std::string> args;
    for (int i = 1; i < count; ++i) args.push_back(path_to_utf8(argv[i]));
    return args;
}

int run_explorer_action(const fs::path& selection, bool compress) {
    // Stage beside the selected item so files and directories can be published
    // transactionally, including on removable drives and network shares.
    try {
        auto input = fs::absolute(selection).lexically_normal();
        if (!input.has_filename()) input = input.parent_path();
        if (input == input.root_path() || input.filename().empty()) {
            throw ArchiverError::unsupported("Select a file or folder inside a drive");
        }
        const auto parent = input.parent_path();
        const auto stage = staging_directory(parent);
        auto cleanup = make_scope_guard([&]() noexcept {
            std::error_code ec;
            fs::remove_all(stage, ec);
        });
        const auto staged = stage / (compress ? L"contents.zip" : L"contents");
        if (compress) {
            const std::array<fs::path, 1> files{input};
            create(staged, files, CreateOptions{});
        } else {
            fs::create_directory(staged);
            extract(input, staged);
        }
        const auto stem = compress ? input.filename() : utf8_to_path(archive_stem(input));
        const auto output = publish(staged, parent, stem.native(), compress);
        std::cout << "OK   " << path_to_utf8(output) << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Archiver: " << e.what() << '\n';
        const auto message = utf8_to_path(e.what()).wstring();
        MessageBoxW(nullptr, message.c_str(), L"Archiver", MB_OK | MB_ICONERROR);
        return 1;
    }
}
}  // namespace archiver::app
