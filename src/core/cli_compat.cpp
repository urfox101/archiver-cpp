#include "archiver/cli_compat.hpp"

#include <array>
#include <string_view>

namespace archiver::cli {
namespace {

constexpr std::array<std::string_view, 4> kIgnoredExact{"-r", "-r-", "-r0", "-bd"};
constexpr std::array<std::string_view, 4> kIgnoredPrefixes{"-bso", "-bse", "-bsp", "-mmt"};

// rarc's own options that take a value; their value must not be reinterpreted.
constexpr std::array<std::string_view, 17> kValueOptions{
    "-o",          "--out",     "-p",        "--password", "-l",           "--level",
    "--overwrite", "-f",        "--format",  "--prefix",   "--src-password", "-m",
    "--message",   "--max",     "--include", "--exclude",  "--algo"};

[[nodiscard]] bool all_digits(std::string_view s) noexcept {
    if (s.empty()) return false;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

}  // namespace

bool option_takes_value(std::string_view arg) noexcept {
    for (const auto opt : kValueOptions) {
        if (arg == opt) return true;
    }
    return false;
}

bool has_wildcard(std::string_view text) noexcept {
    return text.find_first_of("*?") != std::string_view::npos;
}

NormalizedArgs normalize_switches(std::span<const std::string> args) {
    NormalizedArgs out;
    auto& v = out.args;
    const auto emit = [&](std::string_view opt, std::string_view value) {
        v.emplace_back(opt);
        v.emplace_back(value);
    };
    const auto fail = [&](std::string message) {
        out.error = std::move(message);
        return out;
    };

    bool positional_only = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (positional_only || a.size() < 2 || a.front() != '-') {
            v.emplace_back(a);
            continue;
        }
        if (a == "--") {
            positional_only = true;
            out.positional_from = v.size();
            continue;
        }
        if (a == "--json") {
            out.json = true;
            continue;
        }
        if (option_takes_value(a)) {
            v.emplace_back(a);
            if (i + 1 < args.size()) v.push_back(args[++i]);
            continue;
        }
        if (a.starts_with("--")) {
            v.emplace_back(a);
            continue;
        }

        bool ignored = false;
        for (const auto x : kIgnoredExact) ignored = ignored || a == x;
        for (const auto x : kIgnoredPrefixes) ignored = ignored || a.starts_with(x);
        if (ignored) continue;

        if (a == "-y" || a == "-aoa" || a == "-o+") {
            emit("--overwrite", "replace");
        } else if (a == "-aos" || a == "-o-") {
            emit("--overwrite", "skip");
        } else if (a == "-aou" || a == "-aot" || a == "-or") {
            emit("--overwrite", "rename");
        } else if (a.starts_with("-mx")) {
            std::string_view level = a.substr(3);
            if (level.starts_with('=')) level.remove_prefix(1);
            if (!all_digits(level)) return fail("invalid compression level switch: " + std::string(a));
            emit("-l", level);
        } else if (a.size() > 2 && a[1] == 'm' && all_digits(a.substr(2))) {
            emit("-l", a.substr(2));  // WinRAR -m0..-m5
        } else if (a.starts_with("-scrc")) {
            const std::string_view method = a.substr(5);
            if (method.empty()) return fail("missing hash method in " + std::string(a));
            emit("--algo", method);
        } else if (a.starts_with("-ir!") || a.starts_with("-xr!")) {
            if (a.size() == 4) return fail("missing file mask in " + std::string(a));
            emit(a[1] == 'i' ? "--include" : "--exclude", a.substr(4));
        } else if (a.starts_with("-i!") || a.starts_with("-x!")) {
            if (a.size() == 3) return fail("missing file mask in " + std::string(a));
            emit(a[1] == 'i' ? "--include" : "--exclude", a.substr(3));
        } else if (a.starts_with("-n") && a.size() > 2) {
            emit("--include", a.substr(2));  // WinRAR -n<mask>
        } else if (a.starts_with("-x") && a.size() > 2) {
            emit("--exclude", a.substr(2));  // WinRAR -x<mask>
        } else if (a.starts_with("-t") && a.size() > 2) {
            emit("-f", a.substr(2));
        } else if (a.starts_with("-o") && a.size() > 2) {
            emit("-o", a.substr(2));
        } else if (a.starts_with("-p") && a.size() > 2) {
            emit("-p", a.substr(2));
        } else {
            v.emplace_back(a);  // let the command report it as unknown
        }
    }
    if (!positional_only) out.positional_from = v.size();
    return out;
}

}  // namespace archiver::cli
