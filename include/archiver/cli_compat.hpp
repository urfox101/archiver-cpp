#pragma once

// Translates 7-Zip / WinRAR command-line switches into rarc's own options so
// `rarc x a.zip -oout -pSecret -y -x!*.log` behaves like `7z x ...`.

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver::cli {

struct NormalizedArgs {
    std::vector<std::string> args{};
    std::optional<std::string> error{};  // usage error text, when set
    // args[i] with i >= positional_from came after `--` (which is not kept); equals
    // args.size() when there was no terminator.
    std::size_t positional_from{0};
    // `--json` seen in option position (before `--`, not as an option's value).
    bool json{false};

    // True when args[i] can only be a positional value: it came after `--` or it does
    // not start with '-'. Every command parser must classify arguments through this.
    [[nodiscard]] bool positional(std::size_t i) const noexcept {
        return i >= positional_from || !args[i].starts_with('-');
    }
    // True when args[i] is the option `name` (or `alias`) in option position and a
    // value follows it at args[i + 1].
    [[nodiscard]] bool option(std::size_t i, std::string_view name,
                              std::string_view alias = {}) const noexcept {
        return i < positional_from && i + 1 < args.size() &&
               (args[i] == name || (!alias.empty() && args[i] == alias));
    }
};

// `args` are the arguments after the command word. Recognized forms:
//   -o<dir>  -p<password>              attached values (7-Zip, WinRAR)
//   -mx<N> -mx=<N> -m<N>               compression level      -> -l <N>
//   -t<type>                           archive type           -> -f <type>
//   -y -aoa / -aos / -aou -aot         overwrite policy       -> --overwrite replace|skip|rename
//   -o+ / -o- (WinRAR)                 overwrite all / never  -> --overwrite replace|skip
//   -i!<mask> -ir!<mask> -n<mask>      include mask           -> --include <mask>
//   -x!<mask> -xr!<mask> -x<mask>      exclude mask           -> --exclude <mask>
//   -scrc<method>                      hash method for `h`    -> --algo <method>
//   -r -r- -r0 -bd -bso* -bsp* -mmt*   accepted, no effect (rarc always recurses)
//   --json                             JSON output (option position only)
//   --                                 everything after it is positional
// Positional arguments and rarc's own options pass through unchanged.
[[nodiscard]] NormalizedArgs normalize_switches(std::span<const std::string> args);

// True for rarc's own options that consume the next argument verbatim.
[[nodiscard]] bool option_takes_value(std::string_view arg) noexcept;

// True if the text contains a 7-Zip/WinRAR wildcard (`*` or `?`).
[[nodiscard]] bool has_wildcard(std::string_view text) noexcept;

}  // namespace archiver::cli
