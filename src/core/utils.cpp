#include "archiver/utils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_set>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace archiver {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kUtf8Bom{"\xEF\xBB\xBF", 3};

[[nodiscard]] std::string_view strip_bom(std::string_view s) noexcept {
    if (s.size() >= kUtf8Bom.size() && s.substr(0, kUtf8Bom.size()) == kUtf8Bom) {
        return s.substr(kUtf8Bom.size());
    }
    return s;
}

[[nodiscard]] std::uint64_t current_pid() noexcept {
#if defined(_WIN32)
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

[[nodiscard]] std::string path_identity_key(const fs::path& p) {
    std::string s = path_to_utf8(p);
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
#if defined(_WIN32)
    return detail::ascii_lower(s);
#else
    return s;
#endif
}

void write_text_atomic(const fs::path& path, std::string_view content) {
    if (path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp = path.parent_path() /
                         utf8_to_path(path_to_utf8(path.filename()) + "." +
                                      std::to_string(current_pid()) + "-" + std::to_string(now) +
                                      ".tmp");
    auto cleanup = make_scope_guard([&]() noexcept {
        std::error_code ec;
        fs::remove(tmp, ec);
    });
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) throw ArchiverError::io("cannot open temp file: " + path_to_utf8(tmp));
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        if (!ofs) throw ArchiverError::io("failed writing temp file: " + path_to_utf8(tmp));
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(path, ec);
        ec.clear();
        fs::rename(tmp, path, ec);
        if (ec) throw ArchiverError::io("failed replacing file: " + ec.message());
    }
    cleanup.dismiss();
}

void append_utf8(std::string& out, char32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.append("\xEF\xBF\xBD");
    }
}

[[nodiscard]] std::vector<char32_t> decode_utf8(std::string_view input) {
    std::vector<char32_t> cps;
    cps.reserve(input.size());
    std::size_t i = 0;
    while (i < input.size()) {
        const auto b0 = static_cast<unsigned char>(input[i]);
        if (b0 < 0x80U) {
            cps.push_back(static_cast<char32_t>(b0));
            ++i;
        } else if ((b0 & 0xE0U) == 0xC0U && i + 1 < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[i + 1]);
            if ((b1 & 0xC0U) == 0x80U) {
                cps.push_back(((static_cast<char32_t>(b0 & 0x1FU) << 6U) |
                               static_cast<char32_t>(b1 & 0x3FU)));
                i += 2;
            } else {
                cps.push_back(U'\uFFFD');
                ++i;
            }
        } else if ((b0 & 0xF0U) == 0xE0U && i + 2 < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[i + 1]);
            const auto b2 = static_cast<unsigned char>(input[i + 2]);
            if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U) {
                cps.push_back(((static_cast<char32_t>(b0 & 0x0FU) << 12U) |
                               (static_cast<char32_t>(b1 & 0x3FU) << 6U) |
                               static_cast<char32_t>(b2 & 0x3FU)));
                i += 3;
            } else {
                cps.push_back(U'\uFFFD');
                ++i;
            }
        } else if ((b0 & 0xF8U) == 0xF0U && i + 3 < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[i + 1]);
            const auto b2 = static_cast<unsigned char>(input[i + 2]);
            const auto b3 = static_cast<unsigned char>(input[i + 3]);
            if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U && (b3 & 0xC0U) == 0x80U) {
                cps.push_back(((static_cast<char32_t>(b0 & 0x07U) << 18U) |
                               (static_cast<char32_t>(b1 & 0x3FU) << 12U) |
                               (static_cast<char32_t>(b2 & 0x3FU) << 6U) |
                               static_cast<char32_t>(b3 & 0x3FU)));
                i += 4;
            } else {
                cps.push_back(U'\uFFFD');
                ++i;
            }
        } else {
            cps.push_back(U'\uFFFD');
            ++i;
        }
    }
    return cps;
}

[[nodiscard]] constexpr char32_t fold_cp(char32_t cp) noexcept {
    if (cp >= U'A' && cp <= U'Z') return cp + (U'a' - U'A');
    return cp;
}

[[nodiscard]] bool glob_cps(std::span<const char32_t> pat, std::span<const char32_t> text) noexcept {
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star_p = std::string::npos;
    std::size_t match_t = 0;

    while (t < text.size()) {
        if (p < pat.size() && pat[p] == U'*') {
            star_p = p++;
            match_t = t;
        } else if (p < pat.size() && (pat[p] == U'?' || fold_cp(pat[p]) == fold_cp(text[t]))) {
            ++p;
            ++t;
        } else if (star_p != std::string::npos) {
            p = star_p + 1;
            t = ++match_t;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == U'*') ++p;
    return p == pat.size();
}

void append_json_escaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (const unsigned char c : s) {
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20U) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out.append(buf, 6);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void dump_json_impl(const json::Value& val, std::string& out, int indent, int depth) {
    auto nl = [&](int lvl) {
        if (indent >= 0) {
            out.push_back('\n');
            out.append(static_cast<std::size_t>(indent * lvl), ' ');
        }
    };
    if (val.is_null()) {
        out.append("null");
    } else if (const auto b = val.as_bool()) {
        out.append(*b ? "true" : "false");
    } else if (val.is_int()) {
        out.append(std::to_string(*val.as_int()));
    } else if (val.is_double()) {
        const double d = *val.as_double();
        if (!std::isfinite(d)) {
            out.append("null");
        } else {
            std::ostringstream oss;
            oss << std::setprecision(15) << d;
            out.append(oss.str());
        }
    } else if (const auto* s = val.as_string()) {
        append_json_escaped(out, *s);
    } else if (const auto* arr = val.as_array()) {
        out.push_back('[');
        if (!arr->empty()) {
            for (std::size_t i = 0; i < arr->size(); ++i) {
                if (i > 0) out.push_back(',');
                nl(depth + 1);
                dump_json_impl((*arr)[i], out, indent, depth + 1);
            }
            nl(depth);
        }
        out.push_back(']');
    } else if (const auto* obj = val.as_object()) {
        out.push_back('{');
        if (!obj->empty()) {
            for (std::size_t i = 0; i < obj->size(); ++i) {
                if (i > 0) out.push_back(',');
                nl(depth + 1);
                append_json_escaped(out, (*obj)[i].first);
                out.push_back(':');
                if (indent >= 0) out.push_back(' ');
                dump_json_impl((*obj)[i].second, out, indent, depth + 1);
            }
            nl(depth);
        }
        out.push_back('}');
    }
}

class JsonParser {
public:
    explicit JsonParser(std::string_view src) noexcept : src_(src) {}

    std::optional<json::Value> parse_root() {
        skip_ws();
        auto v = parse_value(0);
        if (!v) return std::nullopt;
        skip_ws();
        if (pos_ != src_.size()) return std::nullopt;
        return v;
    }

private:
    static constexpr int kMaxDepth = 64;

    void skip_ws() noexcept {
        while (pos_ < src_.size() &&
               (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\r' ||
                src_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool consume(std::string_view tok) noexcept {
        if (src_.substr(pos_, tok.size()) == tok) {
            pos_ += tok.size();
            return true;
        }
        return false;
    }

    std::optional<std::uint16_t> hex4() noexcept {
        if (pos_ + 4 > src_.size()) return std::nullopt;
        std::uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = src_[pos_++];
            v <<= 4U;
            if (c >= '0' && c <= '9') v |= static_cast<std::uint16_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint16_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint16_t>(10 + c - 'A');
            else return std::nullopt;
        }
        return v;
    }

    std::optional<std::string> parse_string() {
        if (pos_ >= src_.size() || src_[pos_] != '"') return std::nullopt;
        ++pos_;
        std::string out;
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20U) return std::nullopt;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= src_.size()) return std::nullopt;
            const char esc = src_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    const auto hi = hex4();
                    if (!hi) return std::nullopt;
                    char32_t cp = *hi;
                    if (cp >= 0xD800U && cp <= 0xDBFFU) {
                        if (!consume("\\u")) return std::nullopt;
                        const auto lo = hex4();
                        if (!lo || *lo < 0xDC00U || *lo > 0xDFFFU) return std::nullopt;
                        cp = 0x10000U + (((cp - 0xD800U) << 10U) | (*lo - 0xDC00U));
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: return std::nullopt;
            }
        }
        return std::nullopt;
    }

    std::optional<json::Value> parse_number() {
        const std::size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size()) return std::nullopt;
        if (src_[pos_] == '0') {
            ++pos_;
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        } else {
            return std::nullopt;
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') return std::nullopt;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') return std::nullopt;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        const std::string_view sv = src_.substr(start, pos_ - start);
        if (!is_float) {
            std::int64_t val = 0;
            const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
            if (ec == std::errc{} && ptr == sv.data() + sv.size()) return json::Value(val);
        }
        std::string tmp(sv);
        char* end = nullptr;
        const double d = std::strtod(tmp.c_str(), &end);
        if (end != tmp.c_str() + tmp.size() || !std::isfinite(d)) return std::nullopt;
        return json::Value(d);
    }

    std::optional<json::Value> parse_value(int depth) {
        if (depth > kMaxDepth) return std::nullopt;
        skip_ws();
        if (pos_ >= src_.size()) return std::nullopt;
        const char c = src_[pos_];
        if (c == '"') {
            auto s = parse_string();
            return s ? std::optional<json::Value>(std::move(*s)) : std::nullopt;
        }
        if (c == '{') {
            ++pos_;
            json::Value obj = json::Value::object();
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return obj;
            }
            while (true) {
                skip_ws();
                auto key = parse_string();
                if (!key) return std::nullopt;
                skip_ws();
                if (pos_ >= src_.size() || src_[pos_] != ':') return std::nullopt;
                ++pos_;
                auto val = parse_value(depth + 1);
                if (!val) return std::nullopt;
                obj.set(std::move(*key), std::move(*val));
                skip_ws();
                if (pos_ >= src_.size()) return std::nullopt;
                if (src_[pos_] == '}') {
                    ++pos_;
                    return obj;
                }
                if (src_[pos_] != ',') return std::nullopt;
                ++pos_;
            }
        }
        if (c == '[') {
            ++pos_;
            json::Value arr = json::Value::array();
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return arr;
            }
            while (true) {
                auto val = parse_value(depth + 1);
                if (!val) return std::nullopt;
                arr.push_back(std::move(*val));
                skip_ws();
                if (pos_ >= src_.size()) return std::nullopt;
                if (src_[pos_] == ']') {
                    ++pos_;
                    return arr;
                }
                if (src_[pos_] != ',') return std::nullopt;
                ++pos_;
            }
        }
        if (consume("true")) return json::Value(true);
        if (consume("false")) return json::Value(false);
        if (consume("null")) return json::Value(nullptr);
        return parse_number();
    }

    std::string_view src_;
    std::size_t pos_{0};
};

[[nodiscard]] std::string escape_csv(std::string_view field) {
    std::string safe(field);
    // Neutralize spreadsheet formula injection (=, +, -, @, tab, CR)
    if (!safe.empty() &&
        (safe[0] == '=' || safe[0] == '+' || safe[0] == '-' || safe[0] == '@' ||
         safe[0] == '\t' || safe[0] == '\r')) {
        safe.insert(safe.begin(), '\'');
    }
    const bool needs_quote = safe.find_first_of(",\"\r\n") != std::string::npos;
    if (!needs_quote) return safe;
    std::string out;
    out.push_back('"');
    for (char c : safe) {
        if (c == '"') out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

[[nodiscard]] std::string escape_html(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out.append("&amp;"); break;
            case '<': out.append("&lt;"); break;
            case '>': out.append("&gt;"); break;
            case '"': out.append("&quot;"); break;
            case '\'': out.append("&#39;"); break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

[[nodiscard]] std::string crc_hex(std::optional<std::uint32_t> crc) {
    if (!crc.has_value()) return {};
    char buf[12]{};
    std::snprintf(buf, sizeof(buf), "%08X", *crc);
    return buf;
}

}  // namespace

// -----------------------------------------------------------------------------
// json::Value methods
// -----------------------------------------------------------------------------
namespace json {

std::optional<bool> Value::as_bool() const noexcept {
    if (const auto* p = std::get_if<bool>(&data_)) return *p;
    return std::nullopt;
}
std::optional<std::int64_t> Value::as_int() const noexcept {
    if (const auto* p = std::get_if<std::int64_t>(&data_)) return *p;
    return std::nullopt;
}
std::optional<double> Value::as_double() const noexcept {
    if (const auto* p = std::get_if<double>(&data_)) return *p;
    if (const auto* p = std::get_if<std::int64_t>(&data_)) return static_cast<double>(*p);
    return std::nullopt;
}
const std::string* Value::as_string() const noexcept { return std::get_if<std::string>(&data_); }
const Value::Array* Value::as_array() const noexcept { return std::get_if<Array>(&data_); }
const Value::Object* Value::as_object() const noexcept { return std::get_if<Object>(&data_); }

const Value* Value::find(std::string_view key) const noexcept {
    const auto* obj = as_object();
    if (!obj) return nullptr;
    for (const auto& [k, v] : *obj) {
        if (k == key) return &v;
    }
    return nullptr;
}

void Value::set(std::string key, Value val) {
    if (!is_object()) data_ = Object{};
    auto& obj = std::get<Object>(data_);
    for (auto& [k, v] : obj) {
        if (k == key) {
            v = std::move(val);
            return;
        }
    }
    obj.emplace_back(std::move(key), std::move(val));
}

void Value::push_back(Value val) {
    if (!is_array()) data_ = Array{};
    std::get<Array>(data_).push_back(std::move(val));
}

std::string Value::dump(int indent) const {
    std::string out;
    dump_json_impl(*this, out, indent, 0);
    return out;
}

std::optional<Value> parse(std::string_view input) {
    JsonParser parser(strip_bom(input));
    return parser.parse_root();
}

}  // namespace json

// -----------------------------------------------------------------------------
// select_matches
// -----------------------------------------------------------------------------
bool select_matches(std::string_view masks, std::string_view name) {
    const auto name_cps = decode_utf8(name);
    std::size_t pos = 0;
    while (pos < masks.size()) {
        while (pos < masks.size() &&
               (masks[pos] == ';' || masks[pos] == ' ' || masks[pos] == '\t' ||
                masks[pos] == '\r' || masks[pos] == '\n')) {
            ++pos;
        }
        if (pos >= masks.size()) break;
        const std::size_t start = pos;
        while (pos < masks.size() && masks[pos] != ';' && masks[pos] != ' ' &&
               masks[pos] != '\t' && masks[pos] != '\r' && masks[pos] != '\n') {
            ++pos;
        }
        const std::string_view tok = masks.substr(start, pos - start);
        if (tok == "*.*") return true;
        const auto pat_cps = decode_utf8(tok);
        if (glob_cps(pat_cps, name_cps)) return true;
    }
    return false;
}

// -----------------------------------------------------------------------------
// Report generation
// -----------------------------------------------------------------------------
ReportFormat report_format_from_path(const fs::path& path) {
    const std::string ext = detail::ascii_lower(path_to_utf8(path.extension()));
    if (ext == ".csv") return ReportFormat::Csv;
    if (ext == ".html" || ext == ".htm") return ReportFormat::Html;
    return ReportFormat::Text;
}

std::string format_human_size(std::uint64_t bytes) {
    static constexpr std::array<const char*, 5> kUnits{"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(bytes);
    std::size_t u = 0;
    while (v >= 1024.0 && u + 1 < kUnits.size()) {
        v /= 1024.0;
        ++u;
    }
    std::ostringstream oss;
    if (u == 0) {
        oss << bytes << " B";
    } else {
        oss << std::fixed << std::setprecision(2) << v << ' ' << kUnits[u];
    }
    return oss.str();
}

std::string generate_report(
    const fs::path& archive_path,
    std::string_view fmt_label,
    std::span<const Entry> entries,
    ReportFormat format) {
    std::size_t file_count = 0;
    std::size_t dir_count = 0;
    std::uint64_t total_size = 0;
    std::uint64_t total_comp = 0;
    for (const auto& e : entries) {
        if (e.is_dir) {
            ++dir_count;
        } else {
            ++file_count;
            total_size += e.size;
            if (e.compressed) total_comp += *e.compressed;
        }
    }

    if (format == ReportFormat::Csv) {
        std::ostringstream oss;
        oss << "Name,Size,Compressed,Modified,CRC32,Encrypted,IsDir\n";
        for (const auto& e : entries) {
            oss << escape_csv(e.name) << ','
                << (e.is_dir ? "0" : std::to_string(e.size)) << ','
                << (e.compressed ? std::to_string(*e.compressed) : "") << ','
                << escape_csv(e.modified.value_or("")) << ','
                << crc_hex(e.crc32) << ','
                << (e.encrypted ? "true" : "false") << ','
                << (e.is_dir ? "true" : "false") << '\n';
        }
        return oss.str();
    }

    if (format == ReportFormat::Html) {
        std::ostringstream oss;
        oss << "<!DOCTYPE html>\n<html lang=\"zh-Hant\">\n<head>\n<meta charset=\"utf-8\">\n"
            << "<title>Archiver Report - " << escape_html(path_to_utf8(archive_path.filename()))
            << "</title>\n<style>body{font-family:system-ui,sans-serif;margin:24px;color:#1f2937}"
            << "table{border-collapse:collapse;width:100%;margin-top:16px}"
            << "th,td{border:1px solid #d1d5db;padding:6px 10px;text-align:left}"
            << "th{background:#f3f4f6}.num{text-align:right;font-variant-numeric:tabular-nums}"
            << "</style>\n</head>\n<body>\n<h1>"
            << escape_html(path_to_utf8(archive_path.filename())) << " (" << escape_html(fmt_label)
            << ")</h1>\n<p>總共 " << file_count << " 個檔案、" << dir_count << " 個資料夾，"
            << total_size << " 位元組（壓縮後 " << total_comp << " 位元組）</p>\n"
            << "<table><thead><tr><th>名稱</th><th class=\"num\">大小</th>"
            << "<th class=\"num\">壓縮後</th><th>修改時間</th><th>CRC32</th><th>加密</th></tr></thead><tbody>\n";
        for (const auto& e : entries) {
            oss << "<tr><td>" << escape_html(e.name) << "</td><td class=\"num\">"
                << (e.is_dir ? "&lt;資料夾&gt;" : std::to_string(e.size))
                << "</td><td class=\"num\">"
                << (e.compressed ? std::to_string(*e.compressed) : "")
                << "</td><td>" << escape_html(e.modified.value_or(""))
                << "</td><td>" << crc_hex(e.crc32)
                << "</td><td>" << (e.encrypted ? "*" : "") << "</td></tr>\n";
        }
        oss << "</tbody></table>\n</body>\n</html>\n";
        return oss.str();
    }

    // Text report
    std::ostringstream oss;
    oss << "壓縮檔: " << path_to_utf8(archive_path) << " (" << fmt_label << ")\n";
    oss << "------------------------------------------------------------------------\n";
    oss << std::left << std::setw(36) << "名稱" << std::right << std::setw(12) << "大小"
        << std::setw(12) << "壓縮後" << "  " << std::left << std::setw(17) << "修改時間"
        << std::setw(10) << "CRC32" << "加密\n";
    for (const auto& e : entries) {
        oss << std::left << std::setw(36) << e.name << std::right << std::setw(12)
            << (e.is_dir ? "<DIR>" : std::to_string(e.size)) << std::setw(12)
            << (e.compressed ? std::to_string(*e.compressed) : "-") << "  " << std::left
            << std::setw(17) << e.modified.value_or("") << std::setw(10) << crc_hex(e.crc32)
            << (e.encrypted ? "*" : "") << '\n';
    }
    oss << "------------------------------------------------------------------------\n";
    oss << "總共 " << file_count << " 個檔案、" << dir_count << " 個資料夾，" << total_size
        << " 個位元組（壓縮後 " << total_comp << " 個位元組）\n";
    return oss.str();
}

// -----------------------------------------------------------------------------
// Settings
// -----------------------------------------------------------------------------
Settings Settings::load_from(const fs::path& dir) {
    Settings s{};
    std::ifstream ifs(dir / "settings.json", std::ios::binary);
    if (!ifs) return s;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const auto parsed = json::parse(oss.str());
    if (!parsed || !parsed->is_object()) return s;

    if (const auto* v = parsed->find("last_format")) {
        if (const auto n = v->as_int(); n && *n >= 0) s.last_format = static_cast<std::size_t>(*n);
    }
    if (const auto* v = parsed->find("preview_visible")) {
        if (const auto b = v->as_bool()) s.preview_visible = *b;
    }
    if (const auto* v = parsed->find("overwrite")) {
        if (const auto* str = v->as_string()) {
            if (const auto ow = parse_overwrite(*str)) s.overwrite = *ow;
        }
    }
    if (const auto* v = parsed->find("test_after")) {
        if (const auto b = v->as_bool()) s.test_after = *b;
    }
    if (const auto* v = parsed->find("recent")) {
        if (const auto* arr = v->as_array()) {
            std::unordered_set<std::string> seen;
            for (const auto& item : *arr) {
                if (const auto* str = item.as_string()) {
                    std::string_view sv(*str);
                    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
                    if (sv.empty()) continue;
                    fs::path p = utf8_to_path(*str);
                    if (seen.insert(path_identity_key(p)).second) {
                        s.recent.push_back(std::move(p));
                        if (s.recent.size() >= kMaxRecent) break;
                    }
                }
            }
        }
    }
    return s;
}

void Settings::save_to(const fs::path& dir) const {
    json::Value obj = json::Value::object();
    obj.set("last_format", static_cast<std::uint64_t>(last_format));
    obj.set("preview_visible", preview_visible);
    obj.set("overwrite", std::string(overwrite_key(overwrite)));
    obj.set("test_after", test_after);
    json::Value arr = json::Value::array();
    for (std::size_t i = 0; i < recent.size() && i < kMaxRecent; ++i) {
        arr.push_back(path_to_utf8(recent[i]));
    }
    obj.set("recent", std::move(arr));
    write_text_atomic(dir / "settings.json", obj.dump(2) + "\n");
}

void Settings::push_recent(const fs::path& path) {
    const std::string k = path_identity_key(path);
    recent.erase(std::remove_if(recent.begin(), recent.end(),
                                [&](const fs::path& q) { return path_identity_key(q) == k; }),
                 recent.end());
    recent.insert(recent.begin(), path);
    if (recent.size() > kMaxRecent) recent.resize(kMaxRecent);
}

// -----------------------------------------------------------------------------
// Favorites
// -----------------------------------------------------------------------------
namespace favorites {

std::optional<fs::path> config_dir_from(const EnvLookup& env) {
    auto get = [&](std::string_view k) -> std::optional<std::string> {
        auto v = env(k);
        if (v && !v->empty()) return v;
        return std::nullopt;
    };
    if (auto d = get("ARCHIVER_CONFIG_DIR")) return utf8_to_path(*d);
#if defined(_WIN32)
    if (auto d = get("APPDATA")) return utf8_to_path(*d) / "Archiver";
    return std::nullopt;
#elif defined(__APPLE__)
    if (auto h = get("HOME")) return utf8_to_path(*h) / "Library/Application Support/Archiver";
    return std::nullopt;
#else
    if (auto x = get("XDG_CONFIG_HOME")) return utf8_to_path(*x) / "archiver";
    if (auto h = get("HOME")) return utf8_to_path(*h) / ".config/archiver";
    return std::nullopt;
#endif
}

std::optional<fs::path> config_dir() {
    return config_dir_from([](std::string_view k) -> std::optional<std::string> {
        const std::string key(k);
        if (const char* v = std::getenv(key.c_str()); v != nullptr && *v != '\0') {
            return std::string(v);
        }
        return std::nullopt;
    });
}

std::vector<fs::path> load_from(const fs::path& dir) {
    std::ifstream ifs(dir / "favorites.txt", std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string content(strip_bom(oss.str()));

    std::vector<fs::path> list;
    std::unordered_set<std::string> seen;
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        std::string_view sv(line);
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
        if (sv.empty()) continue;
        fs::path p = utf8_to_path(line);
        if (seen.insert(path_identity_key(p)).second) {
            list.push_back(std::move(p));
        }
    }
    return list;
}

static void save_favorites(const fs::path& dir, const std::vector<fs::path>& list) {
    std::string text;
    for (const auto& p : list) {
        const std::string s = path_to_utf8(p);
        if (s.find('\n') != std::string::npos || s.find('\r') != std::string::npos) continue;
        text += s;
        text.push_back('\n');
    }
    write_text_atomic(dir / "favorites.txt", text);
}

void add_to(const fs::path& dir, const fs::path& path) {
    auto list = load_from(dir);
    const std::string k = path_identity_key(path);
    for (const auto& p : list) {
        if (path_identity_key(p) == k) return;
    }
    list.push_back(path);
    save_favorites(dir, list);
}

void remove_from(const fs::path& dir, const fs::path& path) {
    auto list = load_from(dir);
    const std::string k = path_identity_key(path);
    const std::size_t orig = list.size();
    list.erase(std::remove_if(list.begin(), list.end(),
                              [&](const fs::path& p) { return path_identity_key(p) == k; }),
               list.end());
    if (list.size() != orig) save_favorites(dir, list);
}

}  // namespace favorites

// -----------------------------------------------------------------------------
// Shell Integration
// -----------------------------------------------------------------------------
namespace shell {

std::string generate_windows_reg(std::string_view exe_path) {
    std::string escaped;
    for (char c : exe_path) {
        if (c == '\\') escaped += "\\\\";
        else escaped.push_back(c);
    }
    std::ostringstream oss;
    oss << "Windows Registry Editor Version 5.00\r\n\r\n";
    oss << "[HKEY_CURRENT_USER\\Software\\Classes\\*\\shell\\Archiver]\r\n"
        << "\"MUIVerb\"=\"Archiver\"\r\n"
        << "\"SubCommands\"=\"\"\r\n"
        << "\"Icon\"=\"" << escaped << ",0\"\r\n\r\n";
    oss << "[HKEY_CURRENT_USER\\Software\\Classes\\*\\shell\\Archiver\\shell\\04_compress]\r\n"
        << "\"MUIVerb\"=\"加入壓縮檔...\"\r\n"
        << "[HKEY_CURRENT_USER\\Software\\Classes\\*\\shell\\Archiver\\shell\\04_compress\\command]\r\n"
        << "@=\"\\\"" << escaped << "\\\" --collect --compress \\\"%1\\\"\"\r\n\r\n";
    oss << "[HKEY_CURRENT_USER\\Software\\Classes\\*\\shell\\Archiver\\shell\\07_zip]\r\n"
        << "\"MUIVerb\"=\"壓縮成同名 .zip\"\r\n"
        << "[HKEY_CURRENT_USER\\Software\\Classes\\*\\shell\\Archiver\\shell\\07_zip\\command]\r\n"
        << "@=\"\\\"" << escaped << "\\\" --collect --compress-to zip \\\"%1\\\"\"\r\n";
    return oss.str();
}

std::string generate_linux_desktop(std::string_view exe_path) {
    std::ostringstream oss;
    oss << "[Desktop Entry]\n"
        << "Type=Application\n"
        << "Name=Archiver\n"
        << "Comment=Cross-platform C++20 Archive Manager\n"
        << "Exec=\"" << exe_path << "\" --open %f\n"
        << "Terminal=false\n"
        << "Categories=Utility;Archiving;Compression;\n"
        << "MimeType=application/zip;application/x-tar;application/gzip;application/x-bzip2;application/zstd;\n";
    return oss.str();
}

std::string generate_nautilus_script(std::string_view exe_path, std::string_view flag) {
    std::ostringstream oss;
    oss << "#!/bin/sh\nexec \"" << exe_path << "\" " << flag << " \"$@\"\n";
    return oss.str();
}

std::string generate_dolphin_servicemenu(std::string_view exe_path) {
    std::ostringstream oss;
    oss << "[Desktop Entry]\nType=Service\nMimeType=application/octet-stream;inode/directory;\n"
        << "Actions=ExtractHere;CompressZip;\nX-KDE-Submenu=Archiver\n\n"
        << "[Desktop Action ExtractHere]\nName=解壓縮到這裡\nExec=\"" << exe_path
        << "\" --extract-here %F\n\n"
        << "[Desktop Action CompressZip]\nName=壓縮成同名 .zip\nExec=\"" << exe_path
        << "\" --compress-to zip %F\n";
    return oss.str();
}

std::string generate_nemo_action(std::string_view exe_path) {
    std::ostringstream oss;
    oss << "[Nemo Action]\nName=Archiver: Extract Here\nExec=\"" << exe_path
        << "\" --extract-here %F\nSelection=any\nExtensions=zip;tar;gz;bz2;zst;\n";
    return oss.str();
}

std::string generate_macos_quick_action_plist(
    std::string_view exe_path,
    std::string_view title,
    std::string_view flag) {
    std::ostringstream oss;
    oss << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<plist version=\"1.0\"><dict><key>NSServices</key><array><dict>"
        << "<key>NSMenuItem</key><dict><key>default</key><string>Archiver - " << title
        << "</string></dict><key>Command</key><string>\"" << exe_path << "\" " << flag
        << " \"$@\"</string></dict></array></dict></plist>\n";
    return oss.str();
}

void register_shell(const fs::path& exe_path) {
#if !defined(_WIN32)
    const char* home = std::getenv("HOME");
    if (!home) throw ArchiverError::io("HOME environment variable not set");
    const fs::path app_dir = fs::path(home) / ".local/share/applications";
    write_text_atomic(app_dir / "archiver.desktop",
                      generate_linux_desktop(path_to_utf8(exe_path)));
#else
    (void)exe_path;
#endif
}

void unregister_shell() {
#if !defined(_WIN32)
    const char* home = std::getenv("HOME");
    if (!home) return;
    std::error_code ec;
    fs::remove(fs::path(home) / ".local/share/applications/archiver.desktop", ec);
#endif
}

}  // namespace shell

}  // namespace archiver
