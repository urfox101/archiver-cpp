#pragma once

#include "archiver/types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <istream>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace archiver::tar {

enum class LinkProbe {
    Missing,  // nothing exists at the path
    Plain,    // exists and does not redirect (file, directory, cloud placeholder)
    Link,     // symlink, junction or another name-surrogate reparse point
};

// Classifies `p` without following it.
[[nodiscard]] LinkProbe probe_link(const std::filesystem::path& p) noexcept;

// Sanitizes an in-archive relative path so it cannot escape dest_dir (Zip-Slip protection).
// Lexically rejects empty names, NUL bytes, absolute paths, drive letters (C:), ".."
// components and any component containing ':'. Backslashes count as separators; empty
// and "." components are dropped. It also rejects a name whose already-existing prefix
// below dest_dir is a symlink or junction, because writing through it would leave
// dest_dir. dest_dir itself is trusted and not probed.
[[nodiscard]] std::optional<std::filesystem::path> safe_join(
    const std::filesystem::path& dest_dir,
    std::string_view raw_entry_name);

struct TarHeader {
    std::string name{};
    std::uint64_t size{0};
    std::int64_t mtime{0};
    std::uint32_t mode{0644};
    bool is_dir{false};
};

class TarWriter final {
public:
    explicit TarWriter(std::ostream& out) noexcept : out_(out) {}

    void write_dir(std::string_view name, std::int64_t mtime = 0, std::uint32_t mode = 0755);
    void write_file(
        std::string_view name,
        std::span<const std::uint8_t> data,
        std::int64_t mtime = 0,
        std::uint32_t mode = 0644);
    void write_file_stream(
        std::string_view name,
        std::istream& data_in,
        std::uint64_t size,
        std::int64_t mtime = 0,
        std::uint32_t mode = 0644);
    void finish();

private:
    void write_pax_header(std::string_view name, std::uint64_t size, std::int64_t mtime);
    void write_ustar_block(
        std::string_view name,
        char typeflag,
        std::uint64_t size,
        std::int64_t mtime,
        std::uint32_t mode);

    std::ostream& out_;
    bool finished_{false};
};

// Iterates all USTAR + PAX entries in `in`.
// Callback receives (header, read_payload_fn). If callback returns false, iteration stops.
using TarEntryCallback = std::function<bool(
    const TarHeader& header,
    const std::function<void(const std::function<void(std::span<const std::uint8_t>)>&)>& read_data)>;

void read_tar_stream(std::istream& in, const TarEntryCallback& on_entry, const Progress& p);

}  // namespace archiver::tar
