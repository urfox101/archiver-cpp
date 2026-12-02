#include "archiver/archive_ops.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <vector>

namespace archiver {

namespace {
namespace fs = std::filesystem;
}

fs::path convert_output(const fs::path& src, Format fmt) {
    const std::string stem = archive_stem(src);
    const fs::path dir = src.parent_path();
    const fs::path out = dir / utf8_to_path(stem + "." + std::string(extension(fmt)));
    if (out == src) {
        return dir / utf8_to_path(stem + " (converted)." + std::string(extension(fmt)));
    }
    return out;
}

void convert(
    const fs::path& src,
    const fs::path& dst,
    const CreateOptions& opts,
    const std::optional<std::string>& src_password,
    const Progress& progress) {
    if (!detect_format(src).has_value()) {
        throw ArchiverError::unsupported("unsupported source archive format: " + path_to_utf8(src));
    }
    if (!can_create(opts.format)) {
        throw ArchiverError::unsupported(std::string("cannot create ") +
                                         std::string(label(opts.format)) + " archives");
    }

    std::error_code ec1, ec2;
    const fs::path c_src = fs::weakly_canonical(src, ec1);
    const fs::path c_dst = fs::weakly_canonical(dst, ec2);
    if ((!ec1 && !ec2 && c_src == c_dst) || src == dst) {
        throw ArchiverError::unsupported("output file must differ from the source archive");
    }

    progress.check_cancelled();
    const fs::path dst_parent = dst.parent_path().empty() ? fs::path(".") : dst.parent_path();
    std::error_code ec;
    fs::create_directories(dst_parent, ec);

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path work = dst_parent / utf8_to_path(".archiver-conv-" + std::to_string(stamp));
    const fs::path tmp = dst_parent / utf8_to_path(".archiver-conv-" + std::to_string(stamp) + ".tmp");

    fs::create_directories(work, ec);
    if (ec) throw ArchiverError::io("failed creating convert temp directory: " + ec.message());

    auto cleanup = make_scope_guard([&]() noexcept {
        std::error_code rem_ec;
        fs::remove_all(work, rem_ec);
        fs::remove(tmp, rem_ec);
    });

    extract(src, work, src_password, std::nullopt, progress);

    std::vector<fs::path> inputs;
    if (is_single_file(opts.format)) {
        for (const auto& e : fs::recursive_directory_iterator(work)) {
            if (e.is_regular_file()) inputs.push_back(e.path());
        }
        if (inputs.size() != 1) {
            throw ArchiverError::unsupported(
                std::string(label(opts.format)) +
                " can only hold exactly one file, but the source contains " +
                std::to_string(inputs.size()));
        }
    } else {
        for (const auto& e : fs::directory_iterator(work)) {
            inputs.push_back(e.path());
        }
        std::sort(inputs.begin(), inputs.end());
    }

    progress.check_cancelled();
    create(tmp, inputs, opts, progress);

    ec.clear();
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(dst, ec);
        ec.clear();
        fs::rename(tmp, dst, ec);
        if (ec) throw ArchiverError::io("failed moving converted archive into place: " + ec.message());
    }
}

}  // namespace archiver
