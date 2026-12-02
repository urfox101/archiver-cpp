#include "icon_pack.hpp"

#include "archiver/types.hpp"
#include "archiver/utils.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "resource_ids.hpp"
#endif

namespace archiver::gui {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kIconCount = static_cast<std::size_t>(IconId::Count);
constexpr std::size_t kMaxSvgBytes = 1024U * 1024U;
constexpr std::string_view kUtf8Bom{"\xEF\xBB\xBF", 3};

constexpr std::array<IconSpec, kIconCount> kCatalog = {{
    {IconId::App,          "app",           "app.svg",           201},
    {IconId::Add,          "add",           "add.svg",           202},
    {IconId::ExtractTo,    "extract_to",    "extract_to.svg",    203},
    {IconId::Test,         "test",          "test.svg",          204},
    {IconId::View,         "view",          "view.svg",          205},
    {IconId::Delete,       "delete",        "delete.svg",        206},
    {IconId::Find,         "find",          "find.svg",          207},
    {IconId::Wizard,       "wizard",        "wizard.svg",        208},
    {IconId::Info,         "info",          "info.svg",          209},
    {IconId::Comment,      "comment",       "comment.svg",       210},
    {IconId::Convert,      "convert",       "convert.svg",       211},
    {IconId::Password,     "password",      "password.svg",      212},
    {IconId::Report,       "report",        "report.svg",        213},
    {IconId::Up,           "up",            "up.svg",            214},
    {IconId::FolderClosed, "folder_closed", "folder_closed.svg", 215},
    {IconId::FolderOpen,   "folder_open",   "folder_open.svg",   216},
    {IconId::Archive,      "archive",       "archive.svg",       217},
    {IconId::FileGeneric,  "file_generic",  "file_generic.svg",  218},
    {IconId::FileText,     "file_text",     "file_text.svg",     219},
    {IconId::FileImage,    "file_image",    "file_image.svg",    220},
    {IconId::Lock,         "lock",          "lock.svg",          221},
    {IconId::Drive,        "drive",         "drive.svg",         222},
    {IconId::Favorites,    "favorites",     "favorites.svg",     223},
}};

#ifdef _WIN32
static_assert(IDR_SVG_PACK_MANIFEST == 200);
static_assert(IDR_SVG_APP == 201);
static_assert(IDR_SVG_ADD == 202);
static_assert(IDR_SVG_EXTRACT_TO == 203);
static_assert(IDR_SVG_TEST == 204);
static_assert(IDR_SVG_VIEW == 205);
static_assert(IDR_SVG_DELETE == 206);
static_assert(IDR_SVG_FIND == 207);
static_assert(IDR_SVG_WIZARD == 208);
static_assert(IDR_SVG_INFO == 209);
static_assert(IDR_SVG_COMMENT == 210);
static_assert(IDR_SVG_CONVERT == 211);
static_assert(IDR_SVG_PASSWORD == 212);
static_assert(IDR_SVG_REPORT == 213);
static_assert(IDR_SVG_UP == 214);
static_assert(IDR_SVG_FOLDER_CLOSED == 215);
static_assert(IDR_SVG_FOLDER_OPEN == 216);
static_assert(IDR_SVG_ARCHIVE == 217);
static_assert(IDR_SVG_FILE_GENERIC == 218);
static_assert(IDR_SVG_FILE_TEXT == 219);
static_assert(IDR_SVG_FILE_IMAGE == 220);
static_assert(IDR_SVG_LOCK == 221);
static_assert(IDR_SVG_DRIVE == 222);
static_assert(IDR_SVG_FAVORITES == 223);
#endif

[[nodiscard]] constexpr bool is_xml_ws(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

[[nodiscard]] bool has_svg_extension_ci(const fs::path& p) {
    const std::string ext = detail::ascii_lower(path_to_utf8(p.extension()));
    return ext == ".svg";
}

[[nodiscard]] bool is_safe_relative_filename(std::string_view rel) {
    if (rel.empty() || rel.find('\0') != std::string_view::npos) return false;
    if (rel.front() == '/' || rel.front() == '\\') return false;
    if (rel.size() >= 2 && rel[1] == ':') return false;
    const fs::path p = utf8_to_path(rel).lexically_normal();
    if (p.empty() || p.is_absolute()) return false;
    for (const auto& part : p) {
        if (part == "..") return false;
    }
    return true;
}

[[nodiscard]] std::string read_text_file(const fs::path& path) {
    std::error_code ec;
    if (!fs::exists(path, ec) || !fs::is_regular_file(path, ec)) {
        throw ArchiverError::not_found("missing icon pack file: " + path_to_utf8(path));
    }
    const auto sz = fs::file_size(path, ec);
    if (!ec && sz >= kMaxSvgBytes) {
        throw ArchiverError::format("icon pack file exceeds 1 MiB limit: " + path_to_utf8(path));
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        throw ArchiverError::io("cannot open file: " + path_to_utf8(path));
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (!ifs && !ifs.eof()) {
        throw ArchiverError::io("failed reading file: " + path_to_utf8(path));
    }
    return oss.str();
}

void write_bytes_atomic(const fs::path& path, std::string_view content) {
    if (path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
    }
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp = path.parent_path() /
                         utf8_to_path(path_to_utf8(path.filename()) + "." +
                                      std::to_string(tick) + ".tmp");
    auto cleanup = make_scope_guard([&]() noexcept {
        std::error_code ec;
        fs::remove(tmp, ec);
    });
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            throw ArchiverError::io("cannot create temp file: " + path_to_utf8(tmp));
        }
        if (!content.empty()) {
            ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        ofs.flush();
        if (!ofs) {
            throw ArchiverError::io("failed writing temp file: " + path_to_utf8(tmp));
        }
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(path, ec);
        ec.clear();
        fs::rename(tmp, path, ec);
        if (ec) {
            throw ArchiverError::io("failed replacing file: " + path_to_utf8(path));
        }
    }
    cleanup.dismiss();
}

#ifdef _WIN32
[[nodiscard]] std::string read_embedded_rcdata(int resource_id) {
    const HMODULE mod = ::GetModuleHandleW(nullptr);
    HRSRC hrsrc = ::FindResourceW(mod, MAKEINTRESOURCEW(resource_id), MAKEINTRESOURCEW(10));
    if (!hrsrc) {
        throw ArchiverError::not_found("missing embedded RCDATA resource id " +
                                       std::to_string(resource_id));
    }
    const DWORD size = ::SizeofResource(mod, hrsrc);
    if (size == 0) {
        throw ArchiverError::format("empty embedded RCDATA resource id " +
                                    std::to_string(resource_id));
    }
    HGLOBAL hglob = ::LoadResource(mod, hrsrc);
    if (!hglob) {
        throw ArchiverError::io("LoadResource failed for resource id " +
                                std::to_string(resource_id));
    }
    const void* data = ::LockResource(hglob);
    if (!data) {
        throw ArchiverError::io("LockResource failed for resource id " +
                                std::to_string(resource_id));
    }
    return std::string(static_cast<const char*>(data), static_cast<std::size_t>(size));
}
#endif

}  // namespace

std::span<const IconSpec> icon_catalog() noexcept {
    return kCatalog;
}

const IconSpec& icon_spec(IconId id) noexcept {
    const int idx = static_cast<int>(id);
    if (idx >= 0 && static_cast<std::size_t>(idx) < kCatalog.size()) {
        return kCatalog[static_cast<std::size_t>(idx)];
    }
    return kCatalog[static_cast<std::size_t>(IconId::FileGeneric)];
}

bool validate_svg_document(std::string_view svg_text) noexcept {
    if (svg_text.empty() || svg_text.size() >= kMaxSvgBytes) {
        return false;
    }
    if (svg_text.find('\0') != std::string_view::npos) {
        return false;
    }
    if (svg_text.size() >= kUtf8Bom.size() && svg_text.substr(0, kUtf8Bom.size()) == kUtf8Bom) {
        svg_text.remove_prefix(kUtf8Bom.size());
    }

    // Skip prolog declarations (<?...?>), comments (<!--...-->), and <!DOCTYPE ...>.
    std::size_t pos = 0;
    while (pos < svg_text.size()) {
        while (pos < svg_text.size() && is_xml_ws(svg_text[pos])) {
            ++pos;
        }
        if (pos >= svg_text.size() || svg_text[pos] != '<') {
            return false;
        }
        if (svg_text.substr(pos, 2) == "<?") {
            const std::size_t end = svg_text.find("?>", pos + 2);
            if (end == std::string_view::npos) return false;
            pos = end + 2;
        } else if (svg_text.substr(pos, 4) == "<!--") {
            const std::size_t end = svg_text.find("-->", pos + 4);
            if (end == std::string_view::npos) return false;
            pos = end + 3;
        } else if (svg_text.substr(pos, 2) == "<!") {
            const std::size_t end = svg_text.find('>', pos + 2);
            if (end == std::string_view::npos) return false;
            pos = end + 1;
        } else {
            break;
        }
    }

    // Root element must be <svg ...> or <svg>.
    if (pos + 4 > svg_text.size() || svg_text.substr(pos, 4) != "<svg") {
        return false;
    }
    if (pos + 4 == svg_text.size()) {
        return false;
    }
    const char after_tag = svg_text[pos + 4];
    if (!is_xml_ws(after_tag) && after_tag != '>' && after_tag != '/') {
        return false;
    }

    // Scan opening <svg ...> tag respecting quoted attributes.
    std::size_t cursor = pos + 4;
    char quote = '\0';
    std::size_t open_gt = std::string_view::npos;
    while (cursor < svg_text.size()) {
        const char ch = svg_text[cursor];
        if (quote != '\0') {
            if (ch == quote) quote = '\0';
        } else {
            if (ch == '"' || ch == '\'') {
                quote = ch;
            } else if (ch == '<') {
                return false;
            } else if (ch == '>') {
                open_gt = cursor;
                break;
            }
        }
        ++cursor;
    }
    if (open_gt == std::string_view::npos || quote != '\0') {
        return false;
    }

    // Self-closing <svg ... />
    if (open_gt > pos + 4 && svg_text[open_gt - 1] == '/') {
        return true;
    }

    // Otherwise require a closing </svg> tag (ignoring comments/CDATA).
    std::size_t scan = open_gt + 1;
    while (scan < svg_text.size()) {
        const std::size_t lt = svg_text.find('<', scan);
        if (lt == std::string_view::npos) {
            return false;
        }
        if (svg_text.substr(lt, 4) == "<!--") {
            const std::size_t end = svg_text.find("-->", lt + 4);
            if (end == std::string_view::npos) return false;
            scan = end + 3;
            continue;
        }
        if (svg_text.substr(lt, 9) == "<![CDATA[") {
            const std::size_t end = svg_text.find("]]>", lt + 9);
            if (end == std::string_view::npos) return false;
            scan = end + 3;
            continue;
        }
        if (svg_text.substr(lt, 5) == "</svg") {
            std::size_t close = lt + 5;
            while (close < svg_text.size() && is_xml_ws(svg_text[close])) {
                ++close;
            }
            if (close < svg_text.size() && svg_text[close] == '>') {
                return true;
            }
            return false;
        }
        scan = lt + 1;
    }
    return false;
}

IconPack load_icon_pack_from_dir(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
        throw ArchiverError::not_found("icon pack directory not found: " + path_to_utf8(dir));
    }

    IconPack pack{};
    pack.source_dir = dir;
    pack.name = path_to_utf8(dir.filename());
    if (pack.name.empty()) {
        pack.name = path_to_utf8(dir);
    }
    pack.version = "1.0.0";

    std::array<std::string, kIconCount> filenames{};
    for (std::size_t i = 0; i < kIconCount; ++i) {
        filenames[i] = std::string(kCatalog[i].filename);
    }

    const fs::path manifest_path = dir / "pack.json";
    if (fs::exists(manifest_path, ec)) {
        if (!fs::is_regular_file(manifest_path, ec)) {
            throw ArchiverError::format("pack.json is not a regular file in " + path_to_utf8(dir));
        }
        const std::string manifest_text = read_text_file(manifest_path);
        const auto parsed = json::parse(manifest_text);
        if (!parsed || !parsed->is_object()) {
            throw ArchiverError::format("invalid pack.json in " + path_to_utf8(dir));
        }
        if (const auto* v = parsed->find("name")) {
            if (const auto* s = v->as_string(); s != nullptr && !s->empty()) {
                pack.name = *s;
            }
        }
        if (const auto* v = parsed->find("version")) {
            if (const auto* s = v->as_string(); s != nullptr && !s->empty()) {
                pack.version = *s;
            }
        }
        if (const auto* v = parsed->find("description")) {
            if (const auto* s = v->as_string()) {
                pack.description = *s;
            }
        }
        if (const auto* icons_val = parsed->find("icons")) {
            if (!icons_val->is_object()) {
                throw ArchiverError::format("pack.json 'icons' must be a JSON object");
            }
            for (std::size_t i = 0; i < kIconCount; ++i) {
                if (const auto* entry = icons_val->find(kCatalog[i].key)) {
                    const auto* s = entry->as_string();
                    if (!s || !is_safe_relative_filename(*s)) {
                        throw ArchiverError::format(
                            "invalid icon path in pack.json for key '" +
                            std::string(kCatalog[i].key) + "'");
                    }
                    filenames[i] = *s;
                }
            }
        }
    }

    for (std::size_t i = 0; i < kIconCount; ++i) {
        const fs::path svg_path = dir / utf8_to_path(filenames[i]);
        std::string svg = read_text_file(svg_path);
        if (!validate_svg_document(svg)) {
            throw ArchiverError::format("invalid SVG document: " + path_to_utf8(svg_path));
        }
        pack.svgs[i] = std::move(svg);
    }
    return pack;
}

std::vector<fs::path> discover_icon_packs(const fs::path& themes_root) {
    std::vector<fs::path> packs;
    std::error_code ec;
    if (!fs::exists(themes_root, ec) || !fs::is_directory(themes_root, ec)) {
        return packs;
    }

    for (fs::directory_iterator it(themes_root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_directory(entry_ec)) continue;

        const fs::path candidate = it->path();
        bool has_pack = fs::is_regular_file(candidate / "pack.json", entry_ec);
        if (!has_pack) {
            std::error_code sub_ec;
            for (fs::directory_iterator sub(
                     candidate, fs::directory_options::skip_permission_denied, sub_ec);
                 !sub_ec && sub != fs::directory_iterator{}; sub.increment(sub_ec)) {
                std::error_code file_ec;
                if (sub->is_regular_file(file_ec) && has_svg_extension_ci(sub->path())) {
                    has_pack = true;
                    break;
                }
            }
        }
        if (has_pack) {
            packs.push_back(candidate);
        }
    }

    std::sort(packs.begin(), packs.end(), [](const fs::path& a, const fs::path& b) {
        return path_to_utf8(a) < path_to_utf8(b);
    });
    return packs;
}

void export_icon_pack(const IconPack& pack, const fs::path& dest_dir) {
    for (std::size_t i = 0; i < kIconCount; ++i) {
        if (!validate_svg_document(pack.svgs[i])) {
            throw ArchiverError::format("cannot export invalid SVG for key '" +
                                        std::string(kCatalog[i].key) + "'");
        }
    }

    std::error_code ec;
    fs::create_directories(dest_dir, ec);
    if (!fs::is_directory(dest_dir, ec)) {
        throw ArchiverError::io("cannot create icon pack export directory: " +
                                path_to_utf8(dest_dir));
    }

    json::Value manifest = json::Value::object();
    manifest.set("name", pack.name.empty() ? std::string("Archiver SVG Icon Pack") : pack.name);
    manifest.set("version", pack.version.empty() ? std::string("1.0.0") : pack.version);
    manifest.set("description", pack.description);

    json::Value icons_obj = json::Value::object();
    for (const auto& spec : kCatalog) {
        icons_obj.set(std::string(spec.key), std::string(spec.filename));
    }
    manifest.set("icons", std::move(icons_obj));

    write_bytes_atomic(dest_dir / "pack.json", manifest.dump(2) + "\n");
    for (std::size_t i = 0; i < kIconCount; ++i) {
        write_bytes_atomic(dest_dir / utf8_to_path(kCatalog[i].filename), pack.svgs[i]);
    }
}

#ifdef _WIN32
IconPack load_embedded_icon_pack() {
    IconPack pack{};
    pack.name = "Default WinRAR-Inspired SVG Pack";
    pack.version = "1.0.0";

    const std::string manifest_text = read_embedded_rcdata(IDR_SVG_PACK_MANIFEST);
    if (const auto parsed = json::parse(manifest_text); parsed && parsed->is_object()) {
        if (const auto* v = parsed->find("name")) {
            if (const auto* s = v->as_string(); s != nullptr && !s->empty()) {
                pack.name = *s;
            }
        }
        if (const auto* v = parsed->find("version")) {
            if (const auto* s = v->as_string(); s != nullptr && !s->empty()) {
                pack.version = *s;
            }
        }
        if (const auto* v = parsed->find("description")) {
            if (const auto* s = v->as_string()) {
                pack.description = *s;
            }
        }
    }

    for (std::size_t i = 0; i < kIconCount; ++i) {
        std::string svg = read_embedded_rcdata(kCatalog[i].resource_id);
        if (!validate_svg_document(svg)) {
            throw ArchiverError::format("embedded SVG resource is invalid for key '" +
                                        std::string(kCatalog[i].key) + "'");
        }
        pack.svgs[i] = std::move(svg);
    }
    return pack;
}
#endif

}  // namespace archiver::gui
