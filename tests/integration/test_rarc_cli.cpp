#include <gtest/gtest.h>

#include "archiver/utils.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;

namespace {

struct CmdResult {
    int exit_code{-1};
    std::string stdout_text{};
};

CmdResult run_cmd(const std::string& cmd) {
    CmdResult res{};
#if defined(_WIN32)
    // cmd.exe strips one pair of outer quotes from `/c "<command>"`, so wrap the
    // whole line to keep a quoted executable path intact.
    FILE* pipe = _popen(("\"" + cmd + " 2>NUL\"").c_str(), "r");
#else
    FILE* pipe = popen((cmd + " 2>/dev/null").c_str(), "r");
#endif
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

class CliWorkspace : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> seq{0};
        root_ = fs::temp_directory_path() /
                ("archiver_cli_test_" + std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        fs::remove_all(root_, ec);
        ASSERT_TRUE(fs::create_directories(root_));
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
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
    EXPECT_EQ(cj->find("ok")->as_bool(), true);

    // Wrong password -> exit code 3
    auto bad_pw = run_cmd(bin + " --json t \"" + z.string() + "\" -p wrong");
    EXPECT_EQ(bad_pw.exit_code, 3);
    auto bpj = archiver::json::parse(bad_pw.stdout_text);
    ASSERT_TRUE(bpj.has_value());
    EXPECT_EQ(bpj->find("ok")->as_bool(), false);
    EXPECT_EQ(*bpj->find("kind")->as_string(), "password");

    // Correct password -> list, info, preview, comment, extract
    auto l_res = run_cmd(bin + " --json l \"" + z.string() + "\" -p pw123");
    EXPECT_EQ(l_res.exit_code, 0);
    auto lj = archiver::json::parse(l_res.stdout_text);
    ASSERT_TRUE(lj.has_value());
    EXPECT_EQ(lj->find("count")->as_int(), 1);

    auto info_res = run_cmd(bin + " --json info \"" + z.string() + "\" -p pw123");
    EXPECT_EQ(info_res.exit_code, 0);

    auto prev_res = run_cmd(bin + " --json preview \"" + z.string() + "\" hello.txt -p pw123");
    EXPECT_EQ(prev_res.exit_code, 0);
    auto pj = archiver::json::parse(prev_res.stdout_text);
    ASSERT_TRUE(pj.has_value());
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
    EXPECT_EQ(xej->find("failed")->as_int(), 1);
}

std::string quoted(const fs::path& p) { return "\"" + archiver::path_to_utf8(p) + "\""; }

void write_text(const fs::path& p, std::string_view text) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs << text;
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
    EXPECT_EQ(*sj->find("algorithm")->as_string(), "SHA256");
    const auto& results = *sj->find("results");
    ASSERT_EQ(results.as_array()->size(), 1U);
    EXPECT_EQ(*results.as_array()->front().find("digest")->as_string(),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    const auto crc = run_cmd(bin + " h " + quoted(root_ / "abc.txt"));
    ASSERT_EQ(crc.exit_code, 0);
    EXPECT_NE(crc.stdout_text.find("352441c2"), std::string::npos) << crc.stdout_text;
    EXPECT_EQ(run_cmd(bin + " h --algo md5 " + quoted(root_ / "abc.txt")).exit_code, 2);
}

}  // namespace
