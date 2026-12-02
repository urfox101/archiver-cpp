#include <sstream>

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
const std::string classes = "Software\\Classes\\";

struct RegistryValue {
    std::string key;
    std::string name;  // The empty name denotes the default value.
    std::string text;
};

std::vector<RegistryValue> registration(const std::string& exe) {
    const std::string quoted = "\"" + exe + "\"";
    const std::string id = classes + prog_id;
    const std::string icon = quoted + ",0";
    std::vector<RegistryValue> values{
        {owner_key, "ShellExecutable", exe},
        {id, "", "Archiver archive"},
        {id + "\\DefaultIcon", "", icon},
        {id + "\\shell\\open\\command", "", quoted + " --open \"%1\""},
        {capabilities, "ApplicationName", "Archiver"},
        {capabilities, "ApplicationDescription", "Open, compress and extract archives"},
        {capabilities, "ApplicationIcon", icon},
        {"Software\\RegisteredApplications", "Archiver", capabilities},
    };
    const auto verb = [&](const std::string& key, const char* title, const char* flag) {
        values.push_back({key, "MUIVerb", title});
        values.push_back({key, "Icon", icon});
        values.push_back({key, "MultiSelectModel", "Single"});
        values.push_back({key + "\\command", "", quoted + " " + flag + " \"%1\""});
    };
    for (const auto* type : {"*", "Directory"}) {
        verb(classes + type + "\\shell\\Archiver.Compress", "Archiver：壓縮成 ZIP",
             "--shell-compress");
    }
    for (const auto* ext : extensions) {
        values.push_back({classes + ext + "\\OpenWithProgids", prog_id, ""});
        values.push_back({std::string(capabilities) + "\\FileAssociations", ext, prog_id});
        verb(classes + "SystemFileAssociations\\" + ext + "\\shell\\Archiver.Extract",
             "Archiver：解壓縮到資料夾", "--shell-extract");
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
#endif
}  // namespace

std::string generate_windows_reg(std::string_view exe_path) {
    std::ostringstream out;
    out << "Windows Registry Editor Version 5.00\r\n";
    for (const auto& value : registration(std::string(exe_path))) {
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
    const auto values = registration(path_to_utf8(exe_path));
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
    const auto values = registration(path_to_utf8(executable_path()));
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
    for (auto it = values.rbegin(); it != values.rend() - 1; ++it) remove(*it);
    // Keep the owner marker if a value could not be removed, so a retry can finish.
    if (errors.empty()) remove(values.front());
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    if (!errors.empty()) throw ArchiverError::io("Explorer cleanup incomplete:" + errors);
}
#endif
}  // namespace archiver::shell
