#include <gtest/gtest.h>

#include "archiver/utils.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;

namespace {

struct CmdResult {
    int exit_code{-1};
    std::string stdout_text{};
};

std::string quoted(const fs::path& p) { return "\"" + archiver::path_to_utf8(p) + "\""; }

CmdResult run_cmd(const std::string& cmd, const fs::path& stderr_path = {}) {
#if defined(_WIN32)
    constexpr auto null_device = "NUL";
#else
    constexpr auto null_device = "/dev/null";
#endif
    const auto line = cmd + " 2>" + (stderr_path.empty() ? null_device : quoted(stderr_path));
#if defined(_WIN32)
    // cmd.exe strips one pair of outer quotes from `/c "<command>"`, so wrap the
    // whole line to keep a quoted executable path intact.
    FILE* pipe = _popen(("\"" + line + "\"").c_str(), "r");
#else
    FILE* pipe = popen(line.c_str(), "r");
#endif
    CmdResult res{};
    if (!pipe) return res;
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
        res.stdout_text += buf;
    }
#if defined(_WIN32)
    const int status = _pclose(pipe);
#else
    const int status = pclose(pipe);
#endif
#if !defined(_WIN32)
    if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
#else
    res.exit_code = status;
#endif
    return res;
}

void write_text(const fs::path& p, std::string_view text) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs << text;
}

std::string read_text(const fs::path& p) {
    std::ifstream input(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

class CliWorkspace : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> seq{0};
        const auto temp = fs::temp_directory_path();
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::string test_name = ::testing::UnitTest::GetInstance()->current_test_info()->name();
        // CTest starts each test in a different process, so the atomic alone
        // cannot claim a unique directory. Creation acquires the directory.
        for (int attempt = 0; attempt < 16; ++attempt) {
            auto candidate = temp / ("archiver_cli_" + test_name + "_" + std::to_string(tick) + "_" +
                                     std::to_string(seq.fetch_add(1)));
            if (fs::create_directory(candidate)) {
                root_ = std::move(candidate);
                return;
            }
        }
        FAIL() << "Could not create a unique CLI workspace under " << temp;
    }
    void TearDown() override {
        if (!root_.empty()) {
            std::error_code ec;
            fs::remove_all(root_, ec);
        }
    }
    fs::path root_;
};

TEST_F(CliWorkspace, EndToEndJsonAndExitCodes) {
    const std::string bin = std::string("\"") + RARC_BIN_PATH + "\"";
    const fs::path f1 = root_ / "hello.txt";
    {
        std::ofstream ofs(f1, std::ios::binary);
        ofs << "hello from rarc cli test";
    }
    const fs::path z = root_ / "secret.zip";

    // Exit code 2: usage error
    EXPECT_EQ(run_cmd(bin + " unknown_cmd").exit_code, 2);

    // Create encrypted ZIP with --json (exit 0)
    auto c_res = run_cmd(bin + " --json c \"" + z.string() + "\" \"" + f1.string() + "\" -p pw123");
    EXPECT_EQ(c_res.exit_code, 0);
    auto cj = archiver::json::parse(c_res.stdout_text);
    ASSERT_TRUE(cj.has_value());
    ASSERT_NE(cj->find("ok"), nullptr);
    EXPECT_EQ(cj->find("ok")->as_bool(), true);

    // Wrong password -> exit code 3
    auto bad_pw = run_cmd(bin + " --json t \"" + z.string() + "\" -p wrong");
    EXPECT_EQ(bad_pw.exit_code, 3);
    auto bpj = archiver::json::parse(bad_pw.stdout_text);
    ASSERT_TRUE(bpj.has_value());
    ASSERT_NE(bpj->find("ok"), nullptr);
    EXPECT_EQ(bpj->find("ok")->as_bool(), false);
    ASSERT_NE(bpj->find("kind"), nullptr);
    ASSERT_NE(bpj->find("kind")->as_string(), nullptr);
    EXPECT_EQ(*bpj->find("kind")->as_string(), "password");

    // Correct password -> list, info, preview, comment, extract
    auto l_res = run_cmd(bin + " --json l \"" + z.string() + "\" -p pw123");
    EXPECT_EQ(l_res.exit_code, 0);
    auto lj = archiver::json::parse(l_res.stdout_text);
    ASSERT_TRUE(lj.has_value());
    ASSERT_NE(lj->find("count"), nullptr);
    EXPECT_EQ(lj->find("count")->as_int(), 1);

    auto info_res = run_cmd(bin + " --json info \"" + z.string() + "\" -p pw123");
    EXPECT_EQ(info_res.exit_code, 0);

    auto prev_res = run_cmd(bin + " --json preview \"" + z.string() + "\" hello.txt -p pw123");
    EXPECT_EQ(prev_res.exit_code, 0);
    auto pj = archiver::json::parse(prev_res.stdout_text);
    ASSERT_TRUE(pj.has_value());
    ASSERT_NE(pj->find("content"), nullptr);
    ASSERT_NE(pj->find("content")->as_string(), nullptr);
    EXPECT_EQ(*pj->find("content")->as_string(), "hello from rarc cli test");

    // Batch partial failure -> exit code 4
    const fs::path bad_zip = root_ / "broken.zip";
    {
        std::ofstream ofs(bad_zip, std::ios::binary);
        ofs << "corrupt";
    }
    const fs::path out_dir = root_ / "batch_out";
    auto xe_res = run_cmd(bin + " --json xe \"" + z.string() + "\" \"" + bad_zip.string() +
                          "\" -o \"" + out_dir.string() + "\" -p pw123");
    EXPECT_EQ(xe_res.exit_code, 4);
    auto xej = archiver::json::parse(xe_res.stdout_text);
    ASSERT_TRUE(xej.has_value());
    ASSERT_NE(xej->find("failed"), nullptr);
    EXPECT_EQ(xej->find("failed")->as_int(), 1);
}

TEST_F(CliWorkspace, SevenZipStyleSwitchesAndFlatExtract) {
    const std::string bin = std::string("\"") + RARC_BIN_PATH + "\"";
    write_text(root_ / "src" / "a.txt", "top");
    write_text(root_ / "src" / "sub" / "a.txt", "nested");
    write_text(root_ / "src" / "sub" / "b.log", "log");

    // `a` creates a missing archive; -t adds the extension, -mx sets the level.
    const fs::path base = root_ / "pack";
    EXPECT_EQ(run_cmd(bin + " a " + quoted(base) + " " + quoted(root_ / "src") + " -tzip -mx9 -r")
                  .exit_code,
              0);
    const fs::path zip = root_ / "pack.zip";
    ASSERT_TRUE(fs::exists(zip));

    // `l` with an exclusion mask.
    const auto listed = run_cmd(bin + " --json l " + quoted(zip) + " -x!*.log");
    ASSERT_EQ(listed.exit_code, 0);
    const auto lj = archiver::json::parse(listed.stdout_text);
    ASSERT_TRUE(lj.has_value());
    ASSERT_NE(lj->find("count"), nullptr);
    EXPECT_EQ(lj->find("count")->as_int(), 4);  // src/, src/a.txt, src/sub/, src/sub/a.txt

    // `e` flattens; -aou renames the duplicate a.txt; -o is attached.
    const fs::path flat = root_ / "flat";
    EXPECT_EQ(run_cmd(bin + " e " + quoted(zip) + " \"-o" + archiver::path_to_utf8(flat) +
                      "\" -aou -bd")
                  .exit_code,
              0);
    EXPECT_TRUE(fs::exists(flat / "a.txt"));
    EXPECT_TRUE(fs::exists(flat / "a (2).txt"));
    EXPECT_TRUE(fs::exists(flat / "b.log"));
    EXPECT_FALSE(fs::exists(flat / "src"));

    // `x` with a positional wildcard keeps paths and only extracts matches.
    const fs::path some = root_ / "some";
    EXPECT_EQ(run_cmd(bin + " x " + quoted(zip) + " *.log -o " + quoted(some) + " -y").exit_code, 0);
    EXPECT_TRUE(fs::exists(some / "src" / "sub" / "b.log"));
    EXPECT_FALSE(fs::exists(some / "src" / "a.txt"));

    // Malformed 7-Zip switch -> usage error; mismatched -t -> usage error.
    EXPECT_EQ(run_cmd(bin + " x " + quoted(zip) + " -x!").exit_code, 2);
    EXPECT_EQ(run_cmd(bin + " c " + quoted(root_ / "o.tar") + " " + quoted(root_ / "src") + " -tzip")
                  .exit_code,
              2);
}

TEST_F(CliWorkspace, HashCommandMatchesKnownDigests) {
    const std::string bin = std::string("\"") + RARC_BIN_PATH + "\"";
    write_text(root_ / "abc.txt", "abc");
    const auto sha = run_cmd(bin + " --json h -scrcSHA256 " + quoted(root_ / "abc.txt"));
    ASSERT_EQ(sha.exit_code, 0);
    const auto sj = archiver::json::parse(sha.stdout_text);
    ASSERT_TRUE(sj.has_value());
    ASSERT_NE(sj->find("algorithm"), nullptr);
    ASSERT_NE(sj->find("algorithm")->as_string(), nullptr);
    EXPECT_EQ(*sj->find("algorithm")->as_string(), "SHA256");
    ASSERT_NE(sj->find("results"), nullptr);
    const auto& results = *sj->find("results");
    ASSERT_NE(results.as_array(), nullptr);
    ASSERT_EQ(results.as_array()->size(), 1U);
    const auto* digest = results.as_array()->front().find("digest");
    ASSERT_NE(digest, nullptr);
    ASSERT_NE(digest->as_string(), nullptr);
    EXPECT_EQ(*digest->as_string(),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    const auto crc = run_cmd(bin + " h " + quoted(root_ / "abc.txt"));
    ASSERT_EQ(crc.exit_code, 0);
    EXPECT_NE(crc.stdout_text.find("352441c2"), std::string::npos) << crc.stdout_text;
    EXPECT_EQ(run_cmd(bin + " h --algo md5 " + quoted(root_ / "abc.txt")).exit_code, 2);
}

TEST_F(CliWorkspace, InstallerRoundTripPreservesFixtureNamesAndBytes) {
    const auto bin = quoted(RARC_BIN_PATH);
    struct Fixture {
        const char* name;
        std::string_view bytes;
    };
    const std::array fixtures{
        Fixture{"sample file.txt", "Archiver 安裝測試"},
        Fixture{"notes [1] & final.txt", std::string_view("line\0tail\r\n", 11)},
        Fixture{"empty [2].txt", ""},
    };
    for (std::size_t i = 0; i < fixtures.size(); ++i) {
        const auto& fixture = fixtures[i];
        SCOPED_TRACE(fixture.name);
        const auto trial = root_ / ("trial " + std::to_string(i));
        const auto source = trial / fixture.name;
        const auto archive = trial / "sample archive.zip";
        const auto output = trial / "unpacked files";
        write_text(source, fixture.bytes);
        ASSERT_EQ(run_cmd(bin + " c " + quoted(archive) + " " + quoted(source)).exit_code, 0);
        ASSERT_EQ(run_cmd(bin + " t " + quoted(archive)).exit_code, 0);
        ASSERT_EQ(run_cmd(bin + " x " + quoted(archive) + " -o " + quoted(output)).exit_code, 0);
        const auto restored = output / fixture.name;
        ASSERT_TRUE(fs::is_regular_file(restored));
        EXPECT_EQ(read_text(restored), fixture.bytes);
    }
}

TEST_F(CliWorkspace, QuotedExecutablesPreserveExitCodesAndStreams) {
    const auto bin_dir = root_ / "tools & tests";
    ASSERT_TRUE(fs::create_directory(bin_dir));
    const auto cli = bin_dir / fs::path(RARC_BIN_PATH).filename();
    const auto app = bin_dir / fs::path(ARCHIVER_BIN_PATH).filename();
    ASSERT_TRUE(fs::copy_file(RARC_BIN_PATH, cli));
    ASSERT_TRUE(fs::copy_file(ARCHIVER_BIN_PATH, app));

    const auto error = root_ / "error [output].txt";
    for (const auto* flag : {"-V", "--version"}) {
        const auto version = run_cmd(quoted(cli) + " " + flag, error);
        ASSERT_EQ(version.exit_code, 0) << read_text(error);
        EXPECT_EQ(version.stdout_text, "rarc " ARCHIVER_VERSION "\n");
        ASSERT_TRUE(fs::is_regular_file(error));
        EXPECT_TRUE(read_text(error).empty());
    }
    for (const auto* flag : {"-h", "--help"}) {
        const auto cli_help = run_cmd(quoted(cli) + " " + flag, error);
        ASSERT_EQ(cli_help.exit_code, 0) << read_text(error);
        EXPECT_TRUE(cli_help.stdout_text.starts_with("rarc " ARCHIVER_VERSION " "));
        EXPECT_TRUE(read_text(error).empty());
        const auto app_help = run_cmd(quoted(app) + " " + flag, error);
        ASSERT_EQ(app_help.exit_code, 0) << read_text(error);
        EXPECT_TRUE(app_help.stdout_text.starts_with("Usage: archiver "));
        EXPECT_TRUE(read_text(error).empty());
    }

    const auto cli_failure = run_cmd(quoted(cli) + " not-a-command", error);
    EXPECT_EQ(cli_failure.exit_code, 2);
    EXPECT_TRUE(cli_failure.stdout_text.empty());
    EXPECT_TRUE(read_text(error).starts_with("usage error: "));
    const auto app_failure = run_cmd(quoted(app) + " --not-an-option", error);
    EXPECT_EQ(app_failure.exit_code, 1);
    EXPECT_TRUE(app_failure.stdout_text.empty());
    EXPECT_TRUE(read_text(error).starts_with("error: "));
}

#if defined(_WIN32)
std::optional<WORD> pe_subsystem(const fs::path& executable) {
    std::ifstream file(executable, std::ios::binary);
    IMAGE_DOS_HEADER dos{};
    if (!file.read(reinterpret_cast<char*>(&dos), sizeof(dos)) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < static_cast<LONG>(sizeof(dos))) {
        return std::nullopt;
    }
    IMAGE_NT_HEADERS pe{};
    file.seekg(dos.e_lfanew);
    if (!file.read(reinterpret_cast<char*>(&pe), sizeof(pe)) ||
        pe.Signature != IMAGE_NT_SIGNATURE || pe.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC) {
        return std::nullopt;
    }
    return pe.OptionalHeader.Subsystem;
}

TEST(WindowsExecutable, GuiAndCliUseTheirExpectedPeSubsystems) {
    EXPECT_EQ(pe_subsystem(ARCHIVER_BIN_PATH), IMAGE_SUBSYSTEM_WINDOWS_GUI);
    EXPECT_EQ(pe_subsystem(RARC_BIN_PATH), IMAGE_SUBSYSTEM_WINDOWS_CUI);
}
#endif

TEST(ArchiveNames, ZstandardAliasesPreserveTheStemAndFormat) {
    const std::pair<const char*, archiver::Format> aliases[]{
        {".zst", archiver::Format::Zst},
        {".ZsTd", archiver::Format::Zst},
        {".tar.zst", archiver::Format::TarZst},
        {".TAR.ZSTD", archiver::Format::TarZst},
        {".tzst", archiver::Format::TarZst},
    };
    for (const auto& [suffix, format] : aliases) {
        for (const std::string stem : {"bundle", "archive 2.1", "壓縮 測試"}) {
            SCOPED_TRACE(stem + suffix);
            const auto path = archiver::utf8_to_path(stem + suffix);
            EXPECT_EQ(archiver::detect_format(path), format);
            EXPECT_EQ(archiver::archive_stem(path), stem);
        }
    }
}

TEST_F(CliWorkspace, ReleaseNotesDistinguishCompressionAndExtractionSwitches) {
    const auto release = fs::path(ARCHIVER_SOURCE_DIR) / "docs/releases/v1.3.0.md";
    std::istringstream notes(read_text(release));
    std::string line;
    bool documented_extraction = false;
    bool documented_compression = false;
    while (std::getline(notes, line)) {
        if (line.starts_with("- `rarc e` ")) {
            documented_extraction = true;
            EXPECT_EQ(line.find("`-t"), std::string::npos);
            EXPECT_EQ(line.find("`-mx"), std::string::npos);
        }
        if (line.find("`-t<") != std::string::npos && line.find("`-mx<") != std::string::npos) {
            documented_compression = true;
        }
    }
    EXPECT_TRUE(documented_extraction && documented_compression) << release;

    const auto bin = quoted(RARC_BIN_PATH);
    const auto source = root_ / "compression input.txt";
    write_text(source, "switch scoping");
    for (const auto* cmd : {"c", "a"}) {
        for (const auto* level : {"-mx0", "-mx=5", "-m9"}) {
            SCOPED_TRACE(std::string(cmd) + " " + level);
            const auto base = root_ / (std::string(cmd) + level);
            const auto archive = fs::path(base).concat(".zip");
            ASSERT_EQ(run_cmd(bin + " " + cmd + " " + quoted(base) + " " + quoted(source) +
                              " -tzip " + level).exit_code, 0);
            ASSERT_TRUE(fs::is_regular_file(archive));
            ASSERT_EQ(run_cmd(bin + " t " + quoted(archive)).exit_code, 0);
            EXPECT_EQ(run_cmd(bin + " e " + quoted(archive) + " -tzip").exit_code, 2);
            EXPECT_EQ(run_cmd(bin + " e " + quoted(archive) + " " + level).exit_code, 2);
        }
    }
}

}  // namespace
