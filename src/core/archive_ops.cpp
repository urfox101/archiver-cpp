#include "archiver/archive_ops.hpp"

#include "archiver/tar_codec.hpp"
#include "codecs.hpp"
#include "zip_codec.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace archiver {

namespace {

namespace fs = std::filesystem;

[[nodiscard]] Format detect_or_throw(const fs::path& p) {
    const auto fmt = detect_format(p);
    if (!fmt.has_value()) {
        throw ArchiverError::unsupported("unsupported archive format: " + path_to_utf8(p));
    }
    return *fmt;
}

[[nodiscard]] std::string single_inner_name(const fs::path& archive) {
    const std::string stem = archive_stem(archive);
    return stem.empty() ? "output" : stem;
}

[[nodiscard]] std::vector<std::uint8_t> read_file_bytes(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) throw ArchiverError::io("cannot open file: " + path_to_utf8(p));
    const auto sz = ifs.tellg();
    if (sz < 0) throw ArchiverError::io("cannot determine size: " + path_to_utf8(p));
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
    ifs.seekg(0);
    if (sz > 0) {
        ifs.read(reinterpret_cast<char*>(buf.data()), sz);
        if (!ifs) throw ArchiverError::io("failed reading file: " + path_to_utf8(p));
    }
    return buf;
}

void write_file_bytes_atomic(const fs::path& dst, std::span<const std::uint8_t> data) {
    const fs::path parent = dst.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        fs::create_directories(parent, ec);
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp =
        dst.parent_path() / utf8_to_path(".archiver-out-" + std::to_string(now) + ".tmp");
    auto cleanup = make_scope_guard([&]() noexcept {
        std::error_code ec;
        fs::remove(tmp, ec);
    });
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) throw ArchiverError::io("cannot create temp file: " + path_to_utf8(tmp));
        if (!data.empty()) {
            ofs.write(reinterpret_cast<const char*>(data.data()),
                      static_cast<std::streamsize>(data.size()));
        }
        ofs.flush();
        if (!ofs) throw ArchiverError::io("failed writing temp file: " + path_to_utf8(tmp));
    }
    std::error_code ec;
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(dst, ec);
        ec.clear();
        fs::rename(tmp, dst, ec);
        if (ec) throw ArchiverError::io("failed replacing output file: " + ec.message());
    }
    cleanup.dismiss();
}

// Read-only stream over bytes owned elsewhere: TAR parsing no longer copies the whole
// decompressed archive into a std::string and then into an istringstream.
class SpanStreamBuf final : public std::streambuf {
public:
    explicit SpanStreamBuf(std::span<const std::uint8_t> bytes) {
        char* p = const_cast<char*>(reinterpret_cast<const char*>(bytes.data()));
        setg(p, p, p + bytes.size());
    }

protected:
    pos_type seekoff(off_type off, std::ios_base::seekdir dir, std::ios_base::openmode which) override {
        if ((which & std::ios_base::in) == 0) return pos_type(off_type(-1));
        const off_type base = (dir == std::ios_base::beg)   ? 0
                              : (dir == std::ios_base::cur) ? gptr() - eback()
                                                            : egptr() - eback();
        const off_type target = base + off;
        if (target < 0 || target > egptr() - eback()) return pos_type(off_type(-1));
        setg(eback(), eback() + target, egptr());
        return pos_type(target);
    }
    pos_type seekpos(pos_type pos, std::ios_base::openmode which) override {
        return seekoff(off_type(pos), std::ios_base::beg, which);
    }
};

class SpanIStream final : public std::istream {
public:
    explicit SpanIStream(std::span<const std::uint8_t> bytes) : std::istream(nullptr), buf_(bytes) {
        rdbuf(&buf_);
    }

private:
    SpanStreamBuf buf_;
};

// Write-only stream that appends to a std::string, which is then taken without the
// copy std::ostringstream::str() makes.
class StringSinkBuf final : public std::streambuf {
public:
    [[nodiscard]] std::string take() { return std::move(out_); }

protected:
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
        out_.push_back(traits_type::to_char_type(ch));
        return ch;
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        out_.append(s, static_cast<std::size_t>(n));
        return n;
    }

private:
    std::string out_{};
};

class StringSink final : public std::ostream {
public:
    StringSink() : std::ostream(nullptr) { rdbuf(&buf_); }
    [[nodiscard]] std::string take() { return buf_.take(); }

private:
    StringSinkBuf buf_;
};

[[nodiscard]] std::span<const std::uint8_t> bytes_of(const std::string& s) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

// A TAR archive's uncompressed bytes. Plain .tar files are used as read, without the
// extra copy decompress_stream(Format::Tar, ...) makes.
struct TarBytes {
    std::vector<std::uint8_t> raw{};
    std::vector<std::uint8_t> plain{};
    bool plain_is_raw{false};

    [[nodiscard]] std::span<const std::uint8_t> view() const noexcept {
        return plain_is_raw ? std::span<const std::uint8_t>(raw) : std::span<const std::uint8_t>(plain);
    }
};

[[nodiscard]] TarBytes load_tar(const fs::path& archive, Format fmt);

[[nodiscard]] bool is_tar_family(Format f) noexcept {
    return f == Format::Tar || f == Format::TarGz || f == Format::TarBz2 || f == Format::TarZst;
}

[[nodiscard]] bool is_single_supported(Format f) noexcept {
    return f == Format::Gz || f == Format::Bz2 || f == Format::Zst;
}

[[nodiscard]] bool is_selected(
    const std::optional<std::vector<std::string>>& selected,
    std::string_view name) {
    if (!selected.has_value()) return true;
    const std::string n = norm_entry_name(name);
    for (const auto& s : *selected) {
        const std::string sn = norm_entry_name(s);
        if (n == sn || n.starts_with(sn + "/")) return true;
    }
    return false;
}

[[nodiscard]] std::string build_tar_bytes(
    std::span<const fs::path> inputs,
    std::string_view prefix,
    const Progress& progress) {
    StringSink oss;
    tar::TarWriter writer(oss);
    const std::string clean_prefix = norm_entry_name(prefix);
    auto join_arc = [&](const std::string& rel) {
        return clean_prefix.empty() ? rel : (clean_prefix + "/" + rel);
    };

    const auto now = static_cast<std::int64_t>(std::time(nullptr));
    for (const auto& inp : inputs) {
        progress.check_cancelled();
        if (!fs::exists(inp)) {
            throw ArchiverError::not_found("input path does not exist: " + path_to_utf8(inp));
        }
        const std::string base = path_to_utf8(inp.filename());
        if (fs::is_directory(inp)) {
            writer.write_dir(join_arc(base), now);
            std::vector<fastfs::WalkEntry> tree;
            if (fastfs::walk_tree(inp, tree)) {
                // Same entries and order as the loop below, without a stat and a
                // canonicalising fs::relative call per entry.
                for (const auto& w : tree) {
                    progress.check_cancelled();
                    const std::string arc = join_arc(base + "/" + norm_entry_name(path_to_utf8(w.rel)));
                    if (w.is_dir) {
                        writer.write_dir(arc, now);
                    } else {
                        const auto bytes = read_file_bytes(w.path);
                        writer.write_file(arc, bytes, now);
                    }
                }
                continue;
            }
            for (const auto& de : fs::recursive_directory_iterator(inp)) {
                progress.check_cancelled();
                const fs::path rel = fs::relative(de.path(), inp);
                const std::string arc = join_arc(base + "/" + norm_entry_name(path_to_utf8(rel)));
                if (de.is_directory()) {
                    writer.write_dir(arc, now);
                } else if (de.is_regular_file()) {
                    const auto bytes = read_file_bytes(de.path());
                    writer.write_file(arc, bytes, now);
                }
            }
        } else {
            const auto bytes = read_file_bytes(inp);
            writer.write_file(join_arc(base), bytes, now);
        }
    }
    writer.finish();
    return oss.take();
}

TarBytes load_tar(const fs::path& archive, Format fmt) {
    TarBytes t;
    t.raw = read_file_bytes(archive);
    if (fmt == Format::Tar) {
        t.plain_is_raw = true;
    } else {
        t.plain = codecs::decompress_stream(fmt, t.raw);
        std::vector<std::uint8_t>().swap(t.raw);
    }
    return t;
}

}  // namespace

unsigned int threads() noexcept {
    if (const char* env = std::getenv("ARCHIVER_THREADS")) {
        const long val = std::strtol(env, nullptr, 10);
        if (val > 0) return static_cast<unsigned int>(std::min<long>(val, 64));
    }
    const unsigned int hw = std::thread::hardware_concurrency();
    return std::clamp(hw == 0 ? 1U : hw, 1U, 64U);
}

std::optional<std::string> format_timestamp(std::int64_t unix_secs) {
    if (unix_secs <= 0) return std::nullopt;
    const auto t = static_cast<std::time_t>(unix_secs);
    std::tm tm_val{};
#if defined(_WIN32)
    if (localtime_s(&tm_val, &t) != 0) return std::nullopt;
#else
    if (localtime_r(&t, &tm_val) == nullptr) return std::nullopt;
#endif
    // Same text as std::put_time(&tm_val, "%Y-%m-%d %H:%M"), without building an
    // ostringstream and locale facet per call (about 15 us each on MinGW).
    char buf[32];
    const int len = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d",
                                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                                  tm_val.tm_hour, tm_val.tm_min);
    if (len <= 0 || static_cast<std::size_t>(len) >= sizeof(buf)) return std::nullopt;
    return std::string(buf, static_cast<std::size_t>(len));
}

fs::path suggest_output(std::span<const fs::path> inputs, Format fmt) {
    if (inputs.empty()) {
        return utf8_to_path("archive." + std::string(extension(fmt)));
    }
    const fs::path& first = inputs.front();
    const fs::path parent = first.parent_path();
    const std::string base = (inputs.size() == 1)
                                 ? path_to_utf8(first.filename())
                                 : (parent.filename().empty() ? "archive" : path_to_utf8(parent.filename()));
    return parent / utf8_to_path(base + "." + std::string(extension(fmt)));
}

std::vector<Entry> list(
    const fs::path& archive,
    const std::optional<std::string>& password) {
    const Format fmt = detect_or_throw(archive);
    if (fmt == Format::Zip) {
        return zip::zip_list(archive, password);
    }
    if (is_single_supported(fmt)) {
        const auto raw = read_file_bytes(archive);
        const auto plain = codecs::decompress_stream(fmt, raw);
        Entry e{};
        e.name = single_inner_name(archive);
        e.size = plain.size();
        e.compressed = raw.size();
        e.is_dir = false;
        return {std::move(e)};
    }
    if (is_tar_family(fmt)) {
        const auto tar_bytes = load_tar(archive, fmt);
        SpanIStream iss(tar_bytes.view());
        std::vector<Entry> entries;
        tar::read_tar_stream(
            iss,
            [&](const tar::TarHeader& h, const auto&) {
                Entry e{};
                e.name = h.name;
                e.size = h.size;
                e.is_dir = h.is_dir;
                e.modified = format_timestamp(h.mtime);
                entries.push_back(std::move(e));
                return true;
            },
            Progress::none());
        return entries;
    }
    throw ArchiverError::unsupported(std::string("format not natively supported in static build: ") +
                                     std::string(label(fmt)));
}

std::uint64_t test(
    const fs::path& archive,
    const std::optional<std::string>& password,
    const Progress& progress) {
    const Format fmt = detect_or_throw(archive);
    if (fmt == Format::Zip) {
        return zip::zip_test(archive, password, progress);
    }
    if (is_single_supported(fmt)) {
        progress.check_cancelled();
        const auto raw = read_file_bytes(archive);
        (void)codecs::decompress_stream(fmt, raw);
        return 1;
    }
    if (is_tar_family(fmt)) {
        progress.check_cancelled();
        const auto tar_bytes = load_tar(archive, fmt);
        SpanIStream iss(tar_bytes.view());
        std::uint64_t count = 0;
        tar::read_tar_stream(
            iss,
            [&](const tar::TarHeader& h, const auto& read_data) {
                if (!h.is_dir) {
                    read_data([](std::span<const std::uint8_t>) {});
                    ++count;
                }
                return true;
            },
            progress);
        return count;
    }
    throw ArchiverError::unsupported(std::string("format not natively supported in static build: ") +
                                     std::string(label(fmt)));
}

void extract(
    const fs::path& archive,
    const fs::path& dest,
    const std::optional<std::string>& password,
    const std::optional<std::vector<std::string>>& selected,
    const Progress& progress) {
    const Format fmt = detect_or_throw(archive);
    if (fmt == Format::Zip) {
        zip::zip_extract(archive, dest, password, selected, progress);
        return;
    }
    if (is_single_supported(fmt)) {
        progress.check_cancelled();
        const std::string inner = single_inner_name(archive);
        if (!is_selected(selected, inner)) return;
        const auto raw = read_file_bytes(archive);
        const auto plain = codecs::decompress_stream(fmt, raw);
        std::error_code ec;
        fs::create_directories(dest, ec);
        if (ec) throw ArchiverError::io("failed creating dest dir: " + ec.message());
        const auto target = tar::safe_join(dest, inner);
        if (!target.has_value()) {
            throw ArchiverError::format("unsafe output name: " + inner);
        }
        std::ofstream ofs(*target, std::ios::binary | std::ios::trunc);
        if (!ofs) throw ArchiverError::io("cannot write file: " + path_to_utf8(*target));
        if (!plain.empty()) {
            ofs.write(reinterpret_cast<const char*>(plain.data()),
                      static_cast<std::streamsize>(plain.size()));
        }
        ofs.flush();
        if (!ofs) throw ArchiverError::io("failed writing file: " + path_to_utf8(*target));
        return;
    }
    if (is_tar_family(fmt)) {
        progress.check_cancelled();
        const auto tar_bytes = load_tar(archive, fmt);
        std::error_code ec;
        fs::create_directories(dest, ec);
        if (ec) throw ArchiverError::io("failed creating dest dir: " + ec.message());

        SpanIStream iss(tar_bytes.view());
        fs::path last_parent;
        tar::read_tar_stream(
            iss,
            [&](const tar::TarHeader& h, const auto& read_data) {
                if (!is_selected(selected, h.name)) return true;
                const auto target = tar::safe_join(dest, h.name);
                if (!target.has_value()) {
                    throw ArchiverError::format("unsafe archive path blocked (Zip-Slip): " + h.name);
                }
                if (h.is_dir) {
                    fs::create_directories(*target, ec);
                    if (ec) throw ArchiverError::io("failed creating dir: " + ec.message());
                    return true;
                }
                if (target->has_parent_path()) {
                    // Consecutive files usually share a folder: create (or confirm) it once.
                    auto parent = target->parent_path();
                    if (parent != last_parent) {
                        fs::create_directories(parent, ec);
                        if (ec) throw ArchiverError::io("failed creating parent dir: " + ec.message());
                        last_parent = std::move(parent);
                    }
                }
                std::ofstream ofs(*target, std::ios::binary | std::ios::trunc);
                if (!ofs) throw ArchiverError::io("cannot write extracted file: " + path_to_utf8(*target));
                read_data([&](std::span<const std::uint8_t> chunk) {
                    if (!chunk.empty()) {
                        ofs.write(reinterpret_cast<const char*>(chunk.data()),
                                  static_cast<std::streamsize>(chunk.size()));
                    }
                });
                ofs.flush();
                if (!ofs) throw ArchiverError::io("failed writing extracted file: " + path_to_utf8(*target));
                return true;
            },
            progress);
        return;
    }
    throw ArchiverError::unsupported(std::string("format not natively supported in static build: ") +
                                     std::string(label(fmt)));
}

void create(
    const fs::path& output,
    std::span<const fs::path> inputs,
    const CreateOptions& opts,
    const Progress& progress) {
    if (!can_create(opts.format)) {
        throw ArchiverError::unsupported(std::string("cannot create ") +
                                         std::string(label(opts.format)));
    }
    const auto lr = level_range(opts.format);
    const int lvl = opts.level.value_or(lr ? lr->default_level : 6);

    if (opts.format == Format::Zip) {
        zip::zip_create(output, inputs, lvl, opts.password, progress);
        return;
    }
    if (is_single_supported(opts.format)) {
        if (inputs.size() != 1 || fs::is_directory(inputs.front())) {
            throw ArchiverError::unsupported(
                std::string(label(opts.format)) + " can only compress a single file");
        }
        progress.check_cancelled();
        const auto plain = read_file_bytes(inputs.front());
        const auto comp = codecs::compress_stream(opts.format, plain, lvl, threads());
        write_file_bytes_atomic(output, comp);
        return;
    }
    if (is_tar_family(opts.format)) {
        const auto tar_bytes = build_tar_bytes(inputs, {}, progress);
        if (opts.format == Format::Tar) {
            write_file_bytes_atomic(output, bytes_of(tar_bytes));
            return;
        }
        const auto comp = codecs::compress_stream(opts.format, bytes_of(tar_bytes), lvl, threads());
        write_file_bytes_atomic(output, comp);
        return;
    }
    throw ArchiverError::unsupported(std::string("format not natively supported in static build: ") +
                                     std::string(label(opts.format)));
}

void add(
    const fs::path& archive,
    std::span<const fs::path> inputs,
    std::string_view prefix,
    const CreateOptions& opts,
    const Progress& progress) {
    const Format fmt = detect_or_throw(archive);
    const auto lr = level_range(fmt);
    const int lvl = opts.level.value_or(lr ? lr->default_level : 6);

    if (fmt == Format::Zip) {
        zip::zip_add(archive, inputs, prefix, lvl, opts.password, progress);
        return;
    }
    if (is_tar_family(fmt)) {
        // Rewrite TAR stream: keep existing entries not overwritten, then append new entries
        const auto new_tar_bytes = build_tar_bytes(inputs, prefix, progress);
        std::unordered_set<std::string> new_names;
        {
            SpanIStream niss(bytes_of(new_tar_bytes));
            tar::read_tar_stream(
                niss,
                [&](const tar::TarHeader& h, const auto&) {
                    new_names.insert(norm_entry_name(h.name));
                    return true;
                },
                progress);
        }

        const auto old_tar_bytes = load_tar(archive, fmt);
        SpanIStream oiss(old_tar_bytes.view());

        StringSink merged;
        tar::TarWriter writer(merged);
        tar::read_tar_stream(
            oiss,
            [&](const tar::TarHeader& h, const auto& read_data) {
                if (new_names.contains(norm_entry_name(h.name))) return true;
                if (h.is_dir) {
                    writer.write_dir(h.name, h.mtime, h.mode);
                } else {
                    std::vector<std::uint8_t> data;
                    data.reserve(static_cast<std::size_t>(h.size));
                    read_data([&](std::span<const std::uint8_t> chunk) {
                        data.insert(data.end(), chunk.begin(), chunk.end());
                    });
                    writer.write_file(h.name, data, h.mtime, h.mode);
                }
                return true;
            },
            progress);

        SpanIStream niss2(bytes_of(new_tar_bytes));
        tar::read_tar_stream(
            niss2,
            [&](const tar::TarHeader& h, const auto& read_data) {
                if (h.is_dir) {
                    writer.write_dir(h.name, h.mtime, h.mode);
                } else {
                    std::vector<std::uint8_t> data;
                    data.reserve(static_cast<std::size_t>(h.size));
                    read_data([&](std::span<const std::uint8_t> chunk) {
                        data.insert(data.end(), chunk.begin(), chunk.end());
                    });
                    writer.write_file(h.name, data, h.mtime, h.mode);
                }
                return true;
            },
            progress);
        writer.finish();

        const std::string final_tar = merged.take();
        const auto comp = codecs::compress_stream(fmt, bytes_of(final_tar), lvl, threads());
        write_file_bytes_atomic(archive, comp);
        return;
    }
    throw ArchiverError::unsupported("cannot add entries to " + std::string(label(fmt)));
}

void remove_entries(
    const fs::path& archive,
    std::span<const std::string> names,
    const std::optional<std::string>& /*password*/,
    const Progress& progress) {
    const Format fmt = detect_or_throw(archive);
    if (fmt == Format::Zip) {
        zip::zip_delete(archive, names, progress);
        return;
    }
    if (is_tar_family(fmt)) {
        std::vector<std::string> targets;
        for (const auto& n : names) targets.push_back(norm_entry_name(n));

        const auto old_tar_bytes = load_tar(archive, fmt);
        SpanIStream oiss(old_tar_bytes.view());

        StringSink out_tar;
        tar::TarWriter writer(out_tar);
        bool removed_any = false;
        tar::read_tar_stream(
            oiss,
            [&](const tar::TarHeader& h, const auto& read_data) {
                const std::string hn = norm_entry_name(h.name);
                const bool match = std::any_of(targets.begin(), targets.end(), [&](const std::string& t) {
                    return hn == t || hn.starts_with(t + "/");
                });
                if (match) {
                    removed_any = true;
                    return true;
                }
                if (h.is_dir) {
                    writer.write_dir(h.name, h.mtime, h.mode);
                } else {
                    std::vector<std::uint8_t> data;
                    read_data([&](std::span<const std::uint8_t> chunk) {
                        data.insert(data.end(), chunk.begin(), chunk.end());
                    });
                    writer.write_file(h.name, data, h.mtime, h.mode);
                }
                return true;
            },
            progress);
        if (!removed_any) throw ArchiverError::not_found("no matching entries to delete");
        writer.finish();
        const std::string s = out_tar.take();
        const auto lr = level_range(fmt);
        const auto comp = codecs::compress_stream(fmt, bytes_of(s), lr ? lr->default_level : 6, threads());
        write_file_bytes_atomic(archive, comp);
        return;
    }
    throw ArchiverError::unsupported("cannot delete entries from " + std::string(label(fmt)));
}

void rename_entry(
    const fs::path& archive,
    std::string_view from_name,
    std::string_view to_name,
    const std::optional<std::string>& /*password*/,
    const Progress& progress) {
    const Format fmt = detect_or_throw(archive);
    if (fmt == Format::Zip) {
        zip::zip_rename(archive, from_name, to_name, progress);
        return;
    }
    if (is_tar_family(fmt)) {
        const std::string from_norm = norm_entry_name(from_name);
        const std::string to_norm = norm_entry_name(to_name);
        if (from_norm.empty() || to_norm.empty()) {
            throw ArchiverError::unsupported("rename source and target must not be empty");
        }
        if (from_norm == to_norm) return;

        const auto old_tar_bytes = load_tar(archive, fmt);
        SpanIStream oiss(old_tar_bytes.view());

        StringSink out_tar;
        tar::TarWriter writer(out_tar);
        bool found = false;
        tar::read_tar_stream(
            oiss,
            [&](const tar::TarHeader& h, const auto& read_data) {
                const std::string hn = norm_entry_name(h.name);
                std::string new_name = h.name;
                if (hn == from_norm) {
                    new_name = h.is_dir ? (to_norm + "/") : to_norm;
                    found = true;
                } else if (hn.starts_with(from_norm + "/")) {
                    new_name = to_norm + hn.substr(from_norm.size()) + (h.is_dir ? "/" : "");
                    found = true;
                }
                if (h.is_dir) {
                    writer.write_dir(new_name, h.mtime, h.mode);
                } else {
                    std::vector<std::uint8_t> data;
                    read_data([&](std::span<const std::uint8_t> chunk) {
                        data.insert(data.end(), chunk.begin(), chunk.end());
                    });
                    writer.write_file(new_name, data, h.mtime, h.mode);
                }
                return true;
            },
            progress);
        if (!found) throw ArchiverError::not_found("entry not found: " + from_norm);
        writer.finish();
        const std::string s = out_tar.take();
        const auto lr = level_range(fmt);
        const auto comp = codecs::compress_stream(fmt, bytes_of(s), lr ? lr->default_level : 6, threads());
        write_file_bytes_atomic(archive, comp);
        return;
    }
    throw ArchiverError::unsupported("cannot rename entries in " + std::string(label(fmt)));
}

std::optional<std::string> read_comment(const fs::path& archive) {
    const Format fmt = detect_or_throw(archive);
    if (fmt != Format::Zip) {
        throw ArchiverError::unsupported("comments are only supported for ZIP archives");
    }
    return zip::zip_read_comment(archive);
}

void set_comment(const fs::path& archive, std::string_view comment, const Progress& progress) {
    const Format fmt = detect_or_throw(archive);
    if (fmt != Format::Zip) {
        throw ArchiverError::unsupported("comments are only supported for ZIP archives");
    }
    zip::zip_set_comment(archive, comment, progress);
}

EntryData read_entry(
    const fs::path& archive,
    std::string_view name,
    const std::optional<std::string>& password,
    std::size_t max_bytes,
    const Progress& progress) {
    const Format fmt = detect_or_throw(archive);
    if (fmt == Format::Zip) {
        return zip::zip_read_entry(archive, name, password, max_bytes, progress);
    }
    const std::string target = norm_entry_name(name);
    if (is_single_supported(fmt)) {
        if (target != single_inner_name(archive)) {
            throw ArchiverError::not_found("entry not found: " + target);
        }
        const auto raw = read_file_bytes(archive);
        auto plain = codecs::decompress_stream(fmt, raw);
        const bool trunc = plain.size() > max_bytes;
        if (trunc) plain.resize(max_bytes);
        return EntryData{std::move(plain), trunc};
    }
    if (is_tar_family(fmt)) {
        const auto tar_bytes = load_tar(archive, fmt);
        SpanIStream iss(tar_bytes.view());
        std::optional<EntryData> found;
        tar::read_tar_stream(
            iss,
            [&](const tar::TarHeader& h, const auto& read_data) {
                if (!h.is_dir && norm_entry_name(h.name) == target) {
                    EntryData ed{};
                    read_data([&](std::span<const std::uint8_t> chunk) {
                        const auto prefix = chunk.first(
                            std::min(chunk.size(), max_bytes - ed.bytes.size()));
                        ed.bytes.insert(ed.bytes.end(), prefix.begin(), prefix.end());
                        ed.truncated |= prefix.size() < chunk.size();
                    });
                    found = std::move(ed);
                    return false;
                }
                return true;
            },
            progress);
        if (!found) throw ArchiverError::not_found("entry not found: " + target);
        return std::move(*found);
    }
    throw ArchiverError::unsupported(std::string("format not natively supported: ") +
                                     std::string(label(fmt)));
}

}  // namespace archiver
