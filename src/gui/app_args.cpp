#include "app_args.hpp"

namespace archiver::app {

namespace {

constexpr std::string_view kUsage =
    "Usage: archiver [--collect] [OPTION] [FILES...]\n"
    "  <archive>                          open archive\n"
    "  --open <archive>                   open archive\n"
    "  --extract-here <archives...>       extract next to each archive\n"
    "  --extract-to-folder <archives...>  extract into <dir>/<archive name>/\n"
    "  --extract-to <archives...>         extract to destination folder\n"
    "  --compress <files/folders...>      compress files/folders\n"
    "  --compress-to <fmt> <files...>     compress next to inputs without dialog\n"
    "  --test <archives...>               test archive integrity\n"
    "  --collect                          aggregate Explorer multi-select paths\n"
    "  -- <files...>                      treat the rest as paths, even if they start with -\n"
    "  --register-shell                   install right-click menu integration\n"
    "  --unregister-shell                 remove right-click menu integration\n"
#ifdef _WIN32
    "  --shell-compress <file/folder>     create a new ZIP next to the selected item\n"
    "  --shell-extract <archive>          extract into a new sibling folder\n"
    "  --shell-extract-here <archive>     extract beside the archive, renaming collisions\n"
    "  --shell-test <archive>             test an archive and show the result\n"
    "  --shell-hash <crc32|sha256> <path> show CRC-32 or SHA-256 checksums\n"
#endif
    "  -h, --help                         show this help\n";

}  // namespace

std::string_view usage_text() noexcept { return kUsage; }

Invocation parse_invocation(std::span<const std::string> raw_args) {
    Invocation inv{};
    std::size_t idx = 0;
    if (idx < raw_args.size() && raw_args[idx] == "--collect") {
        inv.collect = true;
        ++idx;
        if (idx >= raw_args.size()) {
            throw ArchiverError::unsupported("--collect must be followed by an option");
        }
    }
    if (idx >= raw_args.size()) {
        inv.kind = ActionKind::None;
        return inv;
    }

    const std::string& first = raw_args[idx];
    auto rest_paths = [&](std::size_t start) {
        std::vector<std::filesystem::path> out;
        for (std::size_t i = start; i < raw_args.size(); ++i) {
            out.push_back(utf8_to_path(raw_args[i]));
        }
        return out;
    };

    if (first == "-h" || first == "--help") {
        inv.kind = ActionKind::Help;
        return inv;
    }
    if (first == "--register-shell") {
        inv.kind = ActionKind::RegisterShell;
        return inv;
    }
    if (first == "--unregister-shell") {
        inv.kind = ActionKind::UnregisterShell;
        return inv;
    }
    if (first == "--open") {
        if (raw_args.size() - idx != 2) {
            throw ArchiverError::unsupported("--open requires exactly one archive");
        }
        inv.kind = ActionKind::Open;
        inv.files.push_back(utf8_to_path(raw_args[idx + 1]));
        return inv;
    }
    if (first == "--extract-here") {
        inv.files = rest_paths(idx + 1);
        if (inv.files.empty()) throw ArchiverError::unsupported("--extract-here requires files");
        inv.kind = ActionKind::ExtractHere;
        return inv;
    }
    if (first == "--extract-to-folder") {
        inv.files = rest_paths(idx + 1);
        if (inv.files.empty()) {
            throw ArchiverError::unsupported("--extract-to-folder requires files");
        }
        inv.kind = ActionKind::ExtractToFolder;
        return inv;
    }
    if (first == "--extract-to") {
        inv.files = rest_paths(idx + 1);
        if (inv.files.empty()) throw ArchiverError::unsupported("--extract-to requires files");
        inv.kind = ActionKind::ExtractTo;
        return inv;
    }
    if (first == "--compress") {
        inv.files = rest_paths(idx + 1);
        if (inv.files.empty()) throw ArchiverError::unsupported("--compress requires files");
        inv.kind = ActionKind::Compress;
        return inv;
    }
    if (first == "--test") {
        inv.files = rest_paths(idx + 1);
        if (inv.files.empty()) throw ArchiverError::unsupported("--test requires files");
        inv.kind = ActionKind::Test;
        return inv;
    }
    if (first == "--compress-to") {
        if (raw_args.size() - idx < 3) {
            throw ArchiverError::unsupported("--compress-to requires <fmt> <files...>");
        }
        const auto fmt = parse_writable_format(raw_args[idx + 1]);
        if (!fmt) {
            throw ArchiverError::unsupported("unknown writable format: " + raw_args[idx + 1]);
        }
        inv.kind = ActionKind::CompressTo;
        inv.compress_format = *fmt;
        inv.files = rest_paths(idx + 2);
        return inv;
    }
    // `--` ends option parsing: what follows is paths, even if it starts with '-'.
    const bool terminated = first == "--";
    if (!terminated && first.starts_with("-")) {
        throw ArchiverError::unsupported("unknown option: " + first);
    }
    if (terminated) {
        ++idx;
        if (idx >= raw_args.size()) throw ArchiverError::unsupported("-- requires files");
    }

    // Positional paths: single archive -> Open, multiple paths -> Compress
    inv.files = rest_paths(idx);
    inv.kind = (inv.files.size() == 1) ? ActionKind::Open : ActionKind::Compress;
    return inv;
}

}  // namespace archiver::app
