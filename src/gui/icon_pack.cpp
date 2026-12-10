#include "icon_pack.hpp"

#include "archiver/types.hpp"
#include "archiver/utils.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string_view>
#include <vector>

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
constexpr std::size_t kMaxIconFileBytes = 1024U * 1024U;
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
static_assert(IDR_PNG_FAVORITES - IDR_PNG_APP + 1 == static_cast<int>(IconId::Count));
constexpr std::array<int, kOpticalPngSizes.size()> kOpticalResourceBases{
    IDR_PNG16_APP, IDR_PNG20_APP, IDR_PNG24_APP};
#endif

[[nodiscard]] constexpr bool is_xml_ws(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

[[nodiscard]] constexpr bool is_name_start(unsigned char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_' || ch == ':' ||
           ch >= 0x80U;
}

[[nodiscard]] constexpr bool is_name_char(unsigned char ch) noexcept {
    return is_name_start(ch) || (ch >= '0' && ch <= '9') || ch == '-' || ch == '.';
}

// Returns the end of the XML name starting at pos (pos itself when there is none).
[[nodiscard]] std::size_t scan_xml_name(std::string_view text, std::size_t pos) noexcept {
    if (pos >= text.size() || !is_name_start(static_cast<unsigned char>(text[pos]))) return pos;
    std::size_t end = pos + 1;
    while (end < text.size() && is_name_char(static_cast<unsigned char>(text[end]))) ++end;
    return end;
}

// Character data and attribute values: every '&' starts one of the five predefined
// entity references or a numeric character reference; no DTD means no other names.
[[nodiscard]] bool references_are_valid(std::string_view text) noexcept {
    for (std::size_t amp = text.find('&'); amp != std::string_view::npos; amp = text.find('&', amp + 1)) {
        const std::size_t semi = text.find(';', amp + 1);
        if (semi == std::string_view::npos) return false;
        const std::string_view ref = text.substr(amp + 1, semi - amp - 1);
        if (ref == "lt" || ref == "gt" || ref == "amp" || ref == "quot" || ref == "apos") continue;
        if (ref.size() >= 2 && ref[0] == '#') {
            const bool hex = ref[1] == 'x';
            const std::string_view digits = ref.substr(hex ? 2 : 1);
            if (digits.empty()) return false;
            for (const char ch : digits) {
                const bool ok = (ch >= '0' && ch <= '9') ||
                                (hex && ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')));
                if (!ok) return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

// Checks the document from the root start tag at `pos` to the end: start and end
// tags nest and match by name, the root is <svg>, attributes are quoted, unique and
// free of '<', and after the root only whitespace, comments and PIs remain. This is
// the structure the Direct2D SVG parser needs; the GDI+ fallback is more lenient.
[[nodiscard]] bool xml_body_is_well_formed(std::string_view text, std::size_t pos) {
    for (const char ch : text) {
        const auto u = static_cast<unsigned char>(ch);
        if (u < 0x20U && !is_xml_ws(ch)) return false;
    }
    std::vector<std::string_view> open;
    bool root_seen = false;
    bool root_closed = false;
    while (pos < text.size()) {
        const std::size_t lt = text.find('<', pos);
        const std::string_view chars =
            text.substr(pos, lt == std::string_view::npos ? std::string_view::npos : lt - pos);
        if (open.empty()) {
            for (const char ch : chars) {
                if (!is_xml_ws(ch)) return false;  // text outside the root element
            }
        } else if (!references_are_valid(chars) || chars.find("]]>") != std::string_view::npos) {
            return false;
        }
        if (lt == std::string_view::npos) break;
        pos = lt;

        if (text.substr(pos, 4) == "<!--") {
            const std::size_t end = text.find("--", pos + 4);
            if (end == std::string_view::npos || text.substr(end, 3) != "-->") return false;
            pos = end + 3;
            continue;
        }
        if (text.substr(pos, 2) == "<?") {
            const std::size_t end = text.find("?>", pos + 2);
            if (end == std::string_view::npos) return false;
            pos = end + 2;
            continue;
        }
        if (root_closed) return false;  // a second element or markup after the root
        if (text.substr(pos, 9) == "<![CDATA[") {
            if (open.empty()) return false;
            const std::size_t end = text.find("]]>", pos + 9);
            if (end == std::string_view::npos) return false;
            pos = end + 3;
            continue;
        }
        if (text.substr(pos, 2) == "<!") return false;  // no DOCTYPE inside the root
        if (text.substr(pos, 2) == "</") {
            const std::size_t name_end = scan_xml_name(text, pos + 2);
            const std::string_view name = text.substr(pos + 2, name_end - pos - 2);
            if (name.empty() || open.empty() || open.back() != name) return false;
            pos = name_end;
            while (pos < text.size() && is_xml_ws(text[pos])) ++pos;
            if (pos >= text.size() || text[pos] != '>') return false;
            ++pos;
            open.pop_back();
            root_closed = open.empty();
            continue;
        }

        const std::size_t name_end = scan_xml_name(text, pos + 1);
        const std::string_view name = text.substr(pos + 1, name_end - pos - 1);
        if (name.empty()) return false;
        if (!root_seen && name != "svg") return false;
        root_seen = true;
        pos = name_end;
        std::vector<std::string_view> attrs;
        for (;;) {
            const std::size_t ws_start = pos;
            while (pos < text.size() && is_xml_ws(text[pos])) ++pos;
            if (pos >= text.size()) return false;
            if (text[pos] == '>') {
                ++pos;
                open.push_back(name);
                break;
            }
            if (text.substr(pos, 2) == "/>") {
                pos += 2;
                root_closed = open.empty();
                break;
            }
            if (pos == ws_start) return false;  // attributes are separated by whitespace
            const std::size_t attr_end = scan_xml_name(text, pos);
            const std::string_view attr = text.substr(pos, attr_end - pos);
            if (attr.empty()) return false;
            if (std::find(attrs.begin(), attrs.end(), attr) != attrs.end()) return false;
            attrs.push_back(attr);
            pos = attr_end;
            while (pos < text.size() && is_xml_ws(text[pos])) ++pos;
            if (pos >= text.size() || text[pos] != '=') return false;
            ++pos;
            while (pos < text.size() && is_xml_ws(text[pos])) ++pos;
            if (pos >= text.size() || (text[pos] != '"' && text[pos] != '\'')) return false;
            const char quote = text[pos];
            const std::size_t close = text.find(quote, pos + 1);
            if (close == std::string_view::npos) return false;
            const std::string_view value = text.substr(pos + 1, close - pos - 1);
            if (value.find('<') != std::string_view::npos || !references_are_valid(value)) return false;
            pos = close + 1;
        }
    }
    return root_closed && open.empty();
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

void read_pack_metadata(const json::Value& manifest, IconPack& pack) {
    if (const auto* name = manifest.find("name")) {
        if (const auto* text = name->as_string(); text && !text->empty()) {
            pack.name = *text;
        }
    }
    if (const auto* version = manifest.find("version")) {
        if (const auto* text = version->as_string(); text && !text->empty()) {
            pack.version = *text;
        }
    }
    if (const auto* description = manifest.find("description")) {
        if (const auto* text = description->as_string()) {
            pack.description = *text;
        }
    }
}

void read_pack_filenames(
    const json::Value& manifest,
    std::string_view field,
    std::array<std::string, kIconCount>& filenames) {
    const auto* entries = manifest.find(field);
    if (!entries) return;
    if (!entries->is_object()) {
        throw ArchiverError::format("pack.json '" + std::string(field) + "' must be an object");
    }
    for (std::size_t i = 0; i < kIconCount; ++i) {
        if (const auto* entry = entries->find(kCatalog[i].key)) {
            const auto* path = entry->as_string();
            if (!path || !is_safe_relative_filename(*path)) {
                throw ArchiverError::format(
                    "invalid path in pack.json '" + std::string(field) +
                    "' for key '" + std::string(kCatalog[i].key) + "'");
            }
            filenames[i] = *path;
        }
    }
}

[[nodiscard]] std::string read_pack_file(const fs::path& path) {
    std::error_code ec;
    if (!fs::exists(path, ec) || !fs::is_regular_file(path, ec)) {
        throw ArchiverError::not_found("missing icon pack file: " + path_to_utf8(path));
    }
    const auto sz = fs::file_size(path, ec);
    if (!ec && sz >= kMaxIconFileBytes) {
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
[[nodiscard]] std::string read_embedded_rcdata(int resource_id, bool optional = false) {
    const HMODULE mod = ::GetModuleHandleW(nullptr);
    HRSRC hrsrc = ::FindResourceW(mod, MAKEINTRESOURCEW(resource_id), MAKEINTRESOURCEW(10));
    if (!hrsrc) {
        if (optional) return {};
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
    if (svg_text.empty() || svg_text.size() >= kMaxIconFileBytes) {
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

    try {
        return xml_body_is_well_formed(svg_text, pos);
    } catch (...) {
        return false;  // allocation failure: treat as unusable
    }
}

static unsigned png_icon_side(std::string_view bytes) noexcept {
    constexpr std::string_view header{"\x89PNG\r\n\x1a\n\x00\x00\x00\x0d" "IHDR", 16};
    constexpr std::size_t ihdr_end = 33;
    if (bytes.size() < ihdr_end || bytes.size() >= kMaxIconFileBytes ||
        !bytes.starts_with(header)) {
        return 0;
    }
    const auto dimension_at = [&](std::size_t offset) {
        std::uint32_t value = 0;
        for (const char byte : bytes.substr(offset, 4)) {
            value = (value << 8) | static_cast<unsigned char>(byte);
        }
        return value;
    };
    const auto side = dimension_at(16);
    return side <= kMaxPngIconSide && side == dimension_at(20) ? side : 0;
}

bool validate_png_icon(std::string_view bytes) noexcept {
    return png_icon_side(bytes) != 0;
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

    std::array<std::string, kIconCount> svg_filenames{};
    std::array<std::string, kIconCount> png_filenames{};
    decltype(pack.png_variants) variant_filenames{};
    for (std::size_t i = 0; i < kIconCount; ++i) {
        svg_filenames[i] = kCatalog[i].filename;
    }

    const fs::path manifest_path = dir / "pack.json";
    if (fs::exists(manifest_path, ec)) {
        if (!fs::is_regular_file(manifest_path, ec)) {
            throw ArchiverError::format("pack.json is not a regular file in " + path_to_utf8(dir));
        }
        const std::string manifest_text = read_pack_file(manifest_path);
        const auto parsed = json::parse(manifest_text);
        if (!parsed || !parsed->is_object()) {
            throw ArchiverError::format("invalid pack.json in " + path_to_utf8(dir));
        }
        read_pack_metadata(*parsed, pack);
        read_pack_filenames(*parsed, "icons", svg_filenames);
        read_pack_filenames(*parsed, "pngs", png_filenames);
        if (const auto* variants = parsed->find("png_variants")) {
            if (!variants->is_object()) {
                throw ArchiverError::format("pack.json 'png_variants' must be an object");
            }
            for (std::size_t i = 0; i < kOpticalPngSizes.size(); ++i) {
                read_pack_filenames(*variants, std::to_string(kOpticalPngSizes[i]),
                                    variant_filenames[i]);
            }
        }
    }

    for (std::size_t i = 0; i < kIconCount; ++i) {
        const fs::path svg_path = dir / utf8_to_path(svg_filenames[i]);
        std::string svg = read_pack_file(svg_path);
        if (!validate_svg_document(svg)) {
            throw ArchiverError::format("invalid SVG document: " + path_to_utf8(svg_path));
        }
        pack.svgs[i] = std::move(svg);
        if (!png_filenames[i].empty()) {
            const fs::path png_path = dir / utf8_to_path(png_filenames[i]);
            std::string png = read_pack_file(png_path);
            if (!validate_png_icon(png)) {
                throw ArchiverError::format("invalid PNG icon: " + path_to_utf8(png_path));
            }
            pack.pngs[i] = std::move(png);
        }
        for (std::size_t j = 0; j < kOpticalPngSizes.size(); ++j) {
            if (variant_filenames[j][i].empty()) continue;
            const fs::path variant_path = dir / utf8_to_path(variant_filenames[j][i]);
            std::string png = read_pack_file(variant_path);
            if (png_icon_side(png) != static_cast<unsigned>(kOpticalPngSizes[j])) {
                throw ArchiverError::format(
                    "expected a " + std::to_string(kOpticalPngSizes[j]) +
                    " px PNG icon: " + path_to_utf8(variant_path));
            }
            pack.png_variants[j][i] = std::move(png);
        }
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
        if (!pack.pngs[i].empty() && !validate_png_icon(pack.pngs[i])) {
            throw ArchiverError::format("cannot export invalid PNG for key '" +
                                        std::string(kCatalog[i].key) + "'");
        }
        for (std::size_t j = 0; j < kOpticalPngSizes.size(); ++j) {
            const auto& png = pack.png_variants[j][i];
            if (!png.empty() && png_icon_side(png) != static_cast<unsigned>(kOpticalPngSizes[j])) {
                throw ArchiverError::format("cannot export PNG with mismatched resolution for key '" +
                                            std::string(kCatalog[i].key) + "'");
            }
        }
    }

    std::error_code ec;
    fs::create_directories(dest_dir, ec);
    if (!fs::is_directory(dest_dir, ec)) {
        throw ArchiverError::io("cannot create icon pack export directory: " +
                                path_to_utf8(dest_dir));
    }

    json::Value manifest = json::Value::object();
    manifest.set("name", pack.name.empty() ? std::string("Archiver Icon Pack") : pack.name);
    manifest.set("version", pack.version.empty() ? std::string("1.0.0") : pack.version);
    manifest.set("description", pack.description);

    json::Value icons_obj = json::Value::object();
    json::Value pngs_obj = json::Value::object();
    for (std::size_t i = 0; i < kIconCount; ++i) {
        const auto& spec = kCatalog[i];
        icons_obj.set(std::string(spec.key), std::string(spec.filename));
        write_bytes_atomic(dest_dir / utf8_to_path(spec.filename), pack.svgs[i]);
        if (!pack.pngs[i].empty()) {
            const std::string png_filename = std::string(spec.key) + ".png";
            write_bytes_atomic(dest_dir / utf8_to_path(png_filename), pack.pngs[i]);
            pngs_obj.set(std::string(spec.key), png_filename);
        }
    }
    manifest.set("icons", std::move(icons_obj));
    if (!pngs_obj.as_object()->empty()) {
        manifest.set("pngs", std::move(pngs_obj));
    }
    json::Value variants = json::Value::object();
    for (std::size_t j = 0; j < kOpticalPngSizes.size(); ++j) {
        const std::string size = std::to_string(kOpticalPngSizes[j]);
        json::Value slots = json::Value::object();
        for (std::size_t i = 0; i < kIconCount; ++i) {
            const auto& png = pack.png_variants[j][i];
            if (png.empty()) continue;
            const std::string key(kCatalog[i].key);
            const std::string filename = key + "." + size + ".png";
            write_bytes_atomic(dest_dir / utf8_to_path(filename), png);
            slots.set(key, filename);
        }
        if (!slots.as_object()->empty()) {
            variants.set(size, std::move(slots));
        }
    }
    if (!variants.as_object()->empty()) {
        manifest.set("png_variants", std::move(variants));
    }
    write_bytes_atomic(dest_dir / "pack.json", manifest.dump(2) + "\n");
}

#ifdef _WIN32
IconPack load_embedded_icon_pack() {
    IconPack pack{};
    pack.name = "Archiver Default";
    pack.version = "1.0.0";

    const std::string manifest_text = read_embedded_rcdata(IDR_SVG_PACK_MANIFEST);
    if (const auto parsed = json::parse(manifest_text); parsed && parsed->is_object()) {
        read_pack_metadata(*parsed, pack);
    }

    for (std::size_t i = 0; i < kIconCount; ++i) {
        std::string svg = read_embedded_rcdata(kCatalog[i].resource_id);
        if (!validate_svg_document(svg)) {
            throw ArchiverError::format("embedded SVG resource is invalid for key '" +
                                        std::string(kCatalog[i].key) + "'");
        }
        pack.svgs[i] = std::move(svg);
        std::string png = read_embedded_rcdata(IDR_PNG_APP + static_cast<int>(i), true);
        if (validate_png_icon(png)) {
            pack.pngs[i] = std::move(png);
        }
        for (std::size_t j = 0; j < kOpticalPngSizes.size(); ++j) {
            std::string variant =
                read_embedded_rcdata(kOpticalResourceBases[j] + static_cast<int>(i), true);
            if (png_icon_side(variant) == static_cast<unsigned>(kOpticalPngSizes[j])) {
                pack.png_variants[j][i] = std::move(variant);
            }
        }
    }
    return pack;
}
#endif

}  // namespace archiver::gui
