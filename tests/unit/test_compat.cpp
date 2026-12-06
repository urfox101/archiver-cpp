// 7-Zip / WinRAR compatibility: checksums, switch normalization, filtered extraction.

#include <gtest/gtest.h>

#include "archiver/archive_ops.hpp"
#include "archiver/cli_compat.hpp"
#include "archiver/hash.hpp"
#include "archiver/types.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
using archiver::hash::Algorithm;

namespace {

std::span<const std::byte> bytes_of(std::string_view s) {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

void write_file(const fs::path& p, std::string_view content) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

std::vector<std::string> normalize(std::initializer_list<std::string> in) {
    const std::vector<std::string> args(in);
    const auto out = archiver::cli::normalize_switches(args);
    EXPECT_FALSE(out.error.has_value()) << out.error.value_or("");
    return out.args;
}

class CompatWorkspace : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<unsigned> seq{0};
        root_ = fs::temp_directory_path() /
                ("archiver_compat_" + std::to_string(seq.fetch_add(1)) + "_" +
                 ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::error_code ec;
        fs::remove_all(root_, ec);
        fs::create_directories(root_);
        // src/a.txt, src/sub/a.txt, src/sub/b.log, src/.git/config
        write_file(root_ / "src" / "a.txt", "top");
        write_file(root_ / "src" / "sub" / "a.txt", "nested");
        write_file(root_ / "src" / "sub" / "b.log", "log");
        write_file(root_ / "src" / ".git" / "config", "git");
        archive_ = root_ / "pack.zip";
        const std::array<fs::path, 1> inputs{root_ / "src"};
        archiver::create(archive_, inputs, archiver::CreateOptions{archiver::Format::Zip});
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    fs::path root_;
    fs::path archive_;
};

}  // namespace

// --- Checksums ---------------------------------------------------------------

TEST(Sha256, Fips180Vectors) {
    using archiver::hash::digest_hex;
    EXPECT_EQ(digest_hex(Algorithm::Sha256, bytes_of("")),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(digest_hex(Algorithm::Sha256, bytes_of("abc")),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(digest_hex(Algorithm::Sha256,
                         bytes_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

TEST(Sha256, StreamingMatchesOneShotAcrossBlockBoundaries) {
    const std::string million(1'000'000, 'a');
    archiver::hash::Sha256 h;
    for (std::size_t off = 0; off < million.size(); off += 997) {
        h.update(bytes_of(std::string_view(million).substr(off, 997)));
    }
    const auto streamed = h.finalize();
    EXPECT_EQ(streamed, archiver::hash::sha256(bytes_of(million)));
    EXPECT_EQ(archiver::hash::digest_hex(Algorithm::Sha256, bytes_of(million)),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Hash, Crc32AndSha1KnownValues) {
    using archiver::hash::digest_hex;
    EXPECT_EQ(digest_hex(Algorithm::Crc32, bytes_of("123456789")), "cbf43926");
    EXPECT_EQ(digest_hex(Algorithm::Sha1, bytes_of("abc")),
              "a9993e364706816aba3e25717850c26c9cd0d89d");
}

TEST(Hash, ParseAlgorithmNames) {
    using archiver::hash::parse_algorithm;
    EXPECT_EQ(parse_algorithm("CRC32"), Algorithm::Crc32);
    EXPECT_EQ(parse_algorithm("crc"), Algorithm::Crc32);
    EXPECT_EQ(parse_algorithm("SHA-1"), Algorithm::Sha1);
    EXPECT_EQ(parse_algorithm("SHA256"), Algorithm::Sha256);
    EXPECT_EQ(parse_algorithm("sha_256"), Algorithm::Sha256);
    EXPECT_FALSE(parse_algorithm("md5").has_value());
}

TEST_F(CompatWorkspace, DigestPathsWalksFoldersInSortedOrder) {
    const std::array<fs::path, 1> inputs{root_ / "src"};
    const auto digests = archiver::hash::digest_paths(Algorithm::Crc32, inputs);
    ASSERT_EQ(digests.size(), 4U);
    for (std::size_t i = 1; i < digests.size(); ++i) EXPECT_LT(digests[i - 1].path, digests[i].path);
    EXPECT_EQ(digests.back().hex,
              archiver::hash::file_digest_hex(Algorithm::Crc32, digests.back().path));
    const std::array<fs::path, 1> missing{root_ / "nope"};
    EXPECT_THROW((void)archiver::hash::digest_paths(Algorithm::Crc32, missing),
                 archiver::ArchiverError);
}

// --- Switch normalization ----------------------------------------------------

TEST(CliCompat, AttachedValuesAndLevels) {
    EXPECT_EQ(normalize({"a.zip", "-oout dir", "-pSecret", "-mx9"}),
              (std::vector<std::string>{"a.zip", "-o", "out dir", "-p", "Secret", "-l", "9"}));
    EXPECT_EQ(normalize({"-mx=3", "-m5", "-tzip"}),
              (std::vector<std::string>{"-l", "3", "-l", "5", "-f", "zip"}));
}

TEST(CliCompat, OverwriteSwitches) {
    const std::vector<std::string> replace{"--overwrite", "replace"};
    const std::vector<std::string> skip{"--overwrite", "skip"};
    const std::vector<std::string> rename{"--overwrite", "rename"};
    EXPECT_EQ(normalize({"-y"}), replace);
    EXPECT_EQ(normalize({"-aoa"}), replace);
    EXPECT_EQ(normalize({"-o+"}), replace);
    EXPECT_EQ(normalize({"-aos"}), skip);
    EXPECT_EQ(normalize({"-o-"}), skip);
    EXPECT_EQ(normalize({"-aou"}), rename);
    EXPECT_EQ(normalize({"-aot"}), rename);
}

TEST(CliCompat, MasksHashAndIgnoredSwitches) {
    EXPECT_EQ(normalize({"-x!*.log", "-xr!.git", "-i!*.txt", "-ir!docs/*", "-n*.md", "-x*.tmp"}),
              (std::vector<std::string>{"--exclude", "*.log", "--exclude", ".git", "--include",
                                        "*.txt", "--include", "docs/*", "--include", "*.md",
                                        "--exclude", "*.tmp"}));
    EXPECT_EQ(normalize({"-scrcSHA256", "-r", "-r-", "-bd", "-mmt4", "-bsp1", "f.iso"}),
              (std::vector<std::string>{"--algo", "SHA256", "f.iso"}));
}

TEST(CliCompat, NativeOptionsAndDoubleDashPassThrough) {
    // A value of rarc's own options is never reinterpreted as a switch.
    EXPECT_EQ(normalize({"-o", "-pdir", "-p", "-ofoo", "--overwrite", "skip"}),
              (std::vector<std::string>{"-o", "-pdir", "-p", "-ofoo", "--overwrite", "skip"}));
    EXPECT_EQ(normalize({"--", "-odd-name.txt", "-y"}),
              (std::vector<std::string>{"-odd-name.txt", "-y"}));
    EXPECT_EQ(normalize({"--unknown", "-q"}), (std::vector<std::string>{"--unknown", "-q"}));
}

TEST(CliCompat, MalformedSwitchesAreUsageErrors) {
    for (const std::string bad : {"-x!", "-i!", "-xr!", "-mx", "-mxz", "-scrc"}) {
        const std::vector<std::string> args{bad};
        EXPECT_TRUE(archiver::cli::normalize_switches(args).error.has_value()) << bad;
    }
    EXPECT_TRUE(archiver::cli::has_wildcard("*.txt"));
    EXPECT_TRUE(archiver::cli::has_wildcard("a?.txt"));
    EXPECT_FALSE(archiver::cli::has_wildcard("docs/readme.txt"));
}

// --- Masks and filtered extraction ---------------------------------------------

TEST(EntryMask, NameMasksMatchAnyComponentPathMasksMatchPrefixes) {
    using archiver::entry_matches_mask;
    EXPECT_TRUE(entry_matches_mask("*.log", "src/sub/b.log"));
    EXPECT_FALSE(entry_matches_mask("*.log", "src/sub/b.txt"));
    EXPECT_TRUE(entry_matches_mask(".git", "src/.git/config"));
    EXPECT_TRUE(entry_matches_mask("src/sub", "src/sub/a.txt"));
    EXPECT_TRUE(entry_matches_mask("src\\sub\\", "src/sub/a.txt"));
    EXPECT_FALSE(entry_matches_mask("sub/a.txt", "src/sub/a.txt"));
    EXPECT_TRUE(entry_matches_mask("*/sub/*.txt", "src/sub/a.txt"));
    EXPECT_FALSE(entry_matches_mask("", "src/a.txt"));
}

TEST_F(CompatWorkspace, FlattenRenamesDuplicateNamesAndDropsExcluded) {
    const fs::path out = root_ / "flat";
    archiver::ExtractOptions opts{archiver::Overwrite::Rename};
    opts.flatten = true;
    opts.exclude = {".git"};
    const auto stats = archiver::extract_with(archive_, out, std::nullopt, std::nullopt, opts);
    EXPECT_EQ(stats.renamed, 1U);
    EXPECT_EQ(read_file(out / "a.txt"), "top");
    EXPECT_EQ(read_file(out / "a (2).txt"), "nested");
    EXPECT_TRUE(fs::exists(out / "b.log"));
    EXPECT_FALSE(fs::exists(out / "config"));
    EXPECT_FALSE(fs::exists(out / "src"));
    for (const auto& e : fs::directory_iterator(out)) {
        EXPECT_FALSE(e.path().filename().string().starts_with(".archiver-")) << e.path();
    }
}

TEST_F(CompatWorkspace, FlattenSkipKeepsFirstAndReplaceKeepsLast) {
    archiver::ExtractOptions skip{archiver::Overwrite::Skip};
    skip.flatten = true;
    const auto skipped = archiver::extract_with(archive_, root_ / "skip", std::nullopt,
                                                std::nullopt, skip);
    EXPECT_EQ(skipped.skipped, 1U);
    EXPECT_EQ(read_file(root_ / "skip" / "a.txt"), "top");

    archiver::ExtractOptions replace{archiver::Overwrite::Replace};
    replace.flatten = true;
    (void)archiver::extract_with(archive_, root_ / "replace", std::nullopt, std::nullopt, replace);
    EXPECT_EQ(read_file(root_ / "replace" / "a.txt"), "nested");
}

TEST_F(CompatWorkspace, IncludeKeepsPathsAndReplaceOverwritesExisting) {
    const fs::path out = root_ / "inc";
    write_file(out / "src" / "sub" / "b.log", "old");
    archiver::ExtractOptions opts{archiver::Overwrite::Replace};
    opts.include = {"*.log"};
    (void)archiver::extract_with(archive_, out, std::nullopt, std::nullopt, opts);
    EXPECT_EQ(read_file(out / "src" / "sub" / "b.log"), "log");
    EXPECT_FALSE(fs::exists(out / "src" / "a.txt"));
    EXPECT_FALSE(fs::exists(out / "src" / ".git"));
}

TEST_F(CompatWorkspace, ExcludeWithSkipLeavesExistingFilesUntouched) {
    const fs::path out = root_ / "skipx";
    write_file(out / "src" / "a.txt", "mine");
    archiver::ExtractOptions opts{archiver::Overwrite::Skip};
    opts.exclude = {"*.log"};
    const auto stats = archiver::extract_with(archive_, out, std::nullopt, std::nullopt, opts);
    EXPECT_EQ(read_file(out / "src" / "a.txt"), "mine");
    EXPECT_EQ(stats.skipped, 1U);
    EXPECT_FALSE(fs::exists(out / "src" / "sub" / "b.log"));
    EXPECT_EQ(read_file(out / "src" / "sub" / "a.txt"), "nested");
}
