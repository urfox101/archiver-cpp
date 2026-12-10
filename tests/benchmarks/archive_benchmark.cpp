#include "archiver/archive_ops.hpp"
#include "gui_model.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

void print_result(Clock::duration elapsed, std::size_t count, std::uint64_t checksum) {
    std::cout << std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() << ' '
              << count << ' ' << checksum << '\n';
}

void mix(std::uint64_t& checksum, std::string_view name) {
    for (const unsigned char ch : name) {
        checksum = (checksum ^ ch) * 1099511628211ULL;
    }
    checksum *= 1099511628211ULL;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    const std::string_view input = argv[2];
    const std::string_view mode = argv[1];
    if (mode == "tree" || mode == "deep-tree") {
        std::size_t count{};
        const auto [end, err] = std::from_chars(input.data(), input.data() + input.size(), count);
        if (err != std::errc{} || end != input.data() + input.size() || count == 0) return 2;
        constexpr std::size_t depth = 128;
        std::string prefix;
        if (mode == "deep-tree") {
            for (std::size_t i = 0; i < depth; ++i) prefix += "nested/";
        }
        std::vector<archiver::Entry> entries;
        entries.reserve(count);
        for (std::size_t i = count; i > 0; --i) {
            archiver::Entry entry;
            entry.name = prefix.empty() ? "folder-" + std::to_string(i) + "/sample.txt"
                                        : prefix + std::to_string(i) + ".txt";
            entries.push_back(std::move(entry));
        }
        const auto start = Clock::now();
        const auto tree = archiver::gui::build_archive_tree("fixture", entries);
        const auto elapsed = Clock::now() - start;
        std::uint64_t checksum = 14695981039346656037ULL;
        std::size_t folders = 0;
        if (prefix.empty()) {
            for (const auto& child : tree.children) mix(checksum, child.rel_path);
            folders = tree.children.size();
        } else {
            for (auto node = &tree; !node->children.empty(); node = &node->children.front()) {
                if (node->children.size() != 1) return 1;
                mix(checksum, node->children.front().rel_path);
                ++folders;
            }
        }
        if (folders != (prefix.empty() ? count : depth)) return 1;
        print_result(elapsed, folders, checksum);
    } else if (mode == "zip") {
        const auto start = Clock::now();
        const auto entries = archiver::list(archiver::utf8_to_path(input));
        const auto elapsed = Clock::now() - start;
        std::uint64_t checksum = 14695981039346656037ULL;
        for (const auto& entry : entries) {
            mix(checksum, entry.name);
            checksum ^= entry.size;
            checksum ^= entry.crc32.value_or(0);
        }
        print_result(elapsed, entries.size(), checksum);
    } else if (mode == "folder" || mode == "flat" || mode == "filter" || mode == "summary") {
        // GUI file list at `count` entries: 100 folders of files with mixed extensions.
        std::size_t count{};
        const auto [end, err] = std::from_chars(input.data(), input.data() + input.size(), count);
        if (err != std::errc{} || end != input.data() + input.size() || count == 0) return 2;
        static constexpr std::array<std::string_view, 6> kExts = {".txt", ".png", ".zip", ".cpp", ".bin", ".JPG"};
        std::vector<archiver::Entry> entries;
        entries.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            archiver::Entry entry;
            const bool top = mode != "folder" || i % 10 != 0;
            entry.name = (top ? std::string{} : "dir-" + std::to_string(i % 100) + "/") + "file-" +
                         std::to_string((i * 7919) % count) + std::string(kExts[i % kExts.size()]);
            entry.size = (i * 2654435761ULL) % 1000003ULL;
            entry.compressed = entry.size / 2;
            entry.crc32 = static_cast<std::uint32_t>(i * 2246822519ULL);
            entry.modified = "2026-12-11 01:" + std::to_string(10 + i % 50);
            entries.push_back(std::move(entry));
        }
        std::uint64_t checksum = 14695981039346656037ULL;
        std::size_t rows_count = 0;
        const auto start = Clock::now();
        if (mode == "summary") {
            const auto stats = archiver::gui::compute_archive_summary(entries);
            rows_count = stats.file_count;
            checksum ^= stats.total_size;
        } else {
            const auto rows = archiver::gui::list_archive_folder(
                entries, "", mode == "flat", mode == "filter" ? "*.txt;*.jpg" : "",
                mode == "flat" ? archiver::gui::SortColumn::Size : archiver::gui::SortColumn::Name, true);
            rows_count = rows.size();
            for (const auto& row : rows) mix(checksum, row.full_path);
        }
        const auto elapsed = Clock::now() - start;
        print_result(elapsed, rows_count, checksum);
    } else {
        return 2;
    }
}
