#pragma once

#include "archiver/types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace archiver {

// -----------------------------------------------------------------------------
// Minimal self-contained RFC 8259 JSON value, serializer, and parser
// -----------------------------------------------------------------------------
namespace json {

class Value {
public:
    using Array = std::vector<Value>;
    using Object = std::vector<std::pair<std::string, Value>>;
    using Storage = std::variant<
        std::nullptr_t,
        bool,
        std::int64_t,
        double,
        std::string,
        Array,
        Object>;

    Value() = default;
    Value(std::nullptr_t) noexcept : data_(nullptr) {}
    Value(bool b) noexcept : data_(b) {}
    Value(int v) noexcept : data_(static_cast<std::int64_t>(v)) {}
    Value(std::int64_t v) noexcept : data_(v) {}
    // Values above INT64_MAX are stored as double: the sign and magnitude stay right
    // (at double precision) instead of wrapping to a negative integer.
    Value(std::uint64_t v) noexcept
        : data_(v <= static_cast<std::uint64_t>(INT64_MAX) ? Storage(static_cast<std::int64_t>(v))
                                                           : Storage(static_cast<double>(v))) {}
    Value(double v) noexcept : data_(v) {}
    Value(const char* s) : data_(std::string(s ? s : "")) {}
    Value(std::string_view s) : data_(std::string(s)) {}
    Value(std::string s) noexcept : data_(std::move(s)) {}
    Value(Array arr) noexcept : data_(std::move(arr)) {}
    Value(Object obj) noexcept : data_(std::move(obj)) {}

    [[nodiscard]] static Value array() { return Value(Array{}); }
    [[nodiscard]] static Value object() { return Value(Object{}); }

    [[nodiscard]] bool is_null() const noexcept {
        return std::holds_alternative<std::nullptr_t>(data_);
    }
    [[nodiscard]] bool is_bool() const noexcept {
        return std::holds_alternative<bool>(data_);
    }
    [[nodiscard]] bool is_int() const noexcept {
        return std::holds_alternative<std::int64_t>(data_);
    }
    [[nodiscard]] bool is_double() const noexcept {
        return std::holds_alternative<double>(data_);
    }
    [[nodiscard]] bool is_string() const noexcept {
        return std::holds_alternative<std::string>(data_);
    }
    [[nodiscard]] bool is_array() const noexcept {
        return std::holds_alternative<Array>(data_);
    }
    [[nodiscard]] bool is_object() const noexcept {
        return std::holds_alternative<Object>(data_);
    }

    [[nodiscard]] std::optional<bool> as_bool() const noexcept;
    [[nodiscard]] std::optional<std::int64_t> as_int() const noexcept;
    [[nodiscard]] std::optional<double> as_double() const noexcept;
    [[nodiscard]] const std::string* as_string() const noexcept;
    [[nodiscard]] const Array* as_array() const noexcept;
    [[nodiscard]] const Object* as_object() const noexcept;
    [[nodiscard]] const Value* find(std::string_view key) const noexcept;

    void set(std::string key, Value val);
    void push_back(Value val);

    // indent < 0 emits compact single-line JSON; indent >= 0 pretty-prints.
    [[nodiscard]] std::string dump(int indent = -1) const;

private:
    Storage data_{nullptr};
};

[[nodiscard]] std::optional<Value> parse(std::string_view input);

}  // namespace json

// -----------------------------------------------------------------------------
// WinRAR file-mask globbing (UTF-8 codepoint-aware, iterative backtracking)
// -----------------------------------------------------------------------------
[[nodiscard]] bool select_matches(std::string_view masks, std::string_view name);

// -----------------------------------------------------------------------------
// Report generation (TXT, RFC 4180 CSV + formula guard, XSS-safe HTML)
// -----------------------------------------------------------------------------
enum class ReportFormat {
    Text,
    Csv,
    Html,
};

[[nodiscard]] ReportFormat report_format_from_path(const std::filesystem::path& path);

[[nodiscard]] std::string generate_report(
    const std::filesystem::path& archive_path,
    std::string_view fmt_label,
    std::span<const Entry> entries,
    ReportFormat format);

[[nodiscard]] std::string format_human_size(std::uint64_t bytes);

// -----------------------------------------------------------------------------
// Settings & Favorites persistence
// -----------------------------------------------------------------------------
struct Settings {
    static constexpr std::size_t kMaxRecent = 8;

    std::size_t last_format{0};
    bool preview_visible{true};
    Overwrite overwrite{Overwrite::Replace};
    bool test_after{false};
    std::vector<std::filesystem::path> recent{};

    bool operator==(const Settings&) const = default;

    [[nodiscard]] static Settings load_from(const std::filesystem::path& dir);
    void save_to(const std::filesystem::path& dir) const;
    void push_recent(const std::filesystem::path& path);
};

namespace favorites {

using EnvLookup = std::function<std::optional<std::string>(std::string_view)>;

[[nodiscard]] std::optional<std::filesystem::path> config_dir_from(const EnvLookup& env);
[[nodiscard]] std::optional<std::filesystem::path> config_dir();
[[nodiscard]] std::vector<std::filesystem::path> load_from(const std::filesystem::path& dir);
void add_to(const std::filesystem::path& dir, const std::filesystem::path& path);
void remove_from(const std::filesystem::path& dir, const std::filesystem::path& path);

}  // namespace favorites

// -----------------------------------------------------------------------------
// Cross-platform Shell Integration (Windows HKCU, Linux DEs, macOS Finder)
// -----------------------------------------------------------------------------
namespace shell {

// Returns true when the executable carries the RT_GROUP_ICON with that ID.
using IconProbe = std::function<bool(int resource_id)>;

// Explorer registration (.reg). The one-argument form probes the running
// executable's icon resources; tests inject a deterministic probe.
[[nodiscard]] std::string generate_windows_reg(std::string_view exe_path);
[[nodiscard]] std::string generate_windows_reg(std::string_view exe_path,
                                               const IconProbe& icon_exists);
[[nodiscard]] std::string generate_linux_desktop(std::string_view exe_path);
[[nodiscard]] std::string generate_nautilus_script(std::string_view exe_path, std::string_view flag);
[[nodiscard]] std::string generate_dolphin_servicemenu(std::string_view exe_path);
[[nodiscard]] std::string generate_nemo_action(std::string_view exe_path);
[[nodiscard]] std::string generate_macos_quick_action_plist(
    std::string_view exe_path,
    std::string_view title,
    std::string_view flag);

void register_shell(const std::filesystem::path& exe_path);
void unregister_shell();
#ifdef _WIN32
[[nodiscard]] std::filesystem::path executable_path();
#endif

}  // namespace shell

}  // namespace archiver
