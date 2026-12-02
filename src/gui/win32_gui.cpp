#if defined(_WIN32)

#include "app_args.hpp"
#include "archiver/archive_ops.hpp"
#include "archiver/utils.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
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
#include <shellapi.h>
#include <shlobj.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace archiver::app {

namespace {

namespace fs = std::filesystem;

constexpr UINT kIdFileOpen = 1001;
constexpr UINT kIdFileExtract = 1002;
constexpr UINT kIdFileTest = 1003;
constexpr UINT kIdFileReport = 1004;
constexpr UINT kIdFileExit = 1005;
constexpr UINT kIdHelpAbout = 1010;
constexpr UINT kIdListView = 2001;
constexpr UINT kIdPreview = 2002;
constexpr UINT kIdStatusBar = 2003;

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

struct WindowState {
    HWND hwnd{nullptr};
    HWND list_view{nullptr};
    HWND preview{nullptr};
    HWND status_bar{nullptr};
    std::optional<fs::path> current_archive{};
    std::vector<Entry> entries{};
};

void set_status(WindowState& st, const std::wstring& msg) {
    if (st.status_bar) {
        ::SendMessageW(st.status_bar, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(msg.c_str()));
    }
}

void refresh_list(WindowState& st) {
    if (!st.list_view) return;
    ListView_DeleteAllItems(st.list_view);
    for (std::size_t i = 0; i < st.entries.size(); ++i) {
        const auto& e = st.entries[i];
        std::wstring name_w = utf8_to_wide(e.name);
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = name_w.data();
        ListView_InsertItem(st.list_view, &item);

        std::wstring sz_w = e.is_dir ? L"<DIR>" : utf8_to_wide(format_human_size(e.size));
        ListView_SetItemText(st.list_view, static_cast<int>(i), 1, sz_w.data());

        std::wstring pk_w = e.compressed ? utf8_to_wide(format_human_size(*e.compressed)) : L"-";
        ListView_SetItemText(st.list_view, static_cast<int>(i), 2, pk_w.data());

        std::wstring mod_w = utf8_to_wide(e.modified.value_or(""));
        ListView_SetItemText(st.list_view, static_cast<int>(i), 3, mod_w.data());

        std::wstring crc_w;
        if (e.crc32) {
            char buf[12]{};
            std::snprintf(buf, sizeof(buf), "%08X", *e.crc32);
            crc_w = utf8_to_wide(buf);
        }
        ListView_SetItemText(st.list_view, static_cast<int>(i), 4, crc_w.data());
    }
}

void open_archive(WindowState& st, const fs::path& path) {
    try {
        st.entries = list(path);
        st.current_archive = path;
        refresh_list(st);
        const std::wstring title = L"Archiver C++20 - " + utf8_to_wide(path_to_utf8(path.filename()));
        ::SetWindowTextW(st.hwnd, title.c_str());
        set_status(st, L"已載入 " + std::to_wstring(st.entries.size()) + L" 個項目");
        if (st.preview) ::SetWindowTextW(st.preview, L"點選左側項目以預覽內容...");
    } catch (const std::exception& e) {
        ::MessageBoxW(st.hwnd, utf8_to_wide(e.what()).c_str(), L"開啟失敗", MB_OK | MB_ICONERROR);
    }
}

void preview_selected(WindowState& st) {
    if (!st.current_archive || !st.list_view || !st.preview) return;
    const int sel = ListView_GetNextItem(st.list_view, -1, LVNI_SELECTED);
    if (sel < 0 || static_cast<std::size_t>(sel) >= st.entries.size()) return;
    const auto& entry = st.entries[static_cast<std::size_t>(sel)];
    if (entry.is_dir) {
        ::SetWindowTextW(st.preview, L"[資料夾]");
        return;
    }
    try {
        const auto ed = read_entry(*st.current_archive, entry.name, std::nullopt, 64U * 1024U);
        const auto pc = classify_preview(ed.bytes, entry.name, ed.truncated);
        std::wstring text = (pc.kind == PreviewKind::Image)
                                ? (L"[圖片預覽: " + utf8_to_wide(pc.mime_or_encoding) + L"]")
                                : utf8_to_wide(pc.display_text);
        ::SetWindowTextW(st.preview, text.c_str());
    } catch (const std::exception& e) {
        ::SetWindowTextW(st.preview, utf8_to_wide(std::string("預覽失敗: ") + e.what()).c_str());
    }
}

void do_open_dialog(WindowState& st) {
    wchar_t file_buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = st.hwnd;
    ofn.lpstrFilter = L"Archives (*.zip;*.tar;*.gz;*.bz2;*.zst)\0*.zip;*.tar;*.gz;*.tgz;*.bz2;*.zst\0All Files\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (::GetOpenFileNameW(&ofn)) {
        open_archive(st, utf8_to_path(wide_to_utf8(file_buf)));
    }
}

void do_extract_dialog(WindowState& st) {
    if (!st.current_archive) return;
    BROWSEINFOW bi{};
    bi.hwndOwner = st.hwnd;
    bi.lpszTitle = L"選擇解壓縮目的地資料夾";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = ::SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t dir_buf[MAX_PATH]{};
    if (::SHGetPathFromIDListW(pidl, dir_buf)) {
        try {
            const fs::path dst = utf8_to_path(wide_to_utf8(dir_buf));
            extract(*st.current_archive, dst);
            set_status(st, L"解壓縮完成 -> " + std::wstring(dir_buf));
        } catch (const std::exception& e) {
            ::MessageBoxW(st.hwnd, utf8_to_wide(e.what()).c_str(), L"解壓縮失敗", MB_OK | MB_ICONERROR);
        }
    }
    ::CoTaskMemFree(pidl);
}

void layout_children(WindowState& st, int width, int height) {
    if (!st.status_bar || !st.list_view || !st.preview) return;
    ::SendMessageW(st.status_bar, WM_SIZE, 0, 0);
    RECT sb_rc{};
    ::GetWindowRect(st.status_bar, &sb_rc);
    const int sb_h = sb_rc.bottom - sb_rc.top;
    const int body_h = std::max(0, height - sb_h);
    const int list_w = (width * 65) / 100;
    ::MoveWindow(st.list_view, 0, 0, list_w, body_h, TRUE);
    ::MoveWindow(st.preview, list_w, 0, std::max(0, width - list_w), body_h, TRUE);
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<WindowState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = static_cast<WindowState*>(cs->lpCreateParams);
            st->hwnd = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            ::DragAcceptFiles(hwnd, TRUE);

            st->list_view = ::CreateWindowExW(
                WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SINGLESEL,
                0, 0, 600, 500, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdListView)),
                cs->hInstance, nullptr);
            ListView_SetExtendedListViewStyle(st->list_view,
                                              LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

            const wchar_t* cols[] = {L"名稱", L"大小", L"壓縮後", L"修改時間", L"CRC32"};
            const int widths[] = {280, 95, 95, 130, 85};
            for (int i = 0; i < 5; ++i) {
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_WIDTH;
                col.cx = widths[i];
                col.pszText = const_cast<wchar_t*>(cols[i]);
                ListView_InsertColumn(st->list_view, i, &col);
            }

            st->preview = ::CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", L"拖放壓縮檔到此視窗，或按 Ctrl+O 開啟。",
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY |
                    ES_AUTOVSCROLL | ES_AUTOHSCROLL,
                600, 0, 360, 500, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdPreview)),
                cs->hInstance, nullptr);

            st->status_bar = ::CreateWindowExW(
                0, STATUSCLASSNAMEW, L"就緒",
                WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
                0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdStatusBar)),
                cs->hInstance, nullptr);
            return 0;
        }
        case WM_SIZE:
            if (st) layout_children(*st, LOWORD(lp), HIWORD(lp));
            return 0;
        case WM_DROPFILES:
            if (st) {
                auto hdrop = reinterpret_cast<HDROP>(wp);
                wchar_t path_buf[MAX_PATH]{};
                if (::DragQueryFileW(hdrop, 0, path_buf, MAX_PATH) > 0) {
                    open_archive(*st, utf8_to_path(wide_to_utf8(path_buf)));
                }
                ::DragFinish(hdrop);
            }
            return 0;
        case WM_NOTIFY:
            if (st) {
                auto* hdr = reinterpret_cast<NMHDR*>(lp);
                if (hdr && hdr->idFrom == kIdListView && hdr->code == LVN_ITEMCHANGED) {
                    preview_selected(*st);
                }
            }
            return 0;
        case WM_COMMAND:
            if (!st) break;
            switch (LOWORD(wp)) {
                case kIdFileOpen:
                    do_open_dialog(*st);
                    return 0;
                case kIdFileExtract:
                    do_extract_dialog(*st);
                    return 0;
                case kIdFileTest:
                    if (st->current_archive) {
                        try {
                            const auto n = test(*st->current_archive);
                            ::MessageBoxW(hwnd,
                                          (L"測試通過，共驗證 " + std::to_wstring(n) + L" 個檔案。").c_str(),
                                          L"完整性檢查", MB_OK | MB_ICONINFORMATION);
                        } catch (const std::exception& e) {
                            ::MessageBoxW(hwnd, utf8_to_wide(e.what()).c_str(), L"測試失敗",
                                          MB_OK | MB_ICONERROR);
                        }
                    }
                    return 0;
                case kIdFileReport:
                    if (st->current_archive) {
                        const auto fmt = detect_format(*st->current_archive);
                        const std::string rep = generate_report(
                            *st->current_archive, fmt ? label(*fmt) : "Archive", st->entries,
                            ReportFormat::Text);
                        if (st->preview) ::SetWindowTextW(st->preview, utf8_to_wide(rep).c_str());
                    }
                    return 0;
                case kIdFileExit:
                    ::PostQuitMessage(0);
                    return 0;
                case kIdHelpAbout:
                    ::MessageBoxW(hwnd,
                                  L"Archiver C++20 v1.0.0\n跨平台原生 C++20 壓縮檔管理工具",
                                  L"關於 Archiver", MB_OK | MB_ICONINFORMATION);
                    return 0;
            }
            break;
        case WM_DESTROY:
            ::PostQuitMessage(0);
            return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int run_win32_gui(const std::optional<fs::path>& initial_archive) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES};
    ::InitCommonControlsEx(&icc);

    const HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"ArchiverCppMainWindow";
    ::RegisterClassExW(&wc);

    HMENU menu = ::CreateMenu();
    HMENU file_menu = ::CreatePopupMenu();
    ::AppendMenuW(file_menu, MF_STRING, kIdFileOpen, L"開啟壓縮檔(&O)...\tCtrl+O");
    ::AppendMenuW(file_menu, MF_STRING, kIdFileExtract, L"解壓縮到(&E)...");
    ::AppendMenuW(file_menu, MF_STRING, kIdFileTest, L"測試壓縮檔(&T)");
    ::AppendMenuW(file_menu, MF_STRING, kIdFileReport, L"產生報告(&G)");
    ::AppendMenuW(file_menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(file_menu, MF_STRING, kIdFileExit, L"結束(&X)");
    ::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(file_menu), L"檔案(&F)");

    HMENU help_menu = ::CreatePopupMenu();
    ::AppendMenuW(help_menu, MF_STRING, kIdHelpAbout, L"關於(&A)...");
    ::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(help_menu), L"說明(&H)");

    WindowState state{};
    HWND hwnd = ::CreateWindowExW(
        0, wc.lpszClassName, L"Archiver C++20", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1080, 680, nullptr, menu, hinst, &state);
    if (!hwnd) return 1;

    ::ShowWindow(hwnd, SW_SHOW);
    ::UpdateWindow(hwnd);
    if (initial_archive && fs::is_regular_file(*initial_archive)) {
        open_archive(state, *initial_archive);
    }

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

}  // namespace archiver::app

#endif  // _WIN32
