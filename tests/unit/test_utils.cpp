#include <gtest/gtest.h>

#include "app_args.hpp"
#include "archiver/archive_ops.hpp"
#include "archiver/utils.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

class UtilsWorkspace : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> seq{0};
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        root_ = fs::temp_directory_path() /
                ("archiver_utils_test_" + std::string(info->name()) + "_" +
                 std::to_string(seq.fetch_add(1)));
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

TEST(SelectMatchesTest, CjkWildcardsAndNoExponentialBacktracking) {
    EXPECT_TRUE(archiver::select_matches("*.txt", "notes.TXT"));
    EXPECT_TRUE(archiver::select_matches("*.*", "README"));
    EXPECT_TRUE(archiver::select_matches("*.jpg;*.png", "photo.PNG"));
    EXPECT_TRUE(archiver::select_matches("報告_?.pdf", "報告_一.pdf"));
    EXPECT_FALSE(archiver::select_matches("報告_?.pdf", "報告_十二.pdf"));
    EXPECT_FALSE(archiver::select_matches("", "a.txt"));

    const std::string long_a(120, 'a');
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(archiver::select_matches("a*a*a*a*a*a*a*a*a*a*b", long_a));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    EXPECT_LT(ms, 100);
}

TEST(ReportTest, TxtCsvFormulaGuardAndHtmlXss) {
    archiver::Entry e{};
    e.name = "=cmd|' /C calc'!A0<script>alert(1)</script>";
    e.size = 1234;
    e.compressed = 512;
    e.crc32 = 0xDEADBEEFU;
    e.encrypted = true;
    const std::vector<archiver::Entry> entries = {e};

    const std::string csv =
        archiver::generate_report("test.zip", "ZIP", entries, archiver::ReportFormat::Csv);
    EXPECT_NE(csv.find("'=cmd"), std::string::npos);

    const std::string html =
        archiver::generate_report("test.zip", "ZIP", entries, archiver::ReportFormat::Html);
    EXPECT_EQ(html.find("<script>"), std::string::npos);
    EXPECT_NE(html.find("&lt;script&gt;"), std::string::npos);

    const std::string txt =
        archiver::generate_report("test.zip", "ZIP", entries, archiver::ReportFormat::Text);
    EXPECT_NE(txt.find("DEADBEEF"), std::string::npos);
}

TEST_F(UtilsWorkspace, SettingsAndFavoritesRoundTripAndMalformedJson) {
    archiver::Settings s{};
    s.last_format = 2;
    s.preview_visible = false;
    s.overwrite = archiver::Overwrite::Rename;
    s.test_after = true;
    s.push_recent(fs::path("/a/first.zip"));
    s.push_recent(fs::path("/b/second.zip"));
    s.save_to(root_);

    const auto loaded = archiver::Settings::load_from(root_);
    EXPECT_EQ(loaded, s);

    // Malformed JSON falls back safely to defaults
    {
        std::ofstream ofs(root_ / "settings.json", std::ios::binary | std::ios::trunc);
        ofs << "{not valid json";
    }
    EXPECT_EQ(archiver::Settings::load_from(root_), archiver::Settings{});

    // Favorites round-trip
    archiver::favorites::add_to(root_, archiver::utf8_to_path("/data/專案"));
    archiver::favorites::add_to(root_, archiver::utf8_to_path("/data/專案/"));
    EXPECT_EQ(archiver::favorites::load_from(root_).size(), 1U);
    archiver::favorites::remove_from(root_, archiver::utf8_to_path("/data/專案"));
    EXPECT_TRUE(archiver::favorites::load_from(root_).empty());
}

TEST(PreviewAndArgsTest, PreviewClassificationAndAppArgs) {
    const std::vector<std::uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    EXPECT_EQ(archiver::classify_preview(png, "a.png").kind, archiver::PreviewKind::Image);

    const std::string hello = "Hello UTF-8 世界";
    const std::vector<std::uint8_t> txt(hello.begin(), hello.end());
    EXPECT_EQ(archiver::classify_preview(txt, "a.txt").kind, archiver::PreviewKind::Text);

    const std::vector<std::uint8_t> bin = {0x00, 0xFF, 0x01, 0xFE};
    EXPECT_EQ(archiver::classify_preview(bin, "a.bin").kind, archiver::PreviewKind::Hex);

    const std::vector<std::string> cli = {"--collect", "--compress-to", "tar.gz", "a.txt"};
    const auto inv = archiver::app::parse_invocation(cli);
    EXPECT_TRUE(inv.collect);
    EXPECT_EQ(inv.kind, archiver::app::ActionKind::CompressTo);
    EXPECT_EQ(inv.compress_format, archiver::Format::TarGz);
}

TEST(ShellRegistrationTest, CascadingMenuMatchesWinRarAnd7Zip) {
    const std::string exe = R"(C:\Apps\archiver.exe)";
    const auto reg = archiver::shell::generate_windows_reg(exe, [](int) { return false; });
    const auto has = [&](std::string_view needle) {
        return reg.find(needle) != std::string::npos;
    };

    // One cascading submenu for files, folders and each archive type.
    EXPECT_TRUE(has(R"([HKEY_CURRENT_USER\Software\Classes\*\shell\Archiver])"));
    EXPECT_TRUE(has(R"([HKEY_CURRENT_USER\Software\Classes\Directory\shell\Archiver])"));
    EXPECT_TRUE(
        has(R"([HKEY_CURRENT_USER\Software\Classes\SystemFileAssociations\.zip\shell\Archiver])"));
    EXPECT_TRUE(has(R"("SubCommands"="")"));
    EXPECT_TRUE(has(R"("MUIVerb"="Archiver")"));

    const std::string zip_menu =
        R"([HKEY_CURRENT_USER\Software\Classes\SystemFileAssociations\.zip\shell\Archiver\shell\)";
    const std::string quoted_exe = R"(@="\"C:\\Apps\\archiver.exe\" )";
    const std::pair<const char*, const char*> archive_verbs[] = {
        {"10_open", "--open"},
        {"20_extract_files", "--extract-to"},
        {"30_extract_here", "--shell-extract-here"},
        {"40_extract_folder", "--shell-extract"},
        {"50_test", "--shell-test"},
        {"60_add", "--compress"},
        {"70_add_zip", "--shell-compress"},
    };
    for (const auto& [key, flag] : archive_verbs) {
        SCOPED_TRACE(key);
        const auto section = reg.find(zip_menu + key + R"(\command])");
        ASSERT_NE(section, std::string::npos);
        const auto end = reg.find("\r\n\r\n", section);
        const auto block = reg.substr(section, end == std::string::npos ? end : end - section);
        EXPECT_NE(block.find(quoted_exe + flag + R"( \"%1\"")"), std::string::npos) << block;
    }
    EXPECT_TRUE(has(R"(\shell\Archiver\shell\80_hash\shell\10_crc32\command])"));
    EXPECT_TRUE(has(R"("MUIVerb"="CRC / SHA")"));
    EXPECT_TRUE(has(R"(--shell-hash crc32 \"%1\")"));
    EXPECT_TRUE(has(R"(--shell-hash sha256 \"%1\")"));
    // Plain files never get the extract verbs.
    EXPECT_FALSE(has(R"(Classes\*\shell\Archiver\shell\30_extract_here)"));

    // The v1.2 flat verbs are gone from the new registration.
    EXPECT_FALSE(has("Archiver.Compress"));
    EXPECT_FALSE(has("Archiver.Extract"));

    // Without icon resources every verb uses the first EXE icon.
    EXPECT_FALSE(has(",-11"));
    EXPECT_TRUE(has(R"("Icon"="\"C:\\Apps\\archiver.exe\",0")"));
}

TEST(ShellRegistrationTest, MenuIconsUseNamedResourcesWhenPresent) {
    const std::string exe = R"(C:\Apps\archiver.exe)";
    const auto reg =
        archiver::shell::generate_windows_reg(exe, [](int id) { return id == 113 || id == 120; });
    EXPECT_NE(reg.find(R"(archiver.exe\",-113")"), std::string::npos);  // extract here
    EXPECT_NE(reg.find(R"(archiver.exe\",-120")"), std::string::npos);  // file type icon
    EXPECT_EQ(reg.find(",-114"), std::string::npos);  // a missing resource falls back to ,0
    EXPECT_NE(reg.find(R"(archiver.exe\",0")"), std::string::npos);
}

}  // namespace
