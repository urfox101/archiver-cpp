#pragma once

#ifdef _WIN32

#include "icon_pack.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>

#include <string_view>

namespace archiver::gui {

/// Move-only RAII container owning Win32 HIMAGELIST and HICON handles for the GUI.
struct IconImageSet {
    HIMAGELIST toolbar_large{nullptr};
    HIMAGELIST toolbar_small{nullptr};
    HIMAGELIST list_small{nullptr};
    HICON app_icon_large{nullptr};
    HICON app_icon_small{nullptr};

    IconImageSet() noexcept = default;
    ~IconImageSet() noexcept { destroy(); }

    IconImageSet(const IconImageSet&) = delete;
    IconImageSet& operator=(const IconImageSet&) = delete;

    IconImageSet(IconImageSet&& other) noexcept;
    IconImageSet& operator=(IconImageSet&& other) noexcept;

    void destroy() noexcept;
};

/// Rasterizes an SVG document into a top-down 32bpp premultiplied ARGB DIB section HBITMAP.
/// Primary path uses Direct2D 1.3 (ID2D1DeviceContext5) + WIC via dynamically loaded d2d1.dll;
/// fallback path uses a high-quality anti-aliased GDI+ SVG vector parser/rasterizer.
[[nodiscard]] HBITMAP rasterize_svg_to_hbitmap(std::string_view svg_text, int width, int height);

/// Converts a 32bpp HBITMAP into an alpha-aware HICON of size width x height.
[[nodiscard]] HICON hbitmap_to_hicon(HBITMAP bmp, int width, int height);

/// Builds toolbar (large & small) and file-list/tree ImageLists (ILC_COLOR32, all 23 icons
/// indexed by static_cast<int>(IconId)) plus app HICONs, preferring PNG where present.
[[nodiscard]] IconImageSet build_icon_image_set(
    const IconPack& pack,
    int large_px,
    int small_tb_px,
    int list_px);

}  // namespace archiver::gui

#endif  // _WIN32
