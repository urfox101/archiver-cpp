#pragma once

// Translates 7-Zip / WinRAR command-line switches into rarc's own options so
// `rarc x a.zip -oout -pSecret -y -x!*.log` behaves like `7z x ...`.

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace archiver::cli {

struct NormalizedArgs {
    std::vector<std::string> args{};
    std::optional<std::string> error{};  // usage error text, when set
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
//   --                                 everything after it is positional
// Positional arguments and rarc's own options pass through unchanged.
[[nodiscard]] NormalizedArgs normalize_switches(std::span<const std::string> args);

// True if the text contains a 7-Zip/WinRAR wildcard (`*` or `?`).
[[nodiscard]] bool has_wildcard(std::string_view text) noexcept;

}  // namespace archiver::cli
