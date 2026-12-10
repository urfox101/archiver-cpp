#include "icon_pack.hpp"

#include "archiver/types.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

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
    for (std::size_t i = 0; i < archiver::gui::kOpticalPngSizes.size(); ++i) {
        for (const auto& variant : pack.png_variants[i]) {
            EXPECT_TRUE(archiver::gui::validate_png_icon(variant));
        }
    }
    std::string png = pack.pngs.front();
    ASSERT_GE(png.size(), 33U);
    for (std::size_t end = 0; end < 33; ++end) {
        EXPECT_FALSE(archiver::gui::validate_png_icon(std::string_view(png).substr(0, end))) << end;
    }

    // This preflight checks the PNG header. WIC still does the full decode.
    const std::array<std::uint32_t, 8> sides{0, 1, 16, 20, 24, 512, 513, 0xFFFFFFFF};
    const auto write_dimension = [&](std::size_t offset, std::uint32_t side) {
        for (unsigned byte = 0; byte < 4; ++byte) {
            png[offset + byte] = static_cast<char>((side >> (24 - byte * 8)) & 0xFF);
        }
    };
    for (const auto width : sides) {
        for (const auto height : sides) {
            SCOPED_TRACE(std::to_string(width) + "x" + std::to_string(height));
            write_dimension(16, width);
            write_dimension(20, height);
            EXPECT_EQ(archiver::gui::validate_png_icon(png),
                      width == height && width >= 1 && width <= 512);
        }
    }
}

TEST_F(IconPackPngTest, ExportsAndReloadsMixedIconSlots) {
    auto pack = archiver::gui::load_icon_pack_from_dir(kBundledPack);
    const auto catalog = archiver::gui::icon_catalog();
    for (std::size_t slot = 0; slot < catalog.size(); ++slot) {
        if (slot % 2 == 1) pack.pngs[slot].clear();
        for (std::size_t i = 0; i < pack.png_variants.size(); ++i) {
            if ((slot + i) % 3 == 1) pack.png_variants[i][slot].clear();
        }
    }
    archiver::gui::export_icon_pack(pack, directory_);

    const auto reloaded = archiver::gui::load_icon_pack_from_dir(directory_);
    EXPECT_EQ(reloaded.name, pack.name);
    EXPECT_EQ(reloaded.svgs, pack.svgs);
    EXPECT_EQ(reloaded.pngs, pack.pngs);
    EXPECT_EQ(reloaded.png_variants, pack.png_variants);
    for (std::size_t slot = 0; slot < catalog.size(); ++slot) {
        const std::string key(catalog[slot].key);
        EXPECT_EQ(fs::exists(directory_ / (key + ".png")), !pack.pngs[slot].empty()) << key;
        for (std::size_t i = 0; i < pack.png_variants.size(); ++i) {
            const auto name = key + "." + std::to_string(archiver::gui::kOpticalPngSizes[i]) + ".png";
            EXPECT_EQ(fs::exists(directory_ / name), !pack.png_variants[i][slot].empty()) << name;
        }
    }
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

TEST_F(IconPackPngTest, VariantsRequireTheirDeclaredResolution) {
    const auto pack = archiver::gui::load_icon_pack_from_dir(kBundledPack);
    archiver::gui::export_icon_pack(pack, directory_);

    constexpr auto add = static_cast<std::size_t>(archiver::gui::IconId::Add);
    const auto& sizes = archiver::gui::kOpticalPngSizes;
    for (std::size_t expected = 0; expected < sizes.size(); ++expected) {
        for (std::size_t actual = 0; actual < sizes.size(); ++actual) {
            SCOPED_TRACE(std::to_string(sizes[expected]) + "/" + std::to_string(sizes[actual]));
            {
                std::ofstream manifest(directory_ / "pack.json");
                ASSERT_TRUE(manifest);
                manifest << "{\"png_variants\":{\"" << sizes[expected]
                         << "\":{\"add\":\"add." << sizes[actual] << ".png\"}}}";
            }
            if (expected == actual) {
                const auto reloaded = archiver::gui::load_icon_pack_from_dir(directory_);
                EXPECT_EQ(reloaded.png_variants[expected][add], pack.png_variants[actual][add]);
            } else {
                EXPECT_THROW((void)archiver::gui::load_icon_pack_from_dir(directory_),
                             archiver::ArchiverError);
            }
        }
    }
}

}  // namespace
