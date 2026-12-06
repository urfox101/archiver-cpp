#include "icon_pack.hpp"

#include "archiver/types.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

namespace fs = std::filesystem;

const fs::path kBundledPack = fs::path(ARCHIVER_SOURCE_DIR) / "assets" / "icons" / "default";

class IconPackPngTest : public testing::Test {
protected:
    void SetUp() override {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto candidate = fs::temp_directory_path() / ("archiver-icon-pack-" + std::to_string(tick));
        ASSERT_TRUE(fs::create_directory(candidate));
        directory_ = candidate;
    }

    void TearDown() override {
        if (!directory_.empty()) {
            std::error_code error;
            fs::remove_all(directory_, error);
        }
    }

    fs::path directory_;
};

TEST(IconPackTest, ValidatesBundledPngSlotsAndBoundsDimensions) {
    const auto pack = archiver::gui::load_icon_pack_from_dir(kBundledPack);
    for (const auto& png : pack.pngs) {
        EXPECT_TRUE(archiver::gui::validate_png_icon(png));
    }
    std::string png = pack.pngs.front();
    ASSERT_GE(png.size(), 33U);
    EXPECT_FALSE(archiver::gui::validate_png_icon(png.substr(0, 32)));
    png[16] = 1;
    png[20] = 1;
    EXPECT_FALSE(archiver::gui::validate_png_icon(png));
}

TEST_F(IconPackPngTest, ExportsAndReloadsMixedIconSlots) {
    auto pack = archiver::gui::load_icon_pack_from_dir(kBundledPack);
    pack.pngs[1].clear();
    archiver::gui::export_icon_pack(pack, directory_);

    const auto reloaded = archiver::gui::load_icon_pack_from_dir(directory_);
    EXPECT_EQ(reloaded.name, pack.name);
    EXPECT_EQ(reloaded.svgs, pack.svgs);
    EXPECT_EQ(reloaded.pngs, pack.pngs);
    EXPECT_FALSE(fs::exists(directory_ / "add.png"));
}

TEST_F(IconPackPngTest, RejectsMissingAndEscapingPngPaths) {
    const auto pack = archiver::gui::load_icon_pack_from_dir(kBundledPack);
    archiver::gui::export_icon_pack(pack, directory_);

    ASSERT_TRUE(fs::remove(directory_ / "add.png"));
    EXPECT_THROW((void)archiver::gui::load_icon_pack_from_dir(directory_), archiver::ArchiverError);

    std::ofstream manifest(directory_ / "pack.json");
    manifest << R"({"pngs":{"add":"../add.png"}})";
    manifest.close();
    EXPECT_THROW((void)archiver::gui::load_icon_pack_from_dir(directory_), archiver::ArchiverError);
}

}  // namespace
