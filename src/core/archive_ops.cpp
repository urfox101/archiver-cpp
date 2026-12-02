#include "archiver/archive_ops.hpp"

#include "archiver/tar_codec.hpp"
#include "codecs.hpp"
#include "zip_codec.hpp"

#include <algorithm>
#include <chrono>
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

[[nodiscard]] std::vector<std::uint8_t> build_tar_bytes(
    std::span<const fs::path> inputs,
    std::string_view prefix,
    const Progress& progress) {
    std::ostringstream oss(std::ios::binary);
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
    const std::string str = oss.str();
    return std::vector<std::uint8_t>(str.begin(), str.end());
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
    std::ostringstream oss;
    oss << std::put_time(&tm_val, "%Y-%m-%d %H:%M");
    return oss.str();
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
        const auto raw = read_file_bytes(archive);
        const auto tar_bytes = codecs::decompress_stream(fmt, raw);
        std::string s(reinterpret_cast<const char*>(tar_bytes.data()), tar_bytes.size());
        std::istringstream iss(std::move(s), std::ios::binary);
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
        const auto raw = read_file_bytes(archive);
        const auto tar_bytes = codecs::decompress_stream(fmt, raw);
        std::string s(reinterpret_cast<const char*>(tar_bytes.data()), tar_bytes.size());
        std::istringstream iss(std::move(s), std::ios::binary);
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
        const auto raw = read_file_bytes(archive);
        const auto tar_bytes = codecs::decompress_stream(fmt, raw);
        std::error_code ec;
        fs::create_directories(dest, ec);
        if (ec) throw ArchiverError::io("failed creating dest dir: " + ec.message());

        std::string s(reinterpret_cast<const char*>(tar_bytes.data()), tar_bytes.size());
        std::istringstream iss(std::move(s), std::ios::binary);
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
                    fs::create_directories(target->parent_path(), ec);
                    if (ec) throw ArchiverError::io("failed creating parent dir: " + ec.message());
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
        const auto comp = codecs::compress_stream(opts.format, tar_bytes, lvl, threads());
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
            std::string ns(reinterpret_cast<const char*>(new_tar_bytes.data()), new_tar_bytes.size());
            std::istringstream niss(std::move(ns), std::ios::binary);
            tar::read_tar_stream(
                niss,
                [&](const tar::TarHeader& h, const auto&) {
                    new_names.insert(norm_entry_name(h.name));
                    return true;
                },
                progress);
        }

        const auto raw = read_file_bytes(archive);
        const auto old_tar_bytes = codecs::decompress_stream(fmt, raw);
        std::string os(reinterpret_cast<const char*>(old_tar_bytes.data()), old_tar_bytes.size());
        std::istringstream oiss(std::move(os), std::ios::binary);

        std::ostringstream merged(std::ios::binary);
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

        std::string ns2(reinterpret_cast<const char*>(new_tar_bytes.data()), new_tar_bytes.size());
        std::istringstream niss2(std::move(ns2), std::ios::binary);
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

        const std::string final_tar = merged.str();
        const auto comp = codecs::compress_stream(
            fmt,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(final_tar.data()),
                                          final_tar.size()),
            lvl, threads());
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

        const auto raw = read_file_bytes(archive);
        const auto old_tar_bytes = codecs::decompress_stream(fmt, raw);
        std::string os(reinterpret_cast<const char*>(old_tar_bytes.data()), old_tar_bytes.size());
        std::istringstream oiss(std::move(os), std::ios::binary);

        std::ostringstream out_tar(std::ios::binary);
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
        const std::string s = out_tar.str();
        const auto lr = level_range(fmt);
        const auto comp = codecs::compress_stream(
            fmt,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()),
            lr ? lr->default_level : 6, threads());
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

        const auto raw = read_file_bytes(archive);
        const auto old_tar_bytes = codecs::decompress_stream(fmt, raw);
        std::string os(reinterpret_cast<const char*>(old_tar_bytes.data()), old_tar_bytes.size());
        std::istringstream oiss(std::move(os), std::ios::binary);

        std::ostringstream out_tar(std::ios::binary);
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
        const std::string s = out_tar.str();
        const auto lr = level_range(fmt);
        const auto comp = codecs::compress_stream(
            fmt,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()),
            lr ? lr->default_level : 6, threads());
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
        const auto raw = read_file_bytes(archive);
        const auto tar_bytes = codecs::decompress_stream(fmt, raw);
        std::string s(reinterpret_cast<const char*>(tar_bytes.data()), tar_bytes.size());
        std::istringstream iss(std::move(s), std::ios::binary);
        std::optional<EntryData> found;
        tar::read_tar_stream(
            iss,
            [&](const tar::TarHeader& h, const auto& read_data) {
                if (!h.is_dir && norm_entry_name(h.name) == target) {
                    EntryData ed{};
                    read_data([&](std::span<const std::uint8_t> chunk) {
                        if (ed.bytes.size() <= max_bytes) {
                            const std::size_t take =
                                std::min<std::size_t>(chunk.size(), max_bytes + 1 - ed.bytes.size());
                            ed.bytes.insert(ed.bytes.end(), chunk.begin(),
                                            chunk.begin() + static_cast<std::ptrdiff_t>(take));
                        }
                    });
                    ed.truncated = ed.bytes.size() > max_bytes;
                    if (ed.truncated) ed.bytes.resize(max_bytes);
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
