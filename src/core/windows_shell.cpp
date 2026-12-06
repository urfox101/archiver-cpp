#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "archiver/utils.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// Shell headers depend on the Win32 declarations above.
#include <shlobj.h>
#include <shlwapi.h>
#endif

namespace archiver::shell {
namespace {

constexpr const char* extensions[] = {".zip",  ".jar", ".tar", ".tgz", ".tbz", ".tbz2",
                                      ".tzst", ".gz",  ".bz2", ".zst", ".zstd"};
constexpr auto prog_id = "Archiver.Archive";
constexpr auto capabilities = "Software\\Archiver\\Capabilities";
constexpr auto owner_key = "Software\\Archiver";
constexpr auto owner_value = "ShellExecutable";
const std::string classes = "Software\\Classes\\";

struct RegistryValue {
    std::string key;
    std::string name;  // The empty name denotes the default value.
    std::string text;
};

// Resource IDs of the Explorer menu icons embedded in archiver.exe (see
// src/gui/resource_ids.hpp). A verb uses its own icon when the running
// executable carries that RT_GROUP_ICON, and the first icon otherwise.
constexpr int kIconMenuRoot = 110;
constexpr int kIconOpen = 111;
constexpr int kIconExtractFiles = 112;
constexpr int kIconExtractHere = 113;
constexpr int kIconExtractFolder = 114;
constexpr int kIconTest = 115;
constexpr int kIconAdd = 116;
constexpr int kIconAddZip = 117;
constexpr int kIconHash = 118;
constexpr int kIconFileType = 120;

bool runtime_icon_probe(int resource_id) {
#ifdef _WIN32
    return FindResourceW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(resource_id),
                         MAKEINTRESOURCEW(14) /* RT_GROUP_ICON */) != nullptr;
#else
    (void)resource_id;
    return false;
#endif
}

struct MenuVerb {
    const char* key;    // Sub-key name; the numeric prefix fixes the menu order.
    const char* title;  // MUIVerb text shown in Explorer.
    int icon;
    const char* args;  // Arguments placed before "%1"; empty for a nested submenu.
    std::vector<MenuVerb> children{};
};

// One cascading "Archiver" submenu per association class, like WinRAR and
// 7-Zip. Archive types get the extract verbs on top of the add verbs; Explorer
// shows a single submenu because the verb names are identical.
std::vector<MenuVerb> add_verbs() {
    return {
        {"60_add", "加入壓縮檔…", kIconAdd, "--compress"},
        {"70_add_zip", "加入「名稱.zip」", kIconAddZip, "--shell-compress"},
        {"80_hash",
         "CRC / SHA",
         kIconHash,
         "",
         {{"10_crc32", "CRC-32", kIconHash, "--shell-hash crc32"},
          {"20_sha256", "SHA-256", kIconHash, "--shell-hash sha256"}}},
    };
}

std::vector<MenuVerb> archive_verbs() {
    std::vector<MenuVerb> verbs{
        {"10_open", "開啟壓縮檔", kIconOpen, "--open"},
        {"20_extract_files", "解壓縮檔案…", kIconExtractFiles, "--extract-to"},
        {"30_extract_here", "解壓縮到此處", kIconExtractHere, "--shell-extract-here"},
        {"40_extract_folder", "解壓縮到「壓縮檔名稱\\」", kIconExtractFolder, "--shell-extract"},
        {"50_test", "測試壓縮檔", kIconTest, "--shell-test"},
    };
    for (auto& verb : add_verbs()) verbs.push_back(std::move(verb));
    return verbs;
}

class MenuIcons {
public:
    MenuIcons(std::string quoted_exe, const IconProbe& probe)
        : quoted_(std::move(quoted_exe)), probe_(probe) {}
    [[nodiscard]] std::string operator()(int resource_id) const {
        return probe_ && probe_(resource_id) ? quoted_ + ",-" + std::to_string(resource_id)
                                             : quoted_ + ",0";
    }

private:
    std::string quoted_;
    const IconProbe& probe_;
};

void append_menu(std::vector<RegistryValue>& values, const std::string& key, const char* title,
                 const std::string& icon, const std::vector<MenuVerb>& verbs,
                 const std::string& quoted, const MenuIcons& menu_icon) {
    values.push_back({key, "MUIVerb", title});
    values.push_back({key, "Icon", icon});
    values.push_back({key, "SubCommands", ""});
    for (const auto& verb : verbs) {
        const std::string child = key + "\\shell\\" + verb.key;
        if (!verb.children.empty()) {
            append_menu(values, child, verb.title, menu_icon(verb.icon), verb.children, quoted,
                        menu_icon);
            continue;
        }
        values.push_back({child, "MUIVerb", verb.title});
        values.push_back({child, "Icon", menu_icon(verb.icon)});
        values.push_back({child, "MultiSelectModel", "Single"});
        values.push_back({child + "\\command", "", quoted + " " + verb.args + " \"%1\""});
    }
}

std::vector<RegistryValue> registration(const std::string& exe, const IconProbe& probe) {
    const std::string quoted = "\"" + exe + "\"";
    const MenuIcons menu_icon(quoted, probe);
    const std::string id = classes + prog_id;
    const std::string icon = quoted + ",0";
    std::vector<RegistryValue> values{
        {owner_key, owner_value, exe},
        {id, "", "Archiver archive"},
        {id + "\\DefaultIcon", "", menu_icon(kIconFileType)},
        {id + "\\shell\\open\\command", "", quoted + " --open \"%1\""},
        {capabilities, "ApplicationName", "Archiver"},
        {capabilities, "ApplicationDescription", "Open, compress and extract archives"},
        {capabilities, "ApplicationIcon", icon},
        {"Software\\RegisteredApplications", "Archiver", capabilities},
    };
    const auto root_icon = menu_icon(kIconMenuRoot);
    for (const auto* type : {"*", "Directory"}) {
        append_menu(values, classes + type + "\\shell\\Archiver", "Archiver", root_icon,
                    add_verbs(), quoted, menu_icon);
    }
    const auto verbs = archive_verbs();
    for (const auto* ext : extensions) {
        values.push_back({classes + ext + "\\OpenWithProgids", prog_id, ""});
        values.push_back({std::string(capabilities) + "\\FileAssociations", ext, prog_id});
        append_menu(values, classes + "SystemFileAssociations\\" + ext + "\\shell\\Archiver",
                    "Archiver", root_icon, verbs, quoted, menu_icon);
    }
    return values;
}

std::string reg_quote(std::string_view text) {
    std::string escaped = "\"";
    for (char c : text) {
        if (c == '\\' || c == '"') escaped += '\\';
        escaped += c;
    }
    return escaped + '"';
}

#ifdef _WIN32
std::wstring wide(const std::string& text) {
    return utf8_to_path(text).native();
}

void check_registry(LSTATUS status, const std::string& key) {
    if (status != ERROR_SUCCESS) {
        throw ArchiverError::io("Registry " + key + ": Windows error " + std::to_string(status));
    }
}

bool missing(LSTATUS status) {
    return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}

std::string previous_shell_executable() {
    const auto key = wide(owner_key);
    const auto name = wide(owner_value);
    constexpr DWORD max_path_bytes = 32768U * sizeof(wchar_t);
    DWORD bytes{};
    auto status = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name.c_str(), RRF_RT_REG_SZ,
                               nullptr, nullptr, &bytes);
    if (missing(status) || status == ERROR_UNSUPPORTED_TYPE) return {};
    check_registry(status, owner_key);
    if (bytes < 2 * sizeof(wchar_t) || bytes > max_path_bytes || bytes % sizeof(wchar_t) != 0) {
        return {};
    }
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    status = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name.c_str(), RRF_RT_REG_SZ, nullptr,
                          value.data(), &bytes);
    if (missing(status) || status == ERROR_MORE_DATA || status == ERROR_UNSUPPORTED_TYPE) return {};
    check_registry(status, owner_key);
    if (bytes < 2 * sizeof(wchar_t) || bytes % sizeof(wchar_t) != 0) return {};
    value.resize(bytes / sizeof(wchar_t) - 1);
    if (value.find(L'\0') != std::wstring::npos) return {};
    const std::filesystem::path path(value);
    if (!path.is_absolute() ||
        CompareStringOrdinal(path.filename().c_str(), -1, L"archiver.exe", -1, TRUE) != CSTR_EQUAL) {
        return {};
    }
    return path_to_utf8(path);
}

void set_value(const RegistryValue& value) {
    const auto data = wide(value.text);
    check_registry(RegSetKeyValueW(HKEY_CURRENT_USER, wide(value.key).c_str(),
                                   wide(value.name).c_str(), REG_SZ, data.c_str(),
                                   static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t))),
                   value.key);
}

bool matches(const RegistryValue& value) {
    const auto expected = wide(value.text);
    std::vector<wchar_t> buffer(expected.size() + 1);
    DWORD bytes = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
    const auto status =
        RegGetValueW(HKEY_CURRENT_USER, wide(value.key).c_str(), wide(value.name).c_str(),
                     RRF_RT_REG_SZ, nullptr, buffer.data(), &bytes);
    if (missing(status) || status == ERROR_MORE_DATA || status == ERROR_UNSUPPORTED_TYPE)
        return false;
    check_registry(status, value.key);
    return bytes == buffer.size() * sizeof(wchar_t) && expected == buffer.data();
}

bool has_value(HKEY hive, const std::string& key, const wchar_t* name) {
    DWORD bytes{};
    const auto status = RegGetValueW(hive, wide(key).c_str(), name, RRF_RT_ANY | RRF_NOEXPAND,
                                     nullptr, nullptr, &bytes);
    if (missing(status)) return false;
    check_registry(status, key);
    return true;
}

void remove_value(const RegistryValue& value) {
    if (!matches(value)) return;
    const auto status =
        RegDeleteKeyValueW(HKEY_CURRENT_USER, wide(value.key).c_str(), wide(value.name).c_str());
    if (!missing(status)) check_registry(status, value.key);
    // A non-empty key may contain other applications' or the user's values.
    // Prune empty per-type scaffolding, stopping before shared registry roots.
    std::string key = value.key;
    while (key != "Software" && key != "Software\\RegisteredApplications" &&
           key != "Software\\Classes" && key != "Software\\Classes\\SystemFileAssociations" &&
           SHDeleteEmptyKeyW(HKEY_CURRENT_USER, wide(key).c_str()) == ERROR_SUCCESS) {
        key.resize(key.rfind('\\'));
    }
}

// The v1.1-v1.2 flat verbs can share a key name with another handler. Check the
// entire command before touching metadata, and remove the command last for retry.
void remove_legacy_verbs(const std::string& exe) {
    const std::string quoted = "\"" + exe + "\"";
    const auto remove_verb = [&](const std::string& key, const char* title, const char* flag) {
        const RegistryValue command{key + "\\command", "", quoted + " " + flag + " \"%1\""};
        if (!matches(command)) return;
        remove_value({key, "MUIVerb", title});
        remove_value({key, "Icon", quoted + ",0"});
        remove_value({key, "MultiSelectModel", "Single"});
        remove_value(command);
    };
    for (const auto* type : {"*", "Directory"}) {
        remove_verb(classes + type + "\\shell\\Archiver.Compress", "Archiver：壓縮成 ZIP",
                    "--shell-compress");
    }
    for (const auto* ext : extensions) {
        remove_verb(classes + "SystemFileAssociations\\" + ext + "\\shell\\Archiver.Extract",
                    "Archiver：解壓縮到資料夾", "--shell-extract");
    }
}
#endif
}  // namespace

std::string generate_windows_reg(std::string_view exe_path) {
    return generate_windows_reg(exe_path, IconProbe{runtime_icon_probe});
}

std::string generate_windows_reg(std::string_view exe_path, const IconProbe& icon_exists) {
    std::ostringstream out;
    out << "Windows Registry Editor Version 5.00\r\n";
    for (const auto& value : registration(std::string(exe_path), icon_exists)) {
        out << "\r\n[HKEY_CURRENT_USER\\" << value.key << "]\r\n"
            << (value.name.empty() ? "@" : reg_quote(value.name)) << '=' << reg_quote(value.text)
            << "\r\n";
    }
    return out.str();
}

#ifdef _WIN32
std::filesystem::path executable_path() {
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const auto size =
            GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (!size) throw ArchiverError::io("Cannot resolve the Archiver executable path");
        if (size < buffer.size()) return std::wstring(buffer.data(), size);
        buffer.resize(buffer.size() * 2);
    }
}

void register_shell(const std::filesystem::path& exe_path) {
    const auto exe = path_to_utf8(exe_path);
    const auto previous_exe = previous_shell_executable();
    if (!previous_exe.empty() && previous_exe != exe) remove_legacy_verbs(previous_exe);
    remove_legacy_verbs(exe);
    const auto values = registration(exe, IconProbe{runtime_icon_probe});
    for (const auto& value : values) set_value(value);
    for (const auto* ext : extensions) {
        const std::string choice =
            std::string("Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\") +
            ext + "\\UserChoice";
        if (!has_value(HKEY_CLASSES_ROOT, ext, nullptr) &&
            !has_value(HKEY_CURRENT_USER, choice, L"ProgId")) {
            set_value({classes + ext, "", prog_id});
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

void unregister_shell() {
    const auto exe = path_to_utf8(executable_path());
    const auto values = registration(exe, IconProbe{runtime_icon_probe});
    // An older or portable copy must not remove another installation's registration.
    if (!matches(values.front())) return;
    std::string errors;
    const auto remove = [&](const RegistryValue& value) {
        try {
            remove_value(value);
        } catch (const ArchiverError& error) {
            errors += '\n';
            errors += error.what();
        }
    };
    for (const auto* ext : extensions) remove({classes + ext, "", prog_id});
    try {
        remove_legacy_verbs(exe);
    } catch (const ArchiverError& error) {
        errors += '\n';
        errors += error.what();
    }
    for (auto it = values.rbegin(); it != values.rend() - 1; ++it) remove(*it);
    // Keep the owner marker if a value could not be removed, so a retry can finish.
    if (errors.empty()) remove(values.front());
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    if (!errors.empty()) throw ArchiverError::io("Explorer cleanup incomplete:" + errors);
}
#endif
}  // namespace archiver::shell
