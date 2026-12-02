#if defined(_WIN32)

#include "win32_dialogs.hpp"
#include "svg_renderer.hpp"

#include <commctrl.h>
#include <commdlg.h>
#include <objidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <gdiplus.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cwchar>
#include <exception>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

#ifndef ARCHIVER_VERSION
#define ARCHIVER_VERSION "1.1.0"
#endif

namespace archiver::app {

namespace {

namespace fs = std::filesystem;

constexpr const wchar_t* kModalClassName = L"ArchiverModalDialog";
constexpr int kProgressMax = 1000;
constexpr UINT kMsgProgressUpdate = WM_APP + 1;
constexpr UINT kMsgProgressDone = WM_APP + 2;

constexpr GUID kClsidFileOpenDialog = {
    0xDC1C5A9C, 0xE88A, 0x4DDE, {0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7}};
constexpr GUID kIidIFileOpenDialog = {
    0xD57C7288, 0xD4AD, 0x4768, {0xBE, 0x02, 0x9D, 0x96, 0x95, 0x32, 0xD9, 0x60}};
constexpr GUID kIidIShellItem = {
    0x43826D1E, 0xE718, 0x42EE, {0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE}};

constexpr std::array<Format, 8> kSupportedCreateFormats = {
    Format::Zip,
    Format::Tar,
    Format::TarGz,
    Format::TarBz2,
    Format::TarZst,
    Format::Gz,
    Format::Bz2,
    Format::Zst,
};

[[nodiscard]] std::wstring get_window_text_w(HWND hwnd) {
    const int len = ::GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring buf(static_cast<std::size_t>(len) + 1U, L'\0');
    const int got = ::GetWindowTextW(hwnd, buf.data(), len + 1);
    buf.resize(got > 0 ? static_cast<std::size_t>(got) : 0U);
    return buf;
}

[[nodiscard]] std::wstring lf_to_crlf(std::string_view utf8) {
    std::string normalized;
    normalized.reserve(utf8.size() + 16U);
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        if (utf8[i] == '\r') {
            normalized.push_back('\r');
            if (i + 1 < utf8.size() && utf8[i + 1] == '\n') {
                normalized.push_back('\n');
                ++i;
            } else {
                normalized.push_back('\n');
            }
        } else if (utf8[i] == '\n') {
            normalized.append("\r\n");
        } else {
            normalized.push_back(utf8[i]);
        }
    }
    return utf8_to_wide(normalized);
}

[[nodiscard]] std::string crlf_to_lf(std::wstring_view wide) {
    const std::string utf8 = wide_to_utf8(wide);
    std::string out;
    out.reserve(utf8.size());
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        if (utf8[i] == '\r' && i + 1 < utf8.size() && utf8[i + 1] == '\n') {
            out.push_back('\n');
            ++i;
        } else {
            out.push_back(utf8[i]);
        }
    }
    return out;
}

[[nodiscard]] std::wstring format_combo_label(Format fmt) {
    return utf8_to_wide(label(fmt)) + L" (*." + utf8_to_wide(extension(fmt)) + L")";
}

[[nodiscard]] std::wstring replace_archive_extension(const std::wstring& path_w, Format fmt) {
    const fs::path p = utf8_to_path(wide_to_utf8(path_w));
    const std::string stem = archive_stem(p);
    const std::string clean_stem = stem.empty() ? "archive" : stem;
    const fs::path updated = p.parent_path() / utf8_to_path(clean_stem + "." + std::string(extension(fmt)));
    return updated.wstring();
}

void populate_level_combo(HWND combo, Format fmt, std::optional<int> preferred = std::nullopt) {
    ::SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    const auto lr = level_range(fmt);
    if (!lr) {
        ::SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"不適用（僅封裝）"));
        ::SendMessageW(combo, CB_SETCURSEL, 0, 0);
        ::EnableWindow(combo, FALSE);
        return;
    }
    ::EnableWindow(combo, TRUE);
    int select_idx = 0;
    const int target = preferred.value_or(lr->default_level);
    for (int lvl = lr->min_level; lvl <= lr->max_level; ++lvl) {
        std::wstring text = std::to_wstring(lvl);
        if (lvl == 0) {
            text += L" - 不壓縮（僅儲存）";
        } else if (lvl == lr->min_level) {
            text += L" - 最快";
        } else if (lvl == lr->default_level) {
            text += L" - 標準（預設）";
        } else if (lvl == lr->max_level) {
            text += L" - 最佳壓縮";
        }
        const LRESULT idx = ::SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
        if (idx >= 0) {
            ::SendMessageW(combo, CB_SETITEMDATA, static_cast<WPARAM>(idx), static_cast<LPARAM>(lvl));
            if (lvl == target) select_idx = static_cast<int>(idx);
        }
    }
    ::SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(select_idx), 0);
}

[[nodiscard]] std::optional<int> selected_level_from_combo(HWND combo, Format fmt) {
    if (!level_range(fmt).has_value()) return std::nullopt;
    const LRESULT sel = ::SendMessageW(combo, CB_GETCURSEL, 0, 0);
    if (sel == CB_ERR) return std::nullopt;
    return static_cast<int>(::SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(sel), 0));
}

void update_password_mask(HWND edit_ctrl, wchar_t mask_char, bool show) {
    ::SendMessageW(edit_ctrl, EM_SETPASSWORDCHAR, show ? 0 : static_cast<WPARAM>(mask_char), 0);
    ::InvalidateRect(edit_ctrl, nullptr, TRUE);
}

void adjust_rect_for_dpi(RECT* rc, DWORD style, DWORD ex_style, UINT dpi) noexcept {
    using AdjustDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static const AdjustDpiFn fn = []() noexcept {
        const FARPROC proc = ::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi");
        AdjustDpiFn out = nullptr;
        if (proc) std::memcpy(&out, &proc, sizeof(out));
        return out;
    }();
    if (fn) {
        fn(rc, style, FALSE, ex_style, dpi);
    } else {
        ::AdjustWindowRectEx(rc, style, FALSE, ex_style);
    }
}

void center_window_on_owner(HWND dlg, HWND owner) noexcept {
    RECT rc{};
    ::GetWindowRect(dlg, &rc);
    const int dlg_w = rc.right - rc.left;
    const int dlg_h = rc.bottom - rc.top;

    RECT ref_rc{};
    if (owner && ::IsWindow(owner)) {
        ::GetWindowRect(owner, &ref_rc);
    } else {
        ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &ref_rc, 0);
    }

    int x = ref_rc.left + ((ref_rc.right - ref_rc.left) - dlg_w) / 2;
    int y = ref_rc.top + ((ref_rc.bottom - ref_rc.top) - dlg_h) / 2;

    HMONITOR mon = ::MonitorFromWindow(owner ? owner : dlg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(mon, &mi)) {
        x = std::clamp(x, static_cast<int>(mi.rcWork.left),
                       std::max(static_cast<int>(mi.rcWork.left),
                                static_cast<int>(mi.rcWork.right) - dlg_w));
        y = std::clamp(y, static_cast<int>(mi.rcWork.top),
                       std::max(static_cast<int>(mi.rcWork.top),
                                static_cast<int>(mi.rcWork.bottom) - dlg_h));
    }
    ::SetWindowPos(dlg, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// -----------------------------------------------------------------------------
// Generic Win32 modal dialog harness
// -----------------------------------------------------------------------------
struct ModalSession {
    HWND hwnd{nullptr};
    HWND owner{nullptr};
    HFONT font{nullptr};
    UINT dpi{96};
    int default_id{IDOK};
    bool done{false};
    bool accepted{false};

    std::function<void(HWND)> on_init{};
    std::function<bool(UINT id, UINT code, HWND ctrl)> on_command{};
    std::function<void(NMHDR*)> on_notify{};
    std::function<void(DRAWITEMSTRUCT*)> on_draw_item{};
    std::function<void()> on_destroy{};
    std::function<bool()> on_close{};
    std::function<LRESULT(UINT msg, WPARAM wp, LPARAM lp, bool& handled)> on_message{};

    [[nodiscard]] int px(int logical) const noexcept { return scale_px(logical, dpi); }

    HWND create_ctrl(
        const wchar_t* cls,
        const wchar_t* text,
        DWORD style,
        DWORD ex_style,
        int x,
        int y,
        int w,
        int h,
        int id) const {
        HWND child = ::CreateWindowExW(
            ex_style, cls, text, WS_CHILD | WS_VISIBLE | style,
            px(x), px(y), px(w), px(h),
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            ::GetModuleHandleW(nullptr), nullptr);
        if (child && font) {
            ::SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        }
        return child;
    }

    HWND label(const wchar_t* text, int x, int y, int w, int h, int id = -1, DWORD extra = 0) const {
        return create_ctrl(L"STATIC", text, SS_LEFT | extra, 0, x, y, w, h, id);
    }

    HWND edit(const wchar_t* text, int x, int y, int w, int h, int id, DWORD extra = 0) const {
        return create_ctrl(L"EDIT", text, WS_TABSTOP | ES_AUTOHSCROLL | extra,
                           WS_EX_CLIENTEDGE, x, y, w, h, id);
    }

    HWND button(const wchar_t* text, int x, int y, int w, int h, int id, bool is_default = false) const {
        return create_ctrl(L"BUTTON", text,
                           WS_TABSTOP | (is_default ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                           0, x, y, w, h, id);
    }

    HWND checkbox(const wchar_t* text, int x, int y, int w, int h, int id, bool checked = false) const {
        HWND cb = create_ctrl(L"BUTTON", text, WS_TABSTOP | BS_AUTOCHECKBOX, 0, x, y, w, h, id);
        if (cb && checked) ::SendMessageW(cb, BM_SETCHECK, BST_CHECKED, 0);
        return cb;
    }

    HWND radio(const wchar_t* text, int x, int y, int w, int h, int id, bool group, bool checked) const {
        HWND rb = create_ctrl(L"BUTTON", text,
                              WS_TABSTOP | BS_AUTORADIOBUTTON | (group ? WS_GROUP : 0U),
                              0, x, y, w, h, id);
        if (rb && checked) ::SendMessageW(rb, BM_SETCHECK, BST_CHECKED, 0);
        return rb;
    }

    HWND groupbox(const wchar_t* text, int x, int y, int w, int h, int id = -1) const {
        return create_ctrl(L"BUTTON", text, BS_GROUPBOX, 0, x, y, w, h, id);
    }

    HWND combo(int x, int y, int w, int drop_h, int id) const {
        return create_ctrl(L"COMBOBOX", L"",
                           WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                           0, x, y, w, drop_h, id);
    }

    void finish(bool ok) noexcept {
        accepted = ok;
        done = true;
    }
};

LRESULT CALLBACK modal_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* sess = reinterpret_cast<ModalSession*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        sess = static_cast<ModalSession*>(cs->lpCreateParams);
        if (sess) {
            sess->hwnd = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sess));
        }
        return ::DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!sess) return ::DefWindowProcW(hwnd, msg, wp, lp);

    if (sess->on_message) {
        bool handled = false;
        const LRESULT res = sess->on_message(msg, wp, lp, handled);
        if (handled) return res;
    }

    switch (msg) {
        case WM_CREATE:
            if (sess->on_init) sess->on_init(hwnd);
            return 0;

        case DM_GETDEFID:
            return MAKELRESULT(static_cast<WORD>(sess->default_id), DC_HASDEFID);

        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            ::SetBkMode(hdc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_BTNFACE));
        }

        case WM_DRAWITEM:
            if (sess->on_draw_item) {
                sess->on_draw_item(reinterpret_cast<DRAWITEMSTRUCT*>(lp));
                return TRUE;
            }
            break;

        case WM_NOTIFY:
            if (sess->on_notify) {
                sess->on_notify(reinterpret_cast<NMHDR*>(lp));
                return 0;
            }
            break;

        case WM_COMMAND: {
            const UINT id = LOWORD(wp);
            const UINT code = HIWORD(wp);
            HWND ctrl = reinterpret_cast<HWND>(lp);
            if (sess->on_command && sess->on_command(id, code, ctrl)) {
                return 0;
            }
            if (id == IDOK) {
                sess->finish(true);
                return 0;
            }
            if (id == IDCANCEL) {
                sess->finish(false);
                return 0;
            }
            break;
        }

        case WM_CLOSE:
            if (sess->on_close) {
                if (!sess->on_close()) return 0;
            }
            sess->finish(false);
            return 0;

        case WM_DESTROY:
            if (sess->on_destroy) sess->on_destroy();
            return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

void ensure_modal_class_registered() {
    static std::once_flag once;
    std::call_once(once, []() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = modal_wnd_proc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kModalClassName;
        ::RegisterClassExW(&wc);
    });
}

bool run_modal_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& title,
    int client_w,
    int client_h,
    ModalSession& sess) {
    ensure_modal_class_registered();
    sess.owner = owner;
    sess.font = ui_font;
    sess.dpi = window_dpi(owner);

    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD ex_style = WS_EX_DLGMODALFRAME;
    RECT rc{0, 0, scale_px(client_w, sess.dpi), scale_px(client_h, sess.dpi)};
    adjust_rect_for_dpi(&rc, style, ex_style, sess.dpi);

    HWND dlg = ::CreateWindowExW(
        ex_style, kModalClassName, title.c_str(), style,
        0, 0, rc.right - rc.left, rc.bottom - rc.top,
        owner, nullptr, ::GetModuleHandleW(nullptr), &sess);
    if (!dlg) return false;

    center_window_on_owner(dlg, owner);
    if (owner && ::IsWindow(owner)) ::EnableWindow(owner, FALSE);
    ::ShowWindow(dlg, SW_SHOW);
    ::UpdateWindow(dlg);

    MSG msg{};
    while (!sess.done && ::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_QUIT) {
            ::PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if (!::IsDialogMessageW(dlg, &msg)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }

    if (owner && ::IsWindow(owner)) {
        ::EnableWindow(owner, TRUE);
        ::SetActiveWindow(owner);
    }
    ::DestroyWindow(dlg);
    return sess.accepted;
}

[[nodiscard]] std::optional<fs::path> pick_folder_legacy(
    HWND owner,
    const std::wstring& title,
    const fs::path& initial_dir) {
    BROWSEINFOW bi{};
    bi.hwndOwner = owner;
    bi.lpszTitle = title.c_str();
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    std::wstring init_w = initial_dir.wstring();
    bi.lParam = reinterpret_cast<LPARAM>(init_w.c_str());
    bi.lpfn = [](HWND hwnd, UINT uMsg, LPARAM /*lp*/, LPARAM lpData) -> int {
        if (uMsg == BFFM_INITIALIZED && lpData != 0) {
            const auto* p = reinterpret_cast<const wchar_t*>(lpData);
            if (*p != L'\0') {
                ::SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, lpData);
            }
        }
        return 0;
    };
    PIDLIST_ABSOLUTE pidl = ::SHBrowseForFolderW(&bi);
    if (!pidl) return std::nullopt;
    std::array<wchar_t, 4096> buf{};
    std::optional<fs::path> result;
    if (::SHGetPathFromIDListW(pidl, buf.data())) {
        result = fs::path(buf.data());
    }
    ::CoTaskMemFree(pidl);
    return result;
}

}  // namespace

// -----------------------------------------------------------------------------
// Public Utilities
// -----------------------------------------------------------------------------

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                        nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr,
                          nullptr);
    return out;
}

UINT window_dpi(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static const GetDpiForWindowFn fn = []() noexcept {
        const FARPROC proc = ::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
        GetDpiForWindowFn out = nullptr;
        if (proc) std::memcpy(&out, &proc, sizeof(out));
        return out;
    }();
    if (fn && hwnd && ::IsWindow(hwnd)) {
        const UINT dpi = fn(hwnd);
        if (dpi > 0) return dpi;
    }
    HDC hdc = ::GetDC(hwnd);
    UINT dpi = 96;
    if (hdc) {
        const int log_y = ::GetDeviceCaps(hdc, LOGPIXELSY);
        if (log_y > 0) dpi = static_cast<UINT>(log_y);
        ::ReleaseDC(hwnd, hdc);
    }
    return dpi;
}

int scale_px(int px, UINT dpi) noexcept {
    return ::MulDiv(px, static_cast<int>(dpi), 96);
}

HFONT create_ui_font(UINT dpi, bool bold, int extra_pt) {
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);

    using SpiForDpiFn = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT, UINT);
    static const SpiForDpiFn spi_for_dpi = []() noexcept {
        const FARPROC proc = ::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "SystemParametersInfoForDpi");
        SpiForDpiFn out = nullptr;
        if (proc) std::memcpy(&out, &proc, sizeof(out));
        return out;
    }();

    bool ok = false;
    if (spi_for_dpi) {
        ok = spi_for_dpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi) != FALSE;
    }
    if (!ok) {
        ok = ::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0) != FALSE;
        if (ok && dpi != 96) {
            ncm.lfMessageFont.lfHeight = ::MulDiv(ncm.lfMessageFont.lfHeight, static_cast<int>(dpi), 96);
        }
    }

    LOGFONTW lf = ncm.lfMessageFont;
    if (!ok || lf.lfFaceName[0] == L'\0') {
        lf = LOGFONTW{};
        lf.lfHeight = -::MulDiv(9, static_cast<int>(dpi), 72);
        lf.lfCharSet = DEFAULT_CHARSET;
        std::wcsncpy(lf.lfFaceName, L"Microsoft JhengHei UI", LF_FACESIZE - 1);
    }
    if (extra_pt != 0) {
        const LONG delta = ::MulDiv(extra_pt, static_cast<int>(dpi), 72);
        lf.lfHeight = (lf.lfHeight < 0) ? (lf.lfHeight - delta) : (lf.lfHeight + delta);
    }
    if (bold) {
        lf.lfWeight = FW_SEMIBOLD;
    }
    lf.lfQuality = CLEARTYPE_QUALITY;
    return ::CreateFontIndirectW(&lf);
}

HFONT create_mono_font(UINT dpi) {
    LOGFONTW lf{};
    lf.lfHeight = -::MulDiv(9, static_cast<int>(dpi), 72);
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    lf.lfQuality = CLEARTYPE_QUALITY;
    std::wcsncpy(lf.lfFaceName, L"Consolas", LF_FACESIZE - 1);
    return ::CreateFontIndirectW(&lf);
}

std::span<const Format> supported_create_formats() noexcept {
    return kSupportedCreateFormats;
}

std::size_t format_index_clamped(std::size_t idx) noexcept {
    return idx < kSupportedCreateFormats.size() ? idx : 0U;
}

std::optional<fs::path> pick_open_archive(HWND owner) {
    std::array<wchar_t, 4096> buf{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter =
        L"壓縮檔 (*.zip;*.tar;*.gz;*.tgz;*.bz2;*.tbz2;*.zst;*.tzst)\0"
        L"*.zip;*.tar;*.gz;*.tgz;*.bz2;*.tbz;*.tbz2;*.zst;*.tzst;*.jar\0"
        L"所有檔案 (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = L"開啟壓縮檔";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (!::GetOpenFileNameW(&ofn)) return std::nullopt;
    return fs::path(buf.data());
}

std::vector<fs::path> pick_open_files(HWND owner) {
    std::vector<wchar_t> buf(32768U, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"所有檔案 (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = L"選擇要加入壓縮檔的檔案";
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!::GetOpenFileNameW(&ofn)) return {};

    std::vector<fs::path> out;
    const wchar_t* p = buf.data();
    const fs::path first(p);
    p += std::wcslen(p) + 1;
    if (*p == L'\0') {
        out.push_back(first);
    } else {
        while (*p != L'\0') {
            out.push_back(first / p);
            p += std::wcslen(p) + 1;
        }
    }
    return out;
}

std::optional<fs::path> pick_save_archive(
    HWND owner,
    const fs::path& initial_path,
    Format fmt) {
    std::array<wchar_t, 4096> buf{};
    const std::wstring init_w = initial_path.wstring();
    std::wcsncpy(buf.data(), init_w.c_str(), buf.size() - 1);

    const std::wstring ext_w = utf8_to_wide(extension(fmt));
    std::wstring filter;
    filter += format_combo_label(fmt);
    filter.push_back(L'\0');
    filter += L"*." + ext_w;
    filter.push_back(L'\0');
    filter += L"所有檔案 (*.*)";
    filter.push_back(L'\0');
    filter += L"*.*";
    filter.push_back(L'\0');
    filter.push_back(L'\0');

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrDefExt = ext_w.c_str();
    ofn.lpstrTitle = L"儲存壓縮檔";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!::GetSaveFileNameW(&ofn)) return std::nullopt;
    return fs::path(buf.data());
}

std::optional<fs::path> pick_save_report(HWND owner, const fs::path& archive_path) {
    std::array<wchar_t, 4096> buf{};
    const std::wstring def_name = utf8_to_wide(archive_stem(archive_path)) + L"_報告.txt";
    std::wcsncpy(buf.data(), def_name.c_str(), buf.size() - 1);

    std::wstring init_dir = archive_path.parent_path().wstring();
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter =
        L"純文字報告 (*.txt)\0*.txt\0"
        L"CSV 試算表 (*.csv)\0*.csv\0"
        L"HTML 網頁報告 (*.html)\0*.html\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrInitialDir = init_dir.empty() ? nullptr : init_dir.c_str();
    ofn.lpstrDefExt = L"txt";
    ofn.lpstrTitle = L"產生壓縮檔報告";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!::GetSaveFileNameW(&ofn)) return std::nullopt;

    fs::path chosen(buf.data());
    if (!chosen.has_extension()) {
        if (ofn.nFilterIndex == 2) chosen += L".csv";
        else if (ofn.nFilterIndex == 3) chosen += L".html";
        else chosen += L".txt";
    }
    return chosen;
}

std::optional<fs::path> pick_folder(
    HWND owner,
    const std::wstring& title,
    const fs::path& initial_dir) {
    IFileOpenDialog* pfd = nullptr;
    const HRESULT hr = ::CoCreateInstance(
        kClsidFileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
        kIidIFileOpenDialog, reinterpret_cast<void**>(&pfd));
    if (FAILED(hr) || !pfd) {
        return pick_folder_legacy(owner, title, initial_dir);
    }
    auto release_pfd = make_scope_guard([&]() noexcept { pfd->Release(); });

    DWORD opts = 0;
    if (SUCCEEDED(pfd->GetOptions(&opts))) {
        pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    pfd->SetTitle(title.c_str());

    if (!initial_dir.empty() && fs::exists(initial_dir)) {
        IShellItem* init_item = nullptr;
        if (SUCCEEDED(::SHCreateItemFromParsingName(initial_dir.wstring().c_str(), nullptr,
                                                   kIidIShellItem,
                                                   reinterpret_cast<void**>(&init_item))) &&
            init_item) {
            pfd->SetFolder(init_item);
            init_item->Release();
        }
    }

    if (FAILED(pfd->Show(owner))) return std::nullopt;
    IShellItem* item = nullptr;
    if (FAILED(pfd->GetResult(&item)) || !item) return std::nullopt;
    auto release_item = make_scope_guard([&]() noexcept { item->Release(); });

    PWSTR psz = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) || !psz) return std::nullopt;
    fs::path chosen(psz);
    ::CoTaskMemFree(psz);
    return chosen;
}

// -----------------------------------------------------------------------------
// Background Worker Progress Dialog
// -----------------------------------------------------------------------------

ProgressRunResult run_with_progress_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& title,
    std::function<void(const Progress&)> work) {
    struct Shared {
        std::mutex mu;
        std::uint64_t done{0};
        std::uint64_t total{0};
        std::string current{};
        bool finished{false};
        bool cancelled{false};
        std::string error{};
        std::atomic<bool> cancel_flag{false};
    };

    auto shared = std::make_shared<Shared>();
    HWND h_status = nullptr;
    HWND h_item = nullptr;
    HWND h_bar = nullptr;
    HWND h_cancel = nullptr;
    bool marquee_on = true;
    std::thread worker;

    ModalSession sess{};
    sess.default_id = IDCANCEL;

    sess.on_init = [&](HWND dlg) {
        h_status = sess.label(L"正在準備作業...", 16, 14, 388, 20);
        h_item = sess.label(L"", 16, 36, 388, 20, -1, SS_PATHELLIPSIS);
        h_bar = sess.create_ctrl(
            PROGRESS_CLASSW, L"", PBS_SMOOTH | PBS_MARQUEE, 0, 16, 64, 388, 20, 100);
        ::SendMessageW(h_bar, PBM_SETRANGE32, 0, kProgressMax);
        ::SendMessageW(h_bar, PBM_SETMARQUEE, TRUE, 30);
        h_cancel = sess.button(L"取消", 316, 98, 88, 28, IDCANCEL, true);

        Progress prog{};
        prog.cancel = std::shared_ptr<std::atomic<bool>>(shared, &shared->cancel_flag);
        auto last_post = std::chrono::steady_clock::now();
        prog.callback = [shared, dlg, &last_post](std::uint64_t done, std::uint64_t total,
                                                  std::string_view current) mutable {
            const auto now = std::chrono::steady_clock::now();
            bool should_post = (total > 0 && done >= total);
            {
                std::lock_guard<std::mutex> lk(shared->mu);
                shared->done = done;
                shared->total = total;
                shared->current.assign(current);
                if (!should_post &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - last_post).count() >= 35) {
                    should_post = true;
                    last_post = now;
                }
            }
            if (should_post) {
                ::PostMessageW(dlg, kMsgProgressUpdate, 0, 0);
            }
        };

        worker = std::thread([shared, dlg, w = std::move(work), prog = std::move(prog)]() mutable {
            try {
                w(prog);
            } catch (const ArchiverError& ae) {
                std::lock_guard<std::mutex> lk(shared->mu);
                if (ae.kind() == ErrorKind::Cancelled || shared->cancel_flag.load()) {
                    shared->cancelled = true;
                } else {
                    shared->error = ae.what();
                }
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> lk(shared->mu);
                shared->error = e.what();
            } catch (...) {
                std::lock_guard<std::mutex> lk(shared->mu);
                shared->error = "未知錯誤";
            }
            {
                std::lock_guard<std::mutex> lk(shared->mu);
                shared->finished = true;
                if (shared->cancel_flag.load() && shared->error.empty()) {
                    shared->cancelled = true;
                }
            }
            ::PostMessageW(dlg, kMsgProgressDone, 0, 0);
        });
    };

    sess.on_message = [&](UINT msg, WPARAM, LPARAM, bool& handled) -> LRESULT {
        if (msg == kMsgProgressUpdate) {
            handled = true;
            std::uint64_t done = 0;
            std::uint64_t total = 0;
            std::string cur;
            {
                std::lock_guard<std::mutex> lk(shared->mu);
                done = shared->done;
                total = shared->total;
                cur = shared->current;
            }
            if (!shared->cancel_flag.load()) {
                if (total > 0) {
                    if (marquee_on) {
                        marquee_on = false;
                        ::SendMessageW(h_bar, PBM_SETMARQUEE, FALSE, 0);
                        LONG_PTR style = ::GetWindowLongPtrW(h_bar, GWL_STYLE);
                        ::SetWindowLongPtrW(h_bar, GWL_STYLE, style & ~PBS_MARQUEE);
                    }
                    const int pos = static_cast<int>(
                        std::min<std::uint64_t>(kProgressMax, (done * kProgressMax) / total));
                    ::SendMessageW(h_bar, PBM_SETPOS, static_cast<WPARAM>(pos), 0);
                    const int pct = static_cast<int>(std::min<std::uint64_t>(100U, (done * 100U) / total));
                    ::SetWindowTextW(h_status, (L"正在處理... " + std::to_wstring(pct) + L"%").c_str());
                } else {
                    ::SetWindowTextW(h_status, L"正在處理...");
                }
            }
            if (!cur.empty()) {
                ::SetWindowTextW(h_item, utf8_to_wide(cur).c_str());
            }
            return 0;
        }
        if (msg == kMsgProgressDone) {
            handled = true;
            if (worker.joinable()) worker.join();
            sess.finish(true);
            return 0;
        }
        return 0;
    };

    auto trigger_cancel = [&]() {
        shared->cancel_flag.store(true, std::memory_order_relaxed);
        ::SetWindowTextW(h_status, L"正在取消，請稍候...");
        if (h_cancel) ::EnableWindow(h_cancel, FALSE);
    };

    sess.on_command = [&](UINT id, UINT, HWND) -> bool {
        if (id == IDCANCEL) {
            trigger_cancel();
            return true;
        }
        return false;
    };

    sess.on_close = [&]() -> bool {
        trigger_cancel();
        return false;
    };

    sess.on_destroy = [&]() {
        shared->cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    };

    run_modal_dialog(owner, ui_font, title, 420, 140, sess);
    if (worker.joinable()) worker.join();

    ProgressRunResult out{};
    std::lock_guard<std::mutex> lk(shared->mu);
    out.cancelled = shared->cancelled;
    out.error_message = shared->error;
    out.completed = shared->finished && !shared->cancelled && shared->error.empty();
    return out;
}

// -----------------------------------------------------------------------------
// 1. 加入壓縮檔
// -----------------------------------------------------------------------------

std::optional<AddArchiveDialogResult> show_add_archive_dialog(
    HWND owner,
    HFONT ui_font,
    const AddArchiveDialogInput& input) {
    HWND e_path = nullptr;
    HWND b_browse = nullptr;
    HWND c_fmt = nullptr;
    HWND c_lvl = nullptr;
    HWND e_prefix = nullptr;
    HWND e_pw = nullptr;
    HWND cb_show_pw = nullptr;
    wchar_t pw_mask_char = L'*';

    AddArchiveDialogResult result{};
    result.format = input.default_format;
    result.output_path = input.default_output;
    result.prefix = input.internal_prefix;

    const int extra_h = input.adding_to_existing ? 34 : 0;

    ModalSession sess{};
    sess.on_init = [&](HWND dlg) {
        int y = 14;
        const std::wstring summary =
            input.adding_to_existing
                ? (L"將加入 " + std::to_wstring(input.input_count) + L" 個項目至壓縮檔：")
                : (L"將壓縮 " + std::to_wstring(input.input_count) + L" 個輸入項目為新壓縮檔：");
        sess.label(summary.c_str(), 14, y, 452, 20);
        y += 24;

        sess.label(L"壓縮檔名稱：", 14, y + 3, 96, 20);
        e_path = sess.edit(input.default_output.wstring().c_str(), 114, y, 268, 24, 201);
        b_browse = sess.button(L"瀏覽...", 390, y - 1, 76, 26, 202);
        if (input.adding_to_existing) {
            ::SendMessageW(e_path, EM_SETREADONLY, TRUE, 0);
            ::EnableWindow(b_browse, FALSE);
        }
        y += 34;

        sess.label(L"壓縮檔格式：", 14, y + 3, 96, 20);
        c_fmt = sess.combo(114, y, 160, 220, 203);
        int fmt_sel = 0;
        for (std::size_t i = 0; i < kSupportedCreateFormats.size(); ++i) {
            const Format f = kSupportedCreateFormats[i];
            ::SendMessageW(c_fmt, CB_ADDSTRING, 0,
                           reinterpret_cast<LPARAM>(format_combo_label(f).c_str()));
            if (f == input.default_format) fmt_sel = static_cast<int>(i);
        }
        ::SendMessageW(c_fmt, CB_SETCURSEL, static_cast<WPARAM>(fmt_sel), 0);
        if (input.adding_to_existing) ::EnableWindow(c_fmt, FALSE);
        y += 34;

        sess.label(L"壓縮層級：", 14, y + 3, 96, 20);
        c_lvl = sess.combo(114, y, 220, 240, 204);
        populate_level_combo(c_lvl, input.default_format);
        y += 34;

        if (input.adding_to_existing) {
            sess.label(L"內部資料夾前綴：", 14, y + 3, 96, 20);
            e_prefix = sess.edit(utf8_to_wide(input.internal_prefix).c_str(), 114, y, 352, 24, 205);
            y += 34;
        }

        sess.label(L"加密密碼（選填）：", 14, y + 3, 110, 20);
        e_pw = sess.edit(utf8_to_wide(input.default_password).c_str(), 126, y, 220, 24, 206, ES_PASSWORD);
        const LRESULT ch = ::SendMessageW(e_pw, EM_GETPASSWORDCHAR, 0, 0);
        if (ch != 0) pw_mask_char = static_cast<wchar_t>(ch);
        cb_show_pw = sess.checkbox(L"顯示密碼", 356, y + 2, 110, 22, 207, false);
        const bool can_pw = supports_password(input.default_format);
        ::EnableWindow(e_pw, can_pw ? TRUE : FALSE);
        ::EnableWindow(cb_show_pw, can_pw ? TRUE : FALSE);
        y += 40;

        sess.button(L"確定", 298, y, 80, 28, IDOK, true);
        sess.button(L"取消", 386, y, 80, 28, IDCANCEL, false);
        (void)dlg;
    };

    auto current_format = [&]() -> Format {
        const LRESULT idx = ::SendMessageW(c_fmt, CB_GETCURSEL, 0, 0);
        if (idx >= 0 && static_cast<std::size_t>(idx) < kSupportedCreateFormats.size()) {
            return kSupportedCreateFormats[static_cast<std::size_t>(idx)];
        }
        return Format::Zip;
    };

    sess.on_command = [&](UINT id, UINT code, HWND) -> bool {
        if (id == 202) {
            const Format fmt = current_format();
            const fs::path cur = utf8_to_path(wide_to_utf8(get_window_text_w(e_path)));
            if (auto chosen = pick_save_archive(sess.hwnd, cur, fmt)) {
                ::SetWindowTextW(e_path, chosen->wstring().c_str());
            }
            return true;
        }
        if (id == 203 && code == CBN_SELCHANGE) {
            const Format fmt = current_format();
            populate_level_combo(c_lvl, fmt);
            const bool can_pw = supports_password(fmt);
            ::EnableWindow(e_pw, can_pw ? TRUE : FALSE);
            ::EnableWindow(cb_show_pw, can_pw ? TRUE : FALSE);
            const std::wstring updated = replace_archive_extension(get_window_text_w(e_path), fmt);
            ::SetWindowTextW(e_path, updated.c_str());
            return true;
        }
        if (id == 207) {
            const bool show = ::SendMessageW(cb_show_pw, BM_GETCHECK, 0, 0) == BST_CHECKED;
            update_password_mask(e_pw, pw_mask_char, show);
            return true;
        }
        if (id == IDOK) {
            const std::wstring path_w = get_window_text_w(e_path);
            if (path_w.empty()) {
                ::MessageBoxW(sess.hwnd, L"請指定輸出壓縮檔路徑。", L"加入壓縮檔", MB_OK | MB_ICONWARNING);
                return true;
            }
            result.format = current_format();
            result.output_path = utf8_to_path(wide_to_utf8(path_w));
            result.level = selected_level_from_combo(c_lvl, result.format);
            if (supports_password(result.format)) {
                const std::string pw = wide_to_utf8(get_window_text_w(e_pw));
                if (!pw.empty()) result.password = pw;
            }
            if (e_prefix) {
                result.prefix = norm_entry_name(wide_to_utf8(get_window_text_w(e_prefix)));
            }
            sess.finish(true);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, L"壓縮檔名稱及參數", 480, 212 + extra_h, sess)) {
        return std::nullopt;
    }
    return result;
}

// -----------------------------------------------------------------------------
// 2. 解壓縮路徑及選項
// -----------------------------------------------------------------------------

std::optional<ExtractDialogResult> show_extract_dialog(
    HWND owner,
    HFONT ui_font,
    const ExtractDialogInput& input) {
    HWND e_dest = nullptr;
    HWND r_all = nullptr;
    HWND r_sel = nullptr;
    HWND r_rep = nullptr;
    HWND r_skip = nullptr;
    HWND r_ren = nullptr;
    HWND e_pw = nullptr;
    HWND cb_show_pw = nullptr;
    HWND cb_test = nullptr;
    wchar_t pw_mask_char = L'*';

    ExtractDialogResult result{};

    ModalSession sess{};
    sess.on_init = [&](HWND) {
        sess.label(L"目的地路徑：", 14, 14, 452, 20);
        e_dest = sess.edit(input.default_dest.wstring().c_str(), 14, 36, 368, 24, 301);
        sess.button(L"瀏覽...", 390, 35, 76, 26, 302);

        sess.groupbox(L"解壓縮範圍", 14, 72, 218, 76);
        r_all = sess.radio(L"解壓縮所有檔案", 26, 94, 194, 22, 303, true, !input.has_selection);
        r_sel = sess.radio(L"僅解壓縮已選取的檔案", 26, 118, 194, 22, 304, false, input.has_selection);
        if (!input.has_selection) ::EnableWindow(r_sel, FALSE);

        sess.groupbox(L"覆蓋模式", 244, 72, 222, 98);
        r_rep = sess.radio(L"覆蓋現有檔案", 256, 94, 198, 22, 305, true,
                           input.default_overwrite == Overwrite::Replace);
        r_skip = sess.radio(L"跳過已存在的檔案", 256, 118, 198, 22, 306, false,
                            input.default_overwrite == Overwrite::Skip);
        r_ren = sess.radio(L"自動重新命名（不覆蓋）", 256, 142, 198, 22, 307, false,
                           input.default_overwrite == Overwrite::Rename);

        sess.label(L"密碼（若已加密）：", 14, 182, 120, 20);
        e_pw = sess.edit(utf8_to_wide(input.default_password).c_str(), 138, 180, 214, 24, 308, ES_PASSWORD);
        const LRESULT ch = ::SendMessageW(e_pw, EM_GETPASSWORDCHAR, 0, 0);
        if (ch != 0) pw_mask_char = static_cast<wchar_t>(ch);
        cb_show_pw = sess.checkbox(L"顯示密碼", 360, 182, 106, 22, 309, false);
        if (!input.allow_password) {
            ::EnableWindow(e_pw, FALSE);
            ::EnableWindow(cb_show_pw, FALSE);
        }

        cb_test = sess.checkbox(L"解壓縮後測試壓縮檔完整性", 14, 214, 260, 22, 310,
                                input.default_test_after);

        sess.button(L"確定", 298, 246, 80, 28, IDOK, true);
        sess.button(L"取消", 386, 246, 80, 28, IDCANCEL, false);
    };

    sess.on_command = [&](UINT id, UINT, HWND) -> bool {
        if (id == 302) {
            const fs::path cur = utf8_to_path(wide_to_utf8(get_window_text_w(e_dest)));
            if (auto chosen = pick_folder(sess.hwnd, L"選擇解壓縮目的地資料夾", cur)) {
                ::SetWindowTextW(e_dest, chosen->wstring().c_str());
            }
            return true;
        }
        if (id == 309) {
            const bool show = ::SendMessageW(cb_show_pw, BM_GETCHECK, 0, 0) == BST_CHECKED;
            update_password_mask(e_pw, pw_mask_char, show);
            return true;
        }
        if (id == IDOK) {
            const std::wstring dest_w = get_window_text_w(e_dest);
            if (dest_w.empty()) {
                ::MessageBoxW(sess.hwnd, L"請指定解壓縮目的地資料夾。", L"解壓縮路徑及選項",
                              MB_OK | MB_ICONWARNING);
                return true;
            }
            result.dest_dir = utf8_to_path(wide_to_utf8(dest_w));
            result.selected_only = (::SendMessageW(r_sel, BM_GETCHECK, 0, 0) == BST_CHECKED);
            if (::SendMessageW(r_skip, BM_GETCHECK, 0, 0) == BST_CHECKED) {
                result.overwrite = Overwrite::Skip;
            } else if (::SendMessageW(r_ren, BM_GETCHECK, 0, 0) == BST_CHECKED) {
                result.overwrite = Overwrite::Rename;
            } else {
                result.overwrite = Overwrite::Replace;
            }
            const std::string pw = wide_to_utf8(get_window_text_w(e_pw));
            if (!pw.empty()) result.password = pw;
            result.test_after = (::SendMessageW(cb_test, BM_GETCHECK, 0, 0) == BST_CHECKED);
            sess.finish(true);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, L"解壓縮路徑及選項", 480, 290, sess)) {
        return std::nullopt;
    }
    return result;
}

// -----------------------------------------------------------------------------
// 3. 輸入密碼
// -----------------------------------------------------------------------------

std::optional<std::string> show_password_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& title,
    const std::wstring& prompt,
    std::string_view initial_password) {
    HWND e_pw = nullptr;
    HWND cb_show = nullptr;
    wchar_t pw_mask_char = L'*';
    std::string result;

    ModalSession sess{};
    sess.on_init = [&](HWND) {
        sess.label(prompt.c_str(), 16, 14, 348, 22);
        e_pw = sess.edit(utf8_to_wide(initial_password).c_str(), 16, 40, 348, 24, 401, ES_PASSWORD);
        const LRESULT ch = ::SendMessageW(e_pw, EM_GETPASSWORDCHAR, 0, 0);
        if (ch != 0) pw_mask_char = static_cast<wchar_t>(ch);
        cb_show = sess.checkbox(L"顯示密碼", 16, 72, 160, 22, 402, false);
        sess.button(L"確定", 196, 102, 80, 28, IDOK, true);
        sess.button(L"取消", 284, 102, 80, 28, IDCANCEL, false);
        ::SetFocus(e_pw);
        ::SendMessageW(e_pw, EM_SETSEL, 0, -1);
    };

    sess.on_command = [&](UINT id, UINT, HWND) -> bool {
        if (id == 402) {
            const bool show = ::SendMessageW(cb_show, BM_GETCHECK, 0, 0) == BST_CHECKED;
            update_password_mask(e_pw, pw_mask_char, show);
            return true;
        }
        if (id == IDOK) {
            result = wide_to_utf8(get_window_text_w(e_pw));
            sess.finish(true);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, title, 380, 146, sess)) {
        return std::nullopt;
    }
    return result;
}

// -----------------------------------------------------------------------------
// 4. 壓縮檔註解
// -----------------------------------------------------------------------------

std::optional<std::string> show_comment_dialog(
    HWND owner,
    HFONT ui_font,
    std::string_view initial_comment,
    bool read_only) {
    HWND e_comment = nullptr;
    std::string result;

    ModalSession sess{};
    sess.on_init = [&](HWND) {
        sess.label(L"壓縮檔註解內容：", 14, 12, 452, 20);
        const DWORD extra = ES_MULTILINE | ES_WANTRETURN | WS_VSCROLL | ES_AUTOVSCROLL |
                            (read_only ? ES_READONLY : 0U);
        e_comment = sess.edit(lf_to_crlf(initial_comment).c_str(), 14, 36, 452, 224, 501, extra);
        if (!read_only) {
            sess.button(L"儲存", 298, 272, 80, 28, IDOK, true);
            sess.button(L"取消", 386, 272, 80, 28, IDCANCEL, false);
        } else {
            sess.button(L"關閉", 386, 272, 80, 28, IDCANCEL, true);
            sess.default_id = IDCANCEL;
        }
        ::SetFocus(e_comment);
    };

    sess.on_command = [&](UINT id, UINT, HWND) -> bool {
        if (id == IDOK) {
            result = crlf_to_lf(get_window_text_w(e_comment));
            sess.finish(true);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, L"壓縮檔註解", 480, 316, sess)) {
        return std::nullopt;
    }
    return result;
}

// -----------------------------------------------------------------------------
// 5. 尋找檔案
// -----------------------------------------------------------------------------

std::optional<std::string> show_find_files_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& scope_label,
    std::function<std::vector<FindFilesEntry>(std::string_view mask)> search_fn) {
    HWND e_mask = nullptr;
    HWND lv_res = nullptr;
    HWND l_count = nullptr;
    std::vector<FindFilesEntry> hits;
    std::optional<std::string> jump_target;

    auto run_search = [&]() {
        std::string mask = wide_to_utf8(get_window_text_w(e_mask));
        if (mask.empty()) mask = "*";
        hits = search_fn(mask);
        ListView_DeleteAllItems(lv_res);
        for (std::size_t i = 0; i < hits.size(); ++i) {
            const auto& h = hits[i];
            std::wstring name_w = utf8_to_wide(h.name);
            LVITEMW it{};
            it.mask = LVIF_TEXT;
            it.iItem = static_cast<int>(i);
            it.pszText = name_w.data();
            ListView_InsertItem(lv_res, &it);

            std::wstring folder_w = utf8_to_wide(h.folder.empty() ? "(根目錄)" : h.folder);
            ListView_SetItemText(lv_res, static_cast<int>(i), 1, folder_w.data());

            std::wstring size_w = h.is_dir ? L"<資料夾>" : utf8_to_wide(format_human_size(h.size));
            ListView_SetItemText(lv_res, static_cast<int>(i), 2, size_w.data());

            std::wstring type_w = utf8_to_wide(h.type_label);
            ListView_SetItemText(lv_res, static_cast<int>(i), 3, type_w.data());
        }
        ::SetWindowTextW(l_count, (L"找到 " + std::to_wstring(hits.size()) + L" 個符合項目").c_str());
    };

    auto jump_selected = [&](ModalSession& sess) {
        const int sel = ListView_GetNextItem(lv_res, -1, LVNI_SELECTED);
        if (sel >= 0 && static_cast<std::size_t>(sel) < hits.size()) {
            jump_target = hits[static_cast<std::size_t>(sel)].full_path;
            sess.finish(true);
        }
    };

    ModalSession sess{};
    sess.default_id = 602;  // 搜尋按鈕為預設 Enter 鍵

    sess.on_init = [&](HWND) {
        sess.label((L"搜尋範圍：" + scope_label).c_str(), 14, 12, 572, 20, -1, SS_PATHELLIPSIS);
        sess.label(L"檔名樣式：", 14, 40, 74, 20);
        e_mask = sess.edit(L"*", 92, 37, 402, 24, 601);
        ::SendMessageW(e_mask, EM_SETCUEBANNER, TRUE,
                       reinterpret_cast<LPARAM>(L"輸入萬用字元 (*.txt;*.cpp)..."));
        sess.button(L"搜尋", 502, 36, 84, 26, 602, true);

        lv_res = sess.create_ctrl(
            WC_LISTVIEWW, L"",
            WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
            WS_EX_CLIENTEDGE, 14, 72, 572, 240, 603);
        ::SetWindowTheme(lv_res, L"Explorer", nullptr);
        ListView_SetExtendedListViewStyle(lv_res, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

        const wchar_t* cols[] = {L"名稱", L"所在資料夾", L"大小", L"類型"};
        const int widths[] = {170, 210, 90, 90};
        for (int i = 0; i < 4; ++i) {
            LVCOLUMNW c{};
            c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
            c.fmt = (i == 2) ? LVCFMT_RIGHT : LVCFMT_LEFT;
            c.cx = sess.px(widths[i]);
            c.pszText = const_cast<wchar_t*>(cols[i]);
            ListView_InsertColumn(lv_res, i, &c);
        }

        l_count = sess.label(L"", 14, 324, 340, 20);
        sess.button(L"前往選取項目", 390, 320, 108, 28, 604, false);
        sess.button(L"關閉", 506, 320, 80, 28, IDCANCEL, false);
        ::SetFocus(e_mask);
        ::SendMessageW(e_mask, EM_SETSEL, 0, -1);
        run_search();
    };

    sess.on_notify = [&](NMHDR* hdr) {
        if (!hdr || hdr->idFrom != 603) return;
        if (hdr->code == NM_DBLCLK || hdr->code == LVN_ITEMACTIVATE) {
            jump_selected(sess);
        }
    };

    sess.on_command = [&](UINT id, UINT, HWND) -> bool {
        if (id == 602) {
            run_search();
            return true;
        }
        if (id == 604) {
            jump_selected(sess);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, L"尋找檔案", 600, 362, sess)) {
        return std::nullopt;
    }
    return jump_target;
}

// -----------------------------------------------------------------------------
// 6. 壓縮檔資訊
// -----------------------------------------------------------------------------

void show_archive_info_dialog(
    HWND owner,
    HFONT ui_font,
    const ArchiveInfoDialogInput& info) {
    constexpr int kRatioBarId = 701;

    ModalSession sess{};
    sess.default_id = IDOK;

    const bool has_comment = !info.comment.empty();
    const int dlg_h = has_comment ? 390 : 300;

    sess.on_init = [&](HWND) {
        int y = 14;
        auto add_row = [&](const wchar_t* key, const std::wstring& val) {
            sess.label(key, 16, y, 120, 20);
            sess.label(val.c_str(), 140, y, 324, 20, -1, SS_PATHELLIPSIS);
            y += 23;
        };

        add_row(L"壓縮檔名稱：", info.archive_path.filename().wstring());
        add_row(L"完整路徑：", info.archive_path.wstring());
        add_row(L"壓縮檔格式：", utf8_to_wide(info.format_label));
        add_row(L"檔案／資料夾數：",
                std::to_wstring(info.stats.file_count) + L" 個檔案，" +
                    std::to_wstring(info.stats.dir_count) + L" 個資料夾");
        add_row(L"原始大小總計：", utf8_to_wide(format_human_size(info.stats.total_size)));
        add_row(L"壓縮後大小總計：", utf8_to_wide(format_human_size(info.stats.total_packed)));
        add_row(L"實體檔案大小：", utf8_to_wide(format_human_size(info.archive_file_size)));
        add_row(L"加密保護：", info.has_encrypted ? L"是（含加密項目）" : L"否");

        sess.label(L"壓縮率圖示：", 16, y + 4, 120, 20);
        sess.create_ctrl(L"STATIC", L"", SS_OWNERDRAW, 0, 140, y + 2, 324, 24, kRatioBarId);
        y += 34;

        if (has_comment) {
            sess.label(L"壓縮檔註解：", 16, y, 120, 20);
            sess.edit(lf_to_crlf(info.comment).c_str(), 16, y + 22, 448, 66, 702,
                      ES_MULTILINE | ES_READONLY | WS_VSCROLL | ES_AUTOVSCROLL);
            y += 94;
        }

        sess.button(L"確定", 384, y + 6, 80, 28, IDOK, true);
    };

    sess.on_draw_item = [&](DRAWITEMSTRUCT* dis) {
        if (!dis || dis->CtlID != kRatioBarId) return;
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        const int w = rc.right - rc.left;

        HBRUSH bg_brush = ::CreateSolidBrush(RGB(226, 232, 240));
        ::FillRect(hdc, &rc, bg_brush);
        ::DeleteObject(bg_brush);

        double packed_frac = 1.0;
        if (info.stats.total_size > 0) {
            packed_frac = std::clamp(
                static_cast<double>(info.stats.total_packed) / static_cast<double>(info.stats.total_size),
                0.0, 1.0);
        }
        const int packed_w = std::clamp(static_cast<int>(w * packed_frac), 0, w);

        if (packed_w > 0) {
            RECT left_rc{rc.left, rc.top, rc.left + packed_w, rc.bottom};
            HBRUSH blue_brush = ::CreateSolidBrush(RGB(37, 99, 235));
            ::FillRect(hdc, &left_rc, blue_brush);
            ::DeleteObject(blue_brush);
        }
        if (packed_w < w) {
            RECT right_rc{rc.left + packed_w, rc.top, rc.right, rc.bottom};
            HBRUSH green_brush = ::CreateSolidBrush(RGB(16, 185, 129));
            ::FillRect(hdc, &right_rc, green_brush);
            ::DeleteObject(green_brush);
        }

        HPEN border_pen = ::CreatePen(PS_SOLID, 1, RGB(148, 163, 184));
        HGDIOBJ old_pen = ::SelectObject(hdc, border_pen);
        HGDIOBJ old_brush = ::SelectObject(hdc, ::GetStockObject(HOLLOW_BRUSH));
        ::Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
        ::SelectObject(hdc, old_brush);
        ::SelectObject(hdc, old_pen);
        ::DeleteObject(border_pen);

        const int ratio = info.stats.overall_ratio_percent;
        const int saved = std::max(0, 100 - ratio);
        const std::wstring text =
            L"壓縮比 " + std::to_wstring(ratio) + L"%（節省 " + std::to_wstring(saved) + L"%）";
        ::SetBkMode(hdc, TRANSPARENT);
        ::SetTextColor(hdc, RGB(255, 255, 255));
        RECT shadow_rc = rc;
        ::OffsetRect(&shadow_rc, 1, 1);
        ::SetTextColor(hdc, RGB(15, 23, 42));
        ::DrawTextW(hdc, text.c_str(), -1, &shadow_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        ::SetTextColor(hdc, RGB(255, 255, 255));
        ::DrawTextW(hdc, text.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    };

    run_modal_dialog(owner, ui_font, L"壓縮檔資訊", 480, dlg_h, sess);
}

// -----------------------------------------------------------------------------
// 7. 轉換壓縮檔格式
// -----------------------------------------------------------------------------

std::optional<ConvertDialogResult> show_convert_dialog(
    HWND owner,
    HFONT ui_font,
    const ConvertDialogInput& input) {
    HWND c_fmt = nullptr;
    HWND c_lvl = nullptr;
    HWND e_out = nullptr;
    HWND e_src_pw = nullptr;
    HWND e_dst_pw = nullptr;
    HWND cb_show_pw = nullptr;
    wchar_t pw_mask_char = L'*';

    ConvertDialogResult result{};
    result.target_format = input.default_format;
    result.output_path = convert_output(input.source_path, input.default_format);

    ModalSession sess{};
    sess.on_init = [&](HWND) {
        sess.label(L"來源壓縮檔：", 14, 15, 110, 20);
        HWND e_src = sess.edit(input.source_path.wstring().c_str(), 126, 12, 340, 24, 801, ES_READONLY);
        (void)e_src;

        sess.label(L"目標格式：", 14, 49, 110, 20);
        c_fmt = sess.combo(126, 46, 180, 220, 802);
        int fmt_sel = 0;
        for (std::size_t i = 0; i < kSupportedCreateFormats.size(); ++i) {
            const Format f = kSupportedCreateFormats[i];
            ::SendMessageW(c_fmt, CB_ADDSTRING, 0,
                           reinterpret_cast<LPARAM>(format_combo_label(f).c_str()));
            if (f == input.default_format) fmt_sel = static_cast<int>(i);
        }
        ::SendMessageW(c_fmt, CB_SETCURSEL, static_cast<WPARAM>(fmt_sel), 0);

        sess.label(L"壓縮層級：", 14, 83, 110, 20);
        c_lvl = sess.combo(126, 80, 220, 240, 803);
        populate_level_combo(c_lvl, input.default_format);

        sess.label(L"輸出壓縮檔：", 14, 117, 110, 20);
        e_out = sess.edit(result.output_path.wstring().c_str(), 126, 114, 258, 24, 804);
        sess.button(L"瀏覽...", 390, 113, 76, 26, 805);

        sess.label(L"來源密碼（選填）：", 14, 151, 110, 20);
        e_src_pw = sess.edit(utf8_to_wide(input.default_password).c_str(), 126, 148, 220, 24, 806,
                             ES_PASSWORD);
        const LRESULT ch = ::SendMessageW(e_src_pw, EM_GETPASSWORDCHAR, 0, 0);
        if (ch != 0) pw_mask_char = static_cast<wchar_t>(ch);

        sess.label(L"目標密碼（選填）：", 14, 185, 110, 20);
        e_dst_pw = sess.edit(L"", 126, 182, 220, 24, 807, ES_PASSWORD);
        ::EnableWindow(e_dst_pw, supports_password(input.default_format) ? TRUE : FALSE);

        cb_show_pw = sess.checkbox(L"顯示密碼", 356, 165, 110, 22, 808, false);

        sess.button(L"轉換", 298, 224, 80, 28, IDOK, true);
        sess.button(L"取消", 386, 224, 80, 28, IDCANCEL, false);
    };

    auto current_format = [&]() -> Format {
        const LRESULT idx = ::SendMessageW(c_fmt, CB_GETCURSEL, 0, 0);
        if (idx >= 0 && static_cast<std::size_t>(idx) < kSupportedCreateFormats.size()) {
            return kSupportedCreateFormats[static_cast<std::size_t>(idx)];
        }
        return Format::TarZst;
    };

    sess.on_command = [&](UINT id, UINT code, HWND) -> bool {
        if (id == 802 && code == CBN_SELCHANGE) {
            const Format fmt = current_format();
            populate_level_combo(c_lvl, fmt);
            ::EnableWindow(e_dst_pw, supports_password(fmt) ? TRUE : FALSE);
            ::SetWindowTextW(e_out, convert_output(input.source_path, fmt).wstring().c_str());
            return true;
        }
        if (id == 805) {
            const Format fmt = current_format();
            const fs::path cur = utf8_to_path(wide_to_utf8(get_window_text_w(e_out)));
            if (auto chosen = pick_save_archive(sess.hwnd, cur, fmt)) {
                ::SetWindowTextW(e_out, chosen->wstring().c_str());
            }
            return true;
        }
        if (id == 808) {
            const bool show = ::SendMessageW(cb_show_pw, BM_GETCHECK, 0, 0) == BST_CHECKED;
            update_password_mask(e_src_pw, pw_mask_char, show);
            update_password_mask(e_dst_pw, pw_mask_char, show);
            return true;
        }
        if (id == IDOK) {
            const std::wstring out_w = get_window_text_w(e_out);
            if (out_w.empty()) {
                ::MessageBoxW(sess.hwnd, L"請指定目標壓縮檔路徑。", L"轉換壓縮檔格式",
                              MB_OK | MB_ICONWARNING);
                return true;
            }
            result.target_format = current_format();
            result.output_path = utf8_to_path(wide_to_utf8(out_w));
            result.level = selected_level_from_combo(c_lvl, result.target_format);
            const std::string spw = wide_to_utf8(get_window_text_w(e_src_pw));
            if (!spw.empty()) result.src_password = spw;
            if (supports_password(result.target_format)) {
                const std::string dpw = wide_to_utf8(get_window_text_w(e_dst_pw));
                if (!dpw.empty()) result.dst_password = dpw;
            }
            sess.finish(true);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, L"轉換壓縮檔格式", 480, 268, sess)) {
        return std::nullopt;
    }
    return result;
}

// -----------------------------------------------------------------------------
// 8. Archiver 精靈
// -----------------------------------------------------------------------------

std::optional<WizardAction> show_wizard_dialog(
    HWND owner,
    HFONT ui_font,
    WizardAction default_action) {
    HWND r_extract = nullptr;
    HWND r_create = nullptr;
    HWND r_add = nullptr;
    WizardAction chosen = default_action;

    ModalSession sess{};
    sess.on_init = [&](HWND) {
        sess.label(L"歡迎使用 Archiver 精靈。請選擇您要執行的操作：", 16, 16, 388, 22);
        sess.groupbox(L"操作類型", 16, 44, 388, 114);
        r_extract = sess.radio(L"解壓縮現有壓縮檔", 30, 68, 356, 22, 901, true,
                               default_action == WizardAction::ExtractArchive);
        r_create = sess.radio(L"建立新的壓縮檔", 30, 96, 356, 22, 902, false,
                              default_action == WizardAction::CreateArchive);
        r_add = sess.radio(L"加入檔案到現有壓縮檔", 30, 124, 356, 22, 903, false,
                           default_action == WizardAction::AddToExisting);

        sess.button(L"下一步 >", 228, 172, 88, 28, IDOK, true);
        sess.button(L"取消", 324, 172, 80, 28, IDCANCEL, false);
    };

    sess.on_command = [&](UINT id, UINT, HWND) -> bool {
        if (id == IDOK) {
            if (::SendMessageW(r_create, BM_GETCHECK, 0, 0) == BST_CHECKED) {
                chosen = WizardAction::CreateArchive;
            } else if (::SendMessageW(r_add, BM_GETCHECK, 0, 0) == BST_CHECKED) {
                chosen = WizardAction::AddToExisting;
            } else {
                chosen = WizardAction::ExtractArchive;
            }
            sess.finish(true);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, L"Archiver 精靈", 420, 216, sess)) {
        return std::nullopt;
    }
    return chosen;
}

// -----------------------------------------------------------------------------
// 9. 設定
// -----------------------------------------------------------------------------

std::optional<Settings> show_settings_dialog(
    HWND owner,
    HFONT ui_font,
    const Settings& current) {
    HWND c_fmt = nullptr;
    HWND c_ow = nullptr;
    HWND cb_test = nullptr;
    HWND cb_prev = nullptr;
    Settings updated = current;

    ModalSession sess{};
    sess.on_init = [&](HWND) {
        sess.label(L"預設壓縮格式：", 16, 17, 130, 20);
        c_fmt = sess.combo(152, 14, 232, 220, 1001);
        for (const Format f : kSupportedCreateFormats) {
            ::SendMessageW(c_fmt, CB_ADDSTRING, 0,
                           reinterpret_cast<LPARAM>(format_combo_label(f).c_str()));
        }
        ::SendMessageW(c_fmt, CB_SETCURSEL,
                       static_cast<WPARAM>(format_index_clamped(current.last_format)), 0);

        sess.label(L"預設覆蓋模式：", 16, 53, 130, 20);
        c_ow = sess.combo(152, 50, 232, 120, 1002);
        ::SendMessageW(c_ow, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"覆蓋現有檔案"));
        ::SendMessageW(c_ow, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"跳過已存在的檔案"));
        ::SendMessageW(c_ow, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"自動重新命名"));
        int ow_sel = 0;
        if (current.overwrite == Overwrite::Skip) ow_sel = 1;
        else if (current.overwrite == Overwrite::Rename) ow_sel = 2;
        ::SendMessageW(c_ow, CB_SETCURSEL, static_cast<WPARAM>(ow_sel), 0);

        cb_test = sess.checkbox(L"解壓縮後自動測試壓縮檔完整性", 16, 92, 360, 22, 1003,
                                current.test_after);
        cb_prev = sess.checkbox(L"顯示右側檔案預覽／註解窗格", 16, 122, 360, 22, 1004,
                                current.preview_visible);

        sess.button(L"確定", 216, 162, 80, 28, IDOK, true);
        sess.button(L"取消", 304, 162, 80, 28, IDCANCEL, false);
    };

    sess.on_command = [&](UINT id, UINT, HWND) -> bool {
        if (id == IDOK) {
            const LRESULT fsel = ::SendMessageW(c_fmt, CB_GETCURSEL, 0, 0);
            if (fsel >= 0) updated.last_format = format_index_clamped(static_cast<std::size_t>(fsel));

            const LRESULT osel = ::SendMessageW(c_ow, CB_GETCURSEL, 0, 0);
            if (osel == 1) updated.overwrite = Overwrite::Skip;
            else if (osel == 2) updated.overwrite = Overwrite::Rename;
            else updated.overwrite = Overwrite::Replace;

            updated.test_after = (::SendMessageW(cb_test, BM_GETCHECK, 0, 0) == BST_CHECKED);
            updated.preview_visible = (::SendMessageW(cb_prev, BM_GETCHECK, 0, 0) == BST_CHECKED);
            sess.finish(true);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, L"設定", 400, 206, sess)) {
        return std::nullopt;
    }
    return updated;
}

// -----------------------------------------------------------------------------
// 10. 重新命名 / 選擇群組 / 關於 / 我的最愛 / 檢視器 / 快速鍵
// -----------------------------------------------------------------------------

std::optional<std::string> show_text_prompt_dialog(
    HWND owner,
    HFONT ui_font,
    const std::wstring& title,
    const std::wstring& label_text,
    std::string_view initial_text,
    const std::wstring& cue_banner) {
    HWND e_input = nullptr;
    std::string result;

    ModalSession sess{};
    sess.on_init = [&](HWND) {
        sess.label(label_text.c_str(), 16, 14, 348, 20);
        e_input = sess.edit(utf8_to_wide(initial_text).c_str(), 16, 38, 348, 24, 1101);
        if (!cue_banner.empty()) {
            ::SendMessageW(e_input, EM_SETCUEBANNER, TRUE,
                           reinterpret_cast<LPARAM>(cue_banner.c_str()));
        }
        sess.button(L"確定", 196, 76, 80, 28, IDOK, true);
        sess.button(L"取消", 284, 76, 80, 28, IDCANCEL, false);
        ::SetFocus(e_input);
        ::SendMessageW(e_input, EM_SETSEL, 0, -1);
    };

    sess.on_command = [&](UINT id, UINT, HWND) -> bool {
        if (id == IDOK) {
            result = wide_to_utf8(get_window_text_w(e_input));
            sess.finish(true);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, title, 380, 120, sess)) {
        return std::nullopt;
    }
    return result;
}

void show_about_dialog(
    HWND owner,
    HFONT ui_font,
    const archiver::gui::IconPack& pack) {
    constexpr int kIconCtrlId = 1201;
    const UINT dpi = window_dpi(owner);
    const int icon_px = scale_px(64, dpi);
    HFONT title_font = create_ui_font(dpi, true, 3);
    HICON app_hicon = nullptr;

    const std::size_t app_idx = static_cast<std::size_t>(archiver::gui::IconId::App);
    if (app_idx < pack.svgs.size() && !pack.svgs[app_idx].empty()) {
        HBITMAP bmp = archiver::gui::rasterize_svg_to_hbitmap(pack.svgs[app_idx], icon_px, icon_px);
        if (bmp) {
            app_hicon = archiver::gui::hbitmap_to_hicon(bmp, icon_px, icon_px);
            ::DeleteObject(bmp);
        }
    }

    ModalSession sess{};
    sess.default_id = IDOK;

    sess.on_init = [&](HWND) {
        sess.create_ctrl(L"STATIC", L"", SS_OWNERDRAW, 0, 18, 18, 64, 64, kIconCtrlId);
        HWND l_title = sess.label(L"Archiver v" ARCHIVER_VERSION, 98, 18, 300, 28);
        if (title_font) ::SendMessageW(l_title, WM_SETFONT, reinterpret_cast<WPARAM>(title_font), TRUE);

        sess.label(L"跨平台 C++20 高速壓縮檔管理員", 98, 48, 300, 20);
        const std::wstring theme_line =
            L"目前圖示主題：" + utf8_to_wide(pack.name.empty() ? "預設 SVG 圖示包" : pack.name);
        sess.label(theme_line.c_str(), 98, 70, 300, 20);

        sess.label(
            L"支援格式：ZIP（含加密與註解）、TAR、TAR.GZ、TAR.BZ2、TAR.ZST、GZ、BZ2、ZST\r\n"
            L"內建向量 SVG 圖示引擎與多執行緒壓縮／解壓縮管線。",
            18, 98, 384, 48);

        sess.button(L"確定", 322, 158, 80, 28, IDOK, true);
    };

    sess.on_draw_item = [&](DRAWITEMSTRUCT* dis) {
        if (!dis || dis->CtlID != kIconCtrlId) return;
        ::FillRect(dis->hDC, &dis->rcItem, ::GetSysColorBrush(COLOR_BTNFACE));
        if (app_hicon) {
            ::DrawIconEx(dis->hDC, dis->rcItem.left, dis->rcItem.top, app_hicon,
                         dis->rcItem.right - dis->rcItem.left,
                         dis->rcItem.bottom - dis->rcItem.top,
                         0, nullptr, DI_NORMAL);
        }
    };

    sess.on_destroy = [&]() {
        if (app_hicon) ::DestroyIcon(app_hicon);
        if (title_font) ::DeleteObject(title_font);
    };

    run_modal_dialog(owner, ui_font, L"關於 Archiver", 420, 202, sess);
}

std::optional<OrganizeFavoritesResult> show_organize_favorites_dialog(
    HWND owner,
    HFONT ui_font,
    std::vector<fs::path> favorites) {
    HWND lb = nullptr;
    OrganizeFavoritesResult res{};
    res.updated = std::move(favorites);

    auto refresh_lb = [&](int select_idx) {
        ::SendMessageW(lb, LB_RESETCONTENT, 0, 0);
        for (const auto& p : res.updated) {
            ::SendMessageW(lb, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(p.wstring().c_str()));
        }
        if (!res.updated.empty()) {
            const int clamped = std::clamp(select_idx, 0, static_cast<int>(res.updated.size()) - 1);
            ::SendMessageW(lb, LB_SETCURSEL, static_cast<WPARAM>(clamped), 0);
        }
    };

    ModalSession sess{};
    sess.on_init = [&](HWND) {
        sess.label(L"已儲存的我的最愛路徑（雙擊項目可直接開啟）：", 14, 12, 452, 20);
        lb = sess.create_ctrl(
            L"LISTBOX", L"",
            WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL | WS_HSCROLL,
            WS_EX_CLIENTEDGE, 14, 36, 356, 190, 1301);
        refresh_lb(0);

        sess.button(L"開啟", 380, 36, 86, 26, 1302);
        sess.button(L"上移", 380, 68, 86, 26, 1303);
        sess.button(L"下移", 380, 100, 86, 26, 1304);
        sess.button(L"移除", 380, 132, 86, 26, 1305);

        sess.button(L"確定", 298, 240, 80, 28, IDOK, true);
        sess.button(L"取消", 386, 240, 80, 28, IDCANCEL, false);
    };

    sess.on_command = [&](UINT id, UINT code, HWND) -> bool {
        const LRESULT cur = ::SendMessageW(lb, LB_GETCURSEL, 0, 0);
        const int idx = (cur == LB_ERR) ? -1 : static_cast<int>(cur);
        if ((id == 1301 && code == LBN_DBLCLK) || id == 1302) {
            if (idx >= 0 && static_cast<std::size_t>(idx) < res.updated.size()) {
                res.open_target = res.updated[static_cast<std::size_t>(idx)];
                sess.finish(true);
            }
            return true;
        }
        if (id == 1303 && idx > 0) {
            std::swap(res.updated[static_cast<std::size_t>(idx)],
                      res.updated[static_cast<std::size_t>(idx - 1)]);
            refresh_lb(idx - 1);
            return true;
        }
        if (id == 1304 && idx >= 0 && static_cast<std::size_t>(idx + 1) < res.updated.size()) {
            std::swap(res.updated[static_cast<std::size_t>(idx)],
                      res.updated[static_cast<std::size_t>(idx + 1)]);
            refresh_lb(idx + 1);
            return true;
        }
        if (id == 1305 && idx >= 0 && static_cast<std::size_t>(idx) < res.updated.size()) {
            res.updated.erase(res.updated.begin() + idx);
            refresh_lb(idx);
            return true;
        }
        return false;
    };

    if (!run_modal_dialog(owner, ui_font, L"整理我的最愛", 480, 282, sess)) {
        return std::nullopt;
    }
    return res;
}

void show_file_viewer_dialog(
    HWND owner,
    HFONT ui_font,
    HFONT mono_font,
    const std::wstring& title,
    const PreviewContent& preview,
    std::span<const std::uint8_t> raw_bytes) {
    constexpr int kImgCanvasId = 1401;
    std::unique_ptr<Gdiplus::Image> gp_image;
    HICON svg_icon = nullptr;

    if (preview.kind == PreviewKind::Image) {
        if (preview.mime_or_encoding == "image/svg+xml") {
            const UINT dpi = window_dpi(owner);
            const int px = scale_px(512, dpi);
            if (HBITMAP bmp = archiver::gui::rasterize_svg_to_hbitmap(preview.display_text, px, px)) {
                svg_icon = archiver::gui::hbitmap_to_hicon(bmp, px, px);
                ::DeleteObject(bmp);
            }
        } else if (!raw_bytes.empty()) {
            if (IStream* stm = ::SHCreateMemStream(raw_bytes.data(), static_cast<UINT>(raw_bytes.size()))) {
                gp_image.reset(Gdiplus::Image::FromStream(stm));
                stm->Release();
                if (gp_image && gp_image->GetLastStatus() != Gdiplus::Ok) {
                    gp_image.reset();
                }
            }
        }
    }

    ModalSession sess{};
    sess.default_id = IDCANCEL;

    sess.on_init = [&](HWND) {
        std::wstring info = L"格式／編碼：" + utf8_to_wide(preview.mime_or_encoding);
        if (preview.truncated) info += L"（已截斷顯示）";
        sess.label(info.c_str(), 14, 10, 612, 20);

        if (preview.kind == PreviewKind::Image && (gp_image || svg_icon)) {
            sess.create_ctrl(L"STATIC", L"", SS_OWNERDRAW | WS_BORDER, 0, 14, 34, 612, 372,
                             kImgCanvasId);
        } else {
            HWND ed = sess.edit(lf_to_crlf(preview.display_text).c_str(), 14, 34, 612, 372, 1402,
                                ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_HSCROLL |
                                    ES_AUTOVSCROLL | ES_AUTOHSCROLL);
            if (mono_font) {
                ::SendMessageW(ed, WM_SETFONT, reinterpret_cast<WPARAM>(mono_font), TRUE);
            }
        }
        sess.button(L"關閉", 546, 416, 80, 28, IDCANCEL, true);
    };

    sess.on_draw_item = [&](DRAWITEMSTRUCT* dis) {
        if (!dis || dis->CtlID != kImgCanvasId) return;
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        HBRUSH bg = ::CreateSolidBrush(RGB(248, 250, 252));
        ::FillRect(hdc, &rc, bg);
        ::DeleteObject(bg);

        const int cw = std::max(1, static_cast<int>(rc.right - rc.left));
        const int ch = std::max(1, static_cast<int>(rc.bottom - rc.top));

        if (gp_image) {
            const UINT iw = std::max(1U, gp_image->GetWidth());
            const UINT ih = std::max(1U, gp_image->GetHeight());
            const double scale = std::min(static_cast<double>(cw - 16) / iw,
                                          static_cast<double>(ch - 16) / ih);
            const int dw = std::max(1, static_cast<int>(iw * scale));
            const int dh = std::max(1, static_cast<int>(ih * scale));
            const int dx = rc.left + (cw - dw) / 2;
            const int dy = rc.top + (ch - dh) / 2;
            Gdiplus::Graphics g(hdc);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.DrawImage(gp_image.get(), dx, dy, dw, dh);
        } else if (svg_icon) {
            const int side = std::max(16, std::min(cw, ch) - 24);
            const int dx = rc.left + (cw - side) / 2;
            const int dy = rc.top + (ch - side) / 2;
            ::DrawIconEx(hdc, dx, dy, svg_icon, side, side, 0, nullptr, DI_NORMAL);
        }
    };

    sess.on_destroy = [&]() {
        if (svg_icon) ::DestroyIcon(svg_icon);
    };

    run_modal_dialog(owner, ui_font, L"檢視檔案 - " + title, 640, 458, sess);
}

void show_shortcuts_dialog(HWND owner, HFONT ui_font) {
    const wchar_t* kShortcuts =
        L"檔案操作\r\n"
        L"  Ctrl+O        開啟壓縮檔\r\n"
        L"  Ctrl+D        變更磁碟機\r\n"
        L"  Ctrl+P        設定預設密碼\r\n"
        L"  Ctrl+A        全選項目\r\n"
        L"  Ctrl+G        選擇群組（萬用字元）\r\n"
        L"  Alt+F4        結束 Archiver\r\n"
        L"\r\n"
        L"壓縮與解壓縮命令\r\n"
        L"  Alt+A         加入檔案到壓縮檔\r\n"
        L"  Alt+E         解壓縮到指定資料夾\r\n"
        L"  Alt+W         在目前資料夾解壓縮\r\n"
        L"  Alt+T         測試壓縮檔完整性\r\n"
        L"  Alt+V         檢視選取的檔案\r\n"
        L"  Del           從壓縮檔刪除選取項目\r\n"
        L"  F2            重新命名項目\r\n"
        L"  Alt+M         新增／編輯壓縮檔註解\r\n"
        L"  Alt+I         顯示壓縮檔資訊\r\n"
        L"\r\n"
        L"工具與檢視切換\r\n"
        L"  F3            尋找檔案\r\n"
        L"  Alt+Q         轉換壓縮檔格式\r\n"
        L"  Ctrl+B        加入目前項目至我的最愛\r\n"
        L"  Ctrl+S        開啟設定\r\n"
        L"  Ctrl+T        顯示／隱藏資料夾樹狀結構\r\n"
        L"  Ctrl+E        顯示／隱藏預覽／註解窗格\r\n"
        L"  Ctrl+H        切換平面檢視\r\n"
        L"  Backspace     回到上一層目錄\r\n"
        L"  F5            重新整理清單";

    ModalSession sess{};
    sess.default_id = IDOK;
    sess.on_init = [&](HWND) {
        sess.edit(kShortcuts, 14, 14, 432, 310, 1501,
                  ES_MULTILINE | ES_READONLY | WS_VSCROLL | ES_AUTOVSCROLL);
        sess.button(L"確定", 366, 334, 80, 28, IDOK, true);
    };
    run_modal_dialog(owner, ui_font, L"鍵盤快速鍵", 460, 376, sess);
}

}  // namespace archiver::app

#endif  // _WIN32
