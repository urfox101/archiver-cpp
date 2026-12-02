#include "archiver/archive_ops.hpp"

#include <algorithm>
#include <filesystem>
#include <unordered_set>

namespace archiver {

namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kUnit = 1ULL << 20;  // 1 MiB per batch item

[[nodiscard]] std::string path_key(const fs::path& p) {
    std::string s = path_to_utf8(p);
    return detail::ascii_lower(s);
}

[[nodiscard]] fs::path batch_output_path(
    const fs::path& input,
    const std::optional<fs::path>& out_dir,
    Format fmt,
    const std::unordered_set<std::string>& taken) {
    const std::array<fs::path, 1> single{input};
    const fs::path suggested = suggest_output(single, fmt);
    const std::string name = path_to_utf8(suggested.filename());
    const std::string ext = "." + std::string(extension(fmt));
    const std::string stem =
        (name.size() > ext.size() && name.ends_with(ext)) ? name.substr(0, name.size() - ext.size())
                                                          : name;
    const fs::path dir = out_dir.value_or(input.parent_path());

    fs::path out = dir / utf8_to_path(name);
    std::uint32_t n = 2;
    while (fs::exists(out) || taken.contains(path_key(out))) {
        out = dir / utf8_to_path(stem + " (" + std::to_string(n) + ")" + ext);
        ++n;
    }
    return out;
}

template <typename Fn>
void run_batch_item(
    const Progress& outer,
    std::size_t idx,
    std::size_t total_items,
    const std::string& name,
    Fn&& fn) {
    const std::uint64_t total = static_cast<std::uint64_t>(total_items) * kUnit;
    const std::uint64_t base = static_cast<std::uint64_t>(idx) * kUnit;
    const std::string label =
        "[" + std::to_string(idx + 1) + "/" + std::to_string(total_items) + "] " + name;

    Progress sub{};
    sub.cancel = outer.cancel;
    sub.callback = [&](std::uint64_t done, std::uint64_t tot, std::string_view) {
        const std::uint64_t frac =
            (tot == 0) ? 0 : (std::min(done, tot) * kUnit / tot);
        outer.report(base + frac, total, label);
    };

    fn(sub);
    outer.report(base + kUnit, total, label);
}

}  // namespace

fs::path batch_dest_path(const fs::path& archive, const BatchDest& dest) {
    const fs::path parent = archive.parent_path();
    switch (dest.mode) {
        case BatchDest::Mode::Beside:
            return parent.empty() ? fs::path(".") : parent;
        case BatchDest::Mode::BesideInFolder:
            return parent / utf8_to_path(archive_stem(archive));
        case BatchDest::Mode::IntoFolders:
            return dest.dir / utf8_to_path(archive_stem(archive));
    }
    return parent;
}

std::vector<BatchItemResult> create_each(
    std::span<const fs::path> inputs,
    const std::optional<fs::path>& out_dir,
    const CreateOptions& opts,
    const Progress& progress) {
    std::vector<BatchItemResult> results;
    results.reserve(inputs.size());

    std::string dir_err;
    if (out_dir.has_value()) {
        std::error_code ec;
        fs::create_directories(*out_dir, ec);
        if (ec) dir_err = ec.message();
    }

    std::unordered_set<std::string> taken;
    bool stopped = false;

    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const fs::path& input = inputs[i];
        const fs::path output = batch_output_path(input, out_dir, opts.format, taken);
        taken.insert(path_key(output));

        BatchItemResult item{};
        item.input = input;
        item.output = output;

        if (!dir_err.empty()) {
            item.ok = false;
            item.error_kind = ErrorKind::Io;
            item.error_message = dir_err;
        } else if (stopped || progress.is_cancelled()) {
            item.ok = false;
            item.error_kind = ErrorKind::Cancelled;
            item.error_message = "operation cancelled";
            stopped = true;
        } else {
            try {
                const std::array<fs::path, 1> one{input};
                run_batch_item(progress, i, inputs.size(), path_to_utf8(input.filename()),
                               [&](const Progress& sub) { create(output, one, opts, sub); });
                item.ok = true;
            } catch (const ArchiverError& e) {
                item.ok = false;
                item.error_kind = e.kind();
                item.error_message = e.what();
                if (e.kind() == ErrorKind::Cancelled) stopped = true;
            } catch (const std::exception& e) {
                item.ok = false;
                item.error_kind = ErrorKind::Io;
                item.error_message = e.what();
            }
        }
        results.push_back(std::move(item));
    }
    return results;
}

std::vector<BatchItemResult> extract_each_with(
    std::span<const fs::path> archives,
    const BatchDest& dest,
    const std::optional<std::string>& password,
    const ExtractOptions& opts,
    const Progress& progress) {
    std::vector<BatchItemResult> results;
    results.reserve(archives.size());

    std::unordered_set<std::string> taken;
    bool stopped = false;

    for (std::size_t i = 0; i < archives.size(); ++i) {
        const fs::path& archive = archives[i];
        fs::path output = batch_dest_path(archive, dest);
        if (dest.mode != BatchDest::Mode::Beside) {
            const fs::path base = output;
            std::uint32_t k = 2;
            while (taken.contains(path_key(output))) {
                output = base.parent_path() /
                         utf8_to_path(path_to_utf8(base.filename()) + " (" + std::to_string(k) + ")");
                ++k;
            }
            taken.insert(path_key(output));
        }

        BatchItemResult item{};
        item.input = archive;
        item.output = output;

        if (stopped || progress.is_cancelled()) {
            item.ok = false;
            item.error_kind = ErrorKind::Cancelled;
            item.error_message = "operation cancelled";
            stopped = true;
        } else {
            try {
                run_batch_item(progress, i, archives.size(), path_to_utf8(archive.filename()),
                               [&](const Progress& sub) {
                                   (void)extract_with(archive, output, password, std::nullopt, opts,
                                                      sub);
                               });
                item.ok = true;
            } catch (const ArchiverError& e) {
                item.ok = false;
                item.error_kind = e.kind();
                item.error_message = e.what();
                if (e.kind() == ErrorKind::Cancelled) stopped = true;
            } catch (const std::exception& e) {
                item.ok = false;
                item.error_kind = ErrorKind::Io;
                item.error_message = e.what();
            }
        }
        results.push_back(std::move(item));
    }
    return results;
}

}  // namespace archiver
