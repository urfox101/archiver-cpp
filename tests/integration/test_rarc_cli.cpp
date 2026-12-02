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
    FILE* pipe = popen((cmd + " 2>/dev/null").c_str(), "r");
    if (!pipe) return res;
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
        res.stdout_text += buf;
    }
    const int status = pclose(pipe);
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

}  // namespace
