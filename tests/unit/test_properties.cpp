// Property tests: every bug that was fixed in this repository, generalised from the
// handful of inputs that exposed it to a statement that must hold for a whole class of
// inputs. docs/engineering/historical-regressions.md maps each bug to its property.
//
// Configuration (environment):
//   ARCHIVER_PROPERTY_SEED        base seed, decimal or 0x-hex (default 0x5EEDC0DE)
//   ARCHIVER_PROPERTY_ITERATIONS  base iteration count (default 100). Each test runs a
//                                 fixed percentage of it, so 2000 is a 20x run.
//
// On failure the report names the seed, the failing iteration, and the smallest failing
// case found by greedy shrinking. Re-run with the same seed to reproduce.

#include <gtest/gtest.h>

#include "app_args.hpp"
#include "archiver/archive_ops.hpp"
#include "archiver/cli_compat.hpp"
#include "archiver/crypto.hpp"
#include "archiver/tar_codec.hpp"
#include "archiver/types.hpp"
#include "archiver/utils.hpp"
#include "gui_model.hpp"
#include "icon_pack.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using archiver::ArchiverError;
using archiver::ErrorKind;
using archiver::Format;

namespace {

// ---------------------------------------------------------------------------
// Framework: deterministic generator, runner, greedy shrinker
// ---------------------------------------------------------------------------

std::uint64_t env_u64(const char* name, std::uint64_t fallback) {
    const char* text = std::getenv(name);
    if (text == nullptr || *text == '\0') return fallback;
    char* end = nullptr;
    const auto value = std::strtoull(text, &end, 0);
    return end != text && *end == '\0' ? value : fallback;
}

std::uint64_t base_seed() {
    static const std::uint64_t seed = env_u64("ARCHIVER_PROPERTY_SEED", 0x5EEDC0DEULL);
    return seed;
}

std::uint64_t base_iterations() {
    static const std::uint64_t count = env_u64("ARCHIVER_PROPERTY_ITERATIONS", 100);
    return count;
}

std::uint64_t fnv1a(std::string_view text) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const char ch : text) {
        hash = (hash ^ static_cast<unsigned char>(ch)) * 0x100000001b3ULL;
    }
    return hash;
}

class Rng {
public:
    explicit Rng(std::uint64_t seed) : engine_(seed) {}
    std::uint64_t next() { return engine_(); }
    // Uniform in [0, n); n must be positive. Plain modulo keeps results identical on
    // every standard library (the bias is irrelevant for test data).
    std::size_t below(std::size_t n) { return static_cast<std::size_t>(next() % n); }
    std::size_t between(std::size_t lo, std::size_t hi) { return lo + below(hi - lo + 1); }
    bool chance(std::size_t numerator, std::size_t denominator) {
        return below(denominator) < numerator;
    }
    template <class T>
    const T& pick(const std::vector<T>& items) { return items[below(items.size())]; }
    template <class T, std::size_t N>
    const T& pick(const std::array<T, N>& items) { return items[below(N)]; }

private:
    std::mt19937_64 engine_;
};

// A property returns an empty string when it holds, otherwise a description of the
// violation. Exceptions escaping a property are violations too.
#define PROP_REQUIRE(condition, message)                         \
    do {                                                         \
        if (!(condition)) {                                      \
            std::ostringstream prop_message_;                    \
            prop_message_ << message;                            \
            return prop_message_.str();                          \
        }                                                        \
    } while (false)

template <class Case, class Prop>
std::string evaluate(const Prop& prop, const Case& value) {
    try {
        return prop(value);
    } catch (const ArchiverError& error) {
        return std::string("unexpected ArchiverError(") +
               std::string(archiver::error_kind_key(error.kind())) + "): " + error.what();
    } catch (const std::exception& error) {
        return std::string("unexpected exception: ") + error.what();
    } catch (...) {
        return "unexpected non-standard exception";
    }
}

// Runs `weight`% of the base iteration count (at least one). On the first failure the
// case is shrunk greedily: any candidate that still fails replaces the current case.
template <class Case, class Gen, class Prop, class Shrink>
void for_all(const std::string& name, std::size_t weight, const Gen& gen, const Prop& prop,
             const Shrink& shrink) {
    Rng rng(base_seed() ^ fnv1a(name));
    const std::uint64_t count = std::max<std::uint64_t>(1, base_iterations() * weight / 100);
    for (std::uint64_t i = 0; i < count; ++i) {
        Case value = gen(rng);
        std::string failure = evaluate(prop, value);
        if (failure.empty()) continue;

        std::size_t shrinks = 0;
        for (bool progress = true; progress && shrinks < 200;) {
            progress = false;
            for (auto& candidate : shrink(value)) {
                std::string candidate_failure = evaluate(prop, candidate);
                if (candidate_failure.empty()) continue;
                value = std::move(candidate);
                failure = std::move(candidate_failure);
                progress = true;
                ++shrinks;
                break;
            }
        }
        ADD_FAILURE() << "property '" << name << "' failed (seed=" << base_seed()
                      << ", iteration=" << i << " of " << count << ", shrunk " << shrinks
                      << " times)\n  reproduce: ARCHIVER_PROPERTY_SEED=" << base_seed()
                      << " --gtest_filter=*" << name << "*\n  smallest failing case: "
                      << value.show() << "\n  violation: " << failure;
        return;
    }
}

template <class Case>
std::vector<Case> no_shrink(const Case&) { return {}; }

// Each property gets its own directory below the system temp directory, created
// exclusively (create_directory returns true only for the caller that created it), so
// tests running in parallel under ctest can never share a workspace.
class Workspace {
public:
    Workspace() {
        static std::atomic<std::uint64_t> counter{0};
        std::random_device entropy;
        for (int attempt = 0; attempt < 64; ++attempt) {
            const std::uint64_t id = (static_cast<std::uint64_t>(entropy()) << 32U) ^ entropy();
            std::ostringstream name;
            name << "archiver_prop_" << std::hex << id << "_" << counter.fetch_add(1);
            const fs::path candidate = fs::temp_directory_path() / name.str();
            std::error_code error;
            if (fs::create_directory(candidate, error) && !error) {
                root_ = candidate;
                return;
            }
        }
        throw std::runtime_error("cannot create an exclusive temporary workspace");
    }
    ~Workspace() {
        std::error_code error;
        fs::remove_all(root_, error);
    }
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
    [[nodiscard]] const fs::path& root() const { return root_; }
    [[nodiscard]] fs::path operator/(std::string_view name) const {
        return root_ / archiver::utf8_to_path(name);
    }

private:
    fs::path root_;
};

// ---------------------------------------------------------------------------
// Generators aimed at the edges that caused the original bugs
// ---------------------------------------------------------------------------

std::string flip_case(Rng& rng, std::string text) {
    for (auto& ch : text) {
        if (rng.chance(1, 2) && ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        else if (rng.chance(1, 4) && ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return text;
}

std::string ascii_fold(std::string_view text) { return archiver::detail::ascii_lower(text); }

// Names that are legal as a single file-system component on Windows and POSIX.
const std::vector<std::string>& safe_segments() {
    static const std::vector<std::string> pool = {
        "a", "x", "file", "data", "Data", "DATA", "docs", "log", "readme", "README.md",
        "my file", "two  spaces", "a b c", "report (final)", "report (final) (2)", "(parens)",
        "a&b", "a & b", "R&D (2024)", "100%", "x=y", "a;b", "a,b", "a#b", "a@b", "$HOME",
        "~tmp", "a'b", "a+b", "[x]", "{y}", "!bang", "-rf", "--help", "-", "--", "-v",
        "a.b.c", ".hidden", "archive.zip", "backup.tar", "notes.txt.bak", "name.7z",
        "\xE4\xB8\xAD\xE6\x96\x87\xE5\xA0\xB1\xE5\x91\x8A",                    // CJK
        "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x83\x86\xE3\x82\xAD\xE3\x82\xB9\xE3\x83\x88",
        "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4",
        "\xC3\x9C" "n\xC3\xAF" "c\xC3\xB6" "d\xC3\xA9",                           // accents
        "\xCE\xB5\xCE\xBB\xCE\xBB\xCE\xB7\xCE\xBD\xCE\xB9\xCE\xBA\xCE\xAC",     // Greek
        "\xF0\x9F\x99\x82" "emoji",                                             // non-BMP
        "e\xCC\x81",                                                            // combining
        "\xEF\xBD\x86\xEF\xBD\x95\xEF\xBD\x8C\xEF\xBD\x8C",                     // full-width
        "\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x89",
    };
    return pool;
}

// A file-system-safe component: pool entry (optionally case-flipped), a long run, or a
// numbered variant. Never ends in '.' or ' ', never a reserved device name.
std::string gen_segment(Rng& rng, std::size_t max_len = 110) {
    std::string out;
    switch (rng.below(10)) {
        case 0: {  // very long
            const std::size_t length = rng.chance(1, 2) ? rng.between(std::min<std::size_t>(95, max_len), max_len) : rng.between(1, max_len);
            out.assign(length, static_cast<char>('a' + rng.below(26)));
            break;
        }
        case 1:
            out = rng.pick(safe_segments()) + std::to_string(rng.below(100));
            break;
        default:
            out = rng.pick(safe_segments());
    }
    if (rng.chance(1, 3)) out = flip_case(rng, out);
    if (out.size() > max_len) out.resize(max_len);
    // Truncation may split a UTF-8 sequence: back off to a character boundary.
    while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0U) == 0x80U) out.pop_back();
    if (!out.empty() && static_cast<unsigned char>(out.back()) >= 0xC0U) out.pop_back();
    if (out.empty() || out.back() == '.' || out.back() == ' ') out.push_back('z');
    return out;
}

// Bytes of a stated length class. Includes lengths that straddle buffer, block, and
// 16/32-bit boundaries.
std::size_t gen_length(Rng& rng, std::size_t cap) {
    static const std::array<std::size_t, 22> classes = {
        0, 0, 1, 2, 3, 15, 16, 17, 255, 256, 257, 511, 512, 513,
        4095, 4096, 4097, 65535, 65536, 65537, 100000, 150000};
    std::size_t length = rng.chance(2, 3) ? rng.pick(classes) : rng.below(3000);
    return std::min(length, cap);
}

std::string gen_bytes(Rng& rng, std::size_t length) {
    std::string out(length, '\0');
    switch (rng.below(5)) {
        case 0:  // zeros
            break;
        case 1:  // text with CJK
            for (std::size_t i = 0; i < length; ++i) out[i] = std::string_view("archiver \xE4\xB8\xAD\n")[i % 13];
            break;
        case 2:  // incompressible
            for (auto& ch : out) ch = static_cast<char>(rng.next() & 0xFFU);
            break;
        case 3:  // all ones, plus ZIP/TAR-looking signatures
            std::fill(out.begin(), out.end(), '\xFF');
            for (std::size_t i = 0; i + 4 <= length; i += 97) out.replace(i, 4, "PK\x05\x06");
            break;
        default:  // run lengths
            for (std::size_t i = 0; i < length; ++i) out[i] = static_cast<char>('a' + (i / 37) % 7);
    }
    return out;
}

std::string show_bytes_len(std::string_view text) { return "<" + std::to_string(text.size()) + " bytes>"; }

std::vector<std::uint8_t> as_bytes(std::string_view text) {
    return {text.begin(), text.end()};
}

bool is_prefix_bytes(const std::vector<std::uint8_t>& bytes, std::string_view text) {
    return bytes.size() <= text.size() &&
           std::equal(bytes.begin(), bytes.end(), text.begin(),
                      [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); });
}

std::string read_whole(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_whole(const fs::path& path, std::string_view data) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!out) throw std::runtime_error("cannot write " + archiver::path_to_utf8(path));
}

std::string generic_utf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

std::string trim_slashes(std::string name) {
    while (!name.empty() && name.back() == '/') name.pop_back();
    return name;
}

std::string dq(std::string_view text) { return "\"" + std::string(text) + "\""; }

// Shrinks a vector by dropping each element in turn (and halves for long vectors).
template <class T>
std::vector<std::vector<T>> shrink_vector(const std::vector<T>& items) {
    std::vector<std::vector<T>> out;
    if (items.size() > 3) {
        out.emplace_back(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(items.size() / 2));
        out.emplace_back(items.begin() + static_cast<std::ptrdiff_t>(items.size() / 2), items.end());
    }
    for (std::size_t i = 0; i < items.size(); ++i) {
        auto copy = items;
        copy.erase(copy.begin() + static_cast<std::ptrdiff_t>(i));
        out.push_back(std::move(copy));
    }
    return out;
}

// ---------------------------------------------------------------------------
// 1. Format detection from file names
//    Bug: c0909c3 / PR #3 (".zstd" and ".tar.zstd" aliases were not recognised, so a
//    single-file .zstd archive was neither detected nor stripped to its stem).
//    Rule: for every alias, any ASCII case, any stem, in any directory, the format is
//    the longest matching suffix and the stem is exactly what precedes that suffix.
// ---------------------------------------------------------------------------

struct Alias {
    std::string_view ext;
    Format format;
};

// Independent oracle: written out by hand, not read from archiver::detail.
constexpr std::array<Alias, 20> kAliasOracle = {{
    {".zip", Format::Zip},      {".jar", Format::Zip},      {".7z", Format::SevenZ},
    {".rar", Format::Rar},      {".tar", Format::Tar},      {".tar.gz", Format::TarGz},
    {".tgz", Format::TarGz},    {".tar.bz2", Format::TarBz2}, {".tbz2", Format::TarBz2},
    {".tbz", Format::TarBz2},   {".tar.xz", Format::TarXz}, {".txz", Format::TarXz},
    {".tar.zst", Format::TarZst}, {".tar.zstd", Format::TarZst}, {".tzst", Format::TarZst},
    {".gz", Format::Gz},        {".bz2", Format::Bz2},      {".xz", Format::Xz},
    {".zst", Format::Zst},      {".zstd", Format::Zst},
}};

struct NameCase {
    std::string directory;  // may be empty; may itself look like an archive name
    std::string stem;
    std::string ext;  // as written (already case-flipped)
    std::string show() const {
        return "directory=" + dq(directory) + " stem=" + dq(stem) + " ext=" + dq(ext);
    }
};

NameCase gen_name_case(Rng& rng) {
    NameCase c;
    if (rng.chance(1, 3)) {
        c.directory = rng.chance(1, 2) ? gen_segment(rng, 20) + ".zip" : gen_segment(rng, 20);
        // A backslash separates directories on Windows only; elsewhere it is an ordinary
        // file-name character, so the name would not be in a directory at all.
#ifdef _WIN32
        c.directory += rng.chance(1, 2) ? "/" : "\\";
#else
        c.directory += "/";
#endif
    }
    c.stem = gen_segment(rng, 60);
    if (rng.chance(1, 8)) c.stem += ".tar";  // compound: "<stem>.tar" + ".gz" must be a tgz
    c.ext = flip_case(rng, std::string(rng.pick(kAliasOracle).ext));
    return c;
}

std::vector<NameCase> shrink_name_case(const NameCase& c) {
    std::vector<NameCase> out;
    if (!c.directory.empty()) out.push_back({"", c.stem, c.ext});
    if (c.stem != "a") out.push_back({c.directory, "a", c.ext});
    return out;
}

// Longest suffix match among the oracle aliases whose stem is non-empty.
std::optional<Alias> oracle_match(std::string_view filename) {
    const std::string lowered = ascii_fold(filename);
    std::optional<Alias> best;
    for (const auto& alias : kAliasOracle) {
        if (lowered.size() > alias.ext.size() && lowered.ends_with(alias.ext) &&
            (!best || alias.ext.size() > best->ext.size())) {
            best = alias;
        }
    }
    return best;
}

TEST(PropertyFormatDetection, DetectionAndStemAgreeWithSuffixOracleForEveryAliasAndCase) {
    for_all<NameCase>(
        "FormatDetection", 200, gen_name_case,
        [](const NameCase& c) -> std::string {
            const std::string filename = c.stem + c.ext;
            const fs::path path = archiver::utf8_to_path(c.directory + filename);
            const auto expected = oracle_match(filename);
            const auto detected = archiver::detect_format(path);
            PROP_REQUIRE(detected.has_value() == expected.has_value(),
                         "detect_format presence differs for " << dq(filename));
            if (!expected) return {};
            PROP_REQUIRE(*detected == expected->format,
                         "format of " << dq(filename) << " is "
                                      << archiver::label(*detected) << ", expected "
                                      << archiver::label(expected->format));
            const std::string stem = filename.substr(0, filename.size() - expected->ext.size());
            PROP_REQUIRE(archiver::archive_stem(path) == stem,
                         "archive_stem of " << dq(filename) << " is "
                                            << dq(archiver::archive_stem(path)));
            const auto split = archiver::split_name_for_rename(filename);
            PROP_REQUIRE(split.first == stem && split.second == filename.substr(stem.size()),
                         "split_name_for_rename of " << dq(filename) << " -> "
                                                     << dq(split.first) << " + "
                                                     << dq(split.second));
            return {};
        },
        shrink_name_case);
}

TEST(PropertyFormatDetection, NamesWithoutAnAliasOrWithAnEmptyStemAreNotArchives) {
    for_all<NameCase>(
        "FormatDetectionNegative", 100,
        [](Rng& rng) {
            NameCase c = gen_name_case(rng);
            static const std::array<std::string_view, 9> junk = {
                ".zipx", ".z", ".tar.gzip", ".gz.bak", "zip", ".zi p", ".7zz", ".txt", ""};
            c.ext = std::string(rng.pick(junk));
            if (rng.chance(1, 4)) {  // empty stem: the name is only an extension
                c.stem.clear();
                do c.ext = flip_case(rng, std::string(rng.pick(kAliasOracle).ext));
                while (std::count(c.ext.begin(), c.ext.end(), '.') != 1);
            }
            return c;
        },
        [](const NameCase& c) -> std::string {
            const std::string filename = c.stem + c.ext;
            const auto expected = oracle_match(filename);
            const auto detected = archiver::detect_format(archiver::utf8_to_path(c.directory + filename));
            PROP_REQUIRE(detected.has_value() == expected.has_value(),
                         "detect_format(" << dq(filename) << ") presence differs from the oracle");
            if (c.stem.empty()) {
                PROP_REQUIRE(!detected, dq(filename) << " has no stem and must not be an archive");
            }
            return {};
        },
        shrink_name_case);
}

// Every extension that detection understands for a writable format must also be
// accepted wherever a format is named on the command line (`--compress-to`, `-t`).
// `.jar` is excluded: it is a read-side spelling of ZIP, not a format name.
std::string parse_alias_property(const NameCase& c, bool include_zstd_spellings) {
    Format expected{};
    bool found = false;
    for (const auto& alias : kAliasOracle) {
        if (ascii_fold(c.ext) == alias.ext) {
            expected = alias.format;
            found = true;
        }
    }
    if (!found || expected == Format::Rar || ascii_fold(c.ext) == ".jar") return {};
    if (!include_zstd_spellings && ascii_fold(c.ext).ends_with("zstd")) return {};
    std::string text = c.ext;
    if (text.size() > 1 && text.front() == '.' && c.stem.size() % 2 == 0) text.erase(0, 1);
    const auto parsed = archiver::parse_writable_format(text);
    PROP_REQUIRE(parsed.has_value(), "parse_writable_format rejected " << dq(text) << ", which detect_format maps to "
                                                                       << archiver::label(expected));
    PROP_REQUIRE(*parsed == expected, dq(text) << " parsed to " << archiver::label(*parsed));
    return {};
}

TEST(PropertyFormatDetection, ParseWritableFormatAcceptsWritableAliasesInAnyCaseExceptZstd) {
    for_all<NameCase>(
        "ParseWritableFormat", 100, gen_name_case,
        [](const NameCase& c) { return parse_alias_property(c, false); }, shrink_name_case);
}

// c0909c3 made ".zstd" and ".tar.zstd" first-class spellings for detection, the Explorer
// association and the stem; parse_writable_format() used to reject "zstd" and "tar.zstd"
// (`rarc ... -t zstd` failed with "unknown writable format") until the invariants pass.
TEST(PropertyFormatDetection, ParseWritableFormatAcceptsZstdSpellings) {
    for_all<NameCase>(
        "ParseWritableFormatZstd", 100, gen_name_case,
        [](const NameCase& c) { return parse_alias_property(c, true); }, shrink_name_case);
}

TEST(PropertyFormatDetection, EveryWritableFormatsExtensionRoundTrips) {
    for (const Format fmt : archiver::writable_formats()) {
        const std::string ext(archiver::extension(fmt));
        EXPECT_EQ(archiver::parse_writable_format(ext), fmt) << ext;
        EXPECT_EQ(archiver::detect_format(archiver::utf8_to_path("name." + ext)), fmt) << ext;
        EXPECT_EQ(archiver::archive_stem(archiver::utf8_to_path("name." + ext)), "name") << ext;
    }
}

// ---------------------------------------------------------------------------
// 2. Folder tree built from an entry list
//    Bugs: uncommitted gui_model.cpp rewrite (linear child lookup replaced by an index),
//    covered earlier by BuildArchiveTreeCreatesAndSortsImplicitAndExplicitFolders.
//    Rule: the tree holds exactly the entries' ancestor directories, each once, parents
//    before children, siblings sorted, independent of the order of the input.
// ---------------------------------------------------------------------------

struct TreeEntries {
    std::vector<archiver::Entry> entries;
    std::string label;
    std::string show() const {
        std::ostringstream out;
        out << entries.size() << " entries:";
        for (std::size_t i = 0; i < entries.size() && i < 10; ++i) {
            out << " " << dq(entries[i].name) << (entries[i].is_dir ? "/dir" : "");
        }
        return out.str();
    }
};

std::string decorate(Rng& rng, const std::vector<std::string>& parts, bool is_dir) {
    static const std::array<std::string_view, 4> separators = {"/", "/", "\\", "//"};
    std::string name;
    static const std::array<std::string_view, 5> prefixes = {"", "", "./", "/", ".\\"};
    name += rng.pick(prefixes);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) name += rng.pick(separators);
        name += parts[i];
        if (rng.chance(1, 40)) name += "/.";
    }
    if (is_dir && rng.chance(3, 4)) name += '/';
    return name;
}

TreeEntries gen_tree_entries(Rng& rng) {
    TreeEntries t;
    t.label = rng.chance(1, 2) ? "archive.zip" : gen_segment(rng, 30);
    const std::size_t shape = rng.below(10);
    std::vector<std::string> pool;
    for (std::size_t i = 0; i < 6; ++i) pool.push_back(gen_segment(rng, 24));
    pool.push_back("Data");
    pool.push_back("data");
    pool.push_back("DATA");
    auto add = [&](const std::vector<std::string>& parts, bool is_dir) {
        archiver::Entry e{};
        e.name = decorate(rng, parts, is_dir);
        e.is_dir = is_dir;
        e.size = is_dir ? 0 : rng.below(1000);
        t.entries.push_back(std::move(e));
    };
    if (shape == 0) {  // deep chain
        std::vector<std::string> parts;
        const std::size_t depth = rng.between(40, 250);
        for (std::size_t i = 0; i < depth; ++i) parts.push_back("d" + std::to_string(i % 7));
        add(parts, rng.chance(1, 2));
    } else if (shape == 1) {  // wide
        const std::size_t width = rng.between(500, 2500);
        const std::string parent = rng.pick(pool);
        for (std::size_t i = 0; i < width; ++i) {
            add({parent, "child" + std::to_string(i), "leaf.txt"}, false);
        }
    } else {
        const std::size_t count = rng.between(0, 40);
        for (std::size_t i = 0; i < count; ++i) {
            std::vector<std::string> parts;
            const std::size_t depth = rng.between(1, 5);
            for (std::size_t d = 0; d < depth; ++d) parts.push_back(rng.pick(pool));
            add(parts, rng.chance(1, 3));
        }
        if (rng.chance(1, 5)) t.entries.push_back(archiver::Entry{"."});
        if (rng.chance(1, 5)) t.entries.push_back(archiver::Entry{".."});
        if (rng.chance(1, 5)) t.entries.push_back(archiver::Entry{"/"});
        if (rng.chance(1, 5)) t.entries.push_back(archiver::Entry{""});
    }
    return t;
}

std::set<std::string> expected_folders(const std::vector<archiver::Entry>& entries) {
    std::set<std::string> folders;
    for (const auto& e : entries) {
        const std::string norm = archiver::norm_entry_name(e.name);
        if (norm.empty() || norm == "." || norm == "..") continue;
        std::vector<std::string> parts;
        std::size_t start = 0;
        while (start <= norm.size()) {
            const std::size_t end = std::min(norm.find('/', start), norm.size());
            const std::string part = norm.substr(start, end - start);
            if (!part.empty() && part != ".") parts.push_back(part);
            start = end + 1;
        }
        if (parts.empty()) continue;
        const std::size_t depth = e.is_dir ? parts.size() : parts.size() - 1;
        std::string path;
        for (std::size_t i = 0; i < depth; ++i) {
            if (!path.empty()) path += '/';
            path += parts[i];
            folders.insert(path);
        }
    }
    return folders;
}

struct FlatNode {
    std::string rel_path;
    std::string name;
    std::size_t parent;  // index in pre-order, SIZE_MAX for the root
};

std::vector<FlatNode> flatten_preorder(const archiver::gui::ArchiveTreeNode& root) {
    std::vector<FlatNode> out;
    struct Item {
        const archiver::gui::ArchiveTreeNode* node;
        std::size_t parent;
    };
    std::vector<Item> stack{{&root, std::numeric_limits<std::size_t>::max()}};
    while (!stack.empty()) {
        const Item item = stack.back();
        stack.pop_back();
        const std::size_t index = out.size();
        out.push_back({item.node->rel_path, item.node->name, item.parent});
        for (auto child = item.node->children.rbegin(); child != item.node->children.rend(); ++child) {
            stack.push_back({&*child, index});
        }
    }
    return out;
}

std::string serialize_tree(const archiver::gui::ArchiveTreeNode& root) {
    std::string text;
    for (const auto& node : flatten_preorder(root)) {
        text += node.rel_path + '\x1f' + node.name + '\x1e';
    }
    return text;
}

TEST(PropertyFolderTree, ContainsExactlyTheAncestorFoldersEachOnceParentsFirst) {
    for_all<TreeEntries>(
        "FolderTree", 100, gen_tree_entries,
        [](const TreeEntries& t) -> std::string {
            const auto tree = archiver::gui::build_archive_tree(t.label, t.entries);
            PROP_REQUIRE(tree.name == t.label && tree.rel_path.empty(), "root label or path wrong");
            const auto nodes = flatten_preorder(tree);

            std::set<std::string> seen;
            for (std::size_t i = 1; i < nodes.size(); ++i) {
                const auto& node = nodes[i];
                PROP_REQUIRE(seen.insert(node.rel_path).second,
                             "folder " << dq(node.rel_path) << " appears more than once");
                PROP_REQUIRE(node.parent < i, "node " << dq(node.rel_path) << " precedes its parent");
                const std::string& parent_path = nodes[node.parent].rel_path;
                PROP_REQUIRE(node.rel_path == (parent_path.empty() ? "" : parent_path + "/") + node.name,
                             "rel_path " << dq(node.rel_path) << " is not parent + name");
                PROP_REQUIRE(node.name.find('/') == std::string::npos && !node.name.empty(),
                             "bad node name " << dq(node.name));
            }
            const auto expected = expected_folders(t.entries);
            PROP_REQUIRE(seen == expected,
                         "folder set differs: got " << seen.size() << " folders, expected " << expected.size());

            // Siblings are ordered case-insensitively first, then by exact bytes.
            std::vector<const archiver::gui::ArchiveTreeNode*> stack{&tree};
            while (!stack.empty()) {
                const auto* node = stack.back();
                stack.pop_back();
                for (std::size_t i = 1; i < node->children.size(); ++i) {
                    const auto& a = node->children[i - 1];
                    const auto& b = node->children[i];
                    const auto ka = std::pair{ascii_fold(a.name), a.name};
                    const auto kb = std::pair{ascii_fold(b.name), b.name};
                    PROP_REQUIRE(ka < kb, "siblings out of order: " << dq(a.name) << ", " << dq(b.name));
                }
                for (const auto& child : node->children) stack.push_back(&child);
            }
            return {};
        },
        [](const TreeEntries& t) {
            std::vector<TreeEntries> out;
            for (auto& smaller : shrink_vector(t.entries)) out.push_back({std::move(smaller), t.label});
            return out;
        });
}

TEST(PropertyFolderTree, IsIndependentOfInputOrder) {
    for_all<TreeEntries>(
        "FolderTreeOrder", 60, gen_tree_entries,
        [](const TreeEntries& t) -> std::string {
            const std::string reference = serialize_tree(archiver::gui::build_archive_tree(t.label, t.entries));
            auto reversed = t.entries;
            std::reverse(reversed.begin(), reversed.end());
            PROP_REQUIRE(serialize_tree(archiver::gui::build_archive_tree(t.label, reversed)) == reference,
                         "reversing the entries changed the tree");
            std::mt19937_64 shuffler(fnv1a(t.show()));
            for (int round = 0; round < 3; ++round) {
                auto shuffled = t.entries;
                std::shuffle(shuffled.begin(), shuffled.end(), shuffler);
                PROP_REQUIRE(serialize_tree(archiver::gui::build_archive_tree(t.label, shuffled)) == reference,
                             "shuffling the entries changed the tree (round " << round << ")");
            }
            return {};
        },
        [](const TreeEntries& t) {
            std::vector<TreeEntries> out;
            for (auto& smaller : shrink_vector(t.entries)) out.push_back({std::move(smaller), t.label});
            return out;
        });
}

// ---------------------------------------------------------------------------
// 3. Command-line parsing keeps every argument byte-for-byte
//    Bugs: c0909c3 / PR #3 (Explorer passes wide-character arguments with spaces,
//    parentheses and CJK), c78e4c8 / PR #6 (quoting and option handling in rarc).
//    Rule: whatever the operating system hands over as separate arguments reaches the
//    action as the same path, including names that start with '-', contain spaces,
//    '&', '(', ')' or non-ASCII text, and arguments that look like switches.
// ---------------------------------------------------------------------------

// Names an Explorer or shell hands over as paths. Unlike the segments above these may
// start with '-', contain '&' and quotes' look-alikes, and be drive-qualified.
std::string gen_argument(Rng& rng) {
    std::string out;
    if (rng.chance(1, 3)) out = "C:\\Users\\" + gen_segment(rng, 20) + "\\";
    out += gen_segment(rng, 40);
    if (rng.chance(1, 4)) out += (rng.chance(1, 2) ? "\\" : "/") + gen_segment(rng, 20);
    return out;
}

struct ArgCase {
    bool collect{false};
    std::size_t action{0};
    std::vector<std::string> files;
    std::string format_alias;
    std::string show() const {
        std::string text = std::string("collect=") + (collect ? "yes" : "no") +
                           " action=" + std::to_string(action) + " format=" + dq(format_alias) + " files:";
        for (const auto& f : files) text += " " + dq(f);
        return text;
    }
};

constexpr std::array<std::string_view, 6> kFilesActions = {
    "--extract-here", "--extract-to-folder", "--extract-to", "--compress", "--test", "--open"};
constexpr std::array<archiver::app::ActionKind, 6> kFilesKinds = {
    archiver::app::ActionKind::ExtractHere, archiver::app::ActionKind::ExtractToFolder,
    archiver::app::ActionKind::ExtractTo,   archiver::app::ActionKind::Compress,
    archiver::app::ActionKind::Test,        archiver::app::ActionKind::Open};

ArgCase gen_arg_case(Rng& rng) {
    ArgCase c;
    c.collect = rng.chance(1, 4);
    c.action = rng.below(kFilesActions.size() + 2);  // + --compress-to, + positional
    const std::size_t count = c.action == 5 ? (rng.chance(1, 8) ? rng.between(0, 3) : 1) : rng.between(1, 6);
    for (std::size_t i = 0; i < count; ++i) c.files.push_back(gen_argument(rng));
    static const std::array<std::string_view, 8> aliases = {"zip", "TGZ", ".tar.gz", "Tbz2", "tzst", "7Z", "xz", ".GZ"};
    c.format_alias = std::string(rng.pick(aliases));
    return c;
}

std::vector<ArgCase> shrink_arg_case(const ArgCase& c) {
    std::vector<ArgCase> out;
    for (auto& files : shrink_vector(c.files)) {
        ArgCase copy = c;
        copy.files = std::move(files);
        out.push_back(std::move(copy));
    }
    if (c.collect) {
        ArgCase copy = c;
        copy.collect = false;
        out.push_back(std::move(copy));
    }
    return out;
}

std::string files_mismatch(const std::vector<fs::path>& got, const std::vector<std::string>& want) {
    if (got.size() != want.size()) {
        return "file count " + std::to_string(got.size()) + " != " + std::to_string(want.size());
    }
    for (std::size_t i = 0; i < got.size(); ++i) {
        if (archiver::path_to_utf8(got[i]) != want[i]) {
            return "file " + std::to_string(i) + " became " + dq(archiver::path_to_utf8(got[i]));
        }
    }
    return {};
}

TEST(PropertyArgumentParsing, EveryActionKeepsEveryArgumentVerbatim) {
    for_all<ArgCase>(
        "ArgumentParsing", 200, gen_arg_case,
        [](const ArgCase& c) -> std::string {
            std::vector<std::string> args;
            if (c.collect) args.emplace_back("--collect");
            archiver::app::ActionKind want_kind{};
            bool expect_error = false;
            if (c.action < kFilesActions.size()) {
                args.emplace_back(kFilesActions[c.action]);
                want_kind = kFilesKinds[c.action];
                expect_error = c.files.empty() || (c.action == 5 && c.files.size() != 1);
            } else if (c.action == kFilesActions.size()) {
                args.emplace_back("--compress-to");
                args.push_back(c.format_alias);
                want_kind = archiver::app::ActionKind::CompressTo;
                expect_error = c.files.empty();
            } else {
                // Positional form: a lone path opens, several compress. The first must
                // not look like an option, which is what the '--' terminator is for.
                want_kind = c.files.size() == 1 ? archiver::app::ActionKind::Open
                                                : archiver::app::ActionKind::Compress;
                expect_error = c.files.empty() || (!c.files.front().empty() && c.files.front().front() == '-');
                if (!c.files.empty() && c.files.front() == "--") {
                    // A leading "--" is the terminator, not a path: the rest are paths.
                    const std::vector<std::string> rest(c.files.begin() + 1, c.files.end());
                    auto terminated_args = args;
                    terminated_args.insert(terminated_args.end(), c.files.begin(), c.files.end());
                    try {
                        const auto terminated = archiver::app::parse_invocation(terminated_args);
                        PROP_REQUIRE(!rest.empty(), "'--' with no paths was accepted");
                        PROP_REQUIRE(terminated.kind == (rest.size() == 1 ? archiver::app::ActionKind::Open
                                                                          : archiver::app::ActionKind::Compress),
                                     "action kind " << static_cast<int>(terminated.kind));
                        const std::string mismatch = files_mismatch(terminated.files, rest);
                        PROP_REQUIRE(mismatch.empty(), mismatch);
                    } catch (const ArchiverError& error) {
                        PROP_REQUIRE(rest.empty(), "unexpected error: " << error.what());
                        PROP_REQUIRE(error.kind() == ErrorKind::Unsupported, "wrong error kind");
                    }
                    return {};
                }
                if (!c.files.empty() && (c.files.front() == "--help" || c.files.front() == "-h")) {
                    // The one switch that is legitimately meaningful as a first argument.
                    auto help_args = args;
                    help_args.insert(help_args.end(), c.files.begin(), c.files.end());
                    const auto help = archiver::app::parse_invocation(help_args);
                    PROP_REQUIRE(help.kind == archiver::app::ActionKind::Help, "--help was not recognised");
                    return {};
                }
            }
            args.insert(args.end(), c.files.begin(), c.files.end());

            archiver::app::Invocation inv;
            try {
                inv = archiver::app::parse_invocation(args);
            } catch (const ArchiverError& error) {
                PROP_REQUIRE(expect_error, "unexpected error: " << error.what());
                PROP_REQUIRE(error.kind() == ErrorKind::Unsupported, "wrong error kind");
                return {};
            }
            PROP_REQUIRE(!expect_error, "an invalid command line was accepted");
            PROP_REQUIRE(inv.kind == want_kind, "action kind " << static_cast<int>(inv.kind));
            PROP_REQUIRE(inv.collect == c.collect, "collect flag changed");
            const std::string mismatch = files_mismatch(inv.files, c.files);
            PROP_REQUIRE(mismatch.empty(), mismatch);
            if (want_kind == archiver::app::ActionKind::CompressTo) {
                const auto expected_format = archiver::parse_writable_format(c.format_alias);
                PROP_REQUIRE(inv.compress_format == expected_format, "compress format differs");
            }
            return {};
        },
        shrink_arg_case);
}

// The '--' terminator: after it every argument is a path, even one that starts with '-'.
// Fixed by the invariants pass: parse_invocation({"--", "-(parens)"}) used to throw
// "unknown option: --".
TEST(PropertyArgumentParsing, DoubleDashMakesEverythingAfterItAPath) {
    for_all<ArgCase>(
        "ArgumentTerminator", 100,
        [](Rng& rng) {
            ArgCase c = gen_arg_case(rng);
            if (c.files.empty()) c.files.push_back(gen_argument(rng));
            if (rng.chance(1, 2)) c.files.front() = "-" + c.files.front();
            if (rng.chance(1, 4)) c.files.front() = "--" + c.files.front();
            return c;
        },
        [](const ArgCase& c) -> std::string {
            if (c.files.empty()) return {};  // "--" alone names no path
            std::vector<std::string> args{"--"};
            args.insert(args.end(), c.files.begin(), c.files.end());
            const auto inv = archiver::app::parse_invocation(args);
            const auto want = c.files.size() == 1 ? archiver::app::ActionKind::Open
                                                  : archiver::app::ActionKind::Compress;
            PROP_REQUIRE(inv.kind == want, "action kind " << static_cast<int>(inv.kind));
            const std::string mismatch = files_mismatch(inv.files, c.files);
            PROP_REQUIRE(mismatch.empty(), mismatch);
            return {};
        },
        shrink_arg_case);
}

// rarc translates 7-Zip and WinRAR switches before parsing (c78e4c8 / PR #6).
struct SwitchCase {
    std::vector<std::string> args;
    std::string show() const {
        std::string text;
        for (const auto& a : args) text += dq(a) + " ";
        return text;
    }
};

SwitchCase gen_switch_case(Rng& rng) {
    static const std::array<std::string_view, 24> tokens = {
        "-y", "-aoa", "-aos", "-aou", "-o+", "-o-", "-r", "-r-", "-bd", "-bso0", "-mmt4",
        "-mx5", "-mx=9", "-m3", "-scrcsha256", "-ir!*.txt", "-x!.git", "-nreadme", "-tzip",
        "-ooutdir", "-psecret", "-o", "-p", "--"};
    SwitchCase c;
    const std::size_t count = rng.between(0, 10);
    for (std::size_t i = 0; i < count; ++i) {
        c.args.push_back(rng.chance(1, 2) ? std::string(rng.pick(tokens)) : gen_argument(rng));
    }
    return c;
}

std::vector<SwitchCase> shrink_switch_case(const SwitchCase& c) {
    std::vector<SwitchCase> out;
    for (auto& args : shrink_vector(c.args)) out.push_back({std::move(args)});
    return out;
}

TEST(PropertyArgumentParsing, SwitchNormalisationKeepsOptionValuesAndOperandsAfterTerminatorVerbatim) {
    for_all<SwitchCase>(
        "SwitchNormalisation", 150, gen_switch_case,
        [](const SwitchCase& c) -> std::string {
            const auto once = archiver::cli::normalize_switches(c.args);
            if (once.error) return {};
            // A value that follows a value-taking option is never reinterpreted.
            for (const std::string_view option : {"-o", "-p", "--out", "--password", "--include", "--exclude"}) {
                for (const auto& value : c.args) {
                    const std::vector<std::string> pair = {std::string(option), value};
                    const auto result = archiver::cli::normalize_switches(pair);
                    PROP_REQUIRE(!result.error && result.args == pair,
                                 dq(option) << " followed by " << dq(value) << " was rewritten");
                }
            }
            // Everything after '--' is positional and untouched.
            std::vector<std::string> terminated = {"--"};
            terminated.insert(terminated.end(), c.args.begin(), c.args.end());
            const auto result = archiver::cli::normalize_switches(terminated);
            auto kept = terminated;  // the terminator itself may be kept for the command parser or dropped
            PROP_REQUIRE(!result.error && (result.args == c.args || result.args == kept), "arguments after '--' were rewritten");
            return {};
        },
        shrink_switch_case);
}

// normalize_switches() does not keep "--" in its output; the boundary is carried in
// positional_from instead. Before the invariants pass the boundary was lost, so
// {"--", "-m3"} normalised to {"-m3"} and a second pass rewrote it to {"-l", "3"}.
// Rule: re-inserting the terminator at positional_from and normalising again gives the
// same arguments, the same boundary and the same JSON flag.
TEST(PropertyArgumentParsing, SwitchNormalisationIsIdempotentAcrossTheTerminator) {
    for_all<SwitchCase>(
        "SwitchIdempotence", 150, gen_switch_case,
        [](const SwitchCase& c) -> std::string {
            const auto once = archiver::cli::normalize_switches(c.args);
            if (once.error) return {};
            PROP_REQUIRE(once.positional_from <= once.args.size(), "boundary past the end");
            const auto boundary = static_cast<std::ptrdiff_t>(once.positional_from);
            // A value option left dangling at the boundary ("-p" with nothing after it)
            // would take the re-inserted terminator as its value; the command reports
            // that case as a usage error, so it is outside this property.
            if (boundary > 0 && archiver::cli::option_takes_value(once.args[once.positional_from - 1])) return {};
            std::vector<std::string> again(once.args.begin(), once.args.begin() + boundary);
            if (once.json) again.insert(again.begin(), "--json");
            again.emplace_back("--");
            again.insert(again.end(), once.args.begin() + boundary, once.args.end());
            const auto twice = archiver::cli::normalize_switches(again);
            PROP_REQUIRE(!twice.error && twice.args == once.args, "normalising twice changes the arguments");
            PROP_REQUIRE(twice.positional_from == once.positional_from, "normalising twice moves the boundary");
            PROP_REQUIRE(twice.json == once.json, "normalising twice changes the JSON flag");
            return {};
        },
        shrink_switch_case);
}

TEST(PropertyArgumentParsing, PlainArgumentsPassThroughAndLevelSwitchesMapToLevels) {
    for_all<SwitchCase>(
        "SwitchPlainAndLevels", 100,
        [](Rng& rng) {
            SwitchCase c;
            const std::size_t count = rng.between(0, 8);
            for (std::size_t i = 0; i < count; ++i) c.args.push_back(gen_argument(rng));
            for (auto& a : c.args) {
                if (!a.empty() && a.front() == '-') a.erase(0, 1);  // plain operands only
            }
            return c;
        },
        [](const SwitchCase& c) -> std::string {
            const auto plain = archiver::cli::normalize_switches(c.args);
            PROP_REQUIRE(!plain.error && plain.args == c.args, "operands changed");
            for (unsigned level = 0; level < 12; ++level) {
                for (const std::string prefix : {"-mx", "-mx="}) {
                    const std::vector<std::string> in = {prefix + std::to_string(level)};
                    const auto out = archiver::cli::normalize_switches(in);
                    PROP_REQUIRE(!out.error && out.args == (std::vector<std::string>{"-l", std::to_string(level)}),
                                 dq(in[0]) << " did not become '-l " << level << "'");
                }
            }
            for (const std::string bad : {"-mx", "-mx=", "-mxfast", "-mx=1x"}) {
                const std::vector<std::string> in = {bad};
                PROP_REQUIRE(archiver::cli::normalize_switches(in).error.has_value(), dq(bad) << " was accepted");
            }
            return {};
        },
        shrink_switch_case);
}

// ---------------------------------------------------------------------------
// 4. Explorer registration text
//    Bugs: c0909c3 / PR #3 (Explorer commands for paths with spaces, parentheses and
//    CJK), ebe57ce / PR #7 (the 'CRC / SHA' menu label and full-command ownership).
//    Only the generated text is covered here; applying it to the registry is not.
//    Rule: for every executable path the generated .reg text parses back to commands
//    whose argv[0] is that path and whose last argument is %1, every icon reference is
//    the quoted path plus a resource index, and the text is the same for every path
//    apart from the path itself.
// ---------------------------------------------------------------------------

struct RegValue {
    std::string key;
    std::string name;
    std::string text;
};

// Minimal .reg reader: "[key]" lines, then `@="value"` / `"name"="value"` lines.
std::vector<RegValue> parse_reg(const std::string& reg, std::string& error) {
    std::vector<RegValue> values;
    std::istringstream lines(reg);
    std::string line;
    std::string key;
    bool header = false;
    const auto read_string = [&](const std::string& s, std::size_t& pos, std::string& out) {
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        while (pos < s.size()) {
            if (s[pos] == '\\' && pos + 1 < s.size()) {
                out += s[pos + 1];
                pos += 2;
            } else if (s[pos] == '"') {
                ++pos;
                return true;
            } else {
                out += s[pos++];
            }
        }
        return false;
    };
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (!header) {
            header = true;
            if (line != "Windows Registry Editor Version 5.00") error = "bad header: " + line;
            continue;
        }
        if (line.front() == '[') {
            const std::string prefix = "[HKEY_CURRENT_USER\\";
            if (!line.starts_with(prefix) || line.back() != ']') {
                error = "bad key line: " + line;
                return values;
            }
            key = line.substr(prefix.size(), line.size() - prefix.size() - 1);
            continue;
        }
        RegValue value{key, {}, {}};
        std::size_t pos = 0;
        if (line[0] == '@') {
            pos = 1;
        } else if (!read_string(line, pos, value.name)) {
            error = "bad name in: " + line;
            return values;
        }
        if (pos >= line.size() || line[pos] != '=') {
            error = "missing '=' in: " + line;
            return values;
        }
        ++pos;
        if (!read_string(line, pos, value.text) || pos != line.size()) {
            error = "bad value in: " + line;
            return values;
        }
        values.push_back(std::move(value));
    }
    return values;
}

// CommandLineToArgvW rules: backslashes only escape a following quote.
std::vector<std::string> split_command_line(const std::string& text) {
    std::vector<std::string> args;
    std::string current;
    bool in_quotes = false;
    bool started = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::size_t slashes = 0;
        while (i < text.size() && text[i] == '\\') {
            ++slashes;
            ++i;
        }
        if (i < text.size() && text[i] == '"') {
            current.append(slashes / 2, '\\');
            if (slashes % 2 == 1) current += '"';
            else in_quotes = !in_quotes;
            started = true;
            continue;
        }
        current.append(slashes, '\\');
        if (slashes != 0) started = true;
        if (i >= text.size()) break;
        if (text[i] == ' ' && !in_quotes) {
            if (started) args.push_back(current);
            current.clear();
            started = false;
        } else {
            current += text[i];
            started = true;
        }
    }
    if (started) args.push_back(current);
    return args;
}

std::string gen_executable_path(Rng& rng) {
    static const std::array<std::string_view, 6> roots = {
        "C:\\Program Files\\Archiver\\", "C:\\Program Files (x86)\\", "D:\\", "C:\\Users\\", "\\\\server\\share\\", "C:\\"};
    std::string path(rng.pick(roots));
    const std::size_t depth = rng.between(0, 4);
    for (std::size_t i = 0; i < depth; ++i) path += gen_segment(rng, 40) + "\\";
    path += rng.chance(1, 2) ? "archiver.exe" : gen_segment(rng, 30) + ".exe";
    return path;
}

struct ExeCase {
    std::string exe;
    std::string other;
    bool icons_present{false};
    std::string show() const { return "exe=" + dq(exe) + " other=" + dq(other) + (icons_present ? " icons" : " no-icons"); }
};

TEST(PropertyExplorerRegistration, CommandsRoundTripThroughRegAndCommandLineQuoting) {
    for_all<ExeCase>(
        "ExplorerRegistration", 60,
        [](Rng& rng) {
            ExeCase c;
            c.exe = gen_executable_path(rng);
            c.other = gen_executable_path(rng);
            c.icons_present = rng.chance(1, 2);
            return c;
        },
        [](const ExeCase& c) -> std::string {
            const archiver::shell::IconProbe probe = [&](int) { return c.icons_present; };
            const std::string reg = archiver::shell::generate_windows_reg(c.exe, probe);
            std::string error;
            const auto values = parse_reg(reg, error);
            PROP_REQUIRE(error.empty(), "generated text does not parse: " << error);
            PROP_REQUIRE(!values.empty(), "no registry values");

            bool owner = false;
            bool crc_sha = false;
            std::size_t commands = 0;
            for (const auto& v : values) {
                if (v.key == "Software\\Archiver" && v.name == "ShellExecutable") {
                    owner = true;
                    PROP_REQUIRE(v.text == c.exe, "ownership marker " << dq(v.text) << " != the executable");
                }
                if (v.name == "MUIVerb" && v.text == "CRC / SHA") crc_sha = true;
                if (v.key.ends_with("\\command")) {
                    ++commands;
                    const auto argv = split_command_line(v.text);
                    PROP_REQUIRE(argv.size() >= 2 && argv.front() == c.exe && argv.back() == "%1",
                                 "command " << dq(v.text) << " does not parse to [exe, ..., %1]");
                    PROP_REQUIRE(v.text.starts_with(dq(c.exe) + " "), "executable is not quoted in " << dq(v.text));
                    PROP_REQUIRE(argv[1].starts_with("--"), "first argument " << dq(argv[1]) << " is not an option");
                }
                if (v.name == "Icon" || v.name == "ApplicationIcon" || (v.key.ends_with("DefaultIcon") && v.name.empty())) {
                    PROP_REQUIRE(v.text.starts_with(dq(c.exe) + ","),
                                 "icon " << dq(v.text) << " is not the quoted executable plus an index");
                    const std::string index = v.text.substr(c.exe.size() + 3);
                    PROP_REQUIRE(index == "0" || (c.icons_present && index.size() > 1 && index[0] == '-'),
                                 "icon index " << dq(index) << " ignores the icon probe");
                }
            }
            PROP_REQUIRE(owner, "no ownership marker");
            PROP_REQUIRE(crc_sha, "the 'CRC / SHA' menu label is missing");
            PROP_REQUIRE(commands > 0, "no commands registered");

            // Apart from the executable path, the text does not depend on it.
            const auto strip = [&](std::string text, const std::string& exe) {
                std::string escaped;
                for (const char ch : exe) {
                    if (ch == '\\' || ch == '"') escaped += '\\';
                    escaped += ch;
                }
                for (std::size_t at = text.find(escaped); at != std::string::npos; at = text.find(escaped, at)) {
                    text.replace(at, escaped.size(), "<EXE>");
                }
                return text;
            };
            const std::string other_reg = archiver::shell::generate_windows_reg(c.other, probe);
            PROP_REQUIRE(strip(reg, c.exe) == strip(other_reg, c.other),
                         "the registration layout depends on the executable path");
            PROP_REQUIRE(archiver::shell::generate_windows_reg(c.exe, probe) == reg, "output is not deterministic");
            return {};
        },
        no_shrink<ExeCase>);
}

// ---------------------------------------------------------------------------
// 5. Icon pack PNG dimensions
//    Bug: ebe57ce / PR #7 (small icon variants must be exactly their declared size and
//    must mix with ordinary PNG and SVG slots).
//    Rule: a PNG slot is accepted exactly when its header is a PNG whose width equals
//    its height and lies in 1..512; a variant for size S is accepted exactly when that
//    side is S; export refuses a mismatched variant and otherwise reloads identically.
// ---------------------------------------------------------------------------

std::string be32(std::uint32_t value) {
    std::string out(4, '\0');
    for (std::size_t i = 0; i < 4; ++i) out[i] = static_cast<char>((value >> (24U - 8U * i)) & 0xFFU);
    return out;
}

// Header-only PNG: signature, IHDR (width, height, 8-bit RGBA) and a CRC the loader does
// not check. Decoding is left to the platform codec, as in the loader.
std::string synthetic_png(std::uint32_t width, std::uint32_t height, std::size_t padding = 0) {
    std::string png("\x89PNG\r\n\x1a\n\x00\x00\x00\x0d" "IHDR", 16);
    png += be32(width) + be32(height) + std::string("\x08\x06\x00\x00\x00", 5) + std::string(4, '\0');
    png.append(padding, '\0');
    return png;
}

std::uint32_t gen_side(Rng& rng) {
    static const std::array<std::uint32_t, 20> edges = {
        0, 1, 2, 15, 16, 17, 19, 20, 21, 23, 24, 25, 255, 256, 511, 512, 513, 0x7FFFFFFFU, 0x80000000U, 0xFFFFFFFFU};
    return rng.chance(3, 4) ? rng.pick(edges) : static_cast<std::uint32_t>(rng.below(700));
}

struct PngCase {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t cut{0};      // truncate to this many bytes when non-zero
    int corrupt_byte{-1};    // flip this signature/IHDR-tag byte when >= 0
    std::string show() const {
        return std::to_string(width) + "x" + std::to_string(height) + " cut=" + std::to_string(cut) +
               " corrupt=" + std::to_string(corrupt_byte);
    }
};

TEST(PropertyIconPack, PngHeaderIsAcceptedExactlyWhenSquareAndWithinBounds) {
    for_all<PngCase>(
        "PngHeader", 200,
        [](Rng& rng) {
            PngCase c;
            c.width = gen_side(rng);
            c.height = rng.chance(2, 3) ? c.width : gen_side(rng);
            if (rng.chance(1, 5)) c.cut = rng.below(40);
            if (rng.chance(1, 6)) c.corrupt_byte = static_cast<int>(rng.below(16));
            return c;
        },
        [](const PngCase& c) -> std::string {
            std::string png = synthetic_png(c.width, c.height, 17);
            if (c.corrupt_byte >= 0) png[static_cast<std::size_t>(c.corrupt_byte)] ^= 0x20;
            if (c.cut != 0 && c.cut < png.size()) png.resize(c.cut);
            const bool expected = png.size() >= 33 && c.corrupt_byte < 0 && c.width == c.height &&
                                  c.width >= 1 && c.width <= archiver::gui::kMaxPngIconSide;
            PROP_REQUIRE(archiver::gui::validate_png_icon(png) == expected,
                         "validate_png_icon returned " << !expected << ", expected " << expected);
            return {};
        },
        [](const PngCase& c) {
            std::vector<PngCase> out;
            if (c.cut != 0) out.push_back({c.width, c.height, 0, c.corrupt_byte});
            if (c.corrupt_byte >= 0) out.push_back({c.width, c.height, c.cut, -1});
            if (c.width != c.height) out.push_back({c.width, c.width, c.cut, c.corrupt_byte});
            return out;
        });
}

struct VariantAssignment {
    std::size_t size_index;  // index into kOpticalPngSizes
    std::size_t slot;        // icon slot
    std::uint32_t side;      // actual dimensions of the file
    bool square;
};

struct VariantCase {
    std::vector<VariantAssignment> assignments;
    std::string show() const {
        std::ostringstream out;
        for (const auto& a : assignments) {
            out << "[declared " << archiver::gui::kOpticalPngSizes[a.size_index] << " slot " << a.slot << " actual "
                << a.side << (a.square ? "" : " (non-square)") << "] ";
        }
        return out.str();
    }
};

VariantCase gen_variant_case(Rng& rng) {
    VariantCase c;
    const std::size_t count = rng.between(1, 8);
    std::set<std::pair<std::size_t, std::size_t>> used;
    for (std::size_t i = 0; i < count; ++i) {
        VariantAssignment a{rng.below(archiver::gui::kOpticalPngSizes.size()),
                            rng.below(archiver::gui::icon_catalog().size()), 0, true};
        if (!used.insert({a.size_index, a.slot}).second) continue;
        const auto declared = static_cast<std::uint32_t>(archiver::gui::kOpticalPngSizes[a.size_index]);
        a.side = rng.chance(3, 5) ? declared : gen_side(rng);
        a.square = !rng.chance(1, 8);
        c.assignments.push_back(a);
    }
    return c;
}

TEST(PropertyIconPack, VariantsAreAcceptedExactlyWhenActualSizeEqualsDeclaredSize) {
    const Workspace workspace;
    const fs::path bundled = fs::path(ARCHIVER_SOURCE_DIR) / "assets" / "icons" / "default";
    const auto bundled_pack = archiver::gui::load_icon_pack_from_dir(bundled);
    const auto catalog = archiver::gui::icon_catalog();

    // A light pack: the real SVG slots, one ordinary PNG per few slots, no variants.
    auto base = bundled_pack;
    for (std::size_t slot = 0; slot < catalog.size(); ++slot) {
        for (auto& variants : base.png_variants) variants[slot].clear();
        if (slot % 4 != 0) base.pngs[slot].clear();
    }
    const fs::path load_dir = workspace / "load";
    archiver::gui::export_icon_pack(base, load_dir);
    std::size_t run = 0;

    for_all<VariantCase>(
        "IconVariants", 25, gen_variant_case,
        [&](const VariantCase& c) -> std::string {
            // Loader: one variant at a time, through a hand-written manifest.
            for (const auto& a : c.assignments) {
                const auto declared = archiver::gui::kOpticalPngSizes[a.size_index];
                const std::string key(catalog[a.slot].key);
                const std::string png = synthetic_png(a.side, a.square ? a.side : a.side + 1);
                write_whole(load_dir / "variant.png", png);
                write_whole(load_dir / "pack.json",
                            "{\"png_variants\":{\"" + std::to_string(declared) + "\":{\"" + key + "\":\"variant.png\"}}}");
                const bool expected = a.square && a.side == static_cast<std::uint32_t>(declared);
                bool accepted = false;
                try {
                    const auto loaded = archiver::gui::load_icon_pack_from_dir(load_dir);
                    accepted = true;
                    PROP_REQUIRE(loaded.png_variants[a.size_index][a.slot] == png, "the accepted variant changed on load");
                } catch (const ArchiverError& error) {
                    PROP_REQUIRE(error.kind() == ErrorKind::Format, "rejected with a non-format error: " << error.what());
                }
                PROP_REQUIRE(accepted == expected, "loader " << (accepted ? "accepted" : "rejected") << " a " << a.side
                                                            << (a.square ? "" : "x(side+1)") << " px file declared as " << declared);
            }
            // Export + reload of all assignments together, mixed with ordinary PNG slots.
            auto pack = base;
            bool all_match = true;
            for (const auto& a : c.assignments) {
                const auto declared = static_cast<std::uint32_t>(archiver::gui::kOpticalPngSizes[a.size_index]);
                pack.png_variants[a.size_index][a.slot] = synthetic_png(a.side, a.square ? a.side : a.side + 1);
                all_match = all_match && a.square && a.side == declared;
            }
            const fs::path out = workspace / ("export" + std::to_string(run++));
            bool exported = false;
            try {
                archiver::gui::export_icon_pack(pack, out);
                exported = true;
            } catch (const ArchiverError& error) {
                PROP_REQUIRE(error.kind() == ErrorKind::Format, "export failed with " << error.what());
            }
            PROP_REQUIRE(exported == all_match, "export " << (exported ? "accepted" : "refused") << " the pack");
            if (exported) {
                const auto reloaded = archiver::gui::load_icon_pack_from_dir(out);
                PROP_REQUIRE(reloaded.png_variants == pack.png_variants && reloaded.pngs == pack.pngs &&
                                 reloaded.svgs == pack.svgs,
                             "reloaded pack differs from the exported one");
            }
            return {};
        },
        [](const VariantCase& c) {
            std::vector<VariantCase> out;
            for (auto& smaller : shrink_vector(c.assignments)) out.push_back({std::move(smaller)});
            return out;
        });
}

// ---------------------------------------------------------------------------
// 6. Parallel tests need exclusive workspaces
//    Bug: this inventory (uncommitted tests/integration/test_rarc_cli.cpp): CLI tests
//    ran under `ctest --parallel` and shared a temp directory. The CLI helper lives in
//    another target, so this checks the same rule for the helper used by this file.
//    Rule: concurrent allocations never return the same directory, every allocated
//    directory exists and is empty, and a destroyed workspace leaves nothing behind.
// ---------------------------------------------------------------------------

TEST(PropertyWorkspaces, ConcurrentAllocationsAreExclusiveAndCleanedUp) {
    const std::size_t rounds = static_cast<std::size_t>(std::max<std::uint64_t>(1, base_iterations() / 50));
    for (std::size_t round = 0; round < rounds; ++round) {
        constexpr std::size_t kThreads = 8;
        constexpr std::size_t kPerThread = 12;
        std::vector<std::vector<fs::path>> paths(kThreads);
        std::vector<std::string> problems(kThreads);
        {
            std::vector<std::vector<std::unique_ptr<Workspace>>> held(kThreads);
            std::vector<std::thread> threads;
            for (std::size_t t = 0; t < kThreads; ++t) {
                threads.emplace_back([&, t] {
                    try {
                        for (std::size_t i = 0; i < kPerThread; ++i) {
                            held[t].push_back(std::make_unique<Workspace>());
                            paths[t].push_back(held[t].back()->root());
                            std::error_code error;
                            if (!fs::is_directory(paths[t].back(), error) || !fs::is_empty(paths[t].back(), error)) {
                                problems[t] = "workspace is not an empty directory";
                            }
                            write_whole(*held[t].back() / "marker", "x");
                        }
                    } catch (const std::exception& error) {
                        problems[t] = error.what();
                    }
                });
            }
            for (auto& thread : threads) thread.join();
        }
        std::set<fs::path> unique;
        for (std::size_t t = 0; t < kThreads; ++t) {
            EXPECT_TRUE(problems[t].empty()) << problems[t];
            for (const auto& path : paths[t]) {
                EXPECT_TRUE(unique.insert(path).second) << "workspace handed out twice: " << path;
                std::error_code error;
                EXPECT_FALSE(fs::exists(path, error)) << "workspace not cleaned up: " << path;
            }
        }
        EXPECT_EQ(unique.size(), kThreads * kPerThread);
    }
}

// Formats that this build can actually create. A format that advertises can_create()
// but throws Unsupported is reported by AdvertisedFormatsCanBeCreated, so the
// round-trip properties below are not hidden behind that one defect.
const std::vector<Format>& creatable_formats() {
    static const std::vector<Format> formats = [] {
        std::vector<Format> out;
        for (const Format fmt : archiver::writable_formats()) {
            const Workspace ws;
            write_whole(ws / "probe.txt", "probe");
            const std::vector<fs::path> inputs = {ws / "probe.txt"};
            try {
                archiver::create(ws / ("probe." + std::string(archiver::extension(fmt))), inputs,
                                 archiver::CreateOptions{fmt});
                out.push_back(fmt);
            } catch (const ArchiverError& error) {
                if (error.kind() != ErrorKind::Unsupported) throw;
            }
        }
        return out;
    }();
    return formats;
}

// ---------------------------------------------------------------------------
// 7. Create then extract returns the same names and bytes, and list agrees
//    Bugs: AllArchiveFormatsRoundTrip / SingleFileFormatsRoundTrip only ever used three
//    files; the fixes in uncommitted zip_codec.cpp (tail-only central directory read)
//    and archive_ops.cpp (preview limit) must not change what an archive contains.
//    Rule: for every creatable format, names with spaces, parentheses, '&', CJK, a
//    leading '-', 100+ characters, empty files and empty folders survive create ->
//    list -> test -> extract unchanged, and list reports exactly the files created.
// ---------------------------------------------------------------------------

struct FileSpec {
    std::string path;  // relative, '/' separated
    std::string data;
};

struct TreeCase {
    Format fmt{Format::Zip};
    std::vector<FileSpec> files;
    std::vector<std::string> empty_dirs;
    std::optional<std::string> password;
    std::string show() const {
        std::ostringstream out;
        out << archiver::label(fmt) << (password ? " encrypted" : "") << " files:";
        for (const auto& f : files) out << " " << dq(f.path) << show_bytes_len(f.data);
        out << " empty dirs:";
        for (const auto& d : empty_dirs) out << " " << dq(d);
        return out.str();
    }
};

// Tracks which relative paths exist so that no file is placed below another file, no
// folder collides with a file, and no two names differ only in ASCII case (the file
// system, not the archive, would merge those).
class PathBook {
public:
    bool try_add(const std::string& path, bool is_dir) {
        std::vector<std::string> actual;
        std::vector<std::string> folded;
        std::size_t start = 0;
        while (start < path.size()) {
            const std::size_t end = std::min(path.find('/', start), path.size());
            actual.push_back(path.substr(0, end));
            folded.push_back(ascii_fold(actual.back()));
            start = end + 1;
        }
        for (std::size_t i = 0; i + 1 < folded.size(); ++i) {
            const auto found = kinds_.find(folded[i]);
            if (found == kinds_.end()) continue;
            if (!found->second) return false;                        // a file is in the way
            if (spelling_.at(folded[i]) != actual[i]) return false;  // same folder, other case
        }
        if (kinds_.contains(folded.back())) return false;
        for (std::size_t i = 0; i < folded.size(); ++i) {
            kinds_[folded[i]] = i + 1 < folded.size() || is_dir;
            spelling_[folded[i]] = actual[i];
        }
        return true;
    }

private:
    std::map<std::string, bool> kinds_;
    std::map<std::string, std::string> spelling_;
};

std::string gen_relative_path(Rng& rng, std::size_t max_total) {
    const std::size_t depth = rng.chance(1, 2) ? 1 : rng.between(2, 4);
    std::string path;
    for (std::size_t i = 0; i < depth; ++i) {
        const std::size_t budget = max_total > path.size() + 2 ? max_total - path.size() - 1 : 1;
        if (i != 0) path += '/';
        path += gen_segment(rng, std::min<std::size_t>(budget, i + 1 == depth ? 110 : 40));
    }
    return path;
}

bool tree_formats_filter(Format fmt) { return !archiver::is_single_file(fmt); }

TreeCase gen_tree_case(Rng& rng) {
    TreeCase c;
    std::vector<Format> formats;
    for (const Format fmt : creatable_formats()) {
        if (tree_formats_filter(fmt)) formats.push_back(fmt);
    }
    c.fmt = rng.pick(formats);
    if (c.fmt == Format::Zip && rng.chance(1, 5)) c.password = "p@ss (w\xC3\xB6rd) -1";
    PathBook book;
    std::size_t budget = 80000;
    const std::size_t count = rng.between(0, 6);
    for (std::size_t i = 0; i < count; ++i) {
        const std::string path = gen_relative_path(rng, 118);
        if (!book.try_add(path, false)) continue;
        const std::size_t length = gen_length(rng, std::min<std::size_t>(budget, 70000));
        budget -= std::min(budget, length);
        c.files.push_back({path, gen_bytes(rng, length)});
    }
    const std::size_t dirs = rng.between(0, 2);
    for (std::size_t i = 0; i < dirs; ++i) {
        const std::string path = gen_relative_path(rng, 100);
        if (book.try_add(path, true)) c.empty_dirs.push_back(path);
    }
    if (c.files.empty() && c.empty_dirs.empty()) c.files.push_back({"empty", ""});
    return c;
}

std::vector<TreeCase> shrink_tree_case(const TreeCase& c) {
    std::vector<TreeCase> out;
    for (auto& files : shrink_vector(c.files)) {
        if (files.empty() && c.empty_dirs.empty()) continue;
        TreeCase copy = c;
        copy.files = std::move(files);
        out.push_back(std::move(copy));
    }
    for (auto& dirs : shrink_vector(c.empty_dirs)) {
        if (dirs.empty() && c.files.empty()) continue;
        TreeCase copy = c;
        copy.empty_dirs = std::move(dirs);
        out.push_back(std::move(copy));
    }
    for (std::size_t i = 0; i < c.files.size(); ++i) {
        if (c.files[i].data.size() > 1) {
            TreeCase copy = c;
            copy.files[i].data.resize(copy.files[i].data.size() / 2);
            out.push_back(std::move(copy));
        }
    }
    if (c.password) {
        TreeCase copy = c;
        copy.password.reset();
        out.push_back(std::move(copy));
    }
    return out;
}

// All ancestors of the given relative paths.
void add_ancestors(std::set<std::string>& dirs, const std::string& path) {
    for (std::size_t at = path.find('/'); at != std::string::npos; at = path.find('/', at + 1)) {
        dirs.insert(path.substr(0, at));
    }
}

std::string describe_difference(const std::map<std::string, std::string>& want,
                                const std::map<std::string, std::string>& got) {
    for (const auto& [path, data] : want) {
        const auto found = got.find(path);
        if (found == got.end()) return "missing " + dq(path);
        if (found->second != data) {
            return "bytes of " + dq(path) + " differ (" + std::to_string(data.size()) + " vs " +
                   std::to_string(found->second.size()) + ")";
        }
    }
    for (const auto& [path, data] : got) {
        if (!want.contains(path)) return "unexpected " + dq(path);
    }
    return {};
}

TEST(PropertyRoundTrip, MultiEntryFormatsReturnTheSameNamesAndBytes) {
    for_all<TreeCase>(
        "TreeRoundTrip", 25, gen_tree_case,
        [](const TreeCase& c) -> std::string {
            const Workspace ws;
            const fs::path src = ws / "src";
            std::map<std::string, std::string> want;
            std::set<std::string> want_dirs;
            std::vector<std::string> top;
            const auto note_top = [&](const std::string& path) {
                const std::string first = path.substr(0, path.find('/'));
                if (std::find(top.begin(), top.end(), first) == top.end()) top.push_back(first);
            };
            fs::create_directories(src);
            for (const auto& f : c.files) {
                write_whole(src / archiver::utf8_to_path(f.path), f.data);
                want[f.path] = f.data;
                add_ancestors(want_dirs, f.path);
                note_top(f.path);
            }
            for (const auto& d : c.empty_dirs) {
                fs::create_directories(src / archiver::utf8_to_path(d));
                want_dirs.insert(d);
                add_ancestors(want_dirs, d);
                note_top(d);
            }
            std::vector<fs::path> inputs;
            for (const auto& name : top) inputs.push_back(src / archiver::utf8_to_path(name));

            const fs::path archive = ws / ("bundle." + std::string(archiver::extension(c.fmt)));
            archiver::create(archive, inputs, archiver::CreateOptions{c.fmt, std::nullopt, c.password});

            const auto entries = archiver::list(archive, c.password);
            std::map<std::string, std::string> listed;
            std::set<std::string> seen;
            for (const auto& e : entries) {
                const std::string name = trim_slashes(archiver::norm_entry_name(e.name));
                PROP_REQUIRE(seen.insert(name).second, "entry " << dq(name) << " is listed twice");
                if (e.is_dir) {
                    PROP_REQUIRE(want_dirs.contains(name), "listed folder " << dq(name) << " was never created");
                    continue;
                }
                const auto found = want.find(name);
                PROP_REQUIRE(found != want.end(), "listed file " << dq(name) << " was never created");
                PROP_REQUIRE(e.size == found->second.size(),
                             "size of " << dq(name) << " is " << e.size << ", expected " << found->second.size());
                if (e.crc32) {
                    PROP_REQUIRE(*e.crc32 == archiver::crypto::crc32(std::as_bytes(std::span{found->second})),
                                 "CRC-32 of " << dq(name) << " differs");
                }
                PROP_REQUIRE(e.encrypted == c.password.has_value(), "encrypted flag of " << dq(name));
                listed[name] = found->second;
            }
            PROP_REQUIRE(listed.size() == want.size(),
                         "list shows " << listed.size() << " files, " << want.size() << " were created");
            (void)archiver::test(archive, c.password);

            const fs::path out = ws / "out";
            archiver::extract(archive, out, c.password);
            std::map<std::string, std::string> got;
            std::set<std::string> got_dirs;
            for (const auto& item : fs::recursive_directory_iterator(out)) {
                const std::string rel = generic_utf8(item.path().lexically_relative(out));
                if (item.is_directory()) got_dirs.insert(rel);
                else got[rel] = read_whole(item.path());
            }
            const std::string difference = describe_difference(want, got);
            PROP_REQUIRE(difference.empty(), difference);
            PROP_REQUIRE(got_dirs == want_dirs, "extracted folders differ: " << got_dirs.size() << " vs " << want_dirs.size());
            return {};
        },
        shrink_tree_case);
}

struct SingleCase {
    Format fmt{Format::Gz};
    std::string name;
    std::string ext;
    std::string data;
    std::string show() const {
        return std::string(archiver::label(fmt)) + " name=" + dq(name) + " as ." + ext + " " + show_bytes_len(data);
    }
};

TEST(PropertyRoundTrip, SingleFileFormatsKeepTheStemAndBytesForEveryAliasSpelling) {
    for_all<SingleCase>(
        "SingleRoundTrip", 30,
        [](Rng& rng) {
            SingleCase c;
            std::vector<Format> singles;
            for (const Format fmt : creatable_formats()) {
                if (archiver::is_single_file(fmt)) singles.push_back(fmt);
            }
            c.fmt = rng.pick(singles);
            c.name = gen_segment(rng, 70);
            if (ascii_fold(c.name).ends_with(".tar")) c.name += "x";  // "<x>.tar.gz" is a tar.gz by design
            c.ext = std::string(archiver::extension(c.fmt));
            if (c.fmt == Format::Zst && rng.chance(1, 2)) c.ext = "zstd";  // c0909c3
            c.ext = flip_case(rng, c.ext);
            c.data = gen_bytes(rng, gen_length(rng, 70000));
            return c;
        },
        [](const SingleCase& c) -> std::string {
            const Workspace ws;
            write_whole(ws / ("src/" + c.name), c.data);
            const fs::path archive = ws / (c.name + "." + c.ext);
            const std::vector<fs::path> inputs = {ws / ("src/" + c.name)};
            archiver::create(archive, inputs, archiver::CreateOptions{c.fmt});
            PROP_REQUIRE(archiver::detect_format(archive) == c.fmt, "name " << dq(c.name + "." + c.ext) << " is not detected");
            const auto entries = archiver::list(archive);
            PROP_REQUIRE(entries.size() == 1, "list shows " << entries.size() << " entries");
            PROP_REQUIRE(entries[0].name == c.name, "entry name is " << dq(entries[0].name));
            PROP_REQUIRE(entries[0].size == c.data.size(), "listed size " << entries[0].size << " != " << c.data.size());
            PROP_REQUIRE(archiver::test(archive) == 1, "test() count");
            const auto preview = archiver::read_entry(archive, c.name);
            PROP_REQUIRE(preview.truncated == (c.data.size() > archiver::kMaxTextPreviewBytes), "truncated flag");
            PROP_REQUIRE(is_prefix_bytes(preview.bytes, c.data), "preview bytes differ");
            archiver::extract(archive, ws / "out");
            PROP_REQUIRE(fs::is_regular_file(ws / ("out/" + c.name)), "extracted file " << dq(c.name) << " is missing");
            PROP_REQUIRE(read_whole(ws / ("out/" + c.name)) == c.data, "extracted bytes differ");
            return {};
        },
        no_shrink<SingleCase>);
}

// A format that can_create() accepts must be creatable, and one it rejects must fail
// with Unsupported rather than anything else.
// Bug class: can_create() promised formats whose encoder is not built in.
// Fixed by the invariants pass: can_create() used to be true for 7z, tar.xz and xz although
// create("a.7z", {file}, {Format::SevenZ}) throws "format not natively supported".
TEST(PropertyRoundTrip, AdvertisedFormatsCanBeCreated) {
    std::vector<Format> all(archiver::writable_formats().begin(), archiver::writable_formats().end());
    all.push_back(Format::Rar);
    for (const Format fmt : all) {
        const Workspace ws;
        write_whole(ws / "probe.txt", "probe");
        const std::vector<fs::path> inputs = {ws / "probe.txt"};
        const fs::path archive = ws / ("probe." + std::string(archiver::extension(fmt)));
        std::optional<ErrorKind> failure;
        try {
            archiver::create(archive, inputs, archiver::CreateOptions{fmt});
        } catch (const ArchiverError& error) {
            failure = error.kind();
        }
        if (archiver::can_create(fmt)) {
            EXPECT_FALSE(failure.has_value()) << archiver::label(fmt) << " is advertised by can_create() but create() fails";
        } else {
            EXPECT_EQ(failure, ErrorKind::Unsupported) << archiver::label(fmt);
        }
    }
}

// ---------------------------------------------------------------------------
// 8. TAR header encoding of long names, large mtimes and odd sizes
//    Bug: guards the TAR reader paths touched by the preview/size fixes (uncommitted
//    archive_ops.cpp); names over 100 bytes need PAX or prefix records.
//    Rule: any file name up to 700 bytes, any mtime, and any size written by TarWriter
//    is listed with the same name and size and reads back byte-for-byte.
// ---------------------------------------------------------------------------

struct TarCase {
    std::vector<FileSpec> files;
    std::vector<std::int64_t> mtimes;
    std::string show() const {
        std::ostringstream out;
        for (std::size_t i = 0; i < files.size(); ++i) {
            out << " " << dq(files[i].path.size() > 60 ? files[i].path.substr(0, 60) + "..." : files[i].path)
                << "(" << files[i].path.size() << " name bytes, " << files[i].data.size() << " data bytes, mtime "
                << mtimes[i] << ")";
        }
        return out.str();
    }
};

TEST(PropertyTar, LongNamesAndEdgeMtimesSurviveTheHeaderEncoding) {
    for_all<TarCase>(
        "TarHeaders", 40,
        [](Rng& rng) {
            static const std::array<std::int64_t, 8> mtimes = {
                0, 1, 1700000000, 8589934591LL, 8589934592LL, 1099511627776LL, 253402300799LL, 315532800};
            TarCase c;
            std::set<std::string> used;
            const std::size_t count = rng.between(1, 5);
            for (std::size_t i = 0; i < count; ++i) {
                std::string path;
                const std::size_t target = rng.chance(1, 2) ? rng.between(90, 700) : rng.between(1, 60);
                while (path.size() < target) {
                    if (!path.empty()) path += '/';
                    path += gen_segment(rng, rng.chance(1, 4) ? 150 : 30);
                }
                if (!used.insert(path).second) continue;
                bool conflict = false;
                for (const auto& other : used) {
                    if (other != path && (other.starts_with(path + "/") || path.starts_with(other + "/"))) conflict = true;
                }
                if (conflict) {
                    used.erase(path);
                    continue;
                }
                c.files.push_back({path, gen_bytes(rng, gen_length(rng, 20000))});
                c.mtimes.push_back(rng.pick(mtimes));
            }
            return c;
        },
        [](const TarCase& c) -> std::string {
            const Workspace ws;
            const fs::path archive = ws / "headers.tar";
            {
                std::ofstream out(archive, std::ios::binary);
                archiver::tar::TarWriter writer(out);
                for (std::size_t i = 0; i < c.files.size(); ++i) {
                    writer.write_file(c.files[i].path, as_bytes(c.files[i].data), c.mtimes[i]);
                }
                writer.finish();
            }
            const auto entries = archiver::list(archive);
            std::map<std::string, std::uint64_t> listed;
            for (const auto& e : entries) {
                if (!e.is_dir) listed[trim_slashes(archiver::norm_entry_name(e.name))] = e.size;
            }
            PROP_REQUIRE(listed.size() == c.files.size(), "list shows " << listed.size() << " files, expected " << c.files.size());
            for (const auto& f : c.files) {
                const auto found = listed.find(f.path);
                PROP_REQUIRE(found != listed.end(), "name of " << f.path.size() << " bytes was not listed intact");
                PROP_REQUIRE(found->second == f.data.size(), "size of " << dq(f.path) << " is " << found->second);
                const auto data = archiver::read_entry(archive, f.path, std::nullopt, std::numeric_limits<std::size_t>::max());
                PROP_REQUIRE(!data.truncated && data.bytes == as_bytes(f.data), "bytes of " << dq(f.path) << " differ");
            }
            (void)archiver::test(archive);
            return {};
        },
        [](const TarCase& c) {
            std::vector<TarCase> out;
            for (std::size_t i = 0; i < c.files.size() && c.files.size() > 1; ++i) {
                TarCase copy = c;
                copy.files.erase(copy.files.begin() + static_cast<std::ptrdiff_t>(i));
                copy.mtimes.erase(copy.mtimes.begin() + static_cast<std::ptrdiff_t>(i));
                out.push_back(std::move(copy));
            }
            return out;
        });
}

// ---------------------------------------------------------------------------
// 9. ZIP end-of-central-directory search, comments and prefixed data
//    Bug: uncommitted zip_codec.cpp (the EOCD is now searched in the final 22 + 65535
//    bytes only, and list/read_comment read just that tail plus the directory).
//    Rule: a ZIP with a comment of any length 0..65535 (longer comments are cut to
//    65535), with arbitrary bytes before the archive (offsets adjusted, as a
//    self-extractor stub does) and with signature look-alikes inside the comment lists
//    identically, reports the same comment, tests the same count and extracts the same
//    bytes as the archive without them.
// ---------------------------------------------------------------------------

std::uint16_t get_u16(const std::string& bytes, std::size_t at) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[at]) |
                                      (static_cast<unsigned char>(bytes[at + 1]) << 8U));
}

std::uint32_t get_u32(const std::string& bytes, std::size_t at) {
    return static_cast<std::uint32_t>(get_u16(bytes, at)) | (static_cast<std::uint32_t>(get_u16(bytes, at + 2)) << 16U);
}

void put_le(std::string& bytes, std::size_t at, std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i) bytes[at + i] = static_cast<char>((value >> (8U * i)) & 0xFFU);
}

constexpr std::size_t kEocd = 22;

struct ZipCase {
    std::vector<FileSpec> files;
    std::size_t comment_len{0};
    bool fake_signatures{false};
    std::size_t junk_len{0};
    std::uint64_t content_seed{0};
    std::optional<int> level;
    std::string show() const {
        std::ostringstream out;
        out << files.size() << " files (" << (files.empty() ? 0 : files[0].data.size()) << " bytes in the first), comment "
            << comment_len << (fake_signatures ? " with fake signatures" : "") << ", junk " << junk_len
            << ", level " << (level ? std::to_string(*level) : "default");
        return out.str();
    }
};

std::size_t gen_comment_len(Rng& rng) {
    static const std::array<std::size_t, 14> classes = {0, 1, 2, 21, 22, 23, 255, 256, 257, 65534, 65535, 65535, 65536, 70000};
    return rng.chance(2, 3) ? rng.pick(classes) : rng.below(65536);
}

std::size_t gen_junk_len(Rng& rng) {
    static const std::array<std::size_t, 12> classes = {0, 0, 1, 3, 21, 22, 23, 31, 4096, 65535, 65536, 70000};
    return rng.chance(2, 3) ? rng.pick(classes) : rng.below(70000);
}

ZipCase gen_zip_case(Rng& rng) {
    ZipCase c;
    PathBook book;
    const std::size_t count = rng.between(1, 3);
    for (std::size_t i = 0; i < count; ++i) {
        const std::string name = gen_segment(rng, 60);
        if (!book.try_add(name, false)) continue;
        // Mostly small; sometimes large enough that the central directory lies before
        // the 22 + 65535 byte tail window.
        const std::size_t length = i == 0 && rng.chance(1, 3) ? rng.between(60000, 140000) : gen_length(rng, 3000);
        c.files.push_back({name, gen_bytes(rng, length)});
    }
    c.comment_len = gen_comment_len(rng);
    c.fake_signatures = rng.chance(1, 3);
    c.junk_len = gen_junk_len(rng);
    c.content_seed = rng.next();
    if (rng.chance(1, 4)) c.level = 0;  // stored entries
    return c;
}

std::vector<ZipCase> shrink_zip_case(const ZipCase& c) {
    std::vector<ZipCase> out;
    for (auto& files : shrink_vector(c.files)) {
        if (files.empty()) continue;
        ZipCase copy = c;
        copy.files = std::move(files);
        out.push_back(std::move(copy));
    }
    for (const std::size_t smaller : {std::size_t{0}, c.comment_len / 2, c.comment_len > 0 ? c.comment_len - 1 : 0}) {
        if (smaller < c.comment_len) {
            ZipCase copy = c;
            copy.comment_len = smaller;
            out.push_back(std::move(copy));
        }
    }
    for (const std::size_t smaller : {std::size_t{0}, c.junk_len / 2}) {
        if (smaller < c.junk_len) {
            ZipCase copy = c;
            copy.junk_len = smaller;
            out.push_back(std::move(copy));
        }
    }
    if (c.fake_signatures) {
        ZipCase copy = c;
        copy.fake_signatures = false;
        out.push_back(std::move(copy));
    }
    return out;
}

// Comment bytes: no 'P' unless planted, so the only signatures in the comment are the
// ones that were put there on purpose. A planted fake EOCD never carries a comment
// length equal to the bytes that follow it, which would make it indistinguishable from
// the real record.
std::string build_comment(const ZipCase& c) {
    Rng rng(c.content_seed);
    std::string comment(c.comment_len, '\0');
    for (auto& ch : comment) {
        do ch = static_cast<char>(rng.below(256)); while (ch == 'P');
    }
    if (c.fake_signatures) {
        const std::string fake = std::string("PK\x05\x06", 4) + std::string(16, '\xAA') + std::string("\xFF\xFF", 2);
        const std::string local = std::string("PK\x03\x04", 4);
        const std::string central = std::string("PK\x01\x02", 4);
        for (std::size_t at = 0; at + fake.size() <= comment.size(); at += 1 + rng.below(3000)) {
            comment.replace(at, fake.size(), fake);
        }
        if (comment.size() >= 4) comment.replace(comment.size() - 4, 4, rng.chance(1, 2) ? local : central);
    }
    return comment;
}

std::string junk_bytes(std::size_t length, std::uint64_t seed) {
    Rng rng(seed);
    std::string junk(length, '\0');
    for (auto& ch : junk) ch = static_cast<char>(rng.below(256));
    for (std::size_t at = 0; at + 4 <= length; at += 1 + rng.below(997)) {
        junk.replace(at, 4, rng.chance(1, 2) ? std::string("PK\x05\x06", 4) : std::string("PK\x03\x04", 4));
    }
    return junk;
}

// Moves every offset in a ZIP by `shift` bytes, as a stub prepended to an archive does.
// Returns false if the archive is not laid out as the writer produces it.
bool shift_offsets(std::string& zip, std::size_t comment_stored, std::uint32_t shift) {
    if (zip.size() < kEocd + comment_stored) return false;
    const std::size_t eocd = zip.size() - kEocd - comment_stored;
    if (get_u32(zip, eocd) != 0x06054B50U) return false;
    const std::uint32_t cd_offset = get_u32(zip, eocd + 16);
    const std::size_t cd_size = get_u32(zip, eocd + 12);
    std::size_t at = cd_offset;
    while (at < static_cast<std::size_t>(cd_offset) + cd_size) {
        if (at + 46 > zip.size() || get_u32(zip, at) != 0x02014B50U) return false;
        put_le(zip, at + 42, static_cast<std::uint64_t>(get_u32(zip, at + 42)) + shift, 4);
        at += 46 + get_u16(zip, at + 28) + get_u16(zip, at + 30) + get_u16(zip, at + 32);
    }
    put_le(zip, eocd + 16, static_cast<std::uint64_t>(cd_offset) + shift, 4);
    return true;
}

std::string same_listing(const std::vector<archiver::Entry>& a, const std::vector<archiver::Entry>& b) {
    if (a.size() != b.size()) return "entry counts differ: " + std::to_string(a.size()) + " vs " + std::to_string(b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].name != b[i].name || a[i].size != b[i].size || a[i].compressed != b[i].compressed ||
            a[i].is_dir != b[i].is_dir || a[i].crc32 != b[i].crc32 || a[i].encrypted != b[i].encrypted ||
            a[i].modified != b[i].modified) {
            return "entry " + std::to_string(i) + " (" + dq(a[i].name) + ") differs";
        }
    }
    return {};
}

// Builds the case's ZIP, sets the comment, and returns the expected stored comment.
std::string make_zip(const Workspace& ws, const ZipCase& c, const fs::path& archive) {
    std::vector<fs::path> inputs;
    for (const auto& f : c.files) {
        write_whole(ws / ("src/" + f.path), f.data);
        inputs.push_back(ws / ("src/" + f.path));
    }
    archiver::create(archive, inputs, archiver::CreateOptions{Format::Zip, c.level});
    const std::string comment = build_comment(c);
    archiver::set_comment(archive, comment);
    return comment.substr(0, 65535);
}

TEST(PropertyZip, CommentLengthAndPrefixedDataNeverChangeWhatIsListed) {
    for_all<ZipCase>(
        "ZipCommentAndPrefix", 20, gen_zip_case,
        [](const ZipCase& c) -> std::string {
            const Workspace ws;
            const fs::path plain = ws / "plain.zip";
            const std::string stored = make_zip(ws, c, plain);

            const auto reference = archiver::list(plain);
            PROP_REQUIRE(reference.size() == c.files.size(), "list shows " << reference.size() << " of " << c.files.size());
            for (std::size_t i = 0; i < c.files.size(); ++i) {
                PROP_REQUIRE(reference[i].name == c.files[i].path && reference[i].size == c.files[i].data.size(),
                             "entry " << i << " is " << dq(reference[i].name) << " / " << reference[i].size);
            }
            const auto comment = archiver::read_comment(plain);
            PROP_REQUIRE(comment == (stored.empty() ? std::nullopt : std::optional<std::string>(stored)),
                         "comment of stored length " << stored.size() << " did not read back");
            PROP_REQUIRE(archiver::test(plain) == c.files.size(), "test() count");

            std::string bytes = read_whole(plain);
            PROP_REQUIRE(shift_offsets(bytes, stored.size(), static_cast<std::uint32_t>(c.junk_len)), "harness cannot shift offsets");
            const fs::path prefixed = ws / "prefixed.zip";
            write_whole(prefixed, junk_bytes(c.junk_len, c.content_seed ^ 0x9E37U) + bytes);

            PROP_REQUIRE(same_listing(reference, archiver::list(prefixed)).empty(),
                         "prefixed archive lists differently: " << same_listing(reference, archiver::list(prefixed)));
            PROP_REQUIRE(archiver::read_comment(prefixed) == comment, "prefixed archive reads a different comment");
            PROP_REQUIRE(archiver::test(prefixed) == c.files.size(), "prefixed archive tests differently");
            archiver::extract(prefixed, ws / "out");
            for (const auto& f : c.files) {
                PROP_REQUIRE(read_whole(ws / ("out/" + f.path)) == f.data, "extracted " << dq(f.path) << " differs");
            }
            return {};
        },
        shrink_zip_case);
}

// Offsets inside a ZIP are relative to the start of the archive. Stubs that are simply
// concatenated in front of a ZIP (without rewriting offsets) are read by 7-Zip, WinRAR
// and Info-ZIP, which derive the shift from the position of the central directory.
TEST(PropertyZip, PrependedDataWithoutAdjustedOffsetsIsStillReadable) {
    // Reproducing input: any archive plus one byte of leading data, e.g. the ZIP made
    // from {"a": "x"} with the single byte 'M' written in front of it. list() throws
    // "corrupt ZIP central directory header" instead of listing "a".
    for_all<ZipCase>(
        "ZipUnadjustedPrefix", 20,
        [](Rng& rng) {
            ZipCase c = gen_zip_case(rng);
            c.junk_len = std::max<std::size_t>(1, c.junk_len);
            return c;
        },
        [](const ZipCase& c) -> std::string {
            const Workspace ws;
            const fs::path plain = ws / "plain.zip";
            (void)make_zip(ws, c, plain);
            const auto reference = archiver::list(plain);
            const fs::path prefixed = ws / "prefixed.zip";
            write_whole(prefixed, junk_bytes(c.junk_len, c.content_seed) + read_whole(plain));
            PROP_REQUIRE(same_listing(reference, archiver::list(prefixed)).empty(), "listing differs");
            return {};
        },
        shrink_zip_case);
}

// ---------------------------------------------------------------------------
// 10. Offset + size arithmetic in ZIP structures must not wrap
//     Bug: uncommitted zip_codec.cpp (contains_range replaces `local_offset + 30 > size`
//     and `data_off + comp_size > size`, which wrapped for ZIP64 offsets near 2^64 and
//     let the reader dereference far outside the buffer; 32-bit sums are covered too).
//     Rule: whenever a stored offset plus length exceeds the file in 64-bit arithmetic,
//     the operation fails with a format error; every other mutation of a header field
//     either succeeds or fails with an ArchiverError, never another exception.
// ---------------------------------------------------------------------------

struct FieldPatch {
    std::size_t anchor;  // 0 = EOCD, 1 = first central record, 2 = first local header
    std::size_t offset;
    std::size_t width;
    std::uint64_t value;
};

struct MutationCase {
    std::size_t data_len{0};
    int level{0};
    std::vector<FieldPatch> patches;
    std::optional<std::array<std::uint64_t, 3>> zip64;  // ZIP64 extra: uncompressed size, compressed size, local offset
    std::string show() const {
        std::ostringstream out;
        out << "entry of " << data_len << " bytes, level " << level;
        if (zip64) {
            out << std::hex << " zip64 extra [uncompressed 0x" << (*zip64)[0] << ", compressed 0x" << (*zip64)[1]
                << ", offset 0x" << (*zip64)[2] << "]" << std::dec;
        }
        for (const auto& p : patches) {
            out << " [" << (p.anchor == 0 ? "eocd" : p.anchor == 1 ? "central" : "local") << "+" << p.offset << " ("
                << p.width << " bytes) = 0x" << std::hex << p.value << std::dec << "]";
        }
        return out.str();
    }
};

std::uint64_t gen_field_value(Rng& rng, std::size_t width, std::uint64_t file_size) {
    const std::uint64_t max = width == 2 ? 0xFFFFU : 0xFFFFFFFFULL;
    const std::array<std::uint64_t, 14> edges = {0, 1, 2, 29, 30, 31, 45, file_size, file_size + 1,
                                                max / 2, max / 2 + 1, max - 31, max - 1, max};
    const std::uint64_t value = rng.chance(4, 5) ? rng.pick(edges) : rng.next();
    return value & max;
}

MutationCase gen_mutation_case(Rng& rng) {
    static const std::array<FieldPatch, 15> fields = {{
        {0, 8, 2, 0}, {0, 10, 2, 0}, {0, 12, 4, 0}, {0, 16, 4, 0}, {0, 20, 2, 0},
        {1, 16, 4, 0}, {1, 20, 4, 0}, {1, 24, 4, 0}, {1, 28, 2, 0}, {1, 30, 2, 0},
        {1, 32, 2, 0}, {1, 42, 4, 0}, {2, 18, 4, 0}, {2, 26, 2, 0}, {2, 28, 2, 0}}};
    MutationCase c;
    c.data_len = rng.chance(1, 5) ? 0 : rng.between(1, 3000);
    c.level = rng.chance(1, 2) ? 0 : 6;
    if (rng.chance(1, 3)) {  // 64-bit values from a ZIP64 extra field, with sums that wrap 64 bits
        const auto edge64 = [&](std::uint64_t file_size) {
            const std::array<std::uint64_t, 10> edges = {0, 1, 29, 30, file_size, 0x100000000ULL, 0x7FFFFFFFFFFFFFFFULL,
                                                        0x8000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFE0ULL};
            return rng.chance(3, 4) ? rng.pick(edges) - (rng.chance(1, 4) ? rng.below(40) : 0) : rng.next();
        };
        c.zip64 = std::array<std::uint64_t, 3>{edge64(120 + c.data_len), edge64(120 + c.data_len), edge64(120 + c.data_len)};
        if (rng.chance(1, 2)) {  // force a sum that wraps 2^64: local header offset, or payload length
            if (rng.chance(1, 2)) (*c.zip64)[2] = 0 - rng.between(1, 40);
            else (*c.zip64)[1] = 0 - rng.between(1, 80);
        }
        return c;
    }
    if (rng.chance(2, 5)) {  // offset + length pairs chosen so that a 32-bit sum wraps
        const std::uint64_t near_max = 0x100000000ULL - rng.between(1, 64);
        switch (rng.below(3)) {
            case 0:  // central directory offset + size
                c.patches.push_back({0, 16, 4, near_max});
                c.patches.push_back({0, 12, 4, (0x100000000ULL - near_max) + rng.below(64)});
                break;
            case 1:  // local header offset (+30 wraps to a small number)
                c.patches.push_back({1, 42, 4, near_max});
                break;
            default:  // payload size that reaches past the end of the file
                c.patches.push_back({1, 20, 4, 0xFFFFFFFFULL - rng.below(64)});
                break;
        }
        return c;
    }
    const std::size_t count = rng.between(1, 2);
    for (std::size_t i = 0; i < count; ++i) {
        FieldPatch p = rng.pick(fields);
        p.value = gen_field_value(rng, p.width, 120 + c.data_len);
        c.patches.push_back(p);
    }
    return c;
}

template <class Operation>
std::string expect_archiver_error_only(const char* label, const Operation& operation, std::optional<ErrorKind>& kind) {
    try {
        operation();
    } catch (const ArchiverError& error) {
        kind = error.kind();
    } catch (const std::exception& error) {
        return std::string(label) + " threw a non-ArchiverError exception: " + error.what();
    }
    return {};
}

TEST(PropertyZip, MutatedHeaderFieldsFailCleanlyAndNeverWrapAround) {
    for_all<MutationCase>(
        "ZipFieldMutation", 40, gen_mutation_case,
        [](const MutationCase& c) -> std::string {
            const Workspace ws;
            write_whole(ws / "src/payload.txt", std::string(c.data_len, 'x'));
            const fs::path archive = ws / "base.zip";
            const std::vector<fs::path> inputs = {ws / "src/payload.txt"};
            archiver::create(archive, inputs, archiver::CreateOptions{Format::Zip, c.level});
            std::string bytes = read_whole(archive);
            const std::size_t eocd = bytes.size() - kEocd;
            const std::size_t central = get_u32(bytes, eocd + 16);
            std::size_t local = 0;
            std::set<std::pair<std::size_t, std::size_t>> touched;
            std::uint64_t z_local_offset = 0;
            std::uint64_t z_comp_size = 0;
            if (c.zip64) {
                std::string extra;
                extra.resize(4 + 24);
                put_le(extra, 0, 0x0001, 2);
                put_le(extra, 2, 24, 2);
                for (std::size_t i = 0; i < 3; ++i) put_le(extra, 4 + 8 * i, (*c.zip64)[i], 8);
                const std::size_t name_len = get_u16(bytes, central + 28);
                const std::size_t extra_len = get_u16(bytes, central + 30);
                bytes.insert(central + 46 + name_len, extra);
                put_le(bytes, central + 30, extra_len + extra.size(), 2);
                put_le(bytes, central + 20, 0xFFFFFFFFULL, 4);
                put_le(bytes, central + 24, 0xFFFFFFFFULL, 4);
                put_le(bytes, central + 42, 0xFFFFFFFFULL, 4);
                const std::size_t shifted_eocd = bytes.size() - kEocd;
                put_le(bytes, shifted_eocd + 12, static_cast<std::uint64_t>(get_u32(bytes, shifted_eocd + 12)) + extra.size(), 4);
                z_comp_size = (*c.zip64)[1];
                z_local_offset = (*c.zip64)[2];
            }
            for (const auto& p : c.patches) {
                const std::size_t base = p.anchor == 0 ? eocd : p.anchor == 1 ? central : local;
                put_le(bytes, base + p.offset, p.value, p.width);
                touched.insert({p.anchor, p.offset});
            }
            const fs::path mutated = ws / "mutated.zip";
            write_whole(mutated, bytes);
            const std::uint64_t file_size = bytes.size();

            // 1. List must reject a central directory that does not fit in the file.
            std::optional<ErrorKind> list_error;
            const std::size_t eocd_now = bytes.size() - kEocd;  // moves when a ZIP64 extra is inserted
            const auto cd_offset = get_u32(bytes, eocd_now + 16);
            const auto cd_size = get_u32(bytes, eocd_now + 12);
            std::string problem = expect_archiver_error_only("list", [&] { (void)archiver::list(mutated); }, list_error);
            PROP_REQUIRE(problem.empty(), problem);
            if (static_cast<std::uint64_t>(cd_offset) + cd_size > file_size) {
                PROP_REQUIRE(list_error == ErrorKind::Format,
                             "central directory at " << cd_offset << "+" << cd_size << " in a " << file_size
                                                     << "-byte file was not rejected as a format error");
            }

            // 2. test() must reject an entry whose payload does not fit in the file.
            std::optional<ErrorKind> test_error;
            problem = expect_archiver_error_only("test", [&] { (void)archiver::test(mutated); }, test_error);
            PROP_REQUIRE(problem.empty(), problem);
            const bool central_intact = !touched.contains({0, 12}) && !touched.contains({0, 16}) && !touched.contains({1, 28}) &&
                                        !touched.contains({1, 30}) && !touched.contains({1, 32}) && !touched.contains({0, 10}) &&
                                        !touched.contains({0, 20});
            if (central_intact) {
                const std::uint64_t local_offset = c.zip64 ? z_local_offset : get_u32(bytes, central + 42);
                const std::uint64_t comp_size = c.zip64 ? z_comp_size : get_u32(bytes, central + 20);
                // Range checks written so that no sum can wrap, whatever the 64-bit inputs.
                const auto fits = [&](std::uint64_t offset, std::uint64_t length) {
                    return offset <= file_size && length <= file_size - offset;
                };
                bool expect_rejection = !fits(local_offset, 30);
                if (!expect_rejection) {
                    const std::uint64_t data_offset = local_offset + 30 + get_u16(bytes, local_offset + 26) + get_u16(bytes, local_offset + 28);
                    expect_rejection = !fits(data_offset, comp_size);
                }
                if (expect_rejection) {
                    PROP_REQUIRE(test_error == ErrorKind::Format,
                                 "payload at " << local_offset << " (+" << comp_size << ") in a " << file_size
                                               << "-byte file was not rejected as a format error");
                }
            }

            // 3. The other readers fail cleanly too.
            std::optional<ErrorKind> ignored;
            problem = expect_archiver_error_only("read_comment", [&] { (void)archiver::read_comment(mutated); }, ignored);
            PROP_REQUIRE(problem.empty(), problem);
            problem = expect_archiver_error_only("read_entry", [&] { (void)archiver::read_entry(mutated, "payload.txt"); }, ignored);
            PROP_REQUIRE(problem.empty(), problem);
            problem = expect_archiver_error_only("extract", [&] { archiver::extract(mutated, ws / "out"); }, ignored);
            PROP_REQUIRE(problem.empty(), problem);
            return {};
        },
        [](const MutationCase& c) {
            std::vector<MutationCase> out;
            for (auto& patches : shrink_vector(c.patches)) {
                if (patches.empty()) continue;
                MutationCase copy = c;
                copy.patches = std::move(patches);
                out.push_back(std::move(copy));
            }
            if (c.data_len > 0) {
                MutationCase copy = c;
                copy.data_len = c.data_len / 2;
                out.push_back(std::move(copy));
            }
            return out;
        });
}

// ---------------------------------------------------------------------------
// 11. Entry preview is a bounded prefix and says when it was cut
//     Bug: uncommitted archive_ops.cpp (the TAR preview computed max_bytes + 1, which
//     wraps at SIZE_MAX, and measured truncation after the fact).
//     Rule: for every readable format, content length L and limit M (0, 1, L-1, L,
//     L+1, 64 KiB edges, SIZE_MAX - 1, SIZE_MAX) the preview holds exactly the first
//     min(L, M) bytes and truncated is true exactly when L > M.
// ---------------------------------------------------------------------------

struct PreviewCase {
    Format fmt{Format::Zip};
    std::string name;
    std::string data;
    std::string show() const {
        return std::string(archiver::label(fmt)) + " entry " + dq(name) + " " + show_bytes_len(data);
    }
};

TEST(PropertyPreview, ReturnsExactlyTheBoundedPrefixAndFlagsTruncationExactly) {
    constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
    for_all<PreviewCase>(
        "Preview", 25,
        [](Rng& rng) {
            PreviewCase c;
            c.fmt = rng.pick(creatable_formats());
            c.name = gen_segment(rng, 40);
            if (ascii_fold(c.name).ends_with(".tar")) c.name += "x";
            c.data = gen_bytes(rng, gen_length(rng, 150000));
            return c;
        },
        [](const PreviewCase& c) -> std::string {
            const Workspace ws;
            write_whole(ws / ("src/" + c.name), c.data);
            const fs::path archive = ws / (c.name + "." + std::string(archiver::extension(c.fmt)));
            const std::vector<fs::path> inputs = {ws / ("src/" + c.name)};
            archiver::create(archive, inputs, archiver::CreateOptions{c.fmt, 1});
            const std::size_t length = c.data.size();
            std::set<std::size_t> limits = {0, 1, 2, 4096, 65535, 65536, 65537, 131072, kMax, kMax - 1, kMax / 2, length, length + 1};
            if (length > 0) limits.insert(length - 1);
            if (length > 3) limits.insert(length / 3);
            for (const std::size_t limit : limits) {
                const auto preview = archiver::read_entry(archive, c.name, std::nullopt, limit);
                const std::size_t want = std::min(length, limit);
                PROP_REQUIRE(preview.bytes.size() == want,
                             "limit " << limit << " returned " << preview.bytes.size() << " bytes, expected " << want);
                PROP_REQUIRE(is_prefix_bytes(preview.bytes, c.data),
                             "limit " << limit << " returned bytes that are not a prefix");
                PROP_REQUIRE(preview.truncated == (length > limit),
                             "limit " << limit << " on " << length << " bytes reports truncated=" << preview.truncated);
            }
            return {};
        },
        [](const PreviewCase& c) {
            std::vector<PreviewCase> out;
            if (c.data.size() > 1) {
                PreviewCase copy = c;
                copy.data.resize(c.data.size() / 2);
                out.push_back(std::move(copy));
                copy = c;
                copy.data.resize(c.data.size() - 1);
                out.push_back(std::move(copy));
            }
            return out;
        });
}

// ---------------------------------------------------------------------------
// 12. Editing a ZIP keeps its entries and its comment
//     Bug: uncommitted zip_codec.cpp (the comment now travels in ZipDirectory; add,
//     delete and rename must keep carrying it).
//     Rule: after any sequence of add, remove, rename and set_comment, list, read_entry
//     and read_comment agree with a plain in-memory model.
// ---------------------------------------------------------------------------

struct ZipOp {
    enum class Kind { Add, Remove, Rename, Comment } kind{Kind::Add};
    std::string name;     // add: file name, remove/rename: existing entry
    std::string target;   // rename target, add prefix
    std::string payload;  // add content, comment text
};

struct ZipOpsCase {
    std::vector<ZipOp> ops;
    std::string show() const {
        std::ostringstream out;
        static const char* names[] = {"add", "remove", "rename", "comment"};
        for (const auto& op : ops) {
            out << " " << names[static_cast<int>(op.kind)] << "(" << dq(op.target) << "," << dq(op.name) << "," << show_bytes_len(op.payload) << ")";
        }
        return out.str();
    }
};

ZipOpsCase gen_zip_ops(Rng& rng) {
    ZipOpsCase c;
    // The generator tracks the model so that every operation is valid when it runs.
    std::vector<std::string> existing = {"seed"};
    const std::size_t count = rng.between(1, 7);
    for (std::size_t i = 0; i < count; ++i) {
        ZipOp op;
        switch (rng.below(4)) {
            case 0: {
                op.kind = ZipOp::Kind::Add;
                op.name = gen_segment(rng, 40);
                op.target = rng.chance(1, 2) ? "" : gen_segment(rng, 20) + (rng.chance(1, 2) ? "/" + gen_segment(rng, 10) : "");
                op.payload = gen_bytes(rng, gen_length(rng, 5000));
                const std::string full = op.target.empty() ? op.name : op.target + "/" + op.name;
                bool clash = false;
                for (const auto& e : existing) {
                    clash = clash || e == full || e.starts_with(full + "/") || full.starts_with(e + "/");
                }
                if (clash) continue;
                existing.push_back(full);
                break;
            }
            case 1:
                if (existing.size() < 2) continue;
                op.kind = ZipOp::Kind::Remove;
                op.name = existing[rng.below(existing.size())];
                existing.erase(std::find(existing.begin(), existing.end(), op.name));
                break;
            case 2: {
                op.kind = ZipOp::Kind::Rename;
                op.name = existing[rng.below(existing.size())];
                op.target = gen_segment(rng, 40) + "-renamed";
                bool clash = false;
                for (const auto& e : existing) {
                    clash = clash || e == op.target || e.starts_with(op.target + "/");
                }
                if (clash) continue;
                *std::find(existing.begin(), existing.end(), op.name) = op.target;
                break;
            }
            default:
                op.kind = ZipOp::Kind::Comment;
                op.payload = gen_bytes(rng, rng.chance(1, 4) ? 0 : rng.between(1, 400));
                break;
        }
        c.ops.push_back(std::move(op));
    }
    return c;
}

TEST(PropertyZip, AddRemoveRenameAndCommentAgreeWithAModelAfterEveryStep) {
    for_all<ZipOpsCase>(
        "ZipModel", 15, gen_zip_ops,
        [](const ZipOpsCase& c) -> std::string {
            const Workspace ws;
            const fs::path archive = ws / "model.zip";
            write_whole(ws / "src/seed", "seed bytes");
            const std::vector<fs::path> seed = {ws / "src/seed"};
            archiver::create(archive, seed, archiver::CreateOptions{Format::Zip});
            std::map<std::string, std::string> model = {{"seed", "seed bytes"}};
            std::string comment;
            std::size_t step = 0;
            for (const auto& op : c.ops) {
                ++step;
                switch (op.kind) {
                    case ZipOp::Kind::Add: {
                        const fs::path file = ws / ("src/" + std::to_string(step) + "/" + op.name);
                        write_whole(file, op.payload);
                        const std::vector<fs::path> inputs = {file};
                        archiver::add(archive, inputs, op.target, archiver::CreateOptions{Format::Zip});
                        model[op.target.empty() ? op.name : op.target + "/" + op.name] = op.payload;
                        break;
                    }
                    case ZipOp::Kind::Remove: {
                        const std::vector<std::string> names = {op.name};
                        archiver::remove_entries(archive, names);
                        model.erase(op.name);
                        break;
                    }
                    case ZipOp::Kind::Rename:
                        archiver::rename_entry(archive, op.name, op.target);
                        model[op.target] = model.at(op.name);
                        model.erase(op.name);
                        break;
                    case ZipOp::Kind::Comment:
                        archiver::set_comment(archive, op.payload);
                        comment = op.payload;
                        break;
                }
                std::map<std::string, std::uint64_t> listed;
                for (const auto& e : archiver::list(archive)) {
                    if (!e.is_dir) listed[trim_slashes(e.name)] = e.size;
                }
                PROP_REQUIRE(listed.size() == model.size(), "after step " << step << " list shows " << listed.size() << " files, model has " << model.size());
                for (const auto& [name, data] : model) {
                    const auto found = listed.find(name);
                    PROP_REQUIRE(found != listed.end() && found->second == data.size(), "after step " << step << " " << dq(name) << " is missing or has the wrong size");
                    const auto read = archiver::read_entry(archive, name);
                    PROP_REQUIRE(is_prefix_bytes(read.bytes, data) && read.bytes.size() == data.size(),
                                 "after step " << step << " bytes of " << dq(name) << " differ");
                }
                PROP_REQUIRE(archiver::read_comment(archive) == (comment.empty() ? std::nullopt : std::optional<std::string>(comment)),
                             "after step " << step << " the comment was lost or changed");
            }
            return {};
        },
        [](const ZipOpsCase& c) {
            std::vector<ZipOpsCase> out;
            // Dropping an operation can invalidate later ones; those candidates then
            // fail with an exception, which is also a failure, so only prefixes are tried.
            for (std::size_t keep = 0; keep + 1 < c.ops.size(); ++keep) {
                out.push_back({std::vector<ZipOp>(c.ops.begin(), c.ops.begin() + static_cast<std::ptrdiff_t>(keep + 1))});
            }
            return out;
        });
}

}  // namespace
