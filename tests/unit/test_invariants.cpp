// Regression tests for the invariants in docs/engineering/invariants.md.
//
// Each test names its evidence class:
//   * "exhaustive"  - every value of the stated finite domain is checked (proof for that
//                     domain only);
//   * "randomized"  - a fixed-seed sample; this is testing, not proof;
//   * "regression"  - the concrete counterexample that the baseline failed.

#include <gtest/gtest.h>

#include "archiver/archive_ops.hpp"
#include "archiver/cli_compat.hpp"
#include "archiver/tar_codec.hpp"
#include "archiver/types.hpp"
#include "archiver/utils.hpp"

#include "app_args.hpp"
#include "icon_pack.hpp"

#include "../../src/core/codecs.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

class InvariantWorkspace : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<unsigned> seq{0};
        root_ = fs::temp_directory_path() /
                ("archiver_inv_" + std::to_string(seq.fetch_add(1)) + "_" +
                 ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::error_code ec;
        fs::remove_all(root_, ec);
        fs::create_directories(root_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    fs::path root_;
};

void write_bytes(const fs::path& p, std::string_view bytes) {
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string octal_field(std::uint64_t value, std::size_t width) {
    std::string digits;
    do {
        digits.insert(digits.begin(), static_cast<char>('0' + (value & 7U)));
        value >>= 3U;
    } while (value != 0);
    digits.insert(0, width - 1 - digits.size(), '0');
    digits.push_back('\0');
    return digits;
}

// A ustar header with a correct checksum. `size_field` overrides the 12-byte size field.
std::string tar_header(std::string_view name, std::uint64_t size, char typeflag = '0',
                       std::optional<std::string> size_field = std::nullopt) {
    std::string h(512, '\0');
    h.replace(0, name.size(), name);
    h.replace(100, 8, octal_field(0644, 8));
    h.replace(108, 8, octal_field(0, 8));
    h.replace(116, 8, octal_field(0, 8));
    h.replace(124, 12, size_field.value_or(octal_field(size, 12)));
    h.replace(136, 12, octal_field(1, 12));
    h.replace(148, 8, std::string(8, ' '));
    h[156] = typeflag;
    h.replace(257, 6, std::string("ustar\0", 6));
    h.replace(263, 2, "00");
    std::uint64_t sum = 0;
    for (const char c : h) sum += static_cast<unsigned char>(c);
    h.replace(148, 7, octal_field(sum, 7));
    h[155] = ' ';
    return h;
}

std::string padded(std::string data) {
    data.append((512 - data.size() % 512) % 512, '\0');
    return data;
}

std::string pax_record(std::string_view key, std::string_view value) {
    const std::string body = " " + std::string(key) + "=" + std::string(value) + "\n";
    std::size_t n = body.size() + 1;
    while (std::to_string(n).size() + body.size() != n) n = std::to_string(n).size() + body.size();
    return std::to_string(n) + body;
}

std::string pax_header(const std::string& records) {
    return tar_header("PaxHeaders/x", records.size(), 'x') + padded(records);
}

const std::string kTarEnd(1024, '\0');

struct SeenEntry {
    std::string name;
    std::uint64_t size{0};
    std::string data;
    std::int64_t mtime{0};
};

std::vector<SeenEntry> read_all(const std::string& tar, bool consume) {
    std::istringstream in(tar, std::ios::binary);
    std::vector<SeenEntry> seen;
    archiver::tar::read_tar_stream(
        in,
        [&](const archiver::tar::TarHeader& h, const auto& read_data) {
            SeenEntry e{h.name, h.size, {}, h.mtime};
            if (consume) {
                read_data([&](std::span<const std::uint8_t> chunk) {
                    e.data.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
                });
            }
            seen.push_back(std::move(e));
            return true;
        },
        archiver::Progress::none());
    return seen;
}

bool throws_format(const std::function<void()>& fn) {
    try {
        fn();
    } catch (const archiver::ArchiverError& e) {
        return e.kind() == archiver::ErrorKind::Format;
    }
    return false;
}

// ---------------------------------------------------------------------------
// TAR reader and writer
// ---------------------------------------------------------------------------

// Regression: size = 2^64-1 made `entry_size + pad` wrap to 0, so the payload was read
// as the next header and a smuggled entry appeared.
TEST(InvariantTar, PayloadAndPaddingAreSkippedWithoutWrappingSum) {
    const std::string smuggled = tar_header("smuggled.txt", 3) + padded("hi\n");
    const std::string tar = pax_header(pax_record("size", "18446744073709551615")) +
                            tar_header("victim.bin", 0) + smuggled + kTarEnd;
    std::vector<std::string> names;
    EXPECT_TRUE(throws_format([&] {
        for (const auto& e : read_all(tar, false)) names.push_back(e.name);
    }));
    EXPECT_EQ(std::find(names.begin(), names.end(), "smuggled.txt"), names.end());
}

// Regression: a base-256 size of exactly 2^64 kept its low 64 bits (0).
TEST(InvariantTar, Base256FieldsThatOverflowUint64AreRejected) {
    std::string field(12, '\0');
    field[0] = static_cast<char>(0x80);
    field[3] = 1;  // 1 << 64
    const std::string tar = tar_header("big.bin", 0, '0', field) + tar_header("smuggled.txt", 3) +
                            padded("hi\n") + kTarEnd;
    EXPECT_TRUE(throws_format([&] { (void)read_all(tar, false); }));

    // An in-range base-256 size is still accepted.
    std::string small(12, '\0');
    small[0] = static_cast<char>(0x80);
    small[11] = 3;
    const auto seen = read_all(tar_header("ok.txt", 0, '0', small) + padded("abc") + kTarEnd, true);
    ASSERT_EQ(seen.size(), 1U);
    EXPECT_EQ(seen[0].size, 3U);
    EXPECT_EQ(seen[0].data, "abc");
}

// Regression: a record length of 2^64 - pos wrapped pos back to 0 and the loop never ended.
TEST(InvariantTar, PaxRecordLengthCannotMoveTheCursorBackwards) {
    const std::string first = pax_record("comment", "a");
    const std::string second =
        std::to_string(std::numeric_limits<std::uint64_t>::max() - first.size() + 1) + " comment=b\n";
    const std::string tar = pax_header(first + second) + tar_header("ok.txt", 3) + padded("ok\n") + kTarEnd;
    const auto seen = read_all(tar, true);  // the baseline never returned here
    ASSERT_EQ(seen.size(), 1U);
    EXPECT_EQ(seen[0].name, "ok.txt");
}

// Randomized (seed 20261211, 20000 cases): arbitrary PAX payloads terminate, and either
// parse or fail with a format error. Termination itself is proved by SMT.
TEST(InvariantTar, RandomPaxPayloadsTerminate) {
    std::mt19937_64 rng(20261211);
    const std::string alphabet = "0123456789 =\npathsizemtime.\xff";
    for (int iter = 0; iter < 20000; ++iter) {
        std::string payload;
        const std::size_t len = rng() % 64;
        for (std::size_t i = 0; i < len; ++i) payload.push_back(alphabet[rng() % alphabet.size()]);
        if (rng() % 4 == 0) payload = std::to_string(rng()) + payload;
        const std::string tar = pax_header(payload) + tar_header("f", 1) + padded("x") + kTarEnd;
        try {
            (void)read_all(tar, false);
        } catch (const archiver::ArchiverError& e) {
            EXPECT_EQ(e.kind(), archiver::ErrorKind::Format) << e.what();
        }
    }
}

// Regression: the PAX size meant for the file was used as the length of the next 'x'
// header. Python's tarfile reads this archive as renamed.txt with 1024 bytes.
TEST(InvariantTar, PaxSizeAppliesToTheNextFileNotToMetadataHeaders) {
    const std::string tar = pax_header(pax_record("size", "1024")) +
                            pax_header(pax_record("path", "renamed.txt")) + tar_header("file.txt", 0) +
                            padded(std::string(1024, 'A')) + kTarEnd;
    const auto seen = read_all(tar, true);
    ASSERT_EQ(seen.size(), 1U);
    EXPECT_EQ(seen[0].name, "renamed.txt");
    EXPECT_EQ(seen[0].size, 1024U);
    EXPECT_EQ(seen[0].data, std::string(1024, 'A'));
}

// Regression plus randomized (seed 7, 5000 values): mtimes beyond 8^11-1 were truncated
// to their low 11 octal digits (8^11 was written as 0); they now travel in PAX.
TEST(InvariantTar, WriterKeepsEveryNonNegativeMtime) {
    std::vector<std::int64_t> mtimes = {0, 1, 077777777777LL, 0100000000000LL,
                                        std::numeric_limits<std::int64_t>::max()};
    std::mt19937_64 rng(7);
    for (int i = 0; i < 5000; ++i) {
        mtimes.push_back(static_cast<std::int64_t>(rng() >> (1 + rng() % 63)));
    }
    for (const std::int64_t mtime : mtimes) {
        std::ostringstream out(std::ios::binary);
        archiver::tar::TarWriter writer(out);
        const std::array<std::uint8_t, 1> data{'x'};
        writer.write_file("f.txt", data, mtime);
        writer.finish();
        const auto seen = read_all(out.str(), true);
        ASSERT_EQ(seen.size(), 1U);
        EXPECT_EQ(seen[0].mtime, mtime);
        EXPECT_EQ(seen[0].data, "x");
    }
}

// ---------------------------------------------------------------------------
// Path names
// ---------------------------------------------------------------------------

void for_each_string(std::string_view alphabet, std::size_t max_len,
                     const std::function<void(const std::string&)>& fn) {
    std::string s;
    std::function<void()> rec = [&] {
        fn(s);
        if (s.size() == max_len) return;
        for (const char c : alphabet) {
            s.push_back(c);
            rec();
            s.pop_back();
        }
    };
    rec();
}

// Exhaustive: every string of length <= 9 over {a . / \} (349,525 strings).
TEST(InvariantPaths, NormEntryNameIsIdempotentAndCanonical) {
    EXPECT_EQ(archiver::norm_entry_name("/./a"), "a");  // regression: was "./a"
    std::size_t count = 0;
    for_each_string("a./\\", 9, [&](const std::string& s) {
        ++count;
        const std::string once = archiver::norm_entry_name(s);
        ASSERT_EQ(archiver::norm_entry_name(once), once) << s;
        ASSERT_FALSE(once.starts_with('/')) << s;
        ASSERT_FALSE(once.starts_with("./")) << s;
        ASSERT_FALSE(once.ends_with('/')) << s;
        ASSERT_EQ(once.find('\\'), std::string::npos) << s;
    });
    EXPECT_EQ(count, 349525U);
}

// Reference specification of the lexical part of safe_join.
std::optional<std::vector<std::string>> safe_join_spec(std::string_view raw) {
    if (raw.empty() || raw.find('\0') != std::string_view::npos) return std::nullopt;
    std::string n(raw);
    for (auto& c : n) {
        if (c == '\\') c = '/';
    }
    if (n.front() == '/') return std::nullopt;
    if (n.size() >= 2 && n[1] == ':' && std::isalpha(static_cast<unsigned char>(n[0]))) return std::nullopt;
    std::vector<std::string> parts;
    std::stringstream ss(n);
    std::string part;
    while (std::getline(ss, part, '/')) {
        if (part == "..") return std::nullopt;
        if (part.empty() || part == ".") continue;
        if (part.find(':') != std::string::npos) return std::nullopt;
        parts.push_back(part);
    }
    if (parts.empty()) return std::nullopt;
    return parts;
}

// Exhaustive: every string of length <= 6 over {a . / \ : C} (55,987 strings). Accepted
// names stay lexically under dest and equal the specification's components.
TEST(InvariantPaths, SafeJoinMatchesItsLexicalSpecification) {
    const fs::path dest = fs::temp_directory_path() / "archiver_inv_missing_dest_do_not_create";
    for_each_string("a./\\:C", 6, [&](const std::string& s) {
        const auto got = archiver::tar::safe_join(dest, s);
        const auto want = safe_join_spec(s);
        ASSERT_EQ(got.has_value(), want.has_value()) << s;
        if (!got) return;
        const fs::path rel = got->lexically_relative(dest);
        ASSERT_FALSE(rel.empty()) << s;
        ASSERT_FALSE(rel.has_root_path()) << s;
        std::vector<std::string> parts;
        for (const auto& p : rel) parts.push_back(archiver::path_to_utf8(p));
        ASSERT_EQ(parts, *want) << s;
    });
}

void make_dir_link(const fs::path& link, const fs::path& target) {
#ifdef _WIN32
    // Junctions need no privilege, unlike symlinks.
    const std::string cmd = "cmd /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >NUL";
    ASSERT_EQ(std::system(cmd.c_str()), 0);
#else
    fs::create_directory_symlink(target, link);
#endif
}

// Regression: extracting "link/escaped.txt" into a dest that already holds a junction
// "link" -> outside wrote outside dest, in Replace (safe_join) and Skip/Rename (merge).
TEST_F(InvariantWorkspace, ExtractionDoesNotWriteThroughExistingLinks) {
    const fs::path dest = root_ / "dest";
    const fs::path outside = root_ / "outside";
    fs::create_directories(dest);
    fs::create_directories(outside);
    make_dir_link(dest / "link", outside);
    ASSERT_EQ(archiver::tar::probe_link(dest / "link"), archiver::tar::LinkProbe::Link);
    EXPECT_FALSE(archiver::tar::safe_join(dest, "link/escaped.txt").has_value());
    EXPECT_FALSE(archiver::tar::safe_join(dest, "link").has_value());
    EXPECT_TRUE(archiver::tar::safe_join(dest, "plain/escaped.txt").has_value());

    const fs::path archive = root_ / "j.tar";
    write_bytes(archive, tar_header("link/escaped.txt", 4) + padded("esc\n") + kTarEnd);
    for (const auto mode : {archiver::Overwrite::Replace, archiver::Overwrite::Skip,
                            archiver::Overwrite::Rename}) {
        archiver::ExtractOptions opts{};
        opts.overwrite = mode;
        try {
            (void)archiver::extract_with(archive, dest, std::nullopt, std::nullopt, opts);
        } catch (const archiver::ArchiverError&) {
            // Refusing is fine; writing outside is not.
        }
        EXPECT_TRUE(fs::is_empty(outside)) << archiver::overwrite_key(mode);
    }
    std::error_code ec;
    fs::remove(dest / "link", ec);  // remove the junction itself, never its target
}

// ---------------------------------------------------------------------------
// Formats
// ---------------------------------------------------------------------------

constexpr std::array<archiver::Format, 12> kAllFormats = {
    archiver::Format::Zip,    archiver::Format::SevenZ, archiver::Format::Tar,
    archiver::Format::TarGz,  archiver::Format::TarBz2, archiver::Format::TarXz,
    archiver::Format::TarZst, archiver::Format::Gz,     archiver::Format::Bz2,
    archiver::Format::Xz,     archiver::Format::Zst,    archiver::Format::Rar,
};

// Exhaustive over all 12 formats: can_create(f) holds exactly when create() succeeds, and
// every creatable format can be named as an output. Regression: 7z, tar.xz and xz.
TEST_F(InvariantWorkspace, CanCreateTellsTheTruth) {
    const fs::path input = root_ / "in.txt";
    write_bytes(input, "payload");
    const std::array<fs::path, 1> inputs{input};
    for (const auto fmt : kAllFormats) {
        const fs::path out = root_ / ("out." + std::string(archiver::extension(fmt)));
        bool created = true;
        try {
            archiver::create(out, inputs, archiver::CreateOptions{fmt, std::nullopt, std::nullopt});
        } catch (const archiver::ArchiverError& e) {
            created = false;
            EXPECT_EQ(e.kind(), archiver::ErrorKind::Unsupported) << e.what();
        }
        EXPECT_EQ(created, archiver::can_create(fmt)) << archiver::label(fmt);
        if (archiver::can_create(fmt)) {
            const auto ws = archiver::writable_formats();
            EXPECT_NE(std::find(ws.begin(), ws.end(), fmt), ws.end()) << archiver::label(fmt);
            EXPECT_EQ(archiver::parse_writable_format(archiver::extension(fmt)), fmt);
        }
    }
    EXPECT_FALSE(archiver::can_create(archiver::Format::SevenZ));
    EXPECT_FALSE(archiver::can_create(archiver::Format::TarXz));
    EXPECT_FALSE(archiver::can_create(archiver::Format::Xz));
    EXPECT_EQ(archiver::parse_writable_format("zstd"), archiver::Format::Zst);
    EXPECT_EQ(archiver::parse_writable_format(".tar.zstd"), archiver::Format::TarZst);
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

struct ArgModel {
    std::vector<std::string> args;
    std::size_t positional_from{0};
    bool json{false};
};

// Reference semantics for the token alphabet used below.
ArgModel reference_normalize(const std::vector<std::string>& in) {
    ArgModel m;
    bool terminated = false;
    for (std::size_t i = 0; i < in.size(); ++i) {
        const std::string& a = in[i];
        if (terminated) {
            m.args.push_back(a);
        } else if (a == "--") {
            terminated = true;
            m.positional_from = m.args.size();
        } else if (a == "--json") {
            m.json = true;
        } else if (a == "-o" || a == "-p" || a == "--message") {
            m.args.push_back(a);
            if (i + 1 < in.size()) m.args.push_back(in[++i]);
        } else if (a == "-y") {
            m.args.insert(m.args.end(), {"--overwrite", "replace"});
        } else if (a == "-m3") {
            m.args.insert(m.args.end(), {"-l", "3"});
        } else {
            m.args.push_back(a);
        }
    }
    if (!terminated) m.positional_from = m.args.size();
    return m;
}

// Exhaustive: every sequence of length <= 5 over 10 tokens (111,111 sequences). The
// normalizer matches the reference exactly, everything after the first terminator in
// option position is positional and verbatim, and option values are never rewritten.
// Regression: `rarc h -- -notes.txt`, `--json` after `--`, `--message -tfoo`.
TEST(InvariantCli, TerminatorAndOptionValuesHoldForEveryArgumentSequence) {
    const std::array<std::string, 10> tokens = {"--", "-o", "-p", "--message", "--json",
                                                "-x", "-y", "a", "-a", "-m3"};
    std::vector<std::string> seq;
    std::size_t count = 0;
    std::function<void()> rec = [&] {
        ++count;
        const auto got = archiver::cli::normalize_switches(seq);
        ASSERT_FALSE(got.error.has_value());
        const ArgModel want = reference_normalize(seq);
        ASSERT_EQ(got.args, want.args);
        ASSERT_EQ(got.positional_from, want.positional_from);
        ASSERT_EQ(got.json, want.json);
        for (std::size_t i = got.positional_from; i < got.args.size(); ++i) {
            ASSERT_TRUE(got.positional(i));
            ASSERT_FALSE(got.option(i, got.args[i]));
        }
        for (std::size_t i = 0; i + 1 < got.args.size(); ++i) {
            if (got.option(i, "-o") || got.option(i, "-p") || got.option(i, "--message")) {
                ASSERT_LT(i, got.positional_from);
            }
        }
        if (seq.size() == 5) return;
        for (const auto& t : tokens) {
            seq.push_back(t);
            rec();
            seq.pop_back();
        }
    };
    rec();
    EXPECT_EQ(count, 111111U);
}

// Regression for the GUI entry point: `archiver -- -name.zip` opens the file.
TEST(InvariantCli, GuiTerminatorMakesTheRestPaths) {
    const std::vector<std::string> one{"--", "-name.zip"};
    const auto inv = archiver::app::parse_invocation(one);
    EXPECT_EQ(inv.kind, archiver::app::ActionKind::Open);
    ASSERT_EQ(inv.files.size(), 1U);
    EXPECT_EQ(inv.files[0], archiver::utf8_to_path("-name.zip"));
    const std::vector<std::string> two{"--", "--a", "-b"};
    EXPECT_EQ(archiver::app::parse_invocation(two).kind, archiver::app::ActionKind::Compress);
    const std::vector<std::string> none{"--"};
    EXPECT_THROW((void)archiver::app::parse_invocation(none), archiver::ArchiverError);
}

// ---------------------------------------------------------------------------
// Filters
// ---------------------------------------------------------------------------

std::string canonical_name(std::string_view name) {
    std::string out;
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t end = name.find_first_of("/\\", start);
        const std::string_view part = name.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!part.empty() && part != ".") {
            if (!out.empty()) out.push_back('/');
            out.append(part);
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return out;
}

// Exhaustive: names of up to 4 components from {"", ".", "a", "b", "a.txt"} joined by
// '/' or '\' (5,856 names) against 9 masks. Matching depends only on the canonical path
// that extraction writes, so `l --include` and `x --include` agree.
TEST(InvariantFilters, MaskMatchingDependsOnlyOnTheExtractedPath) {
    const std::array<std::string, 5> comps = {"", ".", "a", "b", "a.txt"};
    const std::array<std::string, 9> masks = {"a", "b", "a/b", "a/*", "*.txt", "a/a.txt",
                                              "b/a.txt", "./a", "*"};
    std::size_t names = 0;
    std::function<void(std::string, int)> rec = [&](std::string name, int depth) {
        if (depth > 0) {
            ++names;
            for (const auto& m : masks) {
                ASSERT_EQ(archiver::entry_matches_mask(m, name),
                          archiver::entry_matches_mask(m, canonical_name(name)))
                    << "mask " << m << " name " << name;
            }
        }
        if (depth == 4) return;
        for (const auto& c : comps) {
            if (depth == 0) {
                rec(c, 1);
            } else {
                rec(name + "/" + c, depth + 1);
                rec(name + "\\" + c, depth + 1);
            }
        }
    };
    rec("", 0);
    EXPECT_EQ(names, 5U + 50U + 500U + 5000U);
}

// Regression: a TAR made with `tar -C dir .` stores "./docs/a.txt"; `l --include
// docs/a.txt` listed nothing while `x --include docs/a.txt` extracted the file.
TEST_F(InvariantWorkspace, ListAndExtractFiltersAgree) {
    const fs::path archive = root_ / "dot.tar";
    write_bytes(archive, tar_header("./docs/", 0, '5') + tar_header("./docs/a.txt", 2) + padded("a\n") +
                             tar_header("./docs/b.log", 2) + padded("b\n") + kTarEnd);
    for (const std::string mask : {"docs/a.txt", "*.txt", "docs/*", "a.txt", "./docs/a.txt"}) {
        archiver::ExtractOptions opts{};
        opts.include = {mask};
        std::vector<std::string> listed;
        for (const auto& e : archiver::list(archive)) {
            if (!e.is_dir && archiver::entry_passes_filters(opts, e.name)) listed.push_back(canonical_name(e.name));
        }
        const fs::path dest = root_ / ("x_" + std::to_string(listed.size()) + "_" + std::to_string(std::hash<std::string>{}(mask)));
        (void)archiver::extract_with(archive, dest, std::nullopt, std::nullopt, opts);
        std::vector<std::string> extracted;
        for (const auto& f : fs::recursive_directory_iterator(dest)) {
            if (f.is_regular_file()) extracted.push_back(f.path().lexically_relative(dest).generic_string());
        }
        std::sort(listed.begin(), listed.end());
        std::sort(extracted.begin(), extracted.end());
        EXPECT_EQ(listed, extracted) << mask;
        EXPECT_FALSE(listed.empty()) << mask;
    }
}

// Randomized (seed 11, 20000 names): the rename split is a partition of the name, and a
// rename candidate never equals the original name.
TEST(InvariantFilters, RenameSplitPartitionsTheName) {
    std::mt19937_64 rng(11);
    const std::string alphabet = "ab.Tz7 ";
    const std::array<std::string, 6> tails = {"", ".tar.gz", ".TAR.ZST", ".zip", ".", ".tar.zstd"};
    for (int i = 0; i < 20000; ++i) {
        std::string name;
        const std::size_t len = rng() % 8;
        for (std::size_t k = 0; k < len; ++k) name.push_back(alphabet[rng() % alphabet.size()]);
        name += tails[rng() % tails.size()];
        const auto [stem, ext] = archiver::split_name_for_rename(name);
        ASSERT_EQ(stem + ext, name);
        ASSERT_NE(stem + " (2)" + ext, name);
    }
}

// ---------------------------------------------------------------------------
// SVG validation
// ---------------------------------------------------------------------------

// Reference: token-level well-formedness for the alphabet below.
bool reference_svg(const std::vector<std::string_view>& toks) {
    std::vector<std::string_view> open;
    bool root_seen = false;
    bool root_closed = false;
    for (const auto t : toks) {
        if (t == "<!--c-->") continue;
        if (root_closed) return false;
        if (t == "x") {
            if (open.empty()) return false;
            continue;
        }
        const bool close = t.starts_with("</");
        const bool self = t.ends_with("/>");
        const std::string_view name = t.substr(close ? 2 : 1, t.find_first_of("/>", close ? 2 : 1) - (close ? 2 : 1));
        if (close) {
            if (open.empty() || open.back() != name) return false;
            open.pop_back();
            root_closed = open.empty();
            continue;
        }
        if (!root_seen && name != "svg") return false;
        root_seen = true;
        if (self) {
            root_closed = open.empty();
        } else {
            open.push_back(name);
        }
    }
    return root_closed;
}

// Exhaustive: every sequence of length <= 6 over 8 tokens (299,593 documents).
// Regression: "<svg><path></svg>" was accepted.
TEST(InvariantSvg, ValidatorAcceptsExactlyWellNestedDocuments) {
    EXPECT_FALSE(archiver::gui::validate_svg_document("<svg><path></svg>"));
    const std::array<std::string_view, 8> tokens = {"<svg>", "</svg>", "<g>", "</g>",
                                                    "<g/>", "<svg/>", "x", "<!--c-->"};
    std::vector<std::string_view> seq;
    std::size_t count = 0;
    std::function<void()> rec = [&] {
        ++count;
        std::string doc;
        for (const auto t : seq) doc += t;
        ASSERT_EQ(archiver::gui::validate_svg_document(doc), reference_svg(seq)) << doc;
        if (seq.size() == 6) return;
        for (const auto t : tokens) {
            seq.push_back(t);
            rec();
            seq.pop_back();
        }
    };
    rec();
    EXPECT_EQ(count, 299593U);
}

TEST(InvariantSvg, AttributesAndReferencesMustBeWellFormed) {
    using archiver::gui::validate_svg_document;
    EXPECT_TRUE(validate_svg_document("<svg a=\"1\" b='2'><g c=\"&amp;&#38;&#x26;\"/>t &lt; &gt; u</svg>"));
    EXPECT_TRUE(validate_svg_document("<?xml version=\"1.0\"?><!DOCTYPE svg><svg/><!-- tail -->\n"));
    EXPECT_FALSE(validate_svg_document("<svg a=\"1\" a=\"2\"/>"));      // duplicate attribute
    EXPECT_FALSE(validate_svg_document("<svg a=1/>"));                  // unquoted
    EXPECT_FALSE(validate_svg_document("<svg a=\"1\"b=\"2\"/>"));       // no separator
    EXPECT_FALSE(validate_svg_document("<svg a=\"<\"/>"));              // '<' in value
    EXPECT_FALSE(validate_svg_document("<svg>&nbsp;</svg>"));           // undeclared entity
    EXPECT_FALSE(validate_svg_document("<svg>&amp</svg>"));             // unterminated
    EXPECT_FALSE(validate_svg_document("<svg><!-- a -- b --></svg>"));  // "--" in comment
    EXPECT_FALSE(validate_svg_document("<svg></svg><svg/>"));           // two roots
    EXPECT_FALSE(validate_svg_document("<svg></svg>tail"));             // text after root
    EXPECT_FALSE(validate_svg_document("<svg>\x01</svg>"));             // control character
    EXPECT_FALSE(validate_svg_document("<svg></SVG>"));                 // names are case-sensitive
}

#ifdef ARCHIVER_SOURCE_DIR
// Exhaustive over the shipped theme: every bundled SVG still validates.
TEST(InvariantSvg, EveryBundledSvgValidates) {
    const fs::path dir = fs::path(ARCHIVER_SOURCE_DIR) / "assets" / "icons";
    std::size_t count = 0;
    for (const auto& f : fs::recursive_directory_iterator(dir)) {
        if (f.path().extension() != ".svg") continue;
        std::ifstream ifs(f.path(), std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
        EXPECT_TRUE(archiver::gui::validate_svg_document(text)) << f.path();
        ++count;
    }
    EXPECT_GE(count, 23U);
}
#endif

// ---------------------------------------------------------------------------
// Preview text
// ---------------------------------------------------------------------------

std::string encode_utf8(std::uint32_t cp) {
    std::string out;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

// Reference decoder from the definition (Unicode 3.9): shortest form, no surrogates,
// at most U+10FFFF. NUL counts as binary, matching the preview's rule.
bool reference_utf8(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<unsigned char>(s[i]);
        std::size_t n = 0;
        std::uint32_t cp = 0;
        if (b == 0) return false;
        if (b < 0x80) { n = 1; cp = b; }
        else if ((b >> 5) == 0x6) { n = 2; cp = b & 0x1F; }
        else if ((b >> 4) == 0xE) { n = 3; cp = b & 0x0F; }
        else if ((b >> 3) == 0x1E) { n = 4; cp = b & 0x07; }
        else return false;
        if (i + n > s.size()) return false;
        for (std::size_t k = 1; k < n; ++k) {
            const auto c = static_cast<unsigned char>(s[i + k]);
            if ((c >> 6) != 0x2) return false;
            cp = (cp << 6) | (c & 0x3F);
        }
        const std::uint32_t min_cp[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < min_cp[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += n;
    }
    return true;
}

archiver::PreviewContent classify(std::string_view bytes, bool truncated = false) {
    return archiver::classify_preview(
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()), {},
        truncated);
}

// Exhaustive: all 1- and 2-byte inputs, and all 3-byte inputs whose first byte is one of
// 16 boundary leads (1,114,112 inputs). Text/UTF-8 classification equals the definition.
TEST(InvariantPreview, Utf8ClassificationMatchesTheDefinition) {
    const auto check = [](const std::string& s) {
        const auto first = static_cast<unsigned char>(s[0]);
        if (first == 0xFF || first == 0xFE || first == 0x89 || s.starts_with("\xEF\xBB\xBF")) return;
        const auto pc = classify(s);
        ASSERT_EQ(pc.kind == archiver::PreviewKind::Text, reference_utf8(s)) << std::hex << first;
    };
    for (int a = 0; a < 256; ++a) {
        check(std::string(1, static_cast<char>(a)));
        for (int b = 0; b < 256; ++b) check(std::string{static_cast<char>(a), static_cast<char>(b)});
    }
    for (const int lead : {0x41, 0x7F, 0x80, 0xC1, 0xC2, 0xDF, 0xE0, 0xE1, 0xEC, 0xED, 0xEE, 0xEF, 0xF0, 0xF4, 0xF5, 0xF8}) {
        for (int b = 0; b < 256; ++b) {
            for (int c = 0; c < 256; ++c) {
                check(std::string{static_cast<char>(lead), static_cast<char>(b), static_cast<char>(c)});
            }
        }
    }
}

// Exhaustive over every scalar value U+0001..U+10FFFF and every prefix of its encoding.
// Regression: a preview cut inside a multi-byte character fell back to a hex dump.
TEST(InvariantPreview, TruncatedTextStaysTextOnACodePointBoundary) {
    for (std::uint32_t cp = 1; cp <= 0x10FFFF; ++cp) {
        if (cp >= 0xD800 && cp <= 0xDFFF) continue;
        const std::string enc = "a" + encode_utf8(cp);
        for (std::size_t len = 1; len <= enc.size(); ++len) {
            const bool cut = len < enc.size();
            const auto pc = classify(std::string_view(enc).substr(0, len), cut);
            ASSERT_EQ(pc.kind, archiver::PreviewKind::Text) << std::hex << cp << " len " << len;
            ASSERT_EQ(pc.display_text, cut ? std::string("a") : enc) << std::hex << cp;
        }
    }
    // The display cut at kMaxTextPreviewBytes also lands on a boundary.
    const std::string big = std::string(archiver::kMaxTextPreviewBytes - 1, 'a') + "\xE4\xB8\xAD";
    const auto pc = classify(big);
    ASSERT_EQ(pc.kind, archiver::PreviewKind::Text);
    EXPECT_EQ(pc.display_text.size(), archiver::kMaxTextPreviewBytes - 1);
    EXPECT_TRUE(pc.truncated);
}

// Regression: a UTF-8 BOM followed by invalid bytes was shown as text.
TEST(InvariantPreview, BomBodyMustBeUtf8) {
    EXPECT_EQ(classify("\xEF\xBB\xBF\xC3").kind, archiver::PreviewKind::Hex);
    EXPECT_EQ(classify("\xEF\xBB\xBF\xC3", true).kind, archiver::PreviewKind::Text);
    EXPECT_EQ(classify("\xEF\xBB\xBFok").display_text, "ok");
}

// Exhaustive: every UTF-16 code unit in both byte orders, and every surrogate pair in
// little-endian (1,048,576 pairs). The display is always well-formed UTF-8.
// Regression: U+1F600 became the CESU-8 bytes ED A0 BD ED B8 80.
TEST(InvariantPreview, Utf16DecodesToWellFormedUtf8) {
    const auto with_nul_allowed = [](const std::string& s) {
        std::string t = s;
        for (auto& c : t) {
            if (c == '\0') c = ' ';
        }
        return reference_utf8(t);
    };
    for (std::uint32_t u = 0; u <= 0xFFFF; ++u) {
        const std::string le{'\xFF', '\xFE', static_cast<char>(u & 0xFF), static_cast<char>(u >> 8)};
        const std::string be{'\xFE', '\xFF', static_cast<char>(u >> 8), static_cast<char>(u & 0xFF)};
        const std::string want = (u >= 0xD800 && u <= 0xDFFF) ? encode_utf8(0xFFFD) : encode_utf8(u);
        for (const auto& bytes : {le, be}) {
            const auto pc = classify(bytes);
            ASSERT_EQ(pc.kind, archiver::PreviewKind::Text);
            ASSERT_EQ(pc.display_text, u == 0 ? std::string(1, '\0') : want) << std::hex << u;
        }
    }
    for (std::uint32_t hi = 0xD800; hi <= 0xDBFF; ++hi) {
        for (std::uint32_t lo = 0xDC00; lo <= 0xDFFF; ++lo) {
            const std::string bytes{'\xFF', '\xFE', static_cast<char>(hi & 0xFF), static_cast<char>(hi >> 8),
                                    static_cast<char>(lo & 0xFF), static_cast<char>(lo >> 8)};
            const std::uint32_t cp = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00);
            const auto pc = classify(bytes);
            ASSERT_EQ(pc.display_text, encode_utf8(cp)) << std::hex << cp;
            ASSERT_TRUE(with_nul_allowed(pc.display_text));
        }
    }
}

// ---------------------------------------------------------------------------
// JSON numbers
// ---------------------------------------------------------------------------

// Regression plus randomized (seed 3, 20000 values): uint64 values above INT64_MAX were
// printed as negative integers ("size":-9223372036854775808 for a ZIP64 entry).
TEST(InvariantJson, Uint64KeepsSignAndValue) {
    std::mt19937_64 rng(3);
    std::vector<std::uint64_t> values = {0, 1, static_cast<std::uint64_t>(INT64_MAX),
                                         static_cast<std::uint64_t>(INT64_MAX) + 1,
                                         std::numeric_limits<std::uint64_t>::max()};
    for (int i = 0; i < 20000; ++i) values.push_back(rng() >> (rng() % 64));
    for (const std::uint64_t v : values) {
        const std::string text = archiver::json::Value(v).dump();
        ASSERT_NE(text.front(), '-') << v;
        if (v <= static_cast<std::uint64_t>(INT64_MAX)) {
            ASSERT_EQ(text, std::to_string(v));
        } else {
            const double parsed = std::strtod(text.c_str(), nullptr);
            ASSERT_LT(std::fabs(parsed - static_cast<double>(v)) / static_cast<double>(v), 1e-13) << text;
        }
    }
}

// ---------------------------------------------------------------------------
// ZIP end record
// ---------------------------------------------------------------------------

std::string read_bytes(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream out;
    out << ifs.rdbuf();
    return out.str();
}

void set_threads(const char* value) {
#ifdef _WIN32
    _putenv_s("ARCHIVER_THREADS", value);
#else
    if (*value == '\0') {
        unsetenv("ARCHIVER_THREADS");
    } else {
        setenv("ARCHIVER_THREADS", value, 1);
    }
#endif
}

// Regression: with 65,537 files the writer stored the entry count modulo 65,536 (2 for
// 65,538 entries). The 16-bit counts must now read 0xFFFF and a ZIP64 end record plus
// locator must carry the real count; the reader lists every entry.
// Creating 65,537 files takes about half a minute on Windows, so this runs on demand:
//   archiver_unit_tests --gtest_also_run_disabled_tests --gtest_filter=*Zip64EndRecord*
TEST_F(InvariantWorkspace, DISABLED_ZipWithMoreThan65535EntriesWritesZip64EndRecord) {
    const fs::path src = root_ / "many";
    fs::create_directories(src);
    constexpr std::size_t kFiles = 65537;
    for (std::size_t i = 0; i < kFiles; ++i) {
        std::ofstream(src / std::to_string(i), std::ios::binary);
    }
    const fs::path zip = root_ / "many.zip";
    const std::vector<fs::path> inputs = {src};
    archiver::create(zip, inputs, archiver::CreateOptions{archiver::Format::Zip});

    const std::string bytes = read_bytes(zip);
    ASSERT_GE(bytes.size(), 22U + 20U + 56U);
    const auto u = [&](std::size_t pos, std::size_t width) {
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < width; ++i) {
            v |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[pos + i])) << (8 * i);
        }
        return v;
    };
    const std::size_t eocd = bytes.size() - 22;
    ASSERT_EQ(u(eocd, 4), 0x06054B50U);
    EXPECT_EQ(u(eocd + 8, 2), 0xFFFFU);
    EXPECT_EQ(u(eocd + 10, 2), 0xFFFFU);
    const std::size_t locator = eocd - 20;
    ASSERT_EQ(u(locator, 4), 0x07064B50U);
    const auto record = static_cast<std::size_t>(u(locator + 8, 8));
    ASSERT_EQ(record, locator - 56);
    ASSERT_EQ(u(record, 4), 0x06064B50U);
    EXPECT_EQ(u(record + 24, 8), kFiles + 1);  // the folder itself is an entry
    EXPECT_EQ(u(record + 32, 8), kFiles + 1);
    EXPECT_EQ(u(record + 40, 8), u(eocd + 12, 4));  // directory size
    EXPECT_EQ(u(record + 48, 8), u(eocd + 16, 4));  // directory offset

    EXPECT_EQ(archiver::list(zip).size(), kFiles + 1);
    EXPECT_EQ(archiver::test(zip), kFiles);
}

// Regression: list and extract treated an entry as a folder when it had a trailing slash
// or the DOS directory attribute, while test and preview looked at the slash only. An
// entry "d" marked as a directory by attribute alone must be a folder for all four.
TEST_F(InvariantWorkspace, ZipDirectoryAttributeMeansFolderForEveryOperation) {
    std::string zip;
    const auto put = [&](std::uint64_t value, int width) {
        for (int i = 0; i < width; ++i) zip.push_back(static_cast<char>((value >> (8 * i)) & 0xFFU));
    };
    struct Item {
        std::string name;
        std::string data;
        std::uint32_t crc;
        std::uint32_t attrs;
        std::uint32_t offset;
    };
    std::vector<Item> items = {{"d", "", 0, 0x10U, 0}, {"a.txt", "x", 0x8CDC1683U, 0, 0}};
    for (auto& item : items) {
        item.offset = static_cast<std::uint32_t>(zip.size());
        put(0x04034B50U, 4);
        put(20, 2);
        put(0, 2);
        put(0, 2);
        put(0, 2);
        put(0x21, 2);
        put(item.crc, 4);
        put(item.data.size(), 4);
        put(item.data.size(), 4);
        put(item.name.size(), 2);
        put(0, 2);
        zip += item.name + item.data;
    }
    const std::size_t cd_offset = zip.size();
    for (const auto& item : items) {
        put(0x02014B50U, 4);
        put(20, 2);
        put(20, 2);
        put(0, 2);
        put(0, 2);
        put(0, 2);
        put(0x21, 2);
        put(item.crc, 4);
        put(item.data.size(), 4);
        put(item.data.size(), 4);
        put(item.name.size(), 2);
        put(0, 2);
        put(0, 2);
        put(0, 2);
        put(0, 2);
        put(item.attrs, 4);
        put(item.offset, 4);
        zip += item.name;
    }
    const std::size_t cd_size = zip.size() - cd_offset;
    put(0x06054B50U, 4);
    put(0, 2);
    put(0, 2);
    put(items.size(), 2);
    put(items.size(), 2);
    put(cd_size, 4);
    put(cd_offset, 4);
    put(0, 2);
    const fs::path archive = root_ / "attr.zip";
    write_bytes(archive, zip);

    const auto entries = archiver::list(archive);
    ASSERT_EQ(entries.size(), 2U);
    EXPECT_TRUE(entries[0].is_dir);
    EXPECT_FALSE(entries[1].is_dir);
    EXPECT_EQ(archiver::test(archive), 1U);
    EXPECT_THROW((void)archiver::read_entry(archive, "d"), archiver::ArchiverError);
    EXPECT_NO_THROW((void)archiver::read_entry(archive, "a.txt"));
    archiver::extract(archive, root_ / "out");
    EXPECT_TRUE(fs::is_directory(root_ / "out" / "d"));
    EXPECT_TRUE(fs::is_regular_file(root_ / "out" / "a.txt"));
}

// The writer has no ZIP64 size fields. An entry whose size does not fit 32 bits must make
// every rewrite fail with Unsupported and leave the archive byte-for-byte as it was,
// instead of writing the size modulo 2^32. The oversized entry is simulated: a stored
// one-byte entry whose central record carries a ZIP64 extra claiming 2^32 + 5 bytes, which
// reaches the same check in the writer as a real file over 4 GiB would.
TEST_F(InvariantWorkspace, ZipRewriteRefusesSizesThatNeedZip64) {
    std::string zip;
    const auto put = [&](std::uint64_t value, int width) {
        for (int i = 0; i < width; ++i) zip.push_back(static_cast<char>((value >> (8 * i)) & 0xFFU));
    };
    const std::string name = "big.bin";
    const std::string data = "x";
    put(0x04034B50U, 4);
    put(20, 2);
    put(0, 2);
    put(0, 2);
    put(0, 2);
    put(0x21, 2);
    put(0x8CDC1683U, 4);
    put(data.size(), 4);
    put(data.size(), 4);
    put(name.size(), 2);
    put(0, 2);
    zip += name + data;
    const std::size_t cd_offset = zip.size();
    put(0x02014B50U, 4);
    put(45, 2);
    put(45, 2);
    put(0, 2);
    put(0, 2);
    put(0, 2);
    put(0x21, 2);
    put(0x8CDC1683U, 4);
    put(data.size(), 4);
    put(0xFFFFFFFFU, 4);  // uncompressed size is in the ZIP64 extra
    put(name.size(), 2);
    put(12, 2);
    put(0, 2);
    put(0, 2);
    put(0, 2);
    put(0, 4);
    put(0, 4);
    zip += name;
    put(0x0001U, 2);
    put(8, 2);
    put((1ULL << 32) + 5, 8);
    const std::size_t cd_size = zip.size() - cd_offset;
    put(0x06054B50U, 4);
    put(0, 2);
    put(0, 2);
    put(1, 2);
    put(1, 2);
    put(cd_size, 4);
    put(cd_offset, 4);
    put(0, 2);
    const fs::path archive = root_ / "claims-4g.zip";
    write_bytes(archive, zip);

    const auto listed = archiver::list(archive);
    ASSERT_EQ(listed.size(), 1U);
    ASSERT_EQ(listed[0].size, (1ULL << 32) + 5);

    const fs::path extra = root_ / "extra.txt";
    write_bytes(extra, "y");
    const std::vector<fs::path> inputs = {extra};
    const auto expect_unsupported = [&](const char* what, const std::function<void()>& rewrite) {
        try {
            rewrite();
            ADD_FAILURE() << what << " succeeded";
        } catch (const archiver::ArchiverError& error) {
            EXPECT_EQ(error.kind(), archiver::ErrorKind::Unsupported) << what << ": " << error.what();
        }
        EXPECT_EQ(read_bytes(archive), zip) << what << " changed the archive";
    };
    expect_unsupported("set_comment", [&] { archiver::set_comment(archive, "note"); });
    expect_unsupported("rename_entry", [&] { archiver::rename_entry(archive, "big.bin", "renamed.bin"); });
    expect_unsupported("add", [&] {
        archiver::add(archive, inputs, "", archiver::CreateOptions{archiver::Format::Zip});
    });

    // No temporary file is left beside the archive.
    std::size_t files = 0;
    for (const auto& entry : fs::directory_iterator(root_)) files += entry.is_regular_file() ? 1U : 0U;
    EXPECT_EQ(files, 2U);
}

// Regression: input files over 2 GiB failed with "failed reading file" on Windows because
// one stream call asked for more than INT_MAX bytes. Whole-buffer transfers now go in
// bounded pieces; with a small bound, every size and bound must move exactly the same
// bytes as a single call, and a short source must leave the stream failed.
TEST(InvariantChunkedIo, BoundedCallsTransferTheSameBytes) {
    std::string data(1000, '\0');
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<char>('a' + i % 26);
    for (const std::size_t size : {0U, 1U, 6U, 7U, 8U, 999U, 1000U}) {
        for (const std::size_t bound : {1U, 7U, 64U, 1000U, 4096U}) {
            std::ostringstream out;
            archiver::chunked_io::write(out, data.data(), size, bound);
            ASSERT_TRUE(out.good());
            ASSERT_EQ(out.str(), data.substr(0, size)) << size << "/" << bound;

            std::istringstream in(data.substr(0, size));
            std::string back(size, '?');
            archiver::chunked_io::read(in, back.data(), size, bound);
            ASSERT_TRUE(in.good());
            ASSERT_EQ(back, data.substr(0, size)) << size << "/" << bound;
        }
    }
    std::istringstream too_short(data.substr(0, 10));
    std::string back(20, '?');
    archiver::chunked_io::read(too_short, back.data(), back.size(), 7);
    EXPECT_FALSE(too_short.good());
}

// Regression for the parallel bzip2 writer and reader: the bytes must not depend on the
// worker count, and both worker counts must read them back.
TEST_F(InvariantWorkspace, Bzip2OutputDoesNotDependOnThreadCount) {
    std::mt19937 rng(1);
    std::string data(3'500'000, '\0');
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = (i / 1000) % 3 == 0 ? '\0' : static_cast<char>('a' + rng() % 4);
    }
    const fs::path input = root_ / "data.bin";
    write_bytes(input, data);
    const std::vector<fs::path> inputs = {input};
    for (const int level : {1, 9}) {
        archiver::CreateOptions opts{archiver::Format::Bz2};
        opts.level = level;
        set_threads("1");
        archiver::create(root_ / "one.bz2", inputs, opts);
        set_threads("8");
        archiver::create(root_ / "eight.bz2", inputs, opts);
        EXPECT_EQ(read_bytes(root_ / "one.bz2"), read_bytes(root_ / "eight.bz2")) << "level " << level;
        for (const char* workers : {"1", "8"}) {
            set_threads(workers);
            const fs::path out = root_ / (std::string("out") + workers + "_" + std::to_string(level));
            archiver::extract(root_ / "eight.bz2", out);
            std::size_t files = 0;
            for (const auto& entry : fs::recursive_directory_iterator(out)) {
                if (!entry.is_regular_file()) continue;
                ++files;
                EXPECT_EQ(read_bytes(entry.path()), data) << "level " << level << ", workers " << workers;
            }
            EXPECT_EQ(files, 1U);
        }
    }
    set_threads("");
}

}  // namespace
