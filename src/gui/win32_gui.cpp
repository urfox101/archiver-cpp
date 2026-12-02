#if defined(_WIN32)

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <uxtheme.h>
#include <gdiplus.h>

#include "app_args.hpp"
#include "archiver/archive_ops.hpp"
#include "archiver/utils.hpp"
#include "gui_model.hpp"
#include "icon_pack.hpp"
#include "resource_ids.hpp"
#include "svg_renderer.hpp"
#include "win32_dialogs.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace archiver::app {

namespace {

namespace fs = std::filesystem;

constexpr const wchar_t* kMainWndClass = L"ArchiverCppMainWindow";
constexpr const wchar_t* kPreviewImgClass = L"ArchiverImagePreview";
constexpr UINT kMsgStartupAction = WM_APP + 10;

// Menu & command IDs
constexpr UINT IDM_FILE_OPEN = 1001;
constexpr UINT IDM_FILE_CHANGE_DRIVE = 1002;
constexpr UINT IDM_FILE_DEFAULT_PASSWORD = 1003;
constexpr UINT IDM_FILE_RECENT_CLEAR = 1004;
constexpr UINT IDM_FILE_SELECT_ALL = 1005;
constexpr UINT IDM_FILE_SELECT_GROUP = 1006;
constexpr UINT IDM_FILE_INVERT_SEL = 1007;
constexpr UINT IDM_FILE_EXIT = 1008;
constexpr UINT IDM_RECENT_BASE = 1100;
constexpr UINT kMaxRecentMenuItems = 12;

constexpr UINT IDM_CMD_ADD = 1201;
constexpr UINT IDM_CMD_EXTRACT_TO = 1202;
constexpr UINT IDM_CMD_TEST = 1203;
constexpr UINT IDM_CMD_VIEW = 1204;
constexpr UINT IDM_CMD_DELETE = 1205;
constexpr UINT IDM_CMD_RENAME = 1206;
constexpr UINT IDM_CMD_COMMENT = 1207;
constexpr UINT IDM_CMD_INFO = 1208;
constexpr UINT IDM_CMD_EXTRACT_HERE = 1209;
constexpr UINT IDM_CMD_UP_LEVEL = 1210;
constexpr UINT IDM_CMD_COPY_NAME = 1211;
constexpr UINT IDM_VIEW_REFRESH = 1212;

constexpr UINT IDM_TOOLS_WIZARD = 1301;
constexpr UINT IDM_TOOLS_FIND = 1302;
constexpr UINT IDM_TOOLS_CONVERT = 1303;
constexpr UINT IDM_TOOLS_REPORT = 1304;
constexpr UINT IDM_TOOLS_REG_SHELL = 1305;
constexpr UINT IDM_TOOLS_UNREG_SHELL = 1306;

constexpr UINT IDM_FAV_ADD = 1401;
constexpr UINT IDM_FAV_ORGANIZE = 1402;
constexpr UINT IDM_FAV_ITEM_BASE = 1500;
constexpr UINT kMaxFavoriteMenuItems = 64;

constexpr UINT IDM_OPT_SETTINGS = 1601;
constexpr UINT IDM_OPT_THEME_DEFAULT = 1602;
constexpr UINT IDM_OPT_THEME_RELOAD = 1603;
constexpr UINT IDM_OPT_THEME_EXPORT = 1604;
constexpr UINT IDM_OPT_SHOW_TREE = 1605;
constexpr UINT IDM_OPT_SHOW_PREVIEW = 1606;
constexpr UINT IDM_OPT_FLAT_VIEW = 1607;
constexpr UINT IDM_OPT_TB_LARGE = 1608;
constexpr UINT IDM_OPT_TB_SMALL = 1609;
constexpr UINT IDM_OPT_THEME_BASE = 1700;
constexpr UINT kMaxThemeMenuItems = 64;

constexpr UINT IDM_HELP_KEYS = 1801;
constexpr UINT IDM_HELP_ABOUT = 1802;

// Child control IDs
constexpr UINT IDC_TOOLBAR = 2001;
constexpr UINT IDC_DRIVE_COMBO = 2002;
constexpr UINT IDC_UP_BUTTON = 2003;
constexpr UINT IDC_ADDRESS_EDIT = 2004;
constexpr UINT IDC_FILTER_EDIT = 2005;
constexpr UINT IDC_TREE_VIEW = 2006;
constexpr UINT IDC_LIST_VIEW = 2007;
constexpr UINT IDC_PREVIEW_TABS = 2008;
constexpr UINT IDC_PREVIEW_HEADER = 2009;
constexpr UINT IDC_PREVIEW_EDIT = 2010;
constexpr UINT IDC_PREVIEW_IMAGE = 2011;
constexpr UINT IDC_STATUS_BAR = 2012;

struct ToolbarButtonDef {
    UINT cmd;
    archiver::gui::IconId icon;
    const wchar_t* label;
    const wchar_t* tooltip;
    bool archive_only;
};

constexpr std::array<ToolbarButtonDef, 13> kToolbarButtons = {{
    {IDM_CMD_ADD, archiver::gui::IconId::Add, L"加入", L"加入檔案到壓縮檔 (Alt+A)", false},
    {IDM_CMD_EXTRACT_TO, archiver::gui::IconId::ExtractTo, L"解壓縮到", L"解壓縮到指定資料夾 (Alt+E)", true},
    {IDM_CMD_TEST, archiver::gui::IconId::Test, L"測試", L"測試壓縮檔完整性 (Alt+T)", true},
    {IDM_CMD_VIEW, archiver::gui::IconId::View, L"檢視", L"檢視選取檔案 (Alt+V)", false},
    {IDM_CMD_DELETE, archiver::gui::IconId::Delete, L"刪除", L"從壓縮檔刪除項目 (Del)", true},
    {IDM_TOOLS_FIND, archiver::gui::IconId::Find, L"尋找", L"尋找檔案 (F3)", false},
    {IDM_TOOLS_WIZARD, archiver::gui::IconId::Wizard, L"精靈", L"開啟 Archiver 精靈", false},
    {IDM_CMD_INFO, archiver::gui::IconId::Info, L"資訊", L"顯示壓縮檔資訊 (Alt+I)", true},
    {0, archiver::gui::IconId::Count, nullptr, nullptr, false},  // Separator
    {IDM_CMD_COMMENT, archiver::gui::IconId::Comment, L"註解", L"新增／編輯壓縮檔註解 (Alt+M)", true},
    {IDM_TOOLS_CONVERT, archiver::gui::IconId::Convert, L"轉換", L"轉換壓縮檔格式 (Alt+Q)", true},
    {IDM_TOOLS_REPORT, archiver::gui::IconId::Report, L"報告", L"產生壓縮檔報告", true},
    {IDM_FILE_DEFAULT_PASSWORD, archiver::gui::IconId::Password, L"密碼", L"設定預設密碼 (Ctrl+P)", false},
}};

struct TreeNodeData {
    std::string path_utf8{};
    bool populated{false};
    bool is_archive_node{false};
};

struct GuiPrefs {
    bool tree_visible{true};
    bool flat_view{false};
    bool large_toolbar{true};
    int tree_width_96{185};
    int preview_width_96{255};
    std::string theme_dir{};
};

struct ImagePreviewState {
    std::unique_ptr<Gdiplus::Image> gp_image{};
    HICON svg_icon{nullptr};
    bool has_image{false};

    void clear() noexcept {
        gp_image.reset();
        if (svg_icon) {
            ::DestroyIcon(svg_icon);
            svg_icon = nullptr;
        }
        has_image = false;
    }
};

struct WindowState {
    HWND hwnd{nullptr};
    HWND toolbar{nullptr};
    HWND drive_combo{nullptr};
    HWND up_button{nullptr};
    HWND address_edit{nullptr};
    HWND filter_edit{nullptr};
    HWND tree_view{nullptr};
    HWND list_view{nullptr};
    HWND preview_tabs{nullptr};
    HWND preview_header{nullptr};
    HWND preview_edit{nullptr};
    HWND preview_image{nullptr};
    HWND status_bar{nullptr};

    HMENU main_menu{nullptr};
    HMENU recent_menu{nullptr};
    HMENU favorites_menu{nullptr};
    HMENU theme_menu{nullptr};

    UINT dpi{96};
    HFONT ui_font{nullptr};
    HFONT mono_font{nullptr};

    archiver::gui::IconPack active_pack{};
    archiver::gui::IconImageSet icons{};
    HICON up_btn_icon{nullptr};
    std::vector<fs::path> discovered_themes{};

    Settings settings{};
    GuiPrefs prefs{};
    std::vector<fs::path> favorites{};
    std::string default_password{};

    // Browser vs Archive state
    std::optional<fs::path> current_archive{};
    std::string current_archive_dir{};
    std::vector<Entry> archive_entries{};
    bool archive_has_encrypted{false};
    std::string archive_comment{};
    fs::path current_fs_dir{};

    std::vector<archiver::gui::DisplayRow> displayed_rows{};
    archiver::gui::SortColumn sort_col{archiver::gui::SortColumn::Name};
    bool sort_asc{true};
    std::string filter_mask{};

    // Tree node metadata storage (pointers stored in TVITEMW::lParam)
    std::vector<std::unique_ptr<TreeNodeData>> tree_nodes{};
    bool suppress_tree_notify{false};
    bool suppress_drive_notify{false};
    bool suppress_filter_notify{false};

    // Preview state
    int preview_tab{0};  // 0 = 檔案預覽, 1 = 壓縮檔註解
    std::string last_preview_key{};
    ImagePreviewState img_preview{};
    std::wstring status_message{L"就緒"};

    // Layout & splitter drag
    RECT nav_rect{};
    RECT split_left_rc{};
    RECT split_right_rc{};
    int active_splitter{0};  // 0 = none, 1 = left-center, 2 = center-right
    int drag_start_x{0};
    int drag_start_width{0};

    // Pending CLI invocation action (--compress / --extract-to)
    Invocation startup_invocation{};
};

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

[[nodiscard]] std::string to_lower_ascii(std::string_view s) {
    return archiver::detail::ascii_lower(s);
}

[[nodiscard]] std::string path_key(const fs::path& p) {
    std::string s = path_to_utf8(p.lexically_normal());
    while (s.size() > 3 && (s.back() == '\\' || s.back() == '/')) s.pop_back();
    return to_lower_ascii(s);
}

[[nodiscard]] std::wstring get_edit_text(HWND edit) {
    const int len = ::GetWindowTextLengthW(edit);
    if (len <= 0) return {};
    std::wstring buf(static_cast<std::size_t>(len) + 1U, L'\0');
    const int got = ::GetWindowTextW(edit, buf.data(), len + 1);
    buf.resize(got > 0 ? static_cast<std::size_t>(got) : 0U);
    return buf;
}

[[nodiscard]] std::wstring lf_to_crlf_w(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size() + 16U);
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        if (utf8[i] == '\r') {
            out.push_back('\r');
            if (i + 1 < utf8.size() && utf8[i + 1] == '\n') {
                out.push_back('\n');
                ++i;
            } else {
                out.push_back('\n');
            }
        } else if (utf8[i] == '\n') {
            out.append("\r\n");
        } else {
            out.push_back(utf8[i]);
        }
    }
    return utf8_to_wide(out);
}

[[nodiscard]] bool is_edit_control(HWND hwnd) noexcept {
    if (!hwnd) return false;
    wchar_t cls[32]{};
    ::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    return ::lstrcmpiW(cls, L"Edit") == 0;
}

void save_settings_safe(const Settings& s) noexcept {
    try {
        if (const auto cfg = favorites::config_dir()) {
            s.save_to(*cfg);
        }
    } catch (...) {
    }
}

GuiPrefs load_gui_prefs() noexcept {
    GuiPrefs p{};
    try {
        const auto cfg = favorites::config_dir();
        if (!cfg) return p;
        std::ifstream ifs(*cfg / "gui_prefs.json", std::ios::binary);
        if (!ifs) return p;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const auto root = json::parse(oss.str());
        if (!root || !root->is_object()) return p;
        if (const auto* v = root->find("tree_visible")) {
            if (const auto b = v->as_bool()) p.tree_visible = *b;
        }
        if (const auto* v = root->find("flat_view")) {
            if (const auto b = v->as_bool()) p.flat_view = *b;
        }
        if (const auto* v = root->find("large_toolbar")) {
            if (const auto b = v->as_bool()) p.large_toolbar = *b;
        }
        if (const auto* v = root->find("tree_width")) {
            if (const auto n = v->as_int()) p.tree_width_96 = std::clamp(static_cast<int>(*n), 120, 480);
        }
        if (const auto* v = root->find("preview_width")) {
            if (const auto n = v->as_int()) p.preview_width_96 = std::clamp(static_cast<int>(*n), 180, 620);
        }
        if (const auto* v = root->find("theme_dir")) {
            if (const auto* s = v->as_string()) p.theme_dir = *s;
        }
    } catch (...) {
    }
    return p;
}

void save_gui_prefs(const GuiPrefs& p) noexcept {
    try {
        const auto cfg = favorites::config_dir();
        if (!cfg) return;
        std::error_code ec;
        fs::create_directories(*cfg, ec);
        json::Value obj = json::Value::object();
        obj.set("tree_visible", p.tree_visible);
        obj.set("flat_view", p.flat_view);
        obj.set("large_toolbar", p.large_toolbar);
        obj.set("tree_width", static_cast<std::int64_t>(p.tree_width_96));
        obj.set("preview_width", static_cast<std::int64_t>(p.preview_width_96));
        obj.set("theme_dir", p.theme_dir);

        const fs::path dst = *cfg / "gui_prefs.json";
        const fs::path tmp = *cfg / "gui_prefs.json.tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs) return;
            const std::string text = obj.dump(2) + "\n";
            ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
            ofs.flush();
            if (!ofs) return;
        }
        fs::rename(tmp, dst, ec);
        if (ec) {
            fs::remove(dst, ec);
            ec.clear();
            fs::rename(tmp, dst, ec);
        }
    } catch (...) {
    }
}

[[nodiscard]] fs::path initial_browser_directory() {
    std::error_code ec;
    fs::path cur = fs::current_path(ec);
    if (!ec && !cur.empty() && fs::is_directory(cur, ec)) return cur;
    if (const char* up = std::getenv("USERPROFILE"); up && *up) {
        fs::path p = utf8_to_path(up);
        if (fs::is_directory(p, ec)) return p;
    }
    return fs::path(L"C:\\");
}

// Forward declarations
void layout_children(WindowState& st);
void populate_toolbar_buttons(WindowState& st);
void refresh_tree(WindowState& st);
void refresh_list(WindowState& st);
void update_status_bar(WindowState& st);
void update_preview(WindowState& st, bool force);
void update_command_states(WindowState& st);
void rebuild_recent_menu(WindowState& st);
void rebuild_favorites_menu(WindowState& st);
void rebuild_theme_menu(WindowState& st);
void update_window_title_and_address(WindowState& st);
void update_comment_tab_label(WindowState& st);
void open_archive_file(WindowState& st, const fs::path& path);
void open_browser_dir(WindowState& st, const fs::path& dir);

// -----------------------------------------------------------------------------
// Theme & Icon Management
// -----------------------------------------------------------------------------

std::vector<fs::path> collect_discovered_themes() {
    std::vector<fs::path> roots;
    try {
        const fs::path exe_themes = shell::executable_path().parent_path() / "themes";
        roots.push_back(exe_themes);
    } catch (...) {
    }
    if (const auto cfg = favorites::config_dir()) {
        roots.push_back(*cfg / "themes");
    }

    std::vector<fs::path> packs;
    std::unordered_set<std::string> seen;
    for (const auto& root : roots) {
        for (const auto& dir : archiver::gui::discover_icon_packs(root)) {
            if (seen.insert(path_key(dir)).second) {
                packs.push_back(dir);
            }
        }
    }
    return packs;
}

void apply_icon_pack_and_build_images(WindowState& st) {
    const int large_px = scale_px(32, st.dpi);
    const int small_tb_px = scale_px(16, st.dpi);
    const int list_px = scale_px(16, st.dpi);

    st.icons.destroy();
    st.icons = archiver::gui::build_icon_image_set(st.active_pack, large_px, small_tb_px, list_px);

    if (st.up_btn_icon) {
        ::DestroyIcon(st.up_btn_icon);
        st.up_btn_icon = nullptr;
    }
    const std::size_t up_idx = static_cast<std::size_t>(archiver::gui::IconId::Up);
    if (up_idx < st.active_pack.svgs.size() && !st.active_pack.svgs[up_idx].empty()) {
        const int up_px = scale_px(16, st.dpi);
        if (HBITMAP bmp = archiver::gui::rasterize_svg_to_hbitmap(st.active_pack.svgs[up_idx], up_px, up_px)) {
            st.up_btn_icon = archiver::gui::hbitmap_to_hicon(bmp, up_px, up_px);
            ::DeleteObject(bmp);
        }
    }

    HICON big_ico = st.icons.app_icon_large;
    HICON small_ico = st.icons.app_icon_small;
    if (!big_ico) {
        big_ico = ::LoadIconW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP_ICON));
    }
    if (!small_ico) {
        small_ico = big_ico;
    }
    if (st.hwnd) {
        ::SendMessageW(st.hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big_ico));
        ::SendMessageW(st.hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small_ico));
    }

    if (st.toolbar) {
        HIMAGELIST tb_iml = st.prefs.large_toolbar ? st.icons.toolbar_large : st.icons.toolbar_small;
        const int tb_px = st.prefs.large_toolbar ? large_px : small_tb_px;
        ::SendMessageW(st.toolbar, TB_SETIMAGELIST, 0, reinterpret_cast<LPARAM>(tb_iml));
        ::SendMessageW(st.toolbar, TB_SETBITMAPSIZE, 0, MAKELPARAM(tb_px, tb_px));
        populate_toolbar_buttons(st);
        ::SendMessageW(st.toolbar, TB_SETPADDING, 0,
                       MAKELPARAM(scale_px(10, st.dpi), scale_px(6, st.dpi)));
        ::SendMessageW(st.toolbar, TB_AUTOSIZE, 0, 0);
    }
    if (st.up_button && st.up_btn_icon) {
        ::SendMessageW(st.up_button, BM_SETIMAGE, IMAGE_ICON,
                       reinterpret_cast<LPARAM>(st.up_btn_icon));
    }
    if (st.tree_view) {
        TreeView_SetImageList(st.tree_view, st.icons.list_small, TVSIL_NORMAL);
    }
    if (st.list_view) {
        ListView_SetImageList(st.list_view, st.icons.list_small, LVSIL_SMALL);
    }
}

void load_selected_or_default_pack(WindowState& st, const std::string& theme_dir, bool show_error) {
    if (!theme_dir.empty()) {
        try {
            st.active_pack = archiver::gui::load_icon_pack_from_dir(utf8_to_path(theme_dir));
            st.prefs.theme_dir = theme_dir;
            apply_icon_pack_and_build_images(st);
            return;
        } catch (const std::exception& e) {
            if (show_error && st.hwnd) {
                ::MessageBoxW(st.hwnd, utf8_to_wide(e.what()).c_str(), L"載入圖示包失敗",
                              MB_OK | MB_ICONERROR);
                return;
            }
        }
    }

    try {
        st.active_pack = archiver::gui::load_embedded_icon_pack();
        st.prefs.theme_dir.clear();
    } catch (...) {
        try {
            const fs::path fallback_dir = shell::executable_path().parent_path() / "themes" / "default";
            st.active_pack = archiver::gui::load_icon_pack_from_dir(fallback_dir);
            st.prefs.theme_dir = path_to_utf8(fallback_dir);
        } catch (...) {
            st.active_pack = archiver::gui::IconPack{};
        }
    }
    apply_icon_pack_and_build_images(st);
}

void apply_fonts_to_children(WindowState& st) {
    if (st.ui_font) ::DeleteObject(st.ui_font);
    if (st.mono_font) ::DeleteObject(st.mono_font);
    st.ui_font = create_ui_font(st.dpi);
    st.mono_font = create_mono_font(st.dpi);

    const std::array<HWND, 10> controls = {
        st.toolbar,      st.drive_combo,  st.up_button,      st.address_edit,
        st.filter_edit,  st.tree_view,    st.list_view,      st.preview_tabs,
        st.preview_header, st.status_bar,
    };
    for (HWND c : controls) {
        if (c && st.ui_font) {
            ::SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st.ui_font), TRUE);
        }
    }
    if (st.preview_edit) {
        HFONT f = (st.preview_tab == 0 && st.last_preview_key.ends_with("|hex")) ? st.mono_font : st.ui_font;
        if (f) ::SendMessageW(st.preview_edit, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    }
}

// -----------------------------------------------------------------------------
// Custom Child Window: Image Preview Canvas
// -----------------------------------------------------------------------------

LRESULT CALLBACK image_preview_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<WindowState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = ::BeginPaint(hwnd, &ps);
            RECT rc{};
            ::GetClientRect(hwnd, &rc);
            const int cw = std::max(1, static_cast<int>(rc.right - rc.left));
            const int ch = std::max(1, static_cast<int>(rc.bottom - rc.top));

            HDC mem_dc = ::CreateCompatibleDC(hdc);
            HBITMAP mem_bmp = ::CreateCompatibleBitmap(hdc, cw, ch);
            HGDIOBJ old_bmp = ::SelectObject(mem_dc, mem_bmp);

            HBRUSH bg = ::CreateSolidBrush(RGB(248, 250, 252));
            ::FillRect(mem_dc, &rc, bg);
            ::DeleteObject(bg);

            if (st && st->img_preview.has_image) {
                if (st->img_preview.gp_image) {
                    const UINT iw = std::max(1U, st->img_preview.gp_image->GetWidth());
                    const UINT ih = std::max(1U, st->img_preview.gp_image->GetHeight());
                    const int pad = scale_px(10, st->dpi);
                    const double scale = std::min(
                        static_cast<double>(std::max(1, cw - pad * 2)) / iw,
                        static_cast<double>(std::max(1, ch - pad * 2)) / ih);
                    const int dw = std::max(1, static_cast<int>(iw * scale));
                    const int dh = std::max(1, static_cast<int>(ih * scale));
                    const int dx = (cw - dw) / 2;
                    const int dy = (ch - dh) / 2;

                    Gdiplus::Graphics g(mem_dc);
                    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                    g.DrawImage(st->img_preview.gp_image.get(), dx, dy, dw, dh);
                } else if (st->img_preview.svg_icon) {
                    const int side = std::max(16, std::min(cw, ch) - scale_px(24, st->dpi));
                    const int dx = (cw - side) / 2;
                    const int dy = (ch - side) / 2;
                    ::DrawIconEx(mem_dc, dx, dy, st->img_preview.svg_icon, side, side, 0, nullptr,
                                 DI_NORMAL);
                }
            }

            ::BitBlt(hdc, 0, 0, cw, ch, mem_dc, 0, 0, SRCCOPY);
            ::SelectObject(mem_dc, old_bmp);
            ::DeleteObject(mem_bmp);
            ::DeleteDC(mem_dc);
            ::EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

// -----------------------------------------------------------------------------
// Subclasses (Address bar Enter, ListView Enter/Del/F2)
// -----------------------------------------------------------------------------

void navigate_from_address_bar(WindowState& st) {
    const std::wstring text_w = get_edit_text(st.address_edit);
    if (text_w.empty()) return;

    if (st.current_archive) {
        const std::wstring arc_w = st.current_archive->wstring();
        const std::string arc_low = to_lower_ascii(wide_to_utf8(arc_w));
        const std::string txt_utf8 = wide_to_utf8(text_w);
        const std::string txt_low = to_lower_ascii(txt_utf8);
        if (txt_low == arc_low) {
            st.current_archive_dir.clear();
            refresh_tree(st);
            refresh_list(st);
            update_window_title_and_address(st);
            return;
        }
        if (txt_low.starts_with(arc_low) &&
            (txt_utf8.size() > arc_low.size() &&
             (txt_utf8[arc_low.size()] == '\\' || txt_utf8[arc_low.size()] == '/'))) {
            st.current_archive_dir = norm_entry_name(txt_utf8.substr(arc_low.size() + 1));
            refresh_tree(st);
            refresh_list(st);
            update_window_title_and_address(st);
            return;
        }
    }

    const fs::path p = utf8_to_path(wide_to_utf8(text_w));
    std::error_code ec;
    if (fs::is_directory(p, ec)) {
        open_browser_dir(st, p);
        return;
    }
    if (fs::is_regular_file(p, ec) && detect_format(p).has_value()) {
        open_archive_file(st, p);
        return;
    }
    ::MessageBeep(MB_ICONWARNING);
    st.status_message = L"找不到指定的路徑或壓縮檔";
    update_status_bar(st);
}

LRESULT CALLBACK address_edit_subclass(
    HWND hwnd,
    UINT msg,
    WPARAM wp,
    LPARAM lp,
    UINT_PTR /*uId*/,
    DWORD_PTR dwRefData) {
    auto* st = reinterpret_cast<WindowState*>(dwRefData);
    if (msg == WM_KEYDOWN && wp == VK_RETURN && st) {
        navigate_from_address_bar(*st);
        return 0;
    }
    if (msg == WM_CHAR && wp == L'\r') {
        return 0;
    }
    if (msg == WM_NCDESTROY) {
        ::RemoveWindowSubclass(hwnd, address_edit_subclass, 1);
    }
    return ::DefSubclassProc(hwnd, msg, wp, lp);
}

// -----------------------------------------------------------------------------
// Drive Combo, Titles, Menus, Status Bar
// -----------------------------------------------------------------------------

void populate_drive_combo(WindowState& st) {
    if (!st.drive_combo) return;
    st.suppress_drive_notify = true;
    ::SendMessageW(st.drive_combo, CB_RESETCONTENT, 0, 0);

    const DWORD mask = ::GetLogicalDrives();
    fs::path active_path = st.current_archive ? *st.current_archive : st.current_fs_dir;
    std::wstring active_root = active_path.root_name().wstring();
    if (!active_root.empty() && active_root.back() != L'\\') active_root.push_back(L'\\');

    int sel_idx = 0;
    int idx = 0;
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1U << i)) == 0U) continue;
        std::wstring drv;
        drv.push_back(static_cast<wchar_t>(L'A' + i));
        drv += L":\\";
        ::SendMessageW(st.drive_combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(drv.c_str()));
        if (!active_root.empty() && ::lstrcmpiW(drv.c_str(), active_root.c_str()) == 0) {
            sel_idx = idx;
        }
        ++idx;
    }
    if (idx > 0) {
        ::SendMessageW(st.drive_combo, CB_SETCURSEL, static_cast<WPARAM>(sel_idx), 0);
    }
    st.suppress_drive_notify = false;
}

void update_window_title_and_address(WindowState& st) {
    if (!st.hwnd) return;
    // CRITICAL INVARIANT:
    // - Browser mode: EXACTLY L"Archiver"
    // - Archive mode: EXACTLY L"Archiver - " + filename
    if (st.current_archive) {
        const std::wstring title = L"Archiver - " + st.current_archive->filename().wstring();
        ::SetWindowTextW(st.hwnd, title.c_str());

        std::wstring addr = st.current_archive->wstring();
        if (!st.current_archive_dir.empty()) {
            std::wstring sub = utf8_to_wide(st.current_archive_dir);
            std::replace(sub.begin(), sub.end(), L'/', L'\\');
            addr += L"\\" + sub;
        }
        if (st.address_edit) ::SetWindowTextW(st.address_edit, addr.c_str());
    } else {
        ::SetWindowTextW(st.hwnd, L"Archiver");
        if (st.address_edit) ::SetWindowTextW(st.address_edit, st.current_fs_dir.wstring().c_str());
    }
    populate_drive_combo(st);
}

void update_command_states(WindowState& st) {
    const bool in_archive = st.current_archive.has_value();

    for (const auto& def : kToolbarButtons) {
        if (def.cmd == 0) continue;
        const bool enabled = !def.archive_only || in_archive;
        if (st.toolbar) {
            ::SendMessageW(st.toolbar, TB_ENABLEBUTTON, def.cmd, MAKELONG(enabled ? TRUE : FALSE, 0));
        }
    }

    if (st.main_menu) {
        const UINT flag = MF_BYCOMMAND | (in_archive ? MF_ENABLED : MF_GRAYED);
        const std::array<UINT, 8> archive_cmds = {
            IDM_CMD_EXTRACT_TO, IDM_CMD_EXTRACT_HERE, IDM_CMD_TEST,   IDM_CMD_DELETE,
            IDM_CMD_COMMENT,    IDM_CMD_INFO,         IDM_TOOLS_CONVERT, IDM_TOOLS_REPORT,
        };
        for (UINT cmd : archive_cmds) {
            ::EnableMenuItem(st.main_menu, cmd, flag);
        }

        ::CheckMenuItem(st.main_menu, IDM_OPT_SHOW_TREE,
                        MF_BYCOMMAND | (st.prefs.tree_visible ? MF_CHECKED : MF_UNCHECKED));
        ::CheckMenuItem(st.main_menu, IDM_OPT_SHOW_PREVIEW,
                        MF_BYCOMMAND | (st.settings.preview_visible ? MF_CHECKED : MF_UNCHECKED));
        ::CheckMenuItem(st.main_menu, IDM_OPT_FLAT_VIEW,
                        MF_BYCOMMAND | (st.prefs.flat_view ? MF_CHECKED : MF_UNCHECKED));
        ::CheckMenuItem(st.main_menu, IDM_OPT_TB_LARGE,
                        MF_BYCOMMAND | (st.prefs.large_toolbar ? MF_CHECKED : MF_UNCHECKED));
        ::CheckMenuItem(st.main_menu, IDM_OPT_TB_SMALL,
                        MF_BYCOMMAND | (!st.prefs.large_toolbar ? MF_CHECKED : MF_UNCHECKED));
    }
}

void rebuild_recent_menu(WindowState& st) {
    if (!st.recent_menu) return;
    while (::GetMenuItemCount(st.recent_menu) > 0) {
        ::DeleteMenu(st.recent_menu, 0, MF_BYPOSITION);
    }
    if (st.settings.recent.empty()) {
        ::AppendMenuW(st.recent_menu, MF_STRING | MF_GRAYED, 0, L"（無最近開啟的壓縮檔）");
        return;
    }
    const std::size_t n = std::min<std::size_t>(st.settings.recent.size(), kMaxRecentMenuItems);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& p = st.settings.recent[i];
        std::wstring label = L"&" + std::to_wstring(i + 1) + L" " + p.filename().wstring() +
                             L"  [" + p.parent_path().wstring() + L"]";
        ::AppendMenuW(st.recent_menu, MF_STRING, IDM_RECENT_BASE + static_cast<UINT>(i),
                      label.c_str());
    }
    ::AppendMenuW(st.recent_menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(st.recent_menu, MF_STRING, IDM_FILE_RECENT_CLEAR, L"清除最近開啟清單");
}

void rebuild_favorites_menu(WindowState& st) {
    if (!st.favorites_menu) return;
    while (::GetMenuItemCount(st.favorites_menu) > 2) {
        ::DeleteMenu(st.favorites_menu, 2, MF_BYPOSITION);
    }
    if (st.favorites.empty()) {
        ::AppendMenuW(st.favorites_menu, MF_SEPARATOR, 0, nullptr);
        ::AppendMenuW(st.favorites_menu, MF_STRING | MF_GRAYED, 0, L"（尚未加入我的最愛）");
        return;
    }
    ::AppendMenuW(st.favorites_menu, MF_SEPARATOR, 0, nullptr);
    const std::size_t n = std::min<std::size_t>(st.favorites.size(), kMaxFavoriteMenuItems);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& p = st.favorites[i];
        std::wstring label = p.filename().empty() ? p.wstring()
                                                  : (p.filename().wstring() + L"  [" + p.wstring() + L"]");
        ::AppendMenuW(st.favorites_menu, MF_STRING, IDM_FAV_ITEM_BASE + static_cast<UINT>(i),
                      label.c_str());
    }
}

void rebuild_theme_menu(WindowState& st) {
    if (!st.theme_menu) return;
    while (::GetMenuItemCount(st.theme_menu) > 0) {
        ::DeleteMenu(st.theme_menu, 0, MF_BYPOSITION);
    }
    st.discovered_themes = collect_discovered_themes();

    const UINT def_flags = MF_STRING | (st.prefs.theme_dir.empty() ? MF_CHECKED : MF_UNCHECKED);
    ::AppendMenuW(st.theme_menu, def_flags, IDM_OPT_THEME_DEFAULT, L"預設 SVG 圖示包");

    if (!st.discovered_themes.empty()) {
        ::AppendMenuW(st.theme_menu, MF_SEPARATOR, 0, nullptr);
        const std::size_t n = std::min<std::size_t>(st.discovered_themes.size(), kMaxThemeMenuItems);
        const std::string active_k = st.prefs.theme_dir.empty() ? std::string{} : path_key(utf8_to_path(st.prefs.theme_dir));
        for (std::size_t i = 0; i < n; ++i) {
            const auto& dir = st.discovered_themes[i];
            std::wstring label = dir.filename().wstring() + L"  (" + dir.parent_path().filename().wstring() + L")";
            const bool active = !active_k.empty() && path_key(dir) == active_k;
            ::AppendMenuW(st.theme_menu, MF_STRING | (active ? MF_CHECKED : MF_UNCHECKED),
                          IDM_OPT_THEME_BASE + static_cast<UINT>(i), label.c_str());
        }
    }
    ::AppendMenuW(st.theme_menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(st.theme_menu, MF_STRING, IDM_OPT_THEME_RELOAD, L"重新載入圖示包");
    ::AppendMenuW(st.theme_menu, MF_STRING, IDM_OPT_THEME_EXPORT, L"匯出目前 SVG 圖示包...");
}

std::vector<std::size_t> selected_row_indices(const WindowState& st) {
    std::vector<std::size_t> sel;
    if (!st.list_view) return sel;
    int item = -1;
    while ((item = ListView_GetNextItem(st.list_view, item, LVNI_SELECTED)) != -1) {
        const auto idx = static_cast<std::size_t>(item);
        if (idx < st.displayed_rows.size()) sel.push_back(idx);
    }
    return sel;
}

void update_status_bar(WindowState& st) {
    if (!st.status_bar) return;

    std::wstring part0 = st.status_message;
    if (st.current_archive && st.archive_has_encrypted) {
        part0 += L" [已加密]";
    }
    ::SendMessageW(st.status_bar, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(part0.c_str()));

    const auto sel_indices = selected_row_indices(st);
    const auto sel_stats = archiver::gui::compute_rows_summary(st.displayed_rows, sel_indices);
    std::wstring part1;
    if (sel_stats.file_count == 0 && sel_stats.dir_count == 0) {
        part1 = L"未選取項目";
    } else {
        part1 = L"已選取 " + std::to_wstring(sel_stats.file_count + sel_stats.dir_count) +
                L" 個項目 (" + utf8_to_wide(format_human_size(sel_stats.total_size)) + L")";
    }
    ::SendMessageW(st.status_bar, SB_SETTEXTW, 1, reinterpret_cast<LPARAM>(part1.c_str()));

    archiver::gui::SummaryStats total_stats{};
    if (st.current_archive) {
        total_stats = archiver::gui::compute_archive_summary(st.archive_entries);
    } else {
        std::vector<std::size_t> all_idx(st.displayed_rows.size());
        for (std::size_t i = 0; i < st.displayed_rows.size(); ++i) all_idx[i] = i;
        total_stats = archiver::gui::compute_rows_summary(st.displayed_rows, all_idx);
    }

    std::wstring part2 = std::to_wstring(total_stats.file_count) + L" 檔案 / " +
                         std::to_wstring(total_stats.dir_count) + L" 資料夾 | " +
                         utf8_to_wide(format_human_size(total_stats.total_size));
    if (st.current_archive) {
        part2 += L" -> " + utf8_to_wide(format_human_size(total_stats.total_packed)) +
                 L" (" + std::to_wstring(total_stats.overall_ratio_percent) + L"%)";
    }
    ::SendMessageW(st.status_bar, SB_SETTEXTW, 2, reinterpret_cast<LPARAM>(part2.c_str()));
}

// -----------------------------------------------------------------------------
// TreeView Population (Archive Tree & Lazy Filesystem Tree)
// -----------------------------------------------------------------------------

HTREEITEM insert_tree_item(
    WindowState& st,
    HTREEITEM parent,
    const std::wstring& label,
    archiver::gui::IconId img,
    archiver::gui::IconId sel_img,
    std::string path_utf8,
    bool populated,
    bool is_archive_node,
    int c_children) {
    auto node = std::make_unique<TreeNodeData>();
    node->path_utf8 = std::move(path_utf8);
    node->populated = populated;
    node->is_archive_node = is_archive_node;
    TreeNodeData* raw = node.get();
    st.tree_nodes.push_back(std::move(node));

    TVINSERTSTRUCTW tvis{};
    tvis.hParent = parent;
    tvis.hInsertAfter = TVI_LAST;
    tvis.item.mask = TVIF_TEXT | TVIF_IMAGE | TVIF_SELECTEDIMAGE | TVIF_PARAM | TVIF_CHILDREN;
    tvis.item.pszText = const_cast<wchar_t*>(label.c_str());
    tvis.item.iImage = static_cast<int>(img);
    tvis.item.iSelectedImage = static_cast<int>(sel_img);
    tvis.item.lParam = reinterpret_cast<LPARAM>(raw);
    tvis.item.cChildren = c_children;
    return TreeView_InsertItem(st.tree_view, &tvis);
}

bool dir_has_subdirs(const fs::path& dir) noexcept {
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        std::error_code iec;
        if (it->is_directory(iec)) return true;
    }
    return false;
}

void populate_fs_tree_children(WindowState& st, HTREEITEM parent, TreeNodeData* data) {
    if (!data || data->populated || data->is_archive_node) return;
    data->populated = true;

    const fs::path dir = utf8_to_path(data->path_utf8);
    std::vector<fs::path> subdirs;
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        std::error_code iec;
        if (it->is_directory(iec)) {
            subdirs.push_back(it->path());
        }
    }
    std::sort(subdirs.begin(), subdirs.end(), [](const fs::path& a, const fs::path& b) {
        return to_lower_ascii(path_to_utf8(a.filename())) <
               to_lower_ascii(path_to_utf8(b.filename()));
    });

    for (const auto& sub : subdirs) {
        const int has_kids = dir_has_subdirs(sub) ? 1 : 0;
        insert_tree_item(
            st, parent, sub.filename().wstring(),
            archiver::gui::IconId::FolderClosed,
            archiver::gui::IconId::FolderOpen,
            path_to_utf8(sub), false, false, has_kids);
    }

    TVITEMW item{};
    item.mask = TVIF_CHILDREN;
    item.hItem = parent;
    item.cChildren = subdirs.empty() ? 0 : 1;
    TreeView_SetItem(st.tree_view, &item);
}

void sync_fs_tree_selection(WindowState& st) {
    if (!st.tree_view || st.current_archive) return;
    const fs::path target = st.current_fs_dir.lexically_normal();
    const std::string target_k = path_key(target);

    std::vector<std::string> chain;
    for (fs::path cur = target; !cur.empty();) {
        chain.push_back(path_key(cur));
        const fs::path parent = cur.parent_path();
        if (parent == cur) break;
        cur = parent;
    }
    std::reverse(chain.begin(), chain.end());
    if (chain.empty()) return;

    st.suppress_tree_notify = true;
    HTREEITEM cur_item = TreeView_GetRoot(st.tree_view);
    HTREEITEM matched = nullptr;
    for (std::size_t depth = 0; depth < chain.size() && cur_item; ++depth) {
        HTREEITEM found = nullptr;
        for (HTREEITEM sib = cur_item; sib; sib = TreeView_GetNextSibling(st.tree_view, sib)) {
            TVITEMW tv{};
            tv.mask = TVIF_PARAM;
            tv.hItem = sib;
            if (TreeView_GetItem(st.tree_view, &tv) && tv.lParam) {
                auto* data = reinterpret_cast<TreeNodeData*>(tv.lParam);
                if (path_key(utf8_to_path(data->path_utf8)) == chain[depth]) {
                    found = sib;
                    break;
                }
            }
        }
        if (!found) break;
        matched = found;
        if (chain[depth] == target_k) break;
        TVITEMW tv{};
        tv.mask = TVIF_PARAM;
        tv.hItem = found;
        if (TreeView_GetItem(st.tree_view, &tv) && tv.lParam) {
            populate_fs_tree_children(st, found, reinterpret_cast<TreeNodeData*>(tv.lParam));
        }
        TreeView_Expand(st.tree_view, found, TVE_EXPAND);
        cur_item = TreeView_GetChild(st.tree_view, found);
    }
    if (matched) {
        TreeView_SelectItem(st.tree_view, matched);
        TreeView_EnsureVisible(st.tree_view, matched);
    }
    st.suppress_tree_notify = false;
}

void insert_archive_tree_recursive(
    WindowState& st,
    HTREEITEM parent,
    const archiver::gui::ArchiveTreeNode& node,
    bool is_root,
    HTREEITEM& out_selected) {
    const auto img = is_root ? archiver::gui::IconId::Archive : archiver::gui::IconId::FolderClosed;
    const auto sel_img = is_root ? archiver::gui::IconId::Archive : archiver::gui::IconId::FolderOpen;
    HTREEITEM hitem = insert_tree_item(
        st, parent, utf8_to_wide(node.name), img, sel_img,
        node.rel_path, true, true, node.children.empty() ? 0 : 1);

    if (node.rel_path == st.current_archive_dir) {
        out_selected = hitem;
    }
    for (const auto& ch : node.children) {
        insert_archive_tree_recursive(st, hitem, ch, false, out_selected);
    }
    if (is_root || st.current_archive_dir.starts_with(node.rel_path + "/")) {
        TreeView_Expand(st.tree_view, hitem, TVE_EXPAND);
    }
}

void refresh_tree(WindowState& st) {
    if (!st.tree_view) return;
    st.suppress_tree_notify = true;
    ::SendMessageW(st.tree_view, WM_SETREDRAW, FALSE, 0);
    TreeView_DeleteAllItems(st.tree_view);
    st.tree_nodes.clear();

    if (st.current_archive) {
        const auto tree = archiver::gui::build_archive_tree(
            path_to_utf8(st.current_archive->filename()), st.archive_entries);
        HTREEITEM to_select = nullptr;
        insert_archive_tree_recursive(st, TVI_ROOT, tree, true, to_select);
        if (to_select) {
            TreeView_SelectItem(st.tree_view, to_select);
            TreeView_EnsureVisible(st.tree_view, to_select);
        }
        ::SendMessageW(st.tree_view, WM_SETREDRAW, TRUE, 0);
        st.suppress_tree_notify = false;
        return;
    }

    const DWORD mask = ::GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1U << i)) == 0U) continue;
        std::wstring drv;
        drv.push_back(static_cast<wchar_t>(L'A' + i));
        drv += L":\\";
        insert_tree_item(
            st, TVI_ROOT, drv,
            archiver::gui::IconId::Drive, archiver::gui::IconId::Drive,
            wide_to_utf8(drv), false, false, 1);
    }
    ::SendMessageW(st.tree_view, WM_SETREDRAW, TRUE, 0);
    st.suppress_tree_notify = false;
    sync_fs_tree_selection(st);
}

// -----------------------------------------------------------------------------
// ListView Population & Sort Arrows
// -----------------------------------------------------------------------------

void update_listview_sort_arrows(WindowState& st) {
    if (!st.list_view) return;
    HWND header = ListView_GetHeader(st.list_view);
    if (!header) return;
    const int active_col = static_cast<int>(st.sort_col);
    for (int i = 0; i < 7; ++i) {
        HDITEMW hdi{};
        hdi.mask = HDI_FORMAT;
        if (Header_GetItem(header, i, &hdi)) {
            hdi.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
            if (i == active_col) {
                hdi.fmt |= st.sort_asc ? HDF_SORTUP : HDF_SORTDOWN;
            }
            Header_SetItem(header, i, &hdi);
        }
    }
}

void refresh_list(WindowState& st) {
    if (!st.list_view) return;
    if (st.current_archive) {
        st.displayed_rows = archiver::gui::list_archive_folder(
            st.archive_entries, st.current_archive_dir, st.prefs.flat_view,
            st.filter_mask, st.sort_col, st.sort_asc);
    } else {
        st.displayed_rows = archiver::gui::list_filesystem_folder(
            st.current_fs_dir, st.filter_mask, st.sort_col, st.sort_asc);
    }

    ::SendMessageW(st.list_view, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(st.list_view);

    for (std::size_t i = 0; i < st.displayed_rows.size(); ++i) {
        const auto& r = st.displayed_rows[i];
        std::wstring name_w = utf8_to_wide(r.display_name);

        LVITEMW item{};
        item.mask = LVIF_TEXT | LVIF_IMAGE;
        item.iItem = static_cast<int>(i);
        item.iImage = static_cast<int>(r.icon);
        item.pszText = name_w.data();
        ListView_InsertItem(st.list_view, &item);

        std::wstring sz_w;
        if (r.is_parent_link) {
            sz_w = L"";
        } else if (r.is_dir) {
            sz_w = L"<資料夾>";
        } else {
            sz_w = utf8_to_wide(format_human_size(r.size));
        }
        ListView_SetItemText(st.list_view, static_cast<int>(i), 1, sz_w.data());

        std::wstring pk_w = r.packed ? utf8_to_wide(format_human_size(*r.packed)) : L"";
        ListView_SetItemText(st.list_view, static_cast<int>(i), 2, pk_w.data());

        std::wstring type_w = utf8_to_wide(r.type_label + (r.encrypted ? " (加密)" : ""));
        ListView_SetItemText(st.list_view, static_cast<int>(i), 3, type_w.data());

        std::wstring mod_w = utf8_to_wide(r.modified);
        ListView_SetItemText(st.list_view, static_cast<int>(i), 4, mod_w.data());

        std::wstring ratio_w;
        if (r.ratio_percent) {
            ratio_w = std::to_wstring(*r.ratio_percent) + L"%";
        }
        ListView_SetItemText(st.list_view, static_cast<int>(i), 5, ratio_w.data());

        std::wstring crc_w;
        if (r.crc32) {
            char buf[12]{};
            std::snprintf(buf, sizeof(buf), "%08X", *r.crc32);
            crc_w = utf8_to_wide(buf);
        }
        ListView_SetItemText(st.list_view, static_cast<int>(i), 6, crc_w.data());
    }

    ::SendMessageW(st.list_view, WM_SETREDRAW, TRUE, 0);
    update_listview_sort_arrows(st);
    update_status_bar(st);
    st.last_preview_key.clear();
    update_preview(st, true);
}

// -----------------------------------------------------------------------------
// Right Preview & Comment Pane
// -----------------------------------------------------------------------------

void show_preview_text_view(WindowState& st, const std::wstring& header, const std::wstring& body, bool mono) {
    st.img_preview.clear();
    if (st.preview_header) ::SetWindowTextW(st.preview_header, header.c_str());
    if (st.preview_image) ::ShowWindow(st.preview_image, SW_HIDE);
    if (st.preview_edit) {
        HFONT f = mono ? st.mono_font : st.ui_font;
        if (f) ::SendMessageW(st.preview_edit, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
        ::SetWindowTextW(st.preview_edit, body.c_str());
        ::ShowWindow(st.preview_edit, st.settings.preview_visible ? SW_SHOW : SW_HIDE);
    }
}

void show_preview_image_view(
    WindowState& st,
    const std::wstring& header,
    const PreviewContent& pc,
    std::span<const std::uint8_t> bytes) {
    st.img_preview.clear();
    if (pc.mime_or_encoding == "image/svg+xml") {
        const int side = scale_px(512, st.dpi);
        if (HBITMAP bmp = archiver::gui::rasterize_svg_to_hbitmap(pc.display_text, side, side)) {
            st.img_preview.svg_icon = archiver::gui::hbitmap_to_hicon(bmp, side, side);
            ::DeleteObject(bmp);
            st.img_preview.has_image = st.img_preview.svg_icon != nullptr;
        }
    } else if (!bytes.empty()) {
        if (IStream* stm = ::SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()))) {
            st.img_preview.gp_image.reset(Gdiplus::Image::FromStream(stm));
            stm->Release();
            if (st.img_preview.gp_image && st.img_preview.gp_image->GetLastStatus() == Gdiplus::Ok) {
                st.img_preview.has_image = true;
            } else {
                st.img_preview.gp_image.reset();
            }
        }
    }

    if (!st.img_preview.has_image) {
        show_preview_text_view(st, header, L"[無法解碼此圖片格式]", false);
        return;
    }

    if (st.preview_header) ::SetWindowTextW(st.preview_header, header.c_str());
    if (st.preview_edit) ::ShowWindow(st.preview_edit, SW_HIDE);
    if (st.preview_image) {
        ::ShowWindow(st.preview_image, st.settings.preview_visible ? SW_SHOW : SW_HIDE);
        ::InvalidateRect(st.preview_image, nullptr, TRUE);
    }
}

void update_preview(WindowState& st, bool force) {
    if (!st.settings.preview_visible) return;

    if (st.preview_tab == 1) {
        const std::string key =
            std::string("comment:") + (st.current_archive ? path_key(*st.current_archive) : "none") +
            ":" + st.archive_comment;
        if (!force && key == st.last_preview_key) return;
        st.last_preview_key = key;

        if (!st.current_archive) {
            show_preview_text_view(st, L"壓縮檔註解", L"請先開啟壓縮檔以檢視或編輯註解。", false);
        } else if (st.archive_comment.empty()) {
            show_preview_text_view(
                st,
                L"壓縮檔註解 - " + st.current_archive->filename().wstring(),
                L"（此壓縮檔目前沒有註解，按 Alt+M 可新增或編輯註解）",
                false);
        } else {
            show_preview_text_view(
                st,
                L"壓縮檔註解 - " + st.current_archive->filename().wstring(),
                lf_to_crlf_w(st.archive_comment),
                false);
        }
        return;
    }

    const int sel = ListView_GetNextItem(st.list_view, -1, LVNI_SELECTED);
    if (sel < 0 || static_cast<std::size_t>(sel) >= st.displayed_rows.size()) {
        const std::string key = std::string("empty:") + (st.current_archive ? "arc" : "fs");
        if (!force && key == st.last_preview_key) return;
        st.last_preview_key = key;
        show_preview_text_view(
            st,
            L"檔案預覽",
            st.current_archive ? L"選取左側檔案以預覽文字、\r\n十六進位或圖片內容。"
                               : L"拖放壓縮檔至此視窗開啟，\r\n或雙擊壓縮檔／資料夾瀏覽。",
            false);
        return;
    }

    const auto& row = st.displayed_rows[static_cast<std::size_t>(sel)];
    const std::string sel_key =
        (st.current_archive ? path_key(*st.current_archive) : path_key(st.current_fs_dir)) +
        "|" + row.full_path + "|" + (row.is_dir ? "d" : "f");
    if (!force && sel_key == st.last_preview_key) return;

    if (row.is_parent_link) {
        st.last_preview_key = sel_key;
        show_preview_text_view(st, L"上層資料夾 (..)", L"雙擊回到上一層目錄。", false);
        return;
    }
    if (row.is_dir) {
        st.last_preview_key = sel_key;
        show_preview_text_view(
            st,
            utf8_to_wide(row.display_name),
            L"[資料夾]\r\n雙擊進入資料夾。",
            false);
        return;
    }

    try {
        std::vector<std::uint8_t> raw;
        bool truncated = false;
        const std::size_t read_limit =
            (row.icon == archiver::gui::IconId::FileImage) ? kMaxImagePreviewBytes
                                                           : kMaxTextPreviewBytes;

        if (st.current_archive) {
            const std::optional<std::string> pw =
                st.default_password.empty() ? std::nullopt
                                            : std::optional<std::string>(st.default_password);
            const auto ed = read_entry(*st.current_archive, row.full_path, pw, read_limit);
            raw = ed.bytes;
            truncated = ed.truncated;
        } else {
            const fs::path fpath = utf8_to_path(row.full_path);
            std::error_code ec;
            const auto fsize = fs::file_size(fpath, ec);
            if (!ec) {
                std::ifstream ifs(fpath, std::ios::binary);
                if (ifs) {
                    const std::size_t to_read =
                        static_cast<std::size_t>(std::min<std::uint64_t>(fsize, read_limit));
                    raw.resize(to_read);
                    if (to_read > 0) {
                        ifs.read(reinterpret_cast<char*>(raw.data()),
                                 static_cast<std::streamsize>(to_read));
                        raw.resize(static_cast<std::size_t>(ifs.gcount()));
                    }
                    truncated = fsize > read_limit;
                }
            }
        }

        const PreviewContent pc = classify_preview(raw, row.display_name, truncated);
        const bool is_hex = (pc.kind == PreviewKind::Hex);
        st.last_preview_key = sel_key + (is_hex ? "|hex" : "");

        std::wstring header = utf8_to_wide(row.display_name) + L"  (" +
                              utf8_to_wide(pc.mime_or_encoding) + L")";
        if (pc.truncated) header += L" [已截斷]";

        if (pc.kind == PreviewKind::Image) {
            show_preview_image_view(st, header, pc, raw);
        } else {
            show_preview_text_view(st, header, lf_to_crlf_w(pc.display_text), is_hex);
        }
    } catch (const ArchiverError& ae) {
        st.last_preview_key = sel_key;
        if (ae.kind() == ErrorKind::Password) {
            show_preview_text_view(
                st,
                utf8_to_wide(row.display_name),
                L"[此項目已加密]\r\n請按 Ctrl+P 設定預設密碼，或雙擊／按 Alt+V 輸入密碼檢視。",
                false);
        } else {
            show_preview_text_view(
                st,
                utf8_to_wide(row.display_name),
                L"預覽失敗：" + utf8_to_wide(ae.what()),
                false);
        }
    } catch (const std::exception& e) {
        st.last_preview_key = sel_key;
        show_preview_text_view(
            st,
            utf8_to_wide(row.display_name),
            L"預覽失敗：" + utf8_to_wide(e.what()),
            false);
    }
}

// -----------------------------------------------------------------------------
// Layout & Splitters
// -----------------------------------------------------------------------------

void layout_children(WindowState& st) {
    if (!st.hwnd) return;
    RECT rc{};
    ::GetClientRect(st.hwnd, &rc);
    const int width = std::max(0, static_cast<int>(rc.right - rc.left));
    const int height = std::max(0, static_cast<int>(rc.bottom - rc.top));
    const UINT dpi = st.dpi;

    int top_y = 0;
    if (st.toolbar) {
        ::SendMessageW(st.toolbar, TB_AUTOSIZE, 0, 0);
        int tb_h = scale_px(st.prefs.large_toolbar ? 58 : 38, dpi);
        RECT item_rc{};
        if (::SendMessageW(st.toolbar, TB_GETITEMRECT, 0, reinterpret_cast<LPARAM>(&item_rc)) != 0 &&
            item_rc.bottom > item_rc.top) {
            tb_h = static_cast<int>(item_rc.bottom + scale_px(4, dpi));
        }
        ::MoveWindow(st.toolbar, 0, 0, width, tb_h, TRUE);
        top_y = tb_h;
    }

    const int nav_h = scale_px(34, dpi);
    st.nav_rect = RECT{0, top_y, width, top_y + nav_h};
    {
        const int pad_x = scale_px(6, dpi);
        const int ctrl_h = scale_px(24, dpi);
        const int cy = top_y + (nav_h - ctrl_h) / 2;
        const int drive_w = scale_px(82, dpi);
        const int up_w = scale_px(28, dpi);
        const int filter_w = std::min(scale_px(180, dpi), std::max(scale_px(90, dpi), width / 5));
        const int gap = scale_px(5, dpi);

        int x = pad_x;
        if (st.drive_combo) {
            ::MoveWindow(st.drive_combo, x, cy, drive_w, scale_px(240, dpi), TRUE);
        }
        x += drive_w + gap;
        if (st.up_button) {
            ::MoveWindow(st.up_button, x, cy, up_w, ctrl_h, TRUE);
        }
        x += up_w + gap;
        const int addr_w = std::max(scale_px(80, dpi), width - x - pad_x - filter_w - gap);
        if (st.address_edit) {
            ::MoveWindow(st.address_edit, x, cy, addr_w, ctrl_h, TRUE);
        }
        x += addr_w + gap;
        if (st.filter_edit) {
            ::MoveWindow(st.filter_edit, x, cy, std::max(0, width - x - pad_x), ctrl_h, TRUE);
        }
    }
    top_y += nav_h + scale_px(1, dpi);

    int sb_h = 0;
    if (st.status_bar) {
        ::SendMessageW(st.status_bar, WM_SIZE, 0, 0);
        RECT sb_rc{};
        ::GetWindowRect(st.status_bar, &sb_rc);
        sb_h = sb_rc.bottom - sb_rc.top;
        const int p0 = (width * 36) / 100;
        const int p1 = p0 + (width * 28) / 100;
        const int parts[3] = {p0, p1, -1};
        ::SendMessageW(st.status_bar, SB_SETPARTS, 3, reinterpret_cast<LPARAM>(parts));
    }

    const int body_y = top_y;
    const int body_h = std::max(0, height - body_y - sb_h);
    const int split_w = scale_px(5, dpi);

    const bool show_tree = st.prefs.tree_visible && st.tree_view != nullptr;
    const bool show_prev = st.settings.preview_visible && st.preview_tabs != nullptr;

    int tree_w = show_tree ? scale_px(st.prefs.tree_width_96, dpi) : 0;
    int prev_w = show_prev ? scale_px(st.prefs.preview_width_96, dpi) : 0;
    const int min_list = scale_px(180, dpi);
    if (tree_w + prev_w + min_list > width) {
        const int avail = std::max(0, width - min_list);
        if (show_tree && show_prev) {
            tree_w = avail / 3;
            prev_w = avail - tree_w;
        } else if (show_tree) {
            tree_w = avail;
        } else if (show_prev) {
            prev_w = avail;
        }
    }

    int x = 0;
    if (show_tree) {
        ::ShowWindow(st.tree_view, SW_SHOW);
        ::MoveWindow(st.tree_view, x, body_y, tree_w, body_h, TRUE);
        x += tree_w;
        st.split_left_rc = RECT{x, body_y, x + split_w, body_y + body_h};
        x += split_w;
    } else {
        if (st.tree_view) ::ShowWindow(st.tree_view, SW_HIDE);
        st.split_left_rc = RECT{};
    }

    const int list_w = std::max(0, width - x - (show_prev ? (prev_w + split_w) : 0));
    if (st.list_view) {
        ::MoveWindow(st.list_view, x, body_y, list_w, body_h, TRUE);
    }
    x += list_w;

    if (show_prev) {
        st.split_right_rc = RECT{x, body_y, x + split_w, body_y + body_h};
        x += split_w;
        const int pane_w = std::max(0, width - x);
        const int tab_h = scale_px(28, dpi);
        const int hdr_h = scale_px(22, dpi);
        ::ShowWindow(st.preview_tabs, SW_SHOW);
        ::MoveWindow(st.preview_tabs, x, body_y, pane_w, tab_h, TRUE);
        if (st.preview_header) {
            ::ShowWindow(st.preview_header, SW_SHOW);
            ::MoveWindow(st.preview_header, x + scale_px(4, dpi), body_y + tab_h + scale_px(2, dpi),
                         std::max(0, pane_w - scale_px(8, dpi)), hdr_h, TRUE);
        }
        const int content_y = body_y + tab_h + hdr_h + scale_px(4, dpi);
        const int content_h = std::max(0, body_y + body_h - content_y);
        const bool show_img = (st.preview_tab == 0 && st.img_preview.has_image);
        if (st.preview_image) {
            ::ShowWindow(st.preview_image, show_img ? SW_SHOW : SW_HIDE);
            ::MoveWindow(st.preview_image, x, content_y, pane_w, content_h, TRUE);
        }
        if (st.preview_edit) {
            ::ShowWindow(st.preview_edit, show_img ? SW_HIDE : SW_SHOW);
            ::MoveWindow(st.preview_edit, x, content_y, pane_w, content_h, TRUE);
        }
    } else {
        st.split_right_rc = RECT{};
        if (st.preview_tabs) ::ShowWindow(st.preview_tabs, SW_HIDE);
        if (st.preview_header) ::ShowWindow(st.preview_header, SW_HIDE);
        if (st.preview_edit) ::ShowWindow(st.preview_edit, SW_HIDE);
        if (st.preview_image) ::ShowWindow(st.preview_image, SW_HIDE);
    }
    ::InvalidateRect(st.hwnd, nullptr, FALSE);
}

// -----------------------------------------------------------------------------
// Navigation & Archive Operations
// -----------------------------------------------------------------------------

void open_browser_dir(WindowState& st, const fs::path& dir) {
    std::error_code ec;
    fs::path clean = fs::absolute(dir, ec);
    if (ec || !fs::is_directory(clean, ec)) clean = dir;
    clean = clean.lexically_normal();
    if (clean != clean.root_path() && !clean.has_filename()) {
        clean = clean.parent_path();
    }

    st.current_archive.reset();
    st.current_archive_dir.clear();
    st.archive_entries.clear();
    st.archive_has_encrypted = false;
    st.archive_comment.clear();
    update_comment_tab_label(st);
    st.current_fs_dir = clean;
    st.status_message = L"資料夾瀏覽：" + clean.wstring();

    update_window_title_and_address(st);
    update_command_states(st);
    refresh_tree(st);
    refresh_list(st);
}

void reload_current_archive(WindowState& st, bool keep_dir) {
    if (!st.current_archive) return;
    const fs::path path = *st.current_archive;
    const std::optional<std::string> pw =
        st.default_password.empty() ? std::nullopt
                                    : std::optional<std::string>(st.default_password);
    std::vector<Entry> entries;
    try {
        entries = list(path, pw);
    } catch (const ArchiverError& ae) {
        if (ae.kind() == ErrorKind::Password) {
            if (st.hwnd && !::IsWindowVisible(st.hwnd)) {
                ::ShowWindow(st.hwnd, SW_SHOW);
                ::UpdateWindow(st.hwnd);
            }
            auto entered = show_password_dialog(
                st.hwnd, st.ui_font, L"輸入壓縮檔密碼",
                L"請輸入開啟 " + path.filename().wstring() + L" 的密碼：",
                st.default_password);
            if (!entered) throw;
            st.default_password = *entered;
            entries = list(path, *entered);
        } else {
            throw;
        }
    }

    st.archive_entries = std::move(entries);
    st.archive_has_encrypted = std::any_of(
        st.archive_entries.begin(), st.archive_entries.end(),
        [](const Entry& e) { return e.encrypted; });

    st.archive_comment.clear();
    try {
        if (auto c = read_comment(path)) st.archive_comment = *c;
    } catch (...) {
    }
    update_comment_tab_label(st);
    if (!keep_dir) st.current_archive_dir.clear();
}

void update_comment_tab_label(WindowState& st) {
    if (!st.preview_tabs) return;
    TCITEMW t1{};
    t1.mask = TCIF_TEXT;
    const wchar_t* label = st.archive_comment.empty() ? L"壓縮檔註解" : L"壓縮檔註解 (*)";
    t1.pszText = const_cast<wchar_t*>(label);
    TabCtrl_SetItem(st.preview_tabs, 1, &t1);
}

void open_archive_file(WindowState& st, const fs::path& path) {
    try {
        std::error_code ec;
        const fs::path abs_path = fs::absolute(path, ec);
        const fs::path target = ec ? path : abs_path;

        st.current_archive = target;
        st.current_archive_dir.clear();
        reload_current_archive(st, false);

        if (!target.parent_path().empty()) {
            st.current_fs_dir = target.parent_path();
        }
        st.settings.push_recent(target);
        save_settings_safe(st.settings);
        rebuild_recent_menu(st);

        st.status_message = L"已開啟壓縮檔 (" + std::to_wstring(st.archive_entries.size()) + L" 個項目)";
        update_window_title_and_address(st);
        update_command_states(st);
        refresh_tree(st);
        refresh_list(st);
    } catch (const std::exception& e) {
        st.current_archive.reset();
        st.archive_entries.clear();
        st.archive_has_encrypted = false;
        st.archive_comment.clear();
        update_window_title_and_address(st);
        update_command_states(st);
        refresh_tree(st);
        refresh_list(st);
        ::MessageBoxW(st.hwnd, utf8_to_wide(e.what()).c_str(), L"開啟壓縮檔失敗",
                      MB_OK | MB_ICONERROR);
    }
}

void go_up_one_level(WindowState& st) {
    if (st.current_archive) {
        if (!st.current_archive_dir.empty()) {
            st.current_archive_dir = archiver::gui::parent_archive_dir(st.current_archive_dir);
            refresh_tree(st);
            refresh_list(st);
            update_window_title_and_address(st);
        } else {
            const fs::path parent = st.current_archive->parent_path();
            open_browser_dir(st, parent.empty() ? initial_browser_directory() : parent);
        }
        return;
    }
    if (st.current_fs_dir != st.current_fs_dir.root_path() && st.current_fs_dir.has_parent_path()) {
        const fs::path parent = st.current_fs_dir.parent_path();
        if (!parent.empty() && parent != st.current_fs_dir) {
            open_browser_dir(st, parent);
        }
    }
}

void select_row_by_full_path(WindowState& st, std::string_view full_path) {
    if (!st.list_view) return;
    for (std::size_t i = 0; i < st.displayed_rows.size(); ++i) {
        if (st.displayed_rows[i].full_path == full_path) {
            ListView_SetItemState(st.list_view, -1, 0, LVIS_SELECTED);
            ListView_SetItemState(st.list_view, static_cast<int>(i),
                                  LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(st.list_view, static_cast<int>(i), FALSE);
            update_status_bar(st);
            update_preview(st, true);
            break;
        }
    }
}

// -----------------------------------------------------------------------------
// Commands Implementation
// -----------------------------------------------------------------------------

std::vector<fs::path> gather_selected_fs_paths(const WindowState& st) {
    std::vector<fs::path> out;
    for (const std::size_t idx : selected_row_indices(st)) {
        const auto& r = st.displayed_rows[idx];
        if (!r.is_parent_link) {
            out.push_back(utf8_to_path(r.full_path));
        }
    }
    return out;
}

std::vector<std::string> gather_selected_archive_paths(const WindowState& st) {
    std::vector<std::string> out;
    for (const std::size_t idx : selected_row_indices(st)) {
        const auto& r = st.displayed_rows[idx];
        if (!r.is_parent_link) {
            out.push_back(r.full_path);
        }
    }
    return out;
}

void cmd_add_to_archive_with_inputs(WindowState& st, std::vector<fs::path> inputs, std::optional<fs::path> target_archive = std::nullopt) {
    if (inputs.empty()) {
        inputs = pick_open_files(st.hwnd);
        if (inputs.empty()) return;
    }

    AddArchiveDialogInput dlg_in{};
    dlg_in.input_count = inputs.size();
    dlg_in.default_password = st.default_password;

    if (target_archive && fs::exists(*target_archive)) {
        dlg_in.adding_to_existing = true;
        dlg_in.default_output = *target_archive;
        dlg_in.default_format = detect_format(*target_archive).value_or(Format::Zip);
        dlg_in.internal_prefix = st.current_archive_dir;
    } else if (st.current_archive) {
        dlg_in.adding_to_existing = true;
        dlg_in.default_output = *st.current_archive;
        dlg_in.default_format = detect_format(*st.current_archive).value_or(Format::Zip);
        dlg_in.internal_prefix = st.current_archive_dir;
    } else {
        const auto fmts = supported_create_formats();
        const Format def_fmt = fmts[format_index_clamped(st.settings.last_format)];
        dlg_in.default_format = def_fmt;
        dlg_in.default_output = suggest_output(inputs, def_fmt);
    }

    const auto res = show_add_archive_dialog(st.hwnd, st.ui_font, dlg_in);
    if (!res) return;

    const fs::path out_path = res->output_path;
    const CreateOptions opts{res->format, res->level, res->password};
    const bool existing = fs::exists(out_path);
    const std::string prefix = res->prefix;

    const ProgressRunResult run = run_with_progress_dialog(
        st.hwnd, st.ui_font,
        existing ? L"正在加入檔案到壓縮檔" : L"正在建立壓縮檔",
        [&](const Progress& prog) {
            if (existing) {
                add(out_path, inputs, prefix, opts, prog);
            } else {
                create(out_path, inputs, opts, prog);
            }
        });

    if (run.cancelled) {
        st.status_message = L"已取消壓縮作業";
        update_status_bar(st);
        return;
    }
    if (!run.error_message.empty()) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(run.error_message).c_str(), L"加入壓縮檔失敗",
                      MB_OK | MB_ICONERROR);
        return;
    }

    if (res->password && !res->password->empty()) {
        st.default_password = *res->password;
    }
    open_archive_file(st, out_path);
    st.status_message = existing ? L"已加入檔案至壓縮檔" : L"已建立壓縮檔";
    update_status_bar(st);
}

void cmd_extract_archives(WindowState& st, const std::vector<fs::path>& archives, bool allow_selected_entries) {
    if (archives.empty()) return;

    const fs::path& first_arc = archives.front();
    const std::vector<std::string> selected_entries =
        allow_selected_entries ? gather_selected_archive_paths(st) : std::vector<std::string>{};

    ExtractDialogInput dlg_in{};
    dlg_in.default_dest =
        (archives.size() == 1)
            ? (first_arc.parent_path() / utf8_to_path(archive_stem(first_arc)))
            : first_arc.parent_path();
    dlg_in.has_selection = !selected_entries.empty();
    dlg_in.default_overwrite = st.settings.overwrite;
    dlg_in.default_test_after = st.settings.test_after;
    dlg_in.default_password = st.default_password;

    const auto res = show_extract_dialog(st.hwnd, st.ui_font, dlg_in);
    if (!res) return;

    const ExtractOptions eopts{res->overwrite};
    ExtractStats total_stats{};
    std::vector<BatchItemResult> batch_results;

    const ProgressRunResult run = run_with_progress_dialog(
        st.hwnd, st.ui_font, L"正在解壓縮檔案",
        [&](const Progress& prog) {
            if (archives.size() == 1) {
                const auto sel_opt =
                    (res->selected_only && !selected_entries.empty())
                        ? std::optional<std::vector<std::string>>(selected_entries)
                        : std::nullopt;
                total_stats = extract_with(first_arc, res->dest_dir, res->password, sel_opt, eopts, prog);
                if (res->test_after) {
                    (void)test(first_arc, res->password, prog);
                }
            } else {
                const BatchDest bd = BatchDest::into_folders(res->dest_dir);
                batch_results = extract_each_with(archives, bd, res->password, eopts, prog);
                if (res->test_after) {
                    for (const auto& arc : archives) {
                        (void)test(arc, res->password, prog);
                    }
                }
            }
        });

    if (run.cancelled) {
        st.status_message = L"已取消解壓縮";
        update_status_bar(st);
        return;
    }
    if (!run.error_message.empty()) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(run.error_message).c_str(), L"解壓縮失敗",
                      MB_OK | MB_ICONERROR);
        return;
    }

    if (archives.size() > 1) {
        std::size_t failed = 0;
        std::string first_err;
        for (const auto& br : batch_results) {
            if (!br.ok) {
                ++failed;
                if (first_err.empty()) first_err = br.error_message;
            }
        }
        if (failed > 0) {
            ::MessageBoxW(
                st.hwnd,
                (L"批次解壓縮完成，但有 " + std::to_wstring(failed) + L" 個檔案失敗：\r\n" +
                 utf8_to_wide(first_err))
                    .c_str(),
                L"解壓縮結果", MB_OK | MB_ICONWARNING);
        }
    }

    std::wstring msg = L"解壓縮完成 -> " + res->dest_dir.wstring();
    if (total_stats.skipped > 0 || total_stats.renamed > 0) {
        msg += L"（略過 " + std::to_wstring(total_stats.skipped) +
               L"，重新命名 " + std::to_wstring(total_stats.renamed) + L"）";
    }
    st.status_message = msg;
    update_status_bar(st);
}

void cmd_extract_here(WindowState& st) {
    if (!st.current_archive) return;
    const fs::path arc = *st.current_archive;
    const fs::path dst = arc.parent_path().empty() ? fs::path(".") : arc.parent_path();
    const std::optional<std::string> pw =
        st.default_password.empty() ? std::nullopt
                                    : std::optional<std::string>(st.default_password);
    const ExtractOptions eopts{st.settings.overwrite};

    ExtractStats stats{};
    const ProgressRunResult run = run_with_progress_dialog(
        st.hwnd, st.ui_font, L"在目前資料夾解壓縮",
        [&](const Progress& prog) {
            stats = extract_with(arc, dst, pw, std::nullopt, eopts, prog);
        });
    if (run.cancelled) {
        st.status_message = L"已取消解壓縮";
        update_status_bar(st);
        return;
    }
    if (!run.error_message.empty()) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(run.error_message).c_str(), L"解壓縮失敗",
                      MB_OK | MB_ICONERROR);
        return;
    }
    st.status_message = L"已解壓縮至 " + dst.wstring();
    update_status_bar(st);
}

void cmd_test_archive(WindowState& st, const fs::path& arc) {
    const std::optional<std::string> pw =
        st.default_password.empty() ? std::nullopt
                                    : std::optional<std::string>(st.default_password);
    std::uint64_t tested_count = 0;

    const ProgressRunResult run = run_with_progress_dialog(
        st.hwnd, st.ui_font, L"正在測試壓縮檔",
        [&](const Progress& prog) {
            tested_count = test(arc, pw, prog);
        });
    if (run.cancelled) {
        st.status_message = L"已取消完整性測試";
        update_status_bar(st);
        return;
    }
    if (!run.error_message.empty()) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(run.error_message).c_str(), L"測試失敗",
                      MB_OK | MB_ICONERROR);
        return;
    }
    ::MessageBoxW(
        st.hwnd,
        (L"未發現錯誤！共驗證 " + std::to_wstring(tested_count) + L" 個檔案。").c_str(),
        L"測試壓縮檔", MB_OK | MB_ICONINFORMATION);
    st.status_message = L"完整性檢查通過 (" + std::to_wstring(tested_count) + L" 個檔案)";
    update_status_bar(st);
}

void cmd_view_selected(WindowState& st) {
    const auto sel = selected_row_indices(st);
    if (sel.empty()) return;
    const auto& row = st.displayed_rows[sel.front()];
    if (row.is_parent_link) {
        go_up_one_level(st);
        return;
    }
    if (row.is_dir) {
        if (st.current_archive) {
            st.current_archive_dir = row.full_path;
            refresh_tree(st);
            refresh_list(st);
            update_window_title_and_address(st);
        } else {
            open_browser_dir(st, utf8_to_path(row.full_path));
        }
        return;
    }
    if (!st.current_archive && row.is_archive) {
        open_archive_file(st, utf8_to_path(row.full_path));
        return;
    }

    try {
        std::vector<std::uint8_t> raw;
        bool truncated = false;
        const std::size_t read_limit =
            (row.icon == archiver::gui::IconId::FileImage) ? kMaxImagePreviewBytes
                                                           : kMaxTextPreviewBytes;

        if (st.current_archive) {
            std::optional<std::string> pw =
                st.default_password.empty() ? std::nullopt
                                            : std::optional<std::string>(st.default_password);
            try {
                const auto ed = read_entry(*st.current_archive, row.full_path, pw, read_limit);
                raw = ed.bytes;
                truncated = ed.truncated;
            } catch (const ArchiverError& ae) {
                if (ae.kind() == ErrorKind::Password) {
                    auto entered = show_password_dialog(
                        st.hwnd, st.ui_font, L"輸入密碼",
                        L"此檔案已加密，請輸入密碼以檢視 " + utf8_to_wide(row.display_name) + L"：",
                        st.default_password);
                    if (!entered) return;
                    st.default_password = *entered;
                    const auto ed = read_entry(*st.current_archive, row.full_path, *entered, read_limit);
                    raw = ed.bytes;
                    truncated = ed.truncated;
                } else {
                    throw;
                }
            }
        } else {
            const fs::path fp = utf8_to_path(row.full_path);
            std::error_code ec;
            const auto fsize = fs::file_size(fp, ec);
            std::ifstream ifs(fp, std::ios::binary);
            if (!ifs) throw ArchiverError::io("無法讀取檔案");
            const std::size_t to_read =
                static_cast<std::size_t>(std::min<std::uint64_t>(ec ? read_limit : fsize, read_limit));
            raw.resize(to_read);
            if (to_read > 0) {
                ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(to_read));
                raw.resize(static_cast<std::size_t>(ifs.gcount()));
            }
            truncated = (!ec && fsize > read_limit);
        }

        const PreviewContent pc = classify_preview(raw, row.display_name, truncated);
        show_file_viewer_dialog(
            st.hwnd, st.ui_font, st.mono_font,
            utf8_to_wide(row.display_name), pc, raw);
    } catch (const std::exception& e) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(e.what()).c_str(), L"檢視檔案失敗",
                      MB_OK | MB_ICONERROR);
    }
}

void cmd_delete_selected(WindowState& st) {
    if (!st.current_archive) return;
    const auto targets = gather_selected_archive_paths(st);
    if (targets.empty()) return;

    const std::wstring prompt =
        L"確定要從壓縮檔「" + st.current_archive->filename().wstring() +
        L"」刪除選取的 " + std::to_wstring(targets.size()) + L" 個項目嗎？";
    if (::MessageBoxW(st.hwnd, prompt.c_str(), L"確認刪除",
                      MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }

    const fs::path arc = *st.current_archive;
    const std::optional<std::string> pw =
        st.default_password.empty() ? std::nullopt
                                    : std::optional<std::string>(st.default_password);
    const ProgressRunResult run = run_with_progress_dialog(
        st.hwnd, st.ui_font, L"正在刪除壓縮檔項目",
        [&](const Progress& prog) {
            remove_entries(arc, targets, pw, prog);
        });
    if (run.cancelled) return;
    if (!run.error_message.empty()) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(run.error_message).c_str(), L"刪除失敗",
                      MB_OK | MB_ICONERROR);
        return;
    }

    try {
        reload_current_archive(st, true);
        refresh_tree(st);
        refresh_list(st);
        st.status_message = L"已刪除 " + std::to_wstring(targets.size()) + L" 個項目";
        update_status_bar(st);
    } catch (const std::exception& e) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(e.what()).c_str(), L"重新載入失敗",
                      MB_OK | MB_ICONERROR);
    }
}

void cmd_rename_selected(WindowState& st) {
    const auto sel = selected_row_indices(st);
    if (sel.empty()) return;
    const auto& row = st.displayed_rows[sel.front()];
    if (row.is_parent_link) return;

    const auto new_name = show_text_prompt_dialog(
        st.hwnd, st.ui_font, L"重新命名",
        L"請輸入新的項目名稱：", row.display_name);
    if (!new_name || new_name->empty()) return;

    try {
        if (st.current_archive) {
            const std::string target_path =
                st.current_archive_dir.empty()
                    ? *new_name
                    : (norm_entry_name(st.current_archive_dir) + "/" + *new_name);
            const std::optional<std::string> pw =
                st.default_password.empty() ? std::nullopt
                                            : std::optional<std::string>(st.default_password);
            rename_entry(*st.current_archive, row.full_path, target_path, pw);
            reload_current_archive(st, true);
            refresh_tree(st);
            refresh_list(st);
            select_row_by_full_path(st, norm_entry_name(target_path));
        } else {
            const fs::path src = utf8_to_path(row.full_path);
            const fs::path dst = src.parent_path() / utf8_to_path(*new_name);
            fs::rename(src, dst);
            refresh_tree(st);
            refresh_list(st);
            select_row_by_full_path(st, path_to_utf8(dst));
        }
        st.status_message = L"已重新命名";
        update_status_bar(st);
    } catch (const std::exception& e) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(e.what()).c_str(), L"重新命名失敗",
                      MB_OK | MB_ICONERROR);
    }
}

void cmd_edit_comment(WindowState& st) {
    if (!st.current_archive) return;
    const auto fmt = detect_format(*st.current_archive);
    if (fmt != Format::Zip) {
        ::MessageBoxW(st.hwnd, L"目前僅 ZIP 壓縮檔支援內嵌註解。", L"壓縮檔註解",
                      MB_OK | MB_ICONINFORMATION);
        return;
    }

    const auto edited = show_comment_dialog(st.hwnd, st.ui_font, st.archive_comment, false);
    if (!edited) return;

    const fs::path arc = *st.current_archive;
    const std::string new_comment = *edited;
    const ProgressRunResult run = run_with_progress_dialog(
        st.hwnd, st.ui_font, L"正在更新壓縮檔註解",
        [&](const Progress& prog) {
            set_comment(arc, new_comment, prog);
        });
    if (run.cancelled) return;
    if (!run.error_message.empty()) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(run.error_message).c_str(), L"更新註解失敗",
                      MB_OK | MB_ICONERROR);
        return;
    }
    st.archive_comment = new_comment;
    update_comment_tab_label(st);
    st.last_preview_key.clear();
    update_preview(st, true);
    st.status_message = L"已儲存壓縮檔註解";
    update_status_bar(st);
}

void cmd_show_info(WindowState& st) {
    if (!st.current_archive) return;
    ArchiveInfoDialogInput info{};
    info.archive_path = *st.current_archive;
    const auto fmt = detect_format(*st.current_archive);
    info.format_label = fmt ? std::string(label(*fmt)) : "Archive";
    info.stats = archiver::gui::compute_archive_summary(st.archive_entries);
    std::error_code ec;
    const auto fsz = fs::file_size(*st.current_archive, ec);
    info.archive_file_size = ec ? 0 : fsz;
    info.has_encrypted = st.archive_has_encrypted;
    info.comment = st.archive_comment;
    show_archive_info_dialog(st.hwnd, st.ui_font, info);
}

void cmd_find_files(WindowState& st) {
    const std::wstring scope =
        st.current_archive ? st.current_archive->filename().wstring() : st.current_fs_dir.wstring();

    const auto jump = show_find_files_dialog(
        st.hwnd, st.ui_font, scope,
        [&](std::string_view mask) -> std::vector<FindFilesEntry> {
            std::vector<FindFilesEntry> hits;
            if (st.current_archive) {
                for (const auto& e : st.archive_entries) {
                    const std::string norm = norm_entry_name(e.name);
                    if (norm.empty()) continue;
                    const std::size_t slash = norm.rfind('/');
                    const std::string base =
                        (slash == std::string::npos) ? norm : norm.substr(slash + 1);
                    const std::string folder =
                        (slash == std::string::npos) ? std::string{} : norm.substr(0, slash);
                    if (select_matches(mask, base) || select_matches(mask, norm)) {
                        FindFilesEntry f{};
                        f.name = base;
                        f.folder = folder;
                        f.full_path = norm;
                        f.size = e.size;
                        f.is_dir = e.is_dir;
                        f.type_label = archiver::gui::classify_file_type_label(base, e.is_dir);
                        hits.push_back(std::move(f));
                    }
                }
            } else {
                std::error_code ec;
                for (fs::recursive_directory_iterator it(
                         st.current_fs_dir, fs::directory_options::skip_permission_denied, ec);
                     !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
                    if (hits.size() >= 2000U) break;
                    const fs::path p = it->path();
                    const std::string base = path_to_utf8(p.filename());
                    if (!select_matches(mask, base)) continue;
                    std::error_code iec;
                    const bool is_d = it->is_directory(iec);
                    const auto fsz = (!is_d) ? it->file_size(iec) : 0ULL;
                    FindFilesEntry f{};
                    f.name = base;
                    f.folder = path_to_utf8(p.parent_path());
                    f.full_path = path_to_utf8(p);
                    f.size = iec ? 0ULL : fsz;
                    f.is_dir = is_d;
                    f.type_label = archiver::gui::classify_file_type_label(base, is_d);
                    hits.push_back(std::move(f));
                }
            }
            return hits;
        });

    if (!jump) return;

    if (st.current_archive) {
        const std::string norm = norm_entry_name(*jump);
        const std::size_t slash = norm.rfind('/');
        const std::string folder = (slash == std::string::npos) ? std::string{} : norm.substr(0, slash);
        st.prefs.flat_view = false;
        st.current_archive_dir = folder;
        update_command_states(st);
        refresh_tree(st);
        refresh_list(st);
        update_window_title_and_address(st);
        select_row_by_full_path(st, norm);
    } else {
        const fs::path target = utf8_to_path(*jump);
        open_browser_dir(st, target.parent_path());
        select_row_by_full_path(st, path_to_utf8(target));
    }
}

void cmd_convert_archive(WindowState& st) {
    std::optional<fs::path> src_arc = st.current_archive;
    if (!src_arc) {
        const auto fs_sel = gather_selected_fs_paths(st);
        if (!fs_sel.empty() && fs::is_regular_file(fs_sel.front()) &&
            detect_format(fs_sel.front()).has_value()) {
            src_arc = fs_sel.front();
        } else {
            src_arc = pick_open_archive(st.hwnd);
        }
    }
    if (!src_arc) return;

    ConvertDialogInput dlg_in{};
    dlg_in.source_path = *src_arc;
    const auto cur_fmt = detect_format(*src_arc);
    dlg_in.default_format = (cur_fmt == Format::Zip) ? Format::TarZst : Format::Zip;
    dlg_in.default_password = st.default_password;

    const auto res = show_convert_dialog(st.hwnd, st.ui_font, dlg_in);
    if (!res) return;

    const CreateOptions dst_opts{res->target_format, res->level, res->dst_password};
    const ProgressRunResult run = run_with_progress_dialog(
        st.hwnd, st.ui_font, L"正在轉換壓縮檔格式",
        [&](const Progress& prog) {
            convert(*src_arc, res->output_path, dst_opts, res->src_password, prog);
        });
    if (run.cancelled) return;
    if (!run.error_message.empty()) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(run.error_message).c_str(), L"轉換失敗",
                      MB_OK | MB_ICONERROR);
        return;
    }

    st.status_message = L"已轉換為 " + res->output_path.filename().wstring();
    update_status_bar(st);
    if (::MessageBoxW(st.hwnd,
                      (L"已成功轉換為：\r\n" + res->output_path.wstring() + L"\r\n\r\n是否立即開啟？")
                          .c_str(),
                      L"轉換壓縮檔格式", MB_YESNO | MB_ICONINFORMATION) == IDYES) {
        open_archive_file(st, res->output_path);
    }
}

void cmd_generate_report(WindowState& st) {
    if (!st.current_archive) return;
    const auto out_path = pick_save_report(st.hwnd, *st.current_archive);
    if (!out_path) return;

    try {
        const auto fmt = detect_format(*st.current_archive);
        const std::string rep = generate_report(
            *st.current_archive, fmt ? label(*fmt) : "Archive", st.archive_entries,
            report_format_from_path(*out_path));
        {
            std::ofstream ofs(*out_path, std::ios::binary | std::ios::trunc);
            if (!ofs) throw ArchiverError::io("無法寫入報告檔案");
            ofs.write(rep.data(), static_cast<std::streamsize>(rep.size()));
            ofs.flush();
            if (!ofs) throw ArchiverError::io("寫入報告失敗");
        }
        st.status_message = L"報告已儲存至 " + out_path->filename().wstring();
        update_status_bar(st);
        if (st.settings.preview_visible) {
            st.preview_tab = 0;
            if (st.preview_tabs) TabCtrl_SetCurSel(st.preview_tabs, 0);
            st.last_preview_key.clear();
            show_preview_text_view(
                st, L"已產生報告 - " + out_path->filename().wstring(),
                lf_to_crlf_w(rep), false);
        }
    } catch (const std::exception& e) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(e.what()).c_str(), L"產生報告失敗",
                      MB_OK | MB_ICONERROR);
    }
}

void cmd_wizard(WindowState& st) {
    const WizardAction def_act =
        st.current_archive ? WizardAction::ExtractArchive : WizardAction::CreateArchive;
    const auto chosen = show_wizard_dialog(st.hwnd, st.ui_font, def_act);
    if (!chosen) return;

    switch (*chosen) {
        case WizardAction::ExtractArchive: {
            if (st.current_archive) {
                cmd_extract_archives(st, {*st.current_archive}, true);
            } else if (auto arc = pick_open_archive(st.hwnd)) {
                open_archive_file(st, *arc);
                if (st.current_archive) cmd_extract_archives(st, {*st.current_archive}, false);
            }
            break;
        }
        case WizardAction::CreateArchive: {
            auto files = st.current_archive ? pick_open_files(st.hwnd) : gather_selected_fs_paths(st);
            cmd_add_to_archive_with_inputs(st, std::move(files), std::nullopt);
            break;
        }
        case WizardAction::AddToExisting: {
            std::optional<fs::path> arc = st.current_archive;
            if (!arc) arc = pick_open_archive(st.hwnd);
            if (!arc) return;
            auto files = pick_open_files(st.hwnd);
            if (files.empty()) return;
            cmd_add_to_archive_with_inputs(st, std::move(files), arc);
            break;
        }
    }
}

// -----------------------------------------------------------------------------
// Context Menu & Drag-and-Drop
// -----------------------------------------------------------------------------

void show_list_context_menu(WindowState& st, POINT screen_pt) {
    HMENU popup = ::CreatePopupMenu();
    if (!popup) return;
    if (st.current_archive) {
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_VIEW, L"檢視檔案(&V)");
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_EXTRACT_TO, L"解壓縮到指定資料夾(&E)...");
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_EXTRACT_HERE, L"在目前資料夾解壓縮(&X)");
        ::AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_ADD, L"加入檔案到壓縮檔(&A)...");
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_RENAME, L"重新命名(&R)");
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_DELETE, L"刪除檔案(&D)");
        ::AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_INFO, L"顯示壓縮檔資訊(&I)...");
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_COPY_NAME, L"複製項目路徑");
    } else {
        const auto sel = selected_row_indices(st);
        const bool is_arc = !sel.empty() && st.displayed_rows[sel.front()].is_archive;
        if (is_arc) {
            ::AppendMenuW(popup, MF_STRING, IDM_CMD_VIEW, L"開啟壓縮檔(&O)");
            ::AppendMenuW(popup, MF_STRING, IDM_TOOLS_CONVERT, L"轉換壓縮檔格式(&C)...");
            ::AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        } else {
            ::AppendMenuW(popup, MF_STRING, IDM_CMD_VIEW, L"開啟／檢視(&V)");
        }
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_ADD, L"加入至壓縮檔(&A)...");
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_RENAME, L"重新命名(&R)");
        ::AppendMenuW(popup, MF_STRING, IDM_FAV_ADD, L"加入至我的最愛(&B)");
        ::AppendMenuW(popup, MF_STRING, IDM_CMD_COPY_NAME, L"複製項目路徑");
    }
    ::TrackPopupMenu(popup, TPM_RIGHTBUTTON, screen_pt.x, screen_pt.y, 0, st.hwnd, nullptr);
    ::DestroyMenu(popup);
}

void handle_drop_files(WindowState& st, HDROP hdrop) {
    const UINT count = ::DragQueryFileW(hdrop, 0xFFFFFFFFU, nullptr, 0);
    std::vector<fs::path> dropped;
    dropped.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        const UINT len = ::DragQueryFileW(hdrop, i, nullptr, 0);
        if (len == 0) continue;
        std::wstring buf(static_cast<std::size_t>(len) + 1U, L'\0');
        ::DragQueryFileW(hdrop, i, buf.data(), len + 1);
        buf.resize(len);
        dropped.emplace_back(buf);
    }
    ::DragFinish(hdrop);

    if (dropped.empty()) return;
    if (dropped.size() == 1 && fs::is_regular_file(dropped.front()) &&
        detect_format(dropped.front()).has_value()) {
        open_archive_file(st, dropped.front());
        return;
    }
    if (dropped.size() == 1 && fs::is_directory(dropped.front()) && !st.current_archive) {
        open_browser_dir(st, dropped.front());
        return;
    }
    cmd_add_to_archive_with_inputs(st, std::move(dropped), st.current_archive);
}

// -----------------------------------------------------------------------------
// Menu & Toolbar Creation
// -----------------------------------------------------------------------------

void create_menus(WindowState& st) {
    HMENU bar = ::CreateMenu();
    st.main_menu = bar;

    HMENU file_menu = ::CreatePopupMenu();
    ::AppendMenuW(file_menu, MF_STRING, IDM_FILE_OPEN, L"開啟壓縮檔(&O)...\tCtrl+O");
    ::AppendMenuW(file_menu, MF_STRING, IDM_FILE_CHANGE_DRIVE, L"變更磁碟機(&D)...\tCtrl+D");
    ::AppendMenuW(file_menu, MF_STRING, IDM_FILE_DEFAULT_PASSWORD, L"設定預設密碼(&P)...\tCtrl+P");
    st.recent_menu = ::CreatePopupMenu();
    ::AppendMenuW(file_menu, MF_POPUP, reinterpret_cast<UINT_PTR>(st.recent_menu), L"最近開啟的壓縮檔");
    ::AppendMenuW(file_menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(file_menu, MF_STRING, IDM_FILE_SELECT_ALL, L"全選\tCtrl+A");
    ::AppendMenuW(file_menu, MF_STRING, IDM_FILE_SELECT_GROUP, L"選擇群組\tCtrl+G");
    ::AppendMenuW(file_menu, MF_STRING, IDM_FILE_INVERT_SEL, L"反向選擇");
    ::AppendMenuW(file_menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(file_menu, MF_STRING, IDM_FILE_EXIT, L"結束(&X)\tAlt+F4");
    ::AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(file_menu), L"檔案(&F)");

    HMENU cmd_menu = ::CreatePopupMenu();
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_ADD, L"加入檔案到壓縮檔(&A)...\tAlt+A");
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_EXTRACT_TO, L"解壓縮到指定資料夾(&E)...\tAlt+E");
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_TEST, L"測試壓縮檔(&T)\tAlt+T");
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_VIEW, L"檢視檔案(&V)\tAlt+V");
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_DELETE, L"刪除檔案(&D)\tDel");
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_RENAME, L"重新命名(&R)\tF2");
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_COMMENT, L"新增／編輯壓縮檔註解(&M)...\tAlt+M");
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_INFO, L"顯示資訊(&I)...\tAlt+I");
    ::AppendMenuW(cmd_menu, MF_STRING, IDM_CMD_EXTRACT_HERE, L"在目前資料夾解壓縮(&X)\tAlt+W");
    ::AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(cmd_menu), L"命令(&C)");

    HMENU tools_menu = ::CreatePopupMenu();
    ::AppendMenuW(tools_menu, MF_STRING, IDM_TOOLS_WIZARD, L"精靈(&W)...");
    ::AppendMenuW(tools_menu, MF_STRING, IDM_TOOLS_FIND, L"尋找檔案(&F)...\tF3");
    ::AppendMenuW(tools_menu, MF_STRING, IDM_TOOLS_CONVERT, L"轉換壓縮檔格式(&C)...\tAlt+Q");
    ::AppendMenuW(tools_menu, MF_STRING, IDM_TOOLS_REPORT, L"產生報告(&G)...");
    ::AppendMenuW(tools_menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(tools_menu, MF_STRING, IDM_TOOLS_REG_SHELL, L"登錄檔案總管右鍵選單");
    ::AppendMenuW(tools_menu, MF_STRING, IDM_TOOLS_UNREG_SHELL, L"移除檔案總管右鍵選單");
    ::AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(tools_menu), L"工具(&S)");

    st.favorites_menu = ::CreatePopupMenu();
    ::AppendMenuW(st.favorites_menu, MF_STRING, IDM_FAV_ADD, L"加入至我的最愛(&A)...\tCtrl+B");
    ::AppendMenuW(st.favorites_menu, MF_STRING, IDM_FAV_ORGANIZE, L"整理我的最愛(&O)...");
    ::AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(st.favorites_menu), L"我的最愛(&V)");

    HMENU opt_menu = ::CreatePopupMenu();
    ::AppendMenuW(opt_menu, MF_STRING, IDM_OPT_SETTINGS, L"設定(&S)...\tCtrl+S");
    st.theme_menu = ::CreatePopupMenu();
    ::AppendMenuW(opt_menu, MF_POPUP, reinterpret_cast<UINT_PTR>(st.theme_menu), L"主題／圖示包(&T)");

    HMENU filelist_menu = ::CreatePopupMenu();
    ::AppendMenuW(filelist_menu, MF_STRING, IDM_OPT_SHOW_TREE, L"顯示資料夾樹狀結構\tCtrl+T");
    ::AppendMenuW(filelist_menu, MF_STRING, IDM_OPT_SHOW_PREVIEW, L"顯示預覽／註解窗格\tCtrl+E");
    ::AppendMenuW(filelist_menu, MF_STRING, IDM_OPT_FLAT_VIEW, L"平面檢視\tCtrl+H");
    ::AppendMenuW(opt_menu, MF_POPUP, reinterpret_cast<UINT_PTR>(filelist_menu), L"檔案清單");

    HMENU tbsize_menu = ::CreatePopupMenu();
    ::AppendMenuW(tbsize_menu, MF_STRING, IDM_OPT_TB_LARGE, L"大圖示");
    ::AppendMenuW(tbsize_menu, MF_STRING, IDM_OPT_TB_SMALL, L"小圖示");
    ::AppendMenuW(opt_menu, MF_POPUP, reinterpret_cast<UINT_PTR>(tbsize_menu), L"工具列圖示大小");
    ::AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(opt_menu), L"選項(&O)");

    HMENU help_menu = ::CreatePopupMenu();
    ::AppendMenuW(help_menu, MF_STRING, IDM_HELP_KEYS, L"鍵盤快速鍵(&K)");
    ::AppendMenuW(help_menu, MF_STRING, IDM_HELP_ABOUT, L"關於 Archiver(&A)...");
    ::AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(help_menu), L"說明(&H)");

    ::SetMenu(st.hwnd, bar);
    rebuild_recent_menu(st);
    rebuild_favorites_menu(st);
    rebuild_theme_menu(st);
}

void populate_toolbar_buttons(WindowState& st) {
    if (!st.toolbar) return;
    while (::SendMessageW(st.toolbar, TB_DELETEBUTTON, 0, 0) != 0) {
    }
    std::vector<TBBUTTON> buttons;
    buttons.reserve(kToolbarButtons.size());
    for (const auto& def : kToolbarButtons) {
        TBBUTTON tb{};
        if (def.cmd == 0) {
            tb.iBitmap = scale_px(8, st.dpi);
            tb.fsStyle = BTNS_SEP;
            buttons.push_back(tb);
            continue;
        }
        std::wstring str_dbl_null(def.label);
        str_dbl_null.push_back(L'\0');
        const LRESULT str_idx = ::SendMessageW(
            st.toolbar, TB_ADDSTRINGW, 0, reinterpret_cast<LPARAM>(str_dbl_null.c_str()));
        tb.iBitmap = static_cast<int>(def.icon);
        tb.idCommand = static_cast<int>(def.cmd);
        tb.fsState = TBSTATE_ENABLED;
        tb.fsStyle = BTNS_BUTTON | BTNS_AUTOSIZE;
        tb.iString = str_idx;
        buttons.push_back(tb);
    }

    ::SendMessageW(st.toolbar, TB_ADDBUTTONSW, static_cast<WPARAM>(buttons.size()),
                   reinterpret_cast<LPARAM>(buttons.data()));
}

void create_toolbar(WindowState& st, HINSTANCE hinst) {
    // TBSTYLE_FLAT | TBSTYLE_TOOLTIPS WITHOUT TBSTYLE_LIST so labels render BELOW SVG icons
    st.toolbar = ::CreateWindowExW(
        0, TOOLBARCLASSNAMEW, nullptr,
        WS_CHILD | WS_VISIBLE | TBSTYLE_FLAT | TBSTYLE_TOOLTIPS | CCS_TOP | CCS_NODIVIDER,
        0, 0, 0, 0, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TOOLBAR)),
        hinst, nullptr);
    if (!st.toolbar) return;

    ::SendMessageW(st.toolbar, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    ::SendMessageW(st.toolbar, TB_SETEXTENDEDSTYLE, 0, TBSTYLE_EX_DOUBLEBUFFER);
    ::SendMessageW(st.toolbar, TB_SETMAXTEXTROWS, 1, 0);
    ::SendMessageW(st.toolbar, TB_SETINDENT, scale_px(6, st.dpi), 0);
    ::SendMessageW(st.toolbar, TB_SETPADDING, 0,
                   MAKELPARAM(scale_px(10, st.dpi), scale_px(6, st.dpi)));
    populate_toolbar_buttons(st);
}

void create_child_controls(WindowState& st, HINSTANCE hinst) {
    create_toolbar(st, hinst);

    st.drive_combo = ::CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
        0, 0, 80, 200, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DRIVE_COMBO)),
        hinst, nullptr);

    st.up_button = ::CreateWindowExW(
        0, L"BUTTON", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON | BS_ICON,
        0, 0, 28, 24, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_UP_BUTTON)),
        hinst, nullptr);

    st.address_edit = ::CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
        0, 0, 200, 24, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ADDRESS_EDIT)),
        hinst, nullptr);
    ::SetWindowSubclass(st.address_edit, address_edit_subclass, 1,
                        reinterpret_cast<DWORD_PTR>(&st));

    st.filter_edit = ::CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
        0, 0, 150, 24, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FILTER_EDIT)),
        hinst, nullptr);
    ::SendMessageW(st.filter_edit, EM_SETCUEBANNER, TRUE,
                   reinterpret_cast<LPARAM>(L"篩選 (*.txt)..."));

    st.tree_view = ::CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_TREEVIEWW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT |
            TVS_SHOWSELALWAYS,
        0, 0, 220, 400, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TREE_VIEW)),
        hinst, nullptr);
    ::SetWindowTheme(st.tree_view, L"Explorer", nullptr);

    st.list_view = ::CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS,
        0, 0, 500, 400, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_VIEW)),
        hinst, nullptr);
    ::SetWindowTheme(st.list_view, L"Explorer", nullptr);
    ListView_SetExtendedListViewStyle(
        st.list_view,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_HEADERDRAGDROP);

    struct ColSpec {
        const wchar_t* title;
        int width;
        int fmt;
    };
    constexpr std::array<ColSpec, 7> kCols = {{
        {L"名稱", 190, LVCFMT_LEFT},
        {L"大小", 74, LVCFMT_RIGHT},
        {L"壓縮後", 74, LVCFMT_RIGHT},
        {L"類型", 94, LVCFMT_LEFT},
        {L"修改時間", 112, LVCFMT_LEFT},
        {L"壓縮率", 58, LVCFMT_RIGHT},
        {L"CRC32", 76, LVCFMT_LEFT},
    }};
    for (int i = 0; i < static_cast<int>(kCols.size()); ++i) {
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        col.fmt = kCols[static_cast<std::size_t>(i)].fmt;
        col.cx = scale_px(kCols[static_cast<std::size_t>(i)].width, st.dpi);
        col.pszText = const_cast<wchar_t*>(kCols[static_cast<std::size_t>(i)].title);
        ListView_InsertColumn(st.list_view, i, &col);
    }

    st.preview_tabs = ::CreateWindowExW(
        0, WC_TABCONTROLW, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
        0, 0, 300, 28, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PREVIEW_TABS)),
        hinst, nullptr);
    {
        TCITEMW t0{};
        t0.mask = TCIF_TEXT;
        t0.pszText = const_cast<wchar_t*>(L"檔案預覽");
        TabCtrl_InsertItem(st.preview_tabs, 0, &t0);
        TCITEMW t1{};
        t1.mask = TCIF_TEXT;
        t1.pszText = const_cast<wchar_t*>(L"壓縮檔註解");
        TabCtrl_InsertItem(st.preview_tabs, 1, &t1);
    }

    st.preview_header = ::CreateWindowExW(
        0, L"STATIC", L"檔案預覽",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_PATHELLIPSIS,
        0, 0, 300, 20, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PREVIEW_HEADER)),
        hinst, nullptr);

    st.preview_edit = ::CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY |
            ES_AUTOVSCROLL | ES_AUTOHSCROLL,
        0, 0, 300, 350, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PREVIEW_EDIT)),
        hinst, nullptr);

    st.preview_image = ::CreateWindowExW(
        WS_EX_CLIENTEDGE, kPreviewImgClass, L"",
        WS_CHILD,
        0, 0, 300, 350, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PREVIEW_IMAGE)),
        hinst, nullptr);
    ::SetWindowLongPtrW(st.preview_image, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));

    st.status_bar = ::CreateWindowExW(
        0, STATUSCLASSNAMEW, L"",
        WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
        0, 0, 0, 0, st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STATUS_BAR)),
        hinst, nullptr);
}

// -----------------------------------------------------------------------------
// Main Window Procedure
// -----------------------------------------------------------------------------

LRESULT CALLBACK main_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<WindowState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        st = static_cast<WindowState*>(cs->lpCreateParams);
        if (st) {
            st->hwnd = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        }
        return ::DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!st) return ::DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st->dpi = window_dpi(hwnd);
            ::DragAcceptFiles(hwnd, TRUE);
            create_menus(*st);
            create_child_controls(*st, cs->hInstance);
            apply_fonts_to_children(*st);
            load_selected_or_default_pack(*st, st->prefs.theme_dir, false);
            rebuild_theme_menu(*st);
            update_command_states(*st);
            layout_children(*st);
            return 0;
        }

        case WM_SIZE:
            layout_children(*st);
            return 0;

        case WM_DPICHANGED: {
            st->dpi = HIWORD(wp);
            apply_fonts_to_children(*st);
            apply_icon_pack_and_build_images(*st);
            const auto* suggested = reinterpret_cast<const RECT*>(lp);
            if (suggested) {
                ::SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                               suggested->right - suggested->left,
                               suggested->bottom - suggested->top,
                               SWP_NOZORDER | SWP_NOACTIVATE);
            }
            layout_children(*st);
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = ::BeginPaint(hwnd, &ps);
            RECT nav_bg = st->nav_rect;
            ::FillRect(hdc, &nav_bg, ::GetSysColorBrush(COLOR_BTNFACE));
            RECT line_rc{nav_bg.left, nav_bg.bottom, nav_bg.right, nav_bg.bottom + scale_px(1, st->dpi)};
            HBRUSH div = ::CreateSolidBrush(RGB(203, 213, 225));
            ::FillRect(hdc, &line_rc, div);

            auto paint_splitter = [&](const RECT& sr) {
                if (sr.right <= sr.left) return;
                ::FillRect(hdc, &sr, ::GetSysColorBrush(COLOR_BTNFACE));
                const int cx = (sr.left + sr.right) / 2;
                const int cy = (sr.top + sr.bottom) / 2;
                for (int dy = -2; dy <= 2; ++dy) {
                    RECT dot{cx - 1, cy + dy * 5, cx + 1, cy + dy * 5 + 2};
                    ::FillRect(hdc, &dot, div);
                }
            };
            paint_splitter(st->split_left_rc);
            paint_splitter(st->split_right_rc);
            ::DeleteObject(div);
            ::EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lp) == HTCLIENT) {
                POINT pt{};
                ::GetCursorPos(&pt);
                ::ScreenToClient(hwnd, &pt);
                if (::PtInRect(&st->split_left_rc, pt) || ::PtInRect(&st->split_right_rc, pt)) {
                    ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            break;
        }

        case WM_LBUTTONDOWN: {
            POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            if (::PtInRect(&st->split_left_rc, pt)) {
                st->active_splitter = 1;
                st->drag_start_x = pt.x;
                st->drag_start_width = scale_px(st->prefs.tree_width_96, st->dpi);
                ::SetCapture(hwnd);
                return 0;
            }
            if (::PtInRect(&st->split_right_rc, pt)) {
                st->active_splitter = 2;
                st->drag_start_x = pt.x;
                st->drag_start_width = scale_px(st->prefs.preview_width_96, st->dpi);
                ::SetCapture(hwnd);
                return 0;
            }
            break;
        }

        case WM_MOUSEMOVE: {
            if (st->active_splitter != 0) {
                const int cur_x = static_cast<short>(LOWORD(lp));
                const int delta = cur_x - st->drag_start_x;
                RECT cr{};
                ::GetClientRect(hwnd, &cr);
                const int cw = static_cast<int>(cr.right - cr.left);
                if (st->active_splitter == 1) {
                    const int max_w = std::max(scale_px(140, st->dpi), cw - scale_px(260, st->dpi));
                    const int new_px = std::clamp(st->drag_start_width + delta,
                                                  scale_px(120, st->dpi), max_w);
                    st->prefs.tree_width_96 = ::MulDiv(new_px, 96, static_cast<int>(st->dpi));
                } else if (st->active_splitter == 2) {
                    const int max_w = std::max(scale_px(200, st->dpi), cw - scale_px(260, st->dpi));
                    const int new_px = std::clamp(st->drag_start_width - delta,
                                                  scale_px(180, st->dpi), max_w);
                    st->prefs.preview_width_96 = ::MulDiv(new_px, 96, static_cast<int>(st->dpi));
                }
                layout_children(*st);
                return 0;
            }
            break;
        }

        case WM_LBUTTONUP:
            if (st->active_splitter != 0) {
                st->active_splitter = 0;
                ::ReleaseCapture();
                save_gui_prefs(st->prefs);
                return 0;
            }
            break;

        case WM_DROPFILES:
            handle_drop_files(*st, reinterpret_cast<HDROP>(wp));
            return 0;

        case WM_APP + 10: {
            const auto kind = st->startup_invocation.kind;
            const auto files = st->startup_invocation.files;
            st->startup_invocation = Invocation{};
            if (kind == ActionKind::Compress && !files.empty()) {
                cmd_add_to_archive_with_inputs(*st, files, std::nullopt);
            } else if (kind == ActionKind::ExtractTo && !files.empty()) {
                cmd_extract_archives(*st, files, false);
            }
            return 0;
        }

        case WM_NOTIFY: {
            auto* hdr = reinterpret_cast<NMHDR*>(lp);
            if (!hdr) break;

            if (hdr->code == TTN_GETDISPINFOW) {
                auto* ttd = reinterpret_cast<NMTTDISPINFOW*>(lp);
                if ((ttd->uFlags & TTF_IDISHWND) == 0) {
                    for (const auto& def : kToolbarButtons) {
                        if (def.cmd != 0 && def.cmd == hdr->idFrom && def.tooltip) {
                            std::wcsncpy(ttd->szText, def.tooltip, std::size(ttd->szText) - 1);
                            return 0;
                        }
                    }
                }
                break;
            }

            if (hdr->idFrom == IDC_TREE_VIEW) {
                if (hdr->code == TVN_ITEMEXPANDINGW && !st->suppress_tree_notify) {
                    auto* nmtv = reinterpret_cast<NMTREEVIEWW*>(lp);
                    if (nmtv->action == TVE_EXPAND && nmtv->itemNew.lParam) {
                        populate_fs_tree_children(
                            *st, nmtv->itemNew.hItem,
                            reinterpret_cast<TreeNodeData*>(nmtv->itemNew.lParam));
                    }
                    return 0;
                }
                if (hdr->code == TVN_SELCHANGEDW && !st->suppress_tree_notify) {
                    auto* nmtv = reinterpret_cast<NMTREEVIEWW*>(lp);
                    if (nmtv->itemNew.lParam) {
                        auto* data = reinterpret_cast<TreeNodeData*>(nmtv->itemNew.lParam);
                        if (st->current_archive && data->is_archive_node) {
                            st->current_archive_dir = data->path_utf8;
                            refresh_list(*st);
                            update_window_title_and_address(*st);
                        } else if (!st->current_archive && !data->is_archive_node) {
                            const fs::path chosen = utf8_to_path(data->path_utf8);
                            if (path_key(chosen) != path_key(st->current_fs_dir)) {
                                st->current_fs_dir = chosen;
                                update_window_title_and_address(*st);
                                refresh_list(*st);
                            }
                        }
                    }
                    return 0;
                }
            }

            if (hdr->idFrom == IDC_LIST_VIEW) {
                if (hdr->code == LVN_ITEMCHANGED) {
                    auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lp);
                    if ((nmlv->uChanged & LVIF_STATE) != 0U) {
                        update_status_bar(*st);
                        update_preview(*st, false);
                    }
                    return 0;
                }
                if (hdr->code == LVN_COLUMNCLICK) {
                    auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lp);
                    const auto clicked = static_cast<archiver::gui::SortColumn>(
                        std::clamp(nmlv->iSubItem, 0, 6));
                    if (st->sort_col == clicked) {
                        st->sort_asc = !st->sort_asc;
                    } else {
                        st->sort_col = clicked;
                        st->sort_asc = true;
                    }
                    refresh_list(*st);
                    return 0;
                }
                if (hdr->code == NM_DBLCLK || hdr->code == LVN_ITEMACTIVATE) {
                    cmd_view_selected(*st);
                    return 0;
                }
                if (hdr->code == NM_RCLICK) {
                    POINT pt{};
                    ::GetCursorPos(&pt);
                    show_list_context_menu(*st, pt);
                    return 0;
                }
                if (hdr->code == LVN_KEYDOWN) {
                    auto* kd = reinterpret_cast<NMLVKEYDOWN*>(lp);
                    if (kd->wVKey == VK_DELETE && st->current_archive) {
                        cmd_delete_selected(*st);
                    } else if (kd->wVKey == VK_BACK) {
                        go_up_one_level(*st);
                    }
                    return 0;
                }
            }

            if (hdr->idFrom == IDC_PREVIEW_TABS && hdr->code == TCN_SELCHANGE) {
                st->preview_tab = TabCtrl_GetCurSel(st->preview_tabs);
                st->last_preview_key.clear();
                update_preview(*st, true);
                layout_children(*st);
                return 0;
            }
            break;
        }

        case WM_COMMAND: {
            const UINT id = LOWORD(wp);
            const UINT code = HIWORD(wp);

            if (id == IDC_DRIVE_COMBO && code == CBN_SELCHANGE && !st->suppress_drive_notify) {
                const LRESULT sel = ::SendMessageW(st->drive_combo, CB_GETCURSEL, 0, 0);
                if (sel != CB_ERR) {
                    wchar_t drv[32]{};
                    ::SendMessageW(st->drive_combo, CB_GETLBTEXT, static_cast<WPARAM>(sel),
                                   reinterpret_cast<LPARAM>(drv));
                    open_browser_dir(*st, fs::path(drv));
                }
                return 0;
            }

            if (id == IDC_UP_BUTTON || id == IDM_CMD_UP_LEVEL) {
                go_up_one_level(*st);
                return 0;
            }

            if (id == IDC_FILTER_EDIT && code == EN_CHANGE && !st->suppress_filter_notify) {
                st->filter_mask = wide_to_utf8(get_edit_text(st->filter_edit));
                refresh_list(*st);
                return 0;
            }

            if (id >= IDM_RECENT_BASE && id < IDM_RECENT_BASE + kMaxRecentMenuItems) {
                const std::size_t idx = id - IDM_RECENT_BASE;
                if (idx < st->settings.recent.size()) {
                    open_archive_file(*st, st->settings.recent[idx]);
                }
                return 0;
            }

            if (id >= IDM_FAV_ITEM_BASE && id < IDM_FAV_ITEM_BASE + kMaxFavoriteMenuItems) {
                const std::size_t idx = id - IDM_FAV_ITEM_BASE;
                if (idx < st->favorites.size()) {
                    const fs::path target = st->favorites[idx];
                    if (fs::is_directory(target)) {
                        open_browser_dir(*st, target);
                    } else if (fs::is_regular_file(target) && detect_format(target).has_value()) {
                        open_archive_file(*st, target);
                    } else {
                        ::MessageBoxW(hwnd,
                                      (L"找不到路徑：\r\n" + target.wstring()).c_str(),
                                      L"我的最愛", MB_OK | MB_ICONWARNING);
                    }
                }
                return 0;
            }

            if (id >= IDM_OPT_THEME_BASE && id < IDM_OPT_THEME_BASE + kMaxThemeMenuItems) {
                const std::size_t idx = id - IDM_OPT_THEME_BASE;
                if (idx < st->discovered_themes.size()) {
                    load_selected_or_default_pack(*st, path_to_utf8(st->discovered_themes[idx]), true);
                    save_gui_prefs(st->prefs);
                    rebuild_theme_menu(*st);
                    layout_children(*st);
                }
                return 0;
            }

            switch (id) {
                case IDM_FILE_OPEN:
                    if (auto p = pick_open_archive(hwnd)) open_archive_file(*st, *p);
                    return 0;

                case IDM_FILE_CHANGE_DRIVE:
                    if (st->drive_combo) {
                        ::SetFocus(st->drive_combo);
                        ::SendMessageW(st->drive_combo, CB_SHOWDROPDOWN, TRUE, 0);
                    }
                    return 0;

                case IDM_FILE_DEFAULT_PASSWORD:
                    if (auto pw = show_password_dialog(
                            hwnd, st->ui_font, L"設定預設密碼",
                            L"輸入預設密碼（留空表示清除）：", st->default_password)) {
                        st->default_password = *pw;
                        st->status_message = pw->empty() ? L"已清除預設密碼" : L"已設定預設密碼";
                        update_status_bar(*st);
                        st->last_preview_key.clear();
                        update_preview(*st, true);
                    }
                    return 0;

                case IDM_FILE_RECENT_CLEAR:
                    st->settings.recent.clear();
                    save_settings_safe(st->settings);
                    rebuild_recent_menu(*st);
                    return 0;

                case IDM_FILE_SELECT_ALL:
                    if (HWND focus = ::GetFocus(); is_edit_control(focus)) {
                        ::SendMessageW(focus, EM_SETSEL, 0, -1);
                    } else if (st->list_view) {
                        for (std::size_t i = 0; i < st->displayed_rows.size(); ++i) {
                            const UINT state = st->displayed_rows[i].is_parent_link ? 0U : LVIS_SELECTED;
                            ListView_SetItemState(st->list_view, static_cast<int>(i), state, LVIS_SELECTED);
                        }
                        update_status_bar(*st);
                    }
                    return 0;

                case IDM_FILE_SELECT_GROUP:
                    if (auto mask = show_text_prompt_dialog(
                            hwnd, st->ui_font, L"選擇群組",
                            L"輸入要選取的檔名萬用字元（分號分隔）：",
                            "*.txt;*.md", L"例如：*.txt;*.png")) {
                        if (st->list_view) {
                            for (std::size_t i = 0; i < st->displayed_rows.size(); ++i) {
                                const auto& r = st->displayed_rows[i];
                                const bool match = !r.is_parent_link &&
                                                   select_matches(*mask, r.display_name);
                                ListView_SetItemState(st->list_view, static_cast<int>(i),
                                                      match ? LVIS_SELECTED : 0U, LVIS_SELECTED);
                            }
                            update_status_bar(*st);
                        }
                    }
                    return 0;

                case IDM_FILE_INVERT_SEL:
                    if (st->list_view) {
                        for (std::size_t i = 0; i < st->displayed_rows.size(); ++i) {
                            if (st->displayed_rows[i].is_parent_link) {
                                ListView_SetItemState(st->list_view, static_cast<int>(i), 0, LVIS_SELECTED);
                                continue;
                            }
                            const UINT cur = ListView_GetItemState(st->list_view, static_cast<int>(i), LVIS_SELECTED);
                            const UINT next = (cur & LVIS_SELECTED) ? 0U : LVIS_SELECTED;
                            ListView_SetItemState(st->list_view, static_cast<int>(i), next, LVIS_SELECTED);
                        }
                        update_status_bar(*st);
                    }
                    return 0;

                case IDM_FILE_EXIT:
                    ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    return 0;

                case IDM_CMD_ADD:
                    if (st->current_archive) {
                        cmd_add_to_archive_with_inputs(*st, {}, st->current_archive);
                    } else {
                        cmd_add_to_archive_with_inputs(*st, gather_selected_fs_paths(*st), std::nullopt);
                    }
                    return 0;

                case IDM_CMD_EXTRACT_TO:
                    if (st->current_archive) {
                        cmd_extract_archives(*st, {*st->current_archive}, true);
                    } else {
                        const auto sel = gather_selected_fs_paths(*st);
                        std::vector<fs::path> arcs;
                        for (const auto& p : sel) {
                            if (fs::is_regular_file(p) && detect_format(p).has_value()) arcs.push_back(p);
                        }
                        cmd_extract_archives(*st, arcs, false);
                    }
                    return 0;

                case IDM_CMD_EXTRACT_HERE:
                    cmd_extract_here(*st);
                    return 0;

                case IDM_CMD_TEST:
                    if (st->current_archive) {
                        cmd_test_archive(*st, *st->current_archive);
                    }
                    return 0;

                case IDM_CMD_VIEW:
                    cmd_view_selected(*st);
                    return 0;

                case IDM_CMD_DELETE:
                    if (HWND focus = ::GetFocus(); is_edit_control(focus)) {
                        ::SendMessageW(focus, WM_CLEAR, 0, 0);
                    } else {
                        cmd_delete_selected(*st);
                    }
                    return 0;

                case IDM_CMD_RENAME:
                    cmd_rename_selected(*st);
                    return 0;

                case IDM_CMD_COMMENT:
                    cmd_edit_comment(*st);
                    return 0;

                case IDM_CMD_INFO:
                    cmd_show_info(*st);
                    return 0;

                case IDM_CMD_COPY_NAME: {
                    const auto sel = selected_row_indices(*st);
                    if (!sel.empty()) {
                        const std::wstring w = utf8_to_wide(st->displayed_rows[sel.front()].full_path);
                        if (::OpenClipboard(hwnd)) {
                            ::EmptyClipboard();
                            const SIZE_T bytes = (w.size() + 1) * sizeof(wchar_t);
                            if (HGLOBAL hmem = ::GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                                if (void* ptr = ::GlobalLock(hmem)) {
                                    std::memcpy(ptr, w.c_str(), bytes);
                                    ::GlobalUnlock(hmem);
                                    ::SetClipboardData(CF_UNICODETEXT, hmem);
                                } else {
                                    ::GlobalFree(hmem);
                                }
                            }
                            ::CloseClipboard();
                        }
                    }
                    return 0;
                }

                case IDM_VIEW_REFRESH:
                    if (st->current_archive) {
                        try {
                            reload_current_archive(*st, true);
                        } catch (const std::exception& e) {
                            ::MessageBoxW(hwnd, utf8_to_wide(e.what()).c_str(), L"重新整理失敗",
                                          MB_OK | MB_ICONERROR);
                        }
                    }
                    refresh_tree(*st);
                    refresh_list(*st);
                    return 0;

                case IDM_TOOLS_WIZARD:
                    cmd_wizard(*st);
                    return 0;

                case IDM_TOOLS_FIND:
                    cmd_find_files(*st);
                    return 0;

                case IDM_TOOLS_CONVERT:
                    cmd_convert_archive(*st);
                    return 0;

                case IDM_TOOLS_REPORT:
                    cmd_generate_report(*st);
                    return 0;

                case IDM_TOOLS_REG_SHELL:
                    try {
                        shell::register_shell(shell::executable_path());
                        ::MessageBoxW(hwnd, L"已成功登錄 Windows 檔案總管右鍵選單。",
                                      L"檔案總管整合", MB_OK | MB_ICONINFORMATION);
                    } catch (const std::exception& e) {
                        ::MessageBoxW(hwnd, utf8_to_wide(e.what()).c_str(), L"登錄失敗",
                                      MB_OK | MB_ICONERROR);
                    }
                    return 0;

                case IDM_TOOLS_UNREG_SHELL:
                    try {
                        shell::unregister_shell();
                        ::MessageBoxW(hwnd, L"已移除 Windows 檔案總管右鍵選單。",
                                      L"檔案總管整合", MB_OK | MB_ICONINFORMATION);
                    } catch (const std::exception& e) {
                        ::MessageBoxW(hwnd, utf8_to_wide(e.what()).c_str(), L"移除失敗",
                                      MB_OK | MB_ICONERROR);
                    }
                    return 0;

                case IDM_FAV_ADD: {
                    const fs::path target = st->current_archive ? *st->current_archive : st->current_fs_dir;
                    if (const auto cfg = favorites::config_dir()) {
                        try {
                            favorites::add_to(*cfg, target);
                            st->favorites = favorites::load_from(*cfg);
                            rebuild_favorites_menu(*st);
                            st->status_message = L"已加入我的最愛：" + target.filename().wstring();
                            update_status_bar(*st);
                        } catch (const std::exception& e) {
                            ::MessageBoxW(hwnd, utf8_to_wide(e.what()).c_str(), L"加入失敗",
                                          MB_OK | MB_ICONERROR);
                        }
                    }
                    return 0;
                }

                case IDM_FAV_ORGANIZE:
                    if (const auto cfg = favorites::config_dir()) {
                        if (auto res = show_organize_favorites_dialog(hwnd, st->ui_font, st->favorites)) {
                            for (const auto& old_p : st->favorites) {
                                favorites::remove_from(*cfg, old_p);
                            }
                            for (const auto& new_p : res->updated) {
                                favorites::add_to(*cfg, new_p);
                            }
                            st->favorites = favorites::load_from(*cfg);
                            rebuild_favorites_menu(*st);
                            if (res->open_target) {
                                if (fs::is_directory(*res->open_target)) {
                                    open_browser_dir(*st, *res->open_target);
                                } else if (fs::is_regular_file(*res->open_target) &&
                                           detect_format(*res->open_target).has_value()) {
                                    open_archive_file(*st, *res->open_target);
                                }
                            }
                        }
                    }
                    return 0;

                case IDM_OPT_SETTINGS:
                    if (auto upd = show_settings_dialog(hwnd, st->ui_font, st->settings)) {
                        const bool prev_changed =
                            (upd->preview_visible != st->settings.preview_visible);
                        st->settings = std::move(*upd);
                        save_settings_safe(st->settings);
                        update_command_states(*st);
                        if (prev_changed) {
                            layout_children(*st);
                            if (st->settings.preview_visible) {
                                st->last_preview_key.clear();
                                update_preview(*st, true);
                            }
                        }
                    }
                    return 0;

                case IDM_OPT_THEME_DEFAULT:
                    load_selected_or_default_pack(*st, "", true);
                    save_gui_prefs(st->prefs);
                    rebuild_theme_menu(*st);
                    layout_children(*st);
                    return 0;

                case IDM_OPT_THEME_RELOAD:
                    load_selected_or_default_pack(*st, st->prefs.theme_dir, true);
                    rebuild_theme_menu(*st);
                    layout_children(*st);
                    st->status_message = L"已重新載入 SVG 圖示包";
                    update_status_bar(*st);
                    return 0;

                case IDM_OPT_THEME_EXPORT:
                    if (auto dst = pick_folder(hwnd, L"選擇匯出目前 SVG 圖示包的資料夾")) {
                        try {
                            archiver::gui::export_icon_pack(st->active_pack, *dst);
                            rebuild_theme_menu(*st);
                            ::MessageBoxW(
                                hwnd,
                                (L"已匯出全部 23 個 SVG 圖示與 pack.json 至：\r\n" + dst->wstring())
                                    .c_str(),
                                L"匯出 SVG 圖示包", MB_OK | MB_ICONINFORMATION);
                        } catch (const std::exception& e) {
                            ::MessageBoxW(hwnd, utf8_to_wide(e.what()).c_str(), L"匯出失敗",
                                          MB_OK | MB_ICONERROR);
                        }
                    }
                    return 0;

                case IDM_OPT_SHOW_TREE:
                    st->prefs.tree_visible = !st->prefs.tree_visible;
                    save_gui_prefs(st->prefs);
                    update_command_states(*st);
                    layout_children(*st);
                    return 0;

                case IDM_OPT_SHOW_PREVIEW:
                    st->settings.preview_visible = !st->settings.preview_visible;
                    save_settings_safe(st->settings);
                    update_command_states(*st);
                    layout_children(*st);
                    if (st->settings.preview_visible) {
                        st->last_preview_key.clear();
                        update_preview(*st, true);
                    }
                    return 0;

                case IDM_OPT_FLAT_VIEW:
                    st->prefs.flat_view = !st->prefs.flat_view;
                    save_gui_prefs(st->prefs);
                    update_command_states(*st);
                    refresh_list(*st);
                    return 0;

                case IDM_OPT_TB_LARGE:
                case IDM_OPT_TB_SMALL:
                    st->prefs.large_toolbar = (id == IDM_OPT_TB_LARGE);
                    save_gui_prefs(st->prefs);
                    apply_icon_pack_and_build_images(*st);
                    update_command_states(*st);
                    layout_children(*st);
                    return 0;

                case IDM_HELP_KEYS:
                    show_shortcuts_dialog(hwnd, st->ui_font);
                    return 0;

                case IDM_HELP_ABOUT:
                    show_about_dialog(hwnd, st->ui_font, st->active_pack);
                    return 0;
            }
            break;
        }

        case WM_CLOSE:
            ::DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            st->img_preview.clear();
            st->icons.destroy();
            if (st->up_btn_icon) {
                ::DestroyIcon(st->up_btn_icon);
                st->up_btn_icon = nullptr;
            }
            if (st->ui_font) {
                ::DeleteObject(st->ui_font);
                st->ui_font = nullptr;
            }
            if (st->mono_font) {
                ::DeleteObject(st->mono_font);
                st->mono_font = nullptr;
            }
            ::PostQuitMessage(0);
            return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

HACCEL create_main_accelerators() {
    constexpr std::array<ACCEL, 22> kAccels = {{
        {FCONTROL | FVIRTKEY, 'O', IDM_FILE_OPEN},
        {FCONTROL | FVIRTKEY, 'D', IDM_FILE_CHANGE_DRIVE},
        {FCONTROL | FVIRTKEY, 'P', IDM_FILE_DEFAULT_PASSWORD},
        {FCONTROL | FVIRTKEY, 'A', IDM_FILE_SELECT_ALL},
        {FCONTROL | FVIRTKEY, 'G', IDM_FILE_SELECT_GROUP},
        {FALT | FVIRTKEY, 'A', IDM_CMD_ADD},
        {FALT | FVIRTKEY, 'E', IDM_CMD_EXTRACT_TO},
        {FALT | FVIRTKEY, 'T', IDM_CMD_TEST},
        {FALT | FVIRTKEY, 'V', IDM_CMD_VIEW},
        {FVIRTKEY, VK_DELETE, IDM_CMD_DELETE},
        {FVIRTKEY, VK_F2, IDM_CMD_RENAME},
        {FALT | FVIRTKEY, 'M', IDM_CMD_COMMENT},
        {FALT | FVIRTKEY, 'I', IDM_CMD_INFO},
        {FALT | FVIRTKEY, 'W', IDM_CMD_EXTRACT_HERE},
        {FVIRTKEY, VK_F3, IDM_TOOLS_FIND},
        {FALT | FVIRTKEY, 'Q', IDM_TOOLS_CONVERT},
        {FCONTROL | FVIRTKEY, 'B', IDM_FAV_ADD},
        {FCONTROL | FVIRTKEY, 'S', IDM_OPT_SETTINGS},
        {FCONTROL | FVIRTKEY, 'T', IDM_OPT_SHOW_TREE},
        {FCONTROL | FVIRTKEY, 'E', IDM_OPT_SHOW_PREVIEW},
        {FCONTROL | FVIRTKEY, 'H', IDM_OPT_FLAT_VIEW},
        {FVIRTKEY, VK_F5, IDM_VIEW_REFRESH},
    }};
    return ::CreateAcceleratorTableW(const_cast<LPACCEL>(kAccels.data()),
                                      static_cast<int>(kAccels.size()));
}

}  // namespace

int run_win32_gui(const std::optional<fs::path>& initial_archive) {
    Invocation inv{};
    if (initial_archive) {
        inv.kind = ActionKind::Open;
        inv.files.push_back(*initial_archive);
    }
    return run_win32_gui(inv);
}

int run_win32_gui(const Invocation& invocation) {
    const HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    auto co_guard = make_scope_guard([&]() noexcept {
        if (SUCCEEDED(co_hr)) ::CoUninitialize();
    });

    ULONG_PTR gdiplus_token = 0;
    Gdiplus::GdiplusStartupInput gp_in{};
    const bool gp_ok = (Gdiplus::GdiplusStartup(&gdiplus_token, &gp_in, nullptr) == Gdiplus::Ok);
    auto gp_guard = make_scope_guard([&]() noexcept {
        if (gp_ok) Gdiplus::GdiplusShutdown(gdiplus_token);
    });

    INITCOMMONCONTROLSEX icc{
        sizeof(icc),
        ICC_WIN95_CLASSES | ICC_LISTVIEW_CLASSES | ICC_TREEVIEW_CLASSES |
            ICC_BAR_CLASSES | ICC_TAB_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    ::InitCommonControlsEx(&icc);

    const HINSTANCE hinst = ::GetModuleHandleW(nullptr);

    WNDCLASSEXW img_wc{};
    img_wc.cbSize = sizeof(img_wc);
    img_wc.lpfnWndProc = image_preview_proc;
    img_wc.hInstance = hinst;
    img_wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    img_wc.lpszClassName = kPreviewImgClass;
    ::RegisterClassExW(&img_wc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = main_wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = ::LoadIconW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = ::LoadIconW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kMainWndClass;
    ::RegisterClassExW(&wc);

    auto state_ptr = std::make_unique<WindowState>();
    WindowState& state = *state_ptr;
    if (const auto cfg = favorites::config_dir()) {
        state.settings = Settings::load_from(*cfg);
        state.favorites = favorites::load_from(*cfg);
    }
    state.prefs = load_gui_prefs();
    state.current_fs_dir = initial_browser_directory();
    state.startup_invocation = invocation;

    // Default initial window title MUST be L"Archiver"
    HWND hwnd = ::CreateWindowExW(
        0, kMainWndClass, L"Archiver", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 1180, 740, nullptr, nullptr, hinst, &state);
    if (!hwnd) return 1;

    // Scale initial window comfortably to current monitor DPI, clamped within work area
    {
        const UINT init_dpi = window_dpi(hwnd);
        int want_w = scale_px(1240, init_dpi);
        int want_h = scale_px(760, init_dpi);
        HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(mon, &mi)) {
            const int work_w = mi.rcWork.right - mi.rcWork.left;
            const int work_h = mi.rcWork.bottom - mi.rcWork.top;
            want_w = std::min(want_w, (work_w * 92) / 100);
            want_h = std::min(want_h, (work_h * 92) / 100);
            const int x = mi.rcWork.left + std::max(0, (work_w - want_w) / 2);
            const int y = mi.rcWork.top + std::max(0, (work_h - want_h) / 2);
            ::SetWindowPos(hwnd, nullptr, x, y, want_w, want_h, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    HACCEL haccel = create_main_accelerators();
    auto accel_guard = make_scope_guard([&]() noexcept {
        if (haccel) ::DestroyAcceleratorTable(haccel);
    });

    bool opened_initial_archive = false;
    if ((invocation.kind == ActionKind::Open || invocation.kind == ActionKind::ExtractTo) &&
        invocation.files.size() == 1) {
        const fs::path& p = invocation.files.front();
        std::error_code ec;
        if (fs::is_directory(p, ec)) {
            open_browser_dir(state, p);
        } else if (fs::is_regular_file(p, ec)) {
            open_archive_file(state, p);
            opened_initial_archive = true;
        } else {
            open_browser_dir(state, state.current_fs_dir);
        }
    } else if (!invocation.files.empty()) {
        const fs::path parent = invocation.files.front().parent_path();
        std::error_code ec;
        if (!parent.empty() && fs::is_directory(parent, ec)) {
            open_browser_dir(state, parent);
        } else {
            open_browser_dir(state, state.current_fs_dir);
        }
    } else {
        open_browser_dir(state, state.current_fs_dir);
    }

    ::ShowWindow(hwnd, SW_SHOW);
    ::UpdateWindow(hwnd);

    if (invocation.kind == ActionKind::Compress ||
        (invocation.kind == ActionKind::ExtractTo &&
         (invocation.files.size() > 1 || opened_initial_archive))) {
        ::PostMessageW(hwnd, kMsgStartupAction, 0, 0);
    }

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        bool skip_accel = false;
        if (msg.message == WM_KEYDOWN && is_edit_control(::GetFocus())) {
            if (msg.wParam == VK_DELETE || msg.wParam == VK_F2) {
                skip_accel = true;
            }
        }
        if (!skip_accel && haccel && ::TranslateAcceleratorW(hwnd, haccel, &msg)) {
            continue;
        }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

}  // namespace archiver::app

#endif  // _WIN32
