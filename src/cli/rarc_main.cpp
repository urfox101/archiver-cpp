#include "archiver/archive_ops.hpp"
#include "archiver/cli_compat.hpp"
#include "archiver/hash.hpp"
#include "archiver/utils.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr int kExitOk = 0;
constexpr int kExitFailed = 1;
constexpr int kExitUsage = 2;
constexpr int kExitPassword = 3;
constexpr int kExitPartial = 4;

void print_usage() {
    std::cout
        << "rarc " ARCHIVER_VERSION " — Archiver CLI (壓縮檔命令列工具)\n\n"
        << "Usage: rarc [--json] <command> [args...]\n\n"
        << "Commands:\n"
        << "  l  <archive> [-p password]                              列出內容\n"
        << "  t  <archive> [-p password]                              測試壓縮檔完整性\n"
        << "  x  <archive> [-o dir] [-p pw] [--overwrite replace|skip|rename] [entries|masks...]\n"
        << "                                                          解壓縮（保留路徑）\n"
        << "  e  <archive> [same options as x]                        解壓縮（不含路徑，全部放入輸出資料夾）\n"
        << "  c  <output> <inputs...> [-f fmt] [-l level] [-p password] 建立壓縮檔\n"
        << "  a  <archive> <inputs...> [--prefix dir] [-f fmt] [-l lvl] [-p pw]\n"
        << "                                                          加入檔案（壓縮檔不存在時建立）\n"
        << "  h  <files/folders...> [--algo crc32|sha1|sha256]        計算檔案 CRC/SHA 校驗值\n"
        << "  d  <archive> <entries...> [-p password]                 刪除壓縮檔內項目\n"
        << "  comment show <archive>                                  顯示 ZIP 註解\n"
        << "  comment set <archive> -m <message>                      設定 ZIP 註解\n"
        << "  ce <inputs...> -f <fmt> [-o dir] [-l lvl] [-p pw]       分批壓縮\n"
        << "  xe <archives...> [-o dir] [-p pw] [--overwrite mode]    分批解壓縮\n"
        << "  rn <archive> <from> <to> [-p password]                  重新命名項目\n"
        << "  cv <input> [output] [-f fmt] [-l lvl] [-p pw] [--src-password pw]\n"
        << "                                                          轉換壓縮檔格式\n"
        << "  report <archive> [-o file.txt|csv|html] [-p password]   產生內容報告\n"
        << "  preview <archive> <entry> [--max N] [-p password]       預覽單一項目\n"
        << "  info <archive> [-p password]                            顯示壓縮檔統計資訊\n\n"
        << "  l/x/e filters: --include <mask> --exclude <mask> (repeatable)\n\n"
        << "7-Zip / WinRAR switches are accepted as well, for example:\n"
        << "  rarc x backup.zip -oout -pSecret -y -x!*.log     rarc a docs.zip docs -tzip -mx9\n"
        << "  rarc e photos.tar.gz -oflat -aou -i!*.jpg        rarc h -scrcSHA256 file.iso\n"
        << "  -o<dir> -p<pw> -mx<N> -m<N> -t<type> -y -aoa -aos -aou -aot -o+ -o- -i!m -x!m -ir!m\n"
        << "  -xr!m -n<m> -x<m> -scrc<method> -r -bd (always recursive)\n\n"
        << "Exit codes: 0 ok | 1 failed | 2 usage error | 3 password error | 4 partial batch\n";
}

int exit_code_for(archiver::ErrorKind kind) noexcept {
    return (kind == archiver::ErrorKind::Password) ? kExitPassword : kExitFailed;
}

int emit_error(bool json_out, archiver::ErrorKind kind, const std::string& msg) {
    if (json_out) {
        archiver::json::Value v = archiver::json::Value::object();
        v.set("ok", false);
        v.set("error", msg);
        v.set("kind", std::string(archiver::error_kind_key(kind)));
        std::cout << v.dump() << '\n';
    } else {
        std::cerr << "error: " << msg << '\n';
    }
    return exit_code_for(kind);
}

int emit_usage_error(const std::string& msg) {
    std::cerr << "usage error: " << msg << "\nTry 'rarc --help' for usage.\n";
    return kExitUsage;
}

int emit_batch(bool json_out, const std::vector<archiver::BatchItemResult>& rs) {
    std::size_t failed = 0;
    std::size_t pw_failed = 0;
    for (const auto& r : rs) {
        if (!r.ok) {
            ++failed;
            if (r.error_kind == archiver::ErrorKind::Password) ++pw_failed;
        }
    }

    if (json_out) {
        archiver::json::Value arr = archiver::json::Value::array();
        for (const auto& r : rs) {
            archiver::json::Value item = archiver::json::Value::object();
            item.set("input", archiver::path_to_utf8(r.input));
            item.set("output", archiver::path_to_utf8(r.output));
            item.set("ok", r.ok);
            if (!r.ok) {
                item.set("error", r.error_message);
                item.set("kind", std::string(archiver::error_kind_key(
                                     r.error_kind.value_or(archiver::ErrorKind::Format))));
            }
            arr.push_back(std::move(item));
        }
        archiver::json::Value root = archiver::json::Value::object();
        root.set("ok", failed == 0);
        root.set("total", static_cast<std::uint64_t>(rs.size()));
        root.set("failed", static_cast<std::uint64_t>(failed));
        root.set("results", std::move(arr));
        std::cout << root.dump() << '\n';
    } else {
        for (const auto& r : rs) {
            if (r.ok) {
                std::cout << "OK   " << archiver::path_to_utf8(r.input) << " -> "
                          << archiver::path_to_utf8(r.output) << '\n';
            } else {
                std::cout << "FAIL " << archiver::path_to_utf8(r.input) << ": "
                          << r.error_message << '\n';
            }
        }
    }

    if (failed == 0) return kExitOk;
    if (failed < rs.size()) return kExitPartial;
    if (pw_failed == failed) return kExitPassword;
    return kExitFailed;
}

std::optional<int> parse_int_arg(std::string_view s) {
    try {
        std::size_t idx = 0;
        const int v = std::stoi(std::string(s), &idx);
        if (idx == s.size()) return v;
    } catch (...) {
    }
    return std::nullopt;
}

// Applies a 7-Zip style `-t<type>`: adds the extension when the name has none
// and rejects a name whose extension names another format.
std::optional<std::string> apply_archive_type(fs::path& archive,
                                              const std::optional<archiver::Format>& type) {
    if (!type) return std::nullopt;
    const auto current = archiver::detect_format(archive);
    if (!current) {
        archive += archiver::utf8_to_path("." + std::string(archiver::extension(*type)));
        return std::nullopt;
    }
    if (*current != *type) {
        return "archive name " + archiver::path_to_utf8(archive.filename()) + " does not match type " +
               std::string(archiver::extension(*type));
    }
    return std::nullopt;
}

}  // namespace

int main(int argc, char** argv) {
    bool json_out = false;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string a(argv[i]);
        if (a == "--json") {
            json_out = true;
        } else {
            args.push_back(std::move(a));
        }
    }

    if (args.empty() || args[0] == "-h" || args[0] == "--help") {
        print_usage();
        return kExitOk;
    }
    if (args[0] == "-V" || args[0] == "--version") {
        std::cout << "rarc " ARCHIVER_VERSION "\n";
        return kExitOk;
    }

    const std::string cmd = args[0];
    {
        const std::vector<std::string> rest(args.begin() + 1, args.end());
        auto normalized = archiver::cli::normalize_switches(rest);
        if (normalized.error) return emit_usage_error(*normalized.error);
        args.resize(1);
        args.insert(args.end(), normalized.args.begin(), normalized.args.end());
    }
    const auto progress = archiver::Progress::none();

    try {
        if (cmd == "l") {
            std::optional<fs::path> archive;
            std::optional<std::string> pw;
            archiver::ExtractOptions filter{};
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (args[i] == "--include" && i + 1 < args.size()) {
                    filter.include.push_back(args[++i]);
                } else if (args[i] == "--exclude" && i + 1 < args.size()) {
                    filter.exclude.push_back(args[++i]);
                } else if (!args[i].starts_with("-") && !archive) {
                    archive = archiver::utf8_to_path(args[i]);
                } else if (!args[i].starts_with("-")) {
                    filter.include.push_back(args[i]);
                } else {
                    return emit_usage_error("unexpected argument for 'l': " + args[i]);
                }
            }
            if (!archive) return emit_usage_error("'l' requires <archive>");
            auto entries = archiver::list(*archive, pw);
            std::erase_if(entries, [&](const archiver::Entry& e) {
                return !archiver::entry_passes_filters(filter, e.name);
            });
            if (json_out) {
                archiver::json::Value arr = archiver::json::Value::array();
                for (const auto& e : entries) {
                    archiver::json::Value item = archiver::json::Value::object();
                    item.set("name", e.name);
                    item.set("size", e.size);
                    if (e.compressed) item.set("compressed", *e.compressed);
                    else item.set("compressed", nullptr);
                    if (e.modified) item.set("modified", *e.modified);
                    else item.set("modified", nullptr);
                    item.set("is_dir", e.is_dir);
                    if (e.crc32) {
                        char buf[12]{};
                        std::snprintf(buf, sizeof(buf), "%08x", *e.crc32);
                        item.set("crc32", std::string(buf));
                    } else {
                        item.set("crc32", nullptr);
                    }
                    item.set("encrypted", e.encrypted);
                    arr.push_back(std::move(item));
                }
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("archive", archiver::path_to_utf8(*archive));
                root.set("count", static_cast<std::uint64_t>(entries.size()));
                root.set("entries", std::move(arr));
                std::cout << root.dump() << '\n';
            } else {
                for (const auto& e : entries) {
                    std::cout << std::setw(12) << e.size << ' ' << std::setw(12)
                              << (e.compressed ? std::to_string(*e.compressed) : "-") << ' '
                              << std::left << std::setw(16) << e.modified.value_or("") << std::right
                              << ' ' << e.name << (e.is_dir && !e.name.ends_with("/") ? "/" : "")
                              << '\n';
                }
            }
            return kExitOk;
        }

        if (cmd == "t") {
            std::optional<fs::path> archive;
            std::optional<std::string> pw;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (!args[i].starts_with("-") && !archive) {
                    archive = archiver::utf8_to_path(args[i]);
                } else {
                    return emit_usage_error("unexpected argument for 't': " + args[i]);
                }
            }
            if (!archive) return emit_usage_error("'t' requires <archive>");
            const auto tested = archiver::test(*archive, pw, progress);
            if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("archive", archiver::path_to_utf8(*archive));
                root.set("tested", tested);
                std::cout << root.dump() << '\n';
            } else {
                std::cout << "OK   " << archiver::path_to_utf8(*archive) << " (" << tested
                          << " files tested)\n";
            }
            return kExitOk;
        }

        if (cmd == "x" || cmd == "e") {
            std::optional<fs::path> archive;
            fs::path out_dir(".");
            std::optional<std::string> pw;
            archiver::Overwrite ow = archiver::Overwrite::Replace;
            std::vector<std::string> selected;
            archiver::ExtractOptions opts{};
            opts.flatten = (cmd == "e");

            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-o" || args[i] == "--out") && i + 1 < args.size()) {
                    out_dir = archiver::utf8_to_path(args[++i]);
                } else if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (args[i] == "--overwrite" && i + 1 < args.size()) {
                    const auto parsed = archiver::parse_overwrite(args[++i]);
                    if (!parsed) return emit_usage_error("invalid --overwrite mode");
                    ow = *parsed;
                } else if (args[i] == "--include" && i + 1 < args.size()) {
                    opts.include.push_back(args[++i]);
                } else if (args[i] == "--exclude" && i + 1 < args.size()) {
                    opts.exclude.push_back(args[++i]);
                } else if (!args[i].starts_with("-")) {
                    if (!archive) archive = archiver::utf8_to_path(args[i]);
                    else if (archiver::cli::has_wildcard(args[i])) opts.include.push_back(args[i]);
                    else selected.push_back(args[i]);
                } else {
                    return emit_usage_error("unknown option for '" + cmd + "': " + args[i]);
                }
            }
            if (!archive) return emit_usage_error("'" + cmd + "' requires <archive>");
            opts.overwrite = ow;
            const std::optional<std::vector<std::string>> sel_opt =
                selected.empty() ? std::nullopt : std::optional<std::vector<std::string>>(selected);
            const auto stats =
                archiver::extract_with(*archive, out_dir, pw, sel_opt, opts, progress);
            if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("archive", archiver::path_to_utf8(*archive));
                root.set("out", archiver::path_to_utf8(out_dir));
                root.set("skipped", stats.skipped);
                root.set("renamed", stats.renamed);
                std::cout << root.dump() << '\n';
            } else if (stats.skipped + stats.renamed > 0) {
                std::cout << "OK   " << archiver::path_to_utf8(*archive) << " -> "
                          << archiver::path_to_utf8(out_dir) << " (skipped " << stats.skipped
                          << ", renamed " << stats.renamed << ")\n";
            }
            return kExitOk;
        }

        if (cmd == "c") {
            std::optional<fs::path> output;
            std::vector<fs::path> inputs;
            std::optional<int> level;
            std::optional<std::string> pw;
            std::optional<archiver::Format> type;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-f" || args[i] == "--format") && i + 1 < args.size()) {
                    type = archiver::parse_writable_format(args[++i]);
                    if (!type) return emit_usage_error("unknown archive type: " + args[i]);
                } else if ((args[i] == "-l" || args[i] == "--level") && i + 1 < args.size()) {
                    level = parse_int_arg(args[++i]);
                    if (!level) return emit_usage_error("invalid compression level");
                } else if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (!args[i].starts_with("-")) {
                    if (!output) output = archiver::utf8_to_path(args[i]);
                    else inputs.push_back(archiver::utf8_to_path(args[i]));
                } else {
                    return emit_usage_error("unknown option for 'c': " + args[i]);
                }
            }
            if (!output || inputs.empty()) return emit_usage_error("'c' requires <output> <inputs...>");
            if (const auto err = apply_archive_type(*output, type)) return emit_usage_error(*err);
            const auto fmt = archiver::detect_format(*output);
            if (!fmt) {
                return emit_error(json_out, archiver::ErrorKind::Unsupported,
                                  "unsupported output format: " + archiver::path_to_utf8(*output));
            }
            archiver::create(*output, inputs, archiver::CreateOptions{*fmt, level, pw}, progress);
            if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("output", archiver::path_to_utf8(*output));
                std::cout << root.dump() << '\n';
            }
            return kExitOk;
        }

        if (cmd == "a") {
            std::optional<fs::path> archive;
            std::vector<fs::path> inputs;
            std::string prefix;
            std::optional<int> level;
            std::optional<std::string> pw;
            std::optional<archiver::Format> type;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if (args[i] == "--prefix" && i + 1 < args.size()) {
                    prefix = args[++i];
                } else if ((args[i] == "-f" || args[i] == "--format") && i + 1 < args.size()) {
                    type = archiver::parse_writable_format(args[++i]);
                    if (!type) return emit_usage_error("unknown archive type: " + args[i]);
                } else if ((args[i] == "-l" || args[i] == "--level") && i + 1 < args.size()) {
                    level = parse_int_arg(args[++i]);
                    if (!level) return emit_usage_error("invalid level");
                } else if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (!args[i].starts_with("-")) {
                    if (!archive) archive = archiver::utf8_to_path(args[i]);
                    else inputs.push_back(archiver::utf8_to_path(args[i]));
                } else {
                    return emit_usage_error("unknown option for 'a': " + args[i]);
                }
            }
            if (!archive || inputs.empty()) return emit_usage_error("'a' requires <archive> <inputs...>");
            if (const auto err = apply_archive_type(*archive, type)) return emit_usage_error(*err);
            const auto fmt = archiver::detect_format(*archive);
            if (!fmt) {
                return emit_error(json_out, archiver::ErrorKind::Unsupported,
                                  "unsupported format: " + archiver::path_to_utf8(*archive));
            }
            const archiver::CreateOptions create_opts{*fmt, level, pw};
            std::error_code exists_ec;
            if (prefix.empty() && !fs::exists(*archive, exists_ec)) {
                // 7-Zip and WinRAR create the archive when it does not exist yet.
                archiver::create(*archive, inputs, create_opts, progress);
            } else {
                archiver::add(*archive, inputs, prefix, create_opts, progress);
            }
            if (json_out) {
                archiver::json::Value arr = archiver::json::Value::array();
                for (const auto& inp : inputs) arr.push_back(archiver::path_to_utf8(inp));
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("archive", archiver::path_to_utf8(*archive));
                root.set("prefix", prefix);
                root.set("added", std::move(arr));
                std::cout << root.dump() << '\n';
            }
            return kExitOk;
        }

        if (cmd == "d") {
            std::optional<fs::path> archive;
            std::vector<std::string> names;
            std::optional<std::string> pw;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (!args[i].starts_with("-")) {
                    if (!archive) archive = archiver::utf8_to_path(args[i]);
                    else names.push_back(args[i]);
                } else {
                    return emit_usage_error("unknown option for 'd': " + args[i]);
                }
            }
            if (!archive || names.empty()) return emit_usage_error("'d' requires <archive> <entries...>");
            archiver::remove_entries(*archive, names, pw, progress);
            if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("archive", archiver::path_to_utf8(*archive));
                std::cout << root.dump() << '\n';
            }
            return kExitOk;
        }

        if (cmd == "comment") {
            if (args.size() < 3) return emit_usage_error("'comment' requires 'show' or 'set'");
            if (args[1] == "show") {
                const fs::path archive = archiver::utf8_to_path(args[2]);
                const auto c = archiver::read_comment(archive);
                if (json_out) {
                    archiver::json::Value root = archiver::json::Value::object();
                    root.set("ok", true);
                    root.set("archive", archiver::path_to_utf8(archive));
                    if (c) root.set("comment", *c);
                    else root.set("comment", nullptr);
                    std::cout << root.dump() << '\n';
                } else if (c) {
                    std::cout << *c << '\n';
                }
                return kExitOk;
            }
            if (args[1] == "set") {
                std::optional<fs::path> archive;
                std::optional<std::string> msg;
                for (std::size_t i = 2; i < args.size(); ++i) {
                    if ((args[i] == "-m" || args[i] == "--message") && i + 1 < args.size()) {
                        msg = args[++i];
                    } else if (!args[i].starts_with("-") && !archive) {
                        archive = archiver::utf8_to_path(args[i]);
                    } else {
                        return emit_usage_error("unexpected argument for 'comment set': " + args[i]);
                    }
                }
                if (!archive || !msg) return emit_usage_error("'comment set' requires <archive> -m <msg>");
                archiver::set_comment(*archive, *msg, progress);
                if (json_out) {
                    archiver::json::Value root = archiver::json::Value::object();
                    root.set("ok", true);
                    root.set("archive", archiver::path_to_utf8(*archive));
                    std::cout << root.dump() << '\n';
                }
                return kExitOk;
            }
            return emit_usage_error("unknown comment subcommand: " + args[1]);
        }

        if (cmd == "ce") {
            std::vector<fs::path> inputs;
            std::optional<archiver::Format> fmt;
            std::optional<fs::path> out_dir;
            std::optional<int> level;
            std::optional<std::string> pw;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-f" || args[i] == "--format") && i + 1 < args.size()) {
                    fmt = archiver::parse_writable_format(args[++i]);
                    if (!fmt) return emit_usage_error("unknown format");
                } else if ((args[i] == "-o" || args[i] == "--out") && i + 1 < args.size()) {
                    out_dir = archiver::utf8_to_path(args[++i]);
                } else if ((args[i] == "-l" || args[i] == "--level") && i + 1 < args.size()) {
                    level = parse_int_arg(args[++i]);
                    if (!level) return emit_usage_error("invalid level");
                } else if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (!args[i].starts_with("-")) {
                    inputs.push_back(archiver::utf8_to_path(args[i]));
                } else {
                    return emit_usage_error("unknown option for 'ce': " + args[i]);
                }
            }
            if (inputs.empty() || !fmt) return emit_usage_error("'ce' requires <inputs...> -f <format>");
            const auto rs = archiver::create_each(inputs, out_dir,
                                                  archiver::CreateOptions{*fmt, level, pw}, progress);
            return emit_batch(json_out, rs);
        }

        if (cmd == "xe") {
            std::vector<fs::path> archives;
            std::optional<fs::path> out_dir;
            std::optional<std::string> pw;
            archiver::Overwrite ow = archiver::Overwrite::Replace;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-o" || args[i] == "--out") && i + 1 < args.size()) {
                    out_dir = archiver::utf8_to_path(args[++i]);
                } else if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (args[i] == "--overwrite" && i + 1 < args.size()) {
                    const auto parsed = archiver::parse_overwrite(args[++i]);
                    if (!parsed) return emit_usage_error("invalid --overwrite mode");
                    ow = *parsed;
                } else if (!args[i].starts_with("-")) {
                    archives.push_back(archiver::utf8_to_path(args[i]));
                } else {
                    return emit_usage_error("unknown option for 'xe': " + args[i]);
                }
            }
            if (archives.empty()) return emit_usage_error("'xe' requires <archives...>");
            const auto dest = out_dir ? archiver::BatchDest::into_folders(*out_dir)
                                      : archiver::BatchDest::beside_in_folder();
            const auto rs = archiver::extract_each_with(
                archives, dest, pw, archiver::ExtractOptions{ow}, progress);
            return emit_batch(json_out, rs);
        }

        if (cmd == "rn") {
            std::optional<fs::path> archive;
            std::optional<std::string> from_name;
            std::optional<std::string> to_name;
            std::optional<std::string> pw;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (!args[i].starts_with("-")) {
                    if (!archive) archive = archiver::utf8_to_path(args[i]);
                    else if (!from_name) from_name = args[i];
                    else if (!to_name) to_name = args[i];
                    else return emit_usage_error("too many arguments for 'rn'");
                } else {
                    return emit_usage_error("unknown option for 'rn': " + args[i]);
                }
            }
            if (!archive || !from_name || !to_name) {
                return emit_usage_error("'rn' requires <archive> <from> <to>");
            }
            archiver::rename_entry(*archive, *from_name, *to_name, pw, progress);
            if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("archive", archiver::path_to_utf8(*archive));
                root.set("from", *from_name);
                root.set("to", *to_name);
                std::cout << root.dump() << '\n';
            }
            return kExitOk;
        }

        if (cmd == "cv") {
            std::optional<fs::path> input;
            std::optional<fs::path> output;
            std::optional<archiver::Format> fmt;
            std::optional<int> level;
            std::optional<std::string> pw;
            std::optional<std::string> src_pw;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-f" || args[i] == "--format") && i + 1 < args.size()) {
                    fmt = archiver::parse_writable_format(args[++i]);
                    if (!fmt) return emit_usage_error("unknown format");
                } else if ((args[i] == "-l" || args[i] == "--level") && i + 1 < args.size()) {
                    level = parse_int_arg(args[++i]);
                    if (!level) return emit_usage_error("invalid level");
                } else if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (args[i] == "--src-password" && i + 1 < args.size()) {
                    src_pw = args[++i];
                } else if (!args[i].starts_with("-")) {
                    if (!input) input = archiver::utf8_to_path(args[i]);
                    else if (!output) output = archiver::utf8_to_path(args[i]);
                    else return emit_usage_error("too many arguments for 'cv'");
                } else {
                    return emit_usage_error("unknown option for 'cv': " + args[i]);
                }
            }
            if (!input) return emit_usage_error("'cv' requires <input>");
            const fs::path dst =
                output.value_or(archiver::convert_output(*input, fmt.value_or(archiver::Format::Zip)));
            const auto dst_fmt = archiver::detect_format(dst);
            if (!dst_fmt) {
                return emit_error(json_out, archiver::ErrorKind::Unsupported,
                                  "unsupported output format: " + archiver::path_to_utf8(dst));
            }
            archiver::convert(*input, dst, archiver::CreateOptions{*dst_fmt, level, pw}, src_pw,
                              progress);
            if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("input", archiver::path_to_utf8(*input));
                root.set("output", archiver::path_to_utf8(dst));
                std::cout << root.dump() << '\n';
            } else {
                std::cout << "OK   " << archiver::path_to_utf8(*input) << " -> "
                          << archiver::path_to_utf8(dst) << '\n';
            }
            return kExitOk;
        }

        if (cmd == "report") {
            std::optional<fs::path> archive;
            std::optional<fs::path> out_file;
            std::optional<std::string> pw;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-o" || args[i] == "--out") && i + 1 < args.size()) {
                    out_file = archiver::utf8_to_path(args[++i]);
                } else if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (!args[i].starts_with("-") && !archive) {
                    archive = archiver::utf8_to_path(args[i]);
                } else {
                    return emit_usage_error("unexpected argument for 'report': " + args[i]);
                }
            }
            if (!archive) return emit_usage_error("'report' requires <archive>");
            const auto fmt = archiver::detect_format(*archive);
            const auto entries = archiver::list(*archive, pw);
            const auto rfmt =
                out_file ? archiver::report_format_from_path(*out_file) : archiver::ReportFormat::Text;
            const std::string text = archiver::generate_report(
                *archive, fmt ? archiver::label(*fmt) : "Archive", entries, rfmt);
            if (out_file) {
                std::ofstream ofs(*out_file, std::ios::binary | std::ios::trunc);
                if (!ofs) throw archiver::ArchiverError::io("cannot write report file");
                ofs << text;
                if (json_out) {
                    archiver::json::Value root = archiver::json::Value::object();
                    root.set("ok", true);
                    root.set("output", archiver::path_to_utf8(*out_file));
                    std::cout << root.dump() << '\n';
                }
            } else if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("report", text);
                std::cout << root.dump() << '\n';
            } else {
                std::cout << text;
            }
            return kExitOk;
        }

        if (cmd == "preview") {
            std::optional<fs::path> archive;
            std::optional<std::string> entry_name;
            std::optional<std::string> pw;
            std::size_t max_bytes = 64U * 1024U;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (args[i] == "--max" && i + 1 < args.size()) {
                    const auto v = parse_int_arg(args[++i]);
                    if (!v || *v <= 0) return emit_usage_error("invalid --max bytes");
                    max_bytes = static_cast<std::size_t>(*v);
                } else if (!args[i].starts_with("-")) {
                    if (!archive) archive = archiver::utf8_to_path(args[i]);
                    else if (!entry_name) entry_name = args[i];
                    else return emit_usage_error("too many arguments for 'preview'");
                } else {
                    return emit_usage_error("unknown option for 'preview': " + args[i]);
                }
            }
            if (!archive || !entry_name) return emit_usage_error("'preview' requires <archive> <entry>");
            const auto ed = archiver::read_entry(*archive, *entry_name, pw, max_bytes, progress);
            const auto pc = archiver::classify_preview(ed.bytes, *entry_name, ed.truncated);
            if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("entry", *entry_name);
                root.set("kind", pc.kind == archiver::PreviewKind::Text
                                     ? "text"
                                     : (pc.kind == archiver::PreviewKind::Image ? "image" : "hex"));
                root.set("encoding", pc.mime_or_encoding);
                root.set("truncated", pc.truncated);
                root.set("content", pc.display_text);
                std::cout << root.dump() << '\n';
            } else {
                std::cout << pc.display_text;
                if (!pc.display_text.empty() && pc.display_text.back() != '\n') std::cout << '\n';
            }
            return kExitOk;
        }

        if (cmd == "info") {
            std::optional<fs::path> archive;
            std::optional<std::string> pw;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if ((args[i] == "-p" || args[i] == "--password") && i + 1 < args.size()) {
                    pw = args[++i];
                } else if (!args[i].starts_with("-") && !archive) {
                    archive = archiver::utf8_to_path(args[i]);
                } else {
                    return emit_usage_error("unexpected argument for 'info': " + args[i]);
                }
            }
            if (!archive) return emit_usage_error("'info' requires <archive>");
            const auto fmt = archiver::detect_format(*archive);
            const auto entries = archiver::list(*archive, pw);
            std::uint64_t files = 0, dirs = 0, enc = 0, total_sz = 0, comp_sz = 0;
            for (const auto& e : entries) {
                if (e.is_dir) ++dirs;
                else {
                    ++files;
                    total_sz += e.size;
                    if (e.compressed) comp_sz += *e.compressed;
                }
                if (e.encrypted) ++enc;
            }
            const double ratio =
                (total_sz > 0 && comp_sz > 0) ? (100.0 * static_cast<double>(comp_sz) /
                                                 static_cast<double>(total_sz))
                                              : 0.0;
            if (json_out) {
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("archive", archiver::path_to_utf8(*archive));
                root.set("format", fmt ? std::string(archiver::label(*fmt)) : "unknown");
                root.set("files", files);
                root.set("dirs", dirs);
                root.set("encrypted", enc);
                root.set("uncompressed_bytes", total_sz);
                root.set("compressed_bytes", comp_sz);
                root.set("ratio_percent", ratio);
                std::cout << root.dump() << '\n';
            } else {
                std::cout << "Archive: " << archiver::path_to_utf8(*archive) << '\n'
                          << "Format:  " << (fmt ? archiver::label(*fmt) : "unknown") << '\n'
                          << "Entries: " << files << " files, " << dirs << " dirs"
                          << (enc > 0 ? " (" + std::to_string(enc) + " encrypted)" : "") << '\n'
                          << "Size:    " << archiver::format_human_size(total_sz) << " -> "
                          << archiver::format_human_size(comp_sz) << " (" << std::fixed
                          << std::setprecision(1) << ratio << "%)\n";
            }
            return kExitOk;
        }

        if (cmd == "h") {
            std::vector<fs::path> inputs;
            auto algo = archiver::hash::Algorithm::Crc32;
            for (std::size_t i = 1; i < args.size(); ++i) {
                if (args[i] == "--algo" && i + 1 < args.size()) {
                    const auto parsed = archiver::hash::parse_algorithm(args[++i]);
                    if (!parsed) return emit_usage_error("unknown hash method: " + args[i]);
                    algo = *parsed;
                } else if (!args[i].starts_with("-")) {
                    inputs.push_back(archiver::utf8_to_path(args[i]));
                } else {
                    return emit_usage_error("unknown option for 'h': " + args[i]);
                }
            }
            if (inputs.empty()) return emit_usage_error("'h' requires <files/folders...>");
            const auto digests = archiver::hash::digest_paths(algo, inputs);
            const std::string label(archiver::hash::algorithm_label(algo));
            std::uint64_t total = 0;
            for (const auto& d : digests) total += d.size;
            if (json_out) {
                archiver::json::Value arr = archiver::json::Value::array();
                for (const auto& d : digests) {
                    archiver::json::Value item = archiver::json::Value::object();
                    item.set("path", archiver::path_to_utf8(d.path));
                    item.set("size", d.size);
                    item.set("digest", d.hex);
                    arr.push_back(std::move(item));
                }
                archiver::json::Value root = archiver::json::Value::object();
                root.set("ok", true);
                root.set("algorithm", label);
                root.set("files", static_cast<std::uint64_t>(digests.size()));
                root.set("total_size", total);
                root.set("results", std::move(arr));
                std::cout << root.dump() << '\n';
            } else {
                for (const auto& d : digests) {
                    std::cout << d.hex << ' ' << std::setw(14) << d.size << "  "
                              << archiver::path_to_utf8(d.path) << '\n';
                }
                std::cout << label << " of " << digests.size() << " file(s), " << total
                          << " bytes\n";
            }
            return kExitOk;
        }

        return emit_usage_error("unknown command: " + cmd);
    } catch (const archiver::ArchiverError& e) {
        return emit_error(json_out, e.kind(), e.what());
    } catch (const std::exception& e) {
        return emit_error(json_out, archiver::ErrorKind::Io, e.what());
    }
}
