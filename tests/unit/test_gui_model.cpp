#include <gtest/gtest.h>

#include "archiver/types.hpp"
#include "archiver/utils.hpp"
#include "gui_model.hpp"
#include "icon_pack.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

using archiver::Entry;
using archiver::gui::ArchiveTreeNode;
using archiver::gui::DisplayRow;
using archiver::gui::IconId;
using archiver::gui::IconPack;
using archiver::gui::SortColumn;
using archiver::gui::SummaryStats;

class GuiModelWorkspace : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> seq{0};
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        root_ = fs::temp_directory_path() /
                ("archiver_gui_model_test_" + std::string(info->name()) + "_" +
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

std::vector<Entry> make_sample_entries() {
    std::vector<Entry> out;
    out.push_back(Entry{"docs/", 0, std::nullopt, "2025-01-10 09:00", true, std::nullopt, false});
    out.push_back(Entry{"docs/readme.txt", 1000, 400, "2025-01-12 10:30", false, 0x11111111U, false});
    out.push_back(Entry{"docs/guide/intro.md", 2000, 1000, "2025-01-11 08:15", false, 0x33333333U, false});
    out.push_back(Entry{"src/main.cpp", 500, 250, "2025-01-14 14:20", false, 0x22222222U, true});
    out.push_back(Entry{"images/photo.png", 4000, 3800, "2025-01-09 18:45", false, 0x44444444U, false});
    out.push_back(Entry{"alpha.bin", 300, 150, "2025-01-15 12:00", false, 0x0A0B0C0DU, false});
    out.push_back(Entry{"zeta.zip", 100, 90, "2025-01-08 07:00", false, 0xFFFFFFFFU, false});
    return out;
}

void write_file_str(const fs::path& p, const std::string& content) {
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.good());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    ASSERT_TRUE(ofs.good());
}

TEST(GuiModelTest, ParentArchiveDirNormalization) {
    EXPECT_EQ(archiver::gui::parent_archive_dir(""), "");
    EXPECT_EQ(archiver::gui::parent_archive_dir("/"), "");
    EXPECT_EQ(archiver::gui::parent_archive_dir("docs"), "");
    EXPECT_EQ(archiver::gui::parent_archive_dir("docs/"), "");
    EXPECT_EQ(archiver::gui::parent_archive_dir("docs/guide"), "docs");
    EXPECT_EQ(archiver::gui::parent_archive_dir("./docs/guide/sub/"), "docs/guide");
    EXPECT_EQ(archiver::gui::parent_archive_dir("a\\b\\c\\"), "a/b");
}

TEST(GuiModelTest, BuildArchiveTreeCreatesAndSortsImplicitAndExplicitFolders) {
    const auto entries = make_sample_entries();
    const ArchiveTreeNode tree = archiver::gui::build_archive_tree("sample.zip", entries);
    EXPECT_EQ(tree.name, "sample.zip");
    EXPECT_EQ(tree.rel_path, "");
    ASSERT_EQ(tree.children.size(), 3U);
    EXPECT_EQ(tree.children[0].name, "docs");
    EXPECT_EQ(tree.children[0].rel_path, "docs");
    EXPECT_EQ(tree.children[1].name, "images");
    EXPECT_EQ(tree.children[1].rel_path, "images");
    EXPECT_EQ(tree.children[2].name, "src");
    EXPECT_EQ(tree.children[2].rel_path, "src");

    ASSERT_EQ(tree.children[0].children.size(), 1U);
    EXPECT_EQ(tree.children[0].children[0].name, "guide");
    EXPECT_EQ(tree.children[0].children[0].rel_path, "docs/guide");
}

TEST(GuiModelTest, BuildArchiveTreePreservesExactPrefixesAndOrder) {
    std::vector<Entry> entries = {Entry{"readme.txt"}, Entry{"/"}, Entry{".."}};
    std::set<std::string> expected;
    for (const std::string group : {"data", "Data", "DATA", "images"}) {
        expected.insert(group);
        for (int i = 0; i < 12; ++i) {
            const std::string child = "item" + std::to_string(i);
            const std::string path = group + "/" + child;
            entries.push_back(Entry{"./" + group + "\\./" + child + "/payload.txt"});
            entries.push_back(Entry{.name = path + "/", .is_dir = true});
            entries.push_back(Entry{"/" + path + "//nested/content.txt"});
            expected.insert(path);
            expected.insert(path + "/nested");
        }
    }

    const auto sort_key = [](std::string name) {
        std::string folded = name;
        for (auto& ch : folded) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        return std::pair{std::move(folded), std::move(name)};
    };
    std::mt19937 random(1729);
    for (int trial = 0; trial < 12; ++trial) {
        std::shuffle(entries.begin(), entries.end(), random);
        const auto tree = archiver::gui::build_archive_tree("generated.zip", entries);
        EXPECT_EQ(tree.name, "generated.zip");
        EXPECT_TRUE(tree.rel_path.empty());
        std::set<std::string> paths;
        std::vector<const ArchiveTreeNode*> pending{&tree};
        while (!pending.empty()) {
            const auto* parent = pending.back();
            pending.pop_back();
            EXPECT_TRUE(std::ranges::is_sorted(parent->children, {}, [&](const auto& child) {
                return sort_key(child.name);
            }));
            for (const auto& child : parent->children) {
                const auto prefix = parent->rel_path.empty() ? "" : parent->rel_path + "/";
                EXPECT_EQ(child.rel_path, prefix + child.name);
                EXPECT_TRUE(paths.insert(child.rel_path).second);
                pending.push_back(&child);
            }
        }
        EXPECT_EQ(paths, expected);
    }
}

TEST(GuiModelTest, ListArchiveFolderHierarchyFlatFilterAndAllSortColumns) {
    const auto entries = make_sample_entries();

    // Root hierarchical view: 3 dirs (docs, images, src) + 2 files (alpha.bin, zeta.zip), no '..'
    const auto root_rows = archiver::gui::list_archive_folder(
        entries, "", false, "", SortColumn::Name, true);
    ASSERT_EQ(root_rows.size(), 5U);
    EXPECT_FALSE(root_rows[0].is_parent_link);
    EXPECT_TRUE(root_rows[0].is_dir);
    EXPECT_EQ(root_rows[0].display_name, "docs");
    EXPECT_EQ(root_rows[1].display_name, "images");
    EXPECT_EQ(root_rows[2].display_name, "src");
    EXPECT_FALSE(root_rows[3].is_dir);
    EXPECT_EQ(root_rows[3].display_name, "alpha.bin");
    EXPECT_EQ(root_rows[4].display_name, "zeta.zip");
    EXPECT_TRUE(root_rows[4].is_archive);

    // Subfolder hierarchical view: '..' pinned first, then 'guide' dir, then 'readme.txt'
    const auto docs_rows_desc = archiver::gui::list_archive_folder(
        entries, "docs/", false, "", SortColumn::Name, false);
    ASSERT_EQ(docs_rows_desc.size(), 3U);
    EXPECT_TRUE(docs_rows_desc[0].is_parent_link);
    EXPECT_EQ(docs_rows_desc[0].display_name, "..");
    EXPECT_EQ(docs_rows_desc[0].full_path, "");
    EXPECT_TRUE(docs_rows_desc[1].is_dir);
    EXPECT_EQ(docs_rows_desc[1].display_name, "guide");
    EXPECT_FALSE(docs_rows_desc[2].is_dir);
    EXPECT_EQ(docs_rows_desc[2].display_name, "readme.txt");

    // Deeper subfolder '..' points back to 'docs'
    const auto guide_rows = archiver::gui::list_archive_folder(
        entries, "docs/guide", false, "", SortColumn::Name, true);
    ASSERT_EQ(guide_rows.size(), 2U);
    EXPECT_TRUE(guide_rows[0].is_parent_link);
    EXPECT_EQ(guide_rows[0].full_path, "docs");
    EXPECT_EQ(guide_rows[1].display_name, "intro.md");

    // Flat view: no '..', no directories, all 6 files
    const auto flat_rows = archiver::gui::list_archive_folder(
        entries, "", true, "", SortColumn::Name, true);
    ASSERT_EQ(flat_rows.size(), 6U);
    for (const auto& r : flat_rows) {
        EXPECT_FALSE(r.is_parent_link);
        EXPECT_FALSE(r.is_dir);
    }

    // Filter mask preserves '..' and applies archiver::select_matches
    const auto filtered_docs = archiver::gui::list_archive_folder(
        entries, "docs", false, "*.txt", SortColumn::Name, true);
    ASSERT_EQ(filtered_docs.size(), 2U);
    EXPECT_TRUE(filtered_docs[0].is_parent_link);
    EXPECT_EQ(filtered_docs[1].display_name, "readme.txt");

    const auto filtered_flat = archiver::gui::list_archive_folder(
        entries, "", true, "*.cpp;*.png", SortColumn::Size, true);
    ASSERT_EQ(filtered_flat.size(), 2U);
    EXPECT_EQ(filtered_flat[0].full_path, "src/main.cpp");
    EXPECT_EQ(filtered_flat[1].full_path, "images/photo.png");

    // Verify all 7 sort columns asc/desc on flat list while pinning dirs first on root list
    struct SortCheck {
        SortColumn col;
        std::string min_first_path;
        std::string max_first_path;
    };
    const std::vector<SortCheck> checks = {
        {SortColumn::Name, "alpha.bin", "zeta.zip"},
        {SortColumn::Size, "zeta.zip", "images/photo.png"},
        {SortColumn::Packed, "zeta.zip", "images/photo.png"},
        {SortColumn::Type, "zeta.zip", "alpha.bin"},
        {SortColumn::Modified, "zeta.zip", "alpha.bin"},
        {SortColumn::Ratio, "docs/readme.txt", "images/photo.png"},
        {SortColumn::Crc32, "alpha.bin", "zeta.zip"},
    };
    for (const auto& chk : checks) {
        const auto asc = archiver::gui::list_archive_folder(entries, "", true, "", chk.col, true);
        ASSERT_EQ(asc.size(), 6U);
        EXPECT_EQ(asc.front().full_path, chk.min_first_path);

        const auto desc = archiver::gui::list_archive_folder(entries, "", true, "", chk.col, false);
        ASSERT_EQ(desc.size(), 6U);
        EXPECT_EQ(desc.front().full_path, chk.max_first_path);

        // Even when sorting descending by any column, dirs remain pinned before files.
        const auto root_desc = archiver::gui::list_archive_folder(entries, "", false, "", chk.col, false);
        ASSERT_EQ(root_desc.size(), 5U);
        EXPECT_TRUE(root_desc[0].is_dir);
        EXPECT_TRUE(root_desc[1].is_dir);
        EXPECT_TRUE(root_desc[2].is_dir);
        EXPECT_FALSE(root_desc[3].is_dir);
        EXPECT_FALSE(root_desc[4].is_dir);
    }
}

TEST_F(GuiModelWorkspace, ListFilesystemFolderListsSortsAndFilters) {
    const fs::path sub = root_ / "sub";
    write_file_str(sub / "notes.txt", "hello");
    write_file_str(sub / "photo.png", "1234567890");
    write_file_str(sub / "bundle.zip", "PK");
    ASSERT_TRUE(fs::create_directories(sub / "nested"));

    const auto rows = archiver::gui::list_filesystem_folder(
        sub, "", SortColumn::Size, false);
    ASSERT_EQ(rows.size(), 5U);
    EXPECT_TRUE(rows[0].is_parent_link);
    EXPECT_EQ(rows[0].display_name, "..");
    EXPECT_EQ(archiver::utf8_to_path(rows[0].full_path), root_);

    EXPECT_TRUE(rows[1].is_dir);
    EXPECT_EQ(rows[1].display_name, "nested");
    EXPECT_EQ(rows[1].icon, IconId::FolderClosed);

    // Remaining files sorted descending by Size: photo.png (10), notes.txt (5), bundle.zip (2)
    EXPECT_EQ(rows[2].display_name, "photo.png");
    EXPECT_EQ(rows[2].icon, IconId::FileImage);
    EXPECT_EQ(rows[3].display_name, "notes.txt");
    EXPECT_EQ(rows[3].icon, IconId::FileText);
    EXPECT_EQ(rows[4].display_name, "bundle.zip");
    EXPECT_TRUE(rows[4].is_archive);
    EXPECT_EQ(rows[4].icon, IconId::Archive);

    const auto filtered = archiver::gui::list_filesystem_folder(
        sub, "*.txt", SortColumn::Name, true);
    ASSERT_EQ(filtered.size(), 2U);
    EXPECT_TRUE(filtered[0].is_parent_link);
    EXPECT_EQ(filtered[1].display_name, "notes.txt");
}

TEST(GuiModelTest, SummaryStatsRatioAndClassification) {
    const auto entries = make_sample_entries();
    const SummaryStats all = archiver::gui::compute_archive_summary(entries);
    EXPECT_EQ(all.dir_count, 1U);
    EXPECT_EQ(all.file_count, 6U);
    EXPECT_EQ(all.total_size, 7900U);
    EXPECT_EQ(all.total_packed, 5690U);
    EXPECT_EQ(all.overall_ratio_percent, 72);

    const auto rows = archiver::gui::list_archive_folder(
        entries, "docs", false, "", SortColumn::Name, true);
    // rows: [0]='..', [1]='guide' (dir), [2]='readme.txt' (1000/400)
    const std::vector<std::size_t> selected = {0, 1, 2, 999};
    const SummaryStats sel = archiver::gui::compute_rows_summary(rows, selected);
    EXPECT_EQ(sel.dir_count, 1U);
    EXPECT_EQ(sel.file_count, 1U);
    EXPECT_EQ(sel.total_size, 1000U);
    EXPECT_EQ(sel.total_packed, 400U);
    EXPECT_EQ(sel.overall_ratio_percent, 40);

    const SummaryStats empty_sel = archiver::gui::compute_rows_summary(rows, {});
    EXPECT_EQ(empty_sel.file_count, 0U);
    EXPECT_EQ(empty_sel.dir_count, 0U);
    EXPECT_EQ(empty_sel.total_size, 0U);

    EXPECT_EQ(archiver::gui::format_ratio_percent(100, std::nullopt), "");
    EXPECT_EQ(archiver::gui::format_ratio_percent(100, 50), "50%");
    EXPECT_EQ(archiver::gui::format_ratio_percent(100, 0), "0%");
    EXPECT_EQ(archiver::gui::format_ratio_percent(0, 0), "0%");

    EXPECT_EQ(archiver::gui::classify_file_icon("folder", true), IconId::FolderClosed);
    EXPECT_EQ(archiver::gui::classify_file_icon("a.ZIP", false), IconId::Archive);
    EXPECT_EQ(archiver::gui::classify_file_icon("a.tar.gz", false), IconId::Archive);
    EXPECT_EQ(archiver::gui::classify_file_icon("notes.TXT", false), IconId::FileText);
    EXPECT_EQ(archiver::gui::classify_file_icon("dir/main.CPP", false), IconId::FileText);
    EXPECT_EQ(archiver::gui::classify_file_icon("pic.PNG", false), IconId::FileImage);
    EXPECT_EQ(archiver::gui::classify_file_icon("vec.svg", false), IconId::FileImage);
    EXPECT_EQ(archiver::gui::classify_file_icon("data.bin", false), IconId::FileGeneric);

    EXPECT_EQ(archiver::gui::classify_file_type_label("d", true), "檔案資料夾");
    EXPECT_EQ(archiver::gui::classify_file_type_label("a.zip", false), "ZIP 壓縮檔");
    EXPECT_EQ(archiver::gui::classify_file_type_label("a.txt", false), "文字檔案");
    EXPECT_EQ(archiver::gui::classify_file_type_label("a.png", false), "圖片檔案");
    EXPECT_EQ(archiver::gui::classify_file_type_label("a.bin", false), "檔案");
}

TEST(IconPackTest, CatalogMatchesOrderAndValidateSvgDocument) {
    const auto catalog = archiver::gui::icon_catalog();
    ASSERT_EQ(catalog.size(), 23U);

    std::set<std::string_view> keys;
    std::set<std::string_view> filenames;
    for (std::size_t i = 0; i < catalog.size(); ++i) {
        EXPECT_EQ(static_cast<std::size_t>(catalog[i].id), i);
        EXPECT_EQ(catalog[i].resource_id, 201 + static_cast<int>(i));
        EXPECT_TRUE(keys.insert(catalog[i].key).second);
        EXPECT_TRUE(filenames.insert(catalog[i].filename).second);
        EXPECT_EQ(archiver::gui::icon_spec(catalog[i].id).key, catalog[i].key);
    }
    EXPECT_EQ(catalog[0].key, "app");
    EXPECT_EQ(catalog[22].key, "favorites");

    EXPECT_TRUE(archiver::gui::validate_svg_document(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 48 48\"><rect width=\"10\" height=\"10\"/></svg>"));
    EXPECT_TRUE(archiver::gui::validate_svg_document(
        "<?xml version=\"1.0\"?><!-- ok --><svg viewBox=\"0 0 16 16\"/>"));

    EXPECT_FALSE(archiver::gui::validate_svg_document(""));
    EXPECT_FALSE(archiver::gui::validate_svg_document("<html><body></body></html>"));
    EXPECT_FALSE(archiver::gui::validate_svg_document("<svg viewBox=\"0 0 16 16\">"));
    EXPECT_FALSE(archiver::gui::validate_svg_document("<svg></svg"));
    EXPECT_FALSE(archiver::gui::validate_svg_document(std::string(1024U * 1024U, ' ')));
}

TEST_F(GuiModelWorkspace, LoadDiscoverAndExportIconPack) {
    const fs::path themes = root_ / "themes";
    const fs::path custom_dir = themes / "custom_pack";
    const fs::path empty_dir = themes / "not_a_pack";
    ASSERT_TRUE(fs::create_directories(custom_dir));
    ASSERT_TRUE(fs::create_directories(empty_dir));
    write_file_str(empty_dir / "notes.txt", "ignored");

    IconPack src_pack{};
    src_pack.name = "Custom Test Pack";
    src_pack.version = "2.1.0";
    src_pack.description = "Synthetic test theme";
    const auto catalog = archiver::gui::icon_catalog();
    for (std::size_t i = 0; i < catalog.size(); ++i) {
        src_pack.svgs[i] =
            "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 48 48\">"
            "<circle cx=\"24\" cy=\"24\" r=\"" +
            std::to_string(6 + (i % 10)) + "\"/></svg>";
    }

    archiver::gui::export_icon_pack(src_pack, custom_dir);

    const auto discovered = archiver::gui::discover_icon_packs(themes);
    ASSERT_EQ(discovered.size(), 1U);
    EXPECT_EQ(discovered[0], custom_dir);

    const IconPack loaded = archiver::gui::load_icon_pack_from_dir(custom_dir);
    EXPECT_EQ(loaded.name, "Custom Test Pack");
    EXPECT_EQ(loaded.version, "2.1.0");
    EXPECT_EQ(loaded.description, "Synthetic test theme");
    EXPECT_EQ(loaded.svgs, src_pack.svgs);

    // Removing one SVG triggers ArchiverError on load
    std::error_code ec;
    fs::remove(custom_dir / "lock.svg", ec);
    EXPECT_THROW((void)archiver::gui::load_icon_pack_from_dir(custom_dir), archiver::ArchiverError);

    // Traversal in pack.json is rejected
    write_file_str(custom_dir / "lock.svg", src_pack.svgs[0]);
    write_file_str(custom_dir / "pack.json", "{\"icons\":{\"lock\":\"../escape.svg\"}}");
    EXPECT_THROW((void)archiver::gui::load_icon_pack_from_dir(custom_dir), archiver::ArchiverError);
}

#ifdef ARCHIVER_SOURCE_DIR
TEST(IconPackTest, LoadsBundledDefaultIconPackFromSourceTree) {
    const fs::path default_dir = fs::path(ARCHIVER_SOURCE_DIR) / "assets" / "icons" / "default";
    const IconPack pack = archiver::gui::load_icon_pack_from_dir(default_dir);
    EXPECT_FALSE(pack.name.empty());
    for (const auto& svg : pack.svgs) {
        EXPECT_TRUE(archiver::gui::validate_svg_document(svg));
    }
}
#endif

}  // namespace
