#ifdef _WIN32

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000003
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <commctrl.h>
#include <d2d1_3.h>
#include <gdiplus.h>
#include <objbase.h>
#include <shlwapi.h>
#include <wincodec.h>

#include "svg_renderer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace archiver::gui {

namespace {

// Explicit COM GUIDs for MinGW GCC safety without __uuidof or -luuid dependencies.
constexpr GUID kClsidWicImagingFactory = {
    0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
constexpr GUID kIidIWicImagingFactory = {
    0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
constexpr GUID kGuidWicPixelFormat32bppPBGRA = {
    0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x10}};
constexpr GUID kIidID2D1Factory = {
    0x06152247, 0x6f50, 0x465a, {0x92, 0x45, 0x11, 0x8b, 0xfd, 0x3b, 0x60, 0x07}};
constexpr GUID kIidID2D1DeviceContext5 = {
    0x7836d248, 0x68cc, 0x4df6, {0xb9, 0xe8, 0xde, 0x99, 0x1b, 0xf6, 0x2e, 0xb7}};

template <typename T>
class ComPtr {
public:
    ComPtr() noexcept = default;
    ~ComPtr() noexcept { reset(); }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    void reset(T* p = nullptr) noexcept {
        if (ptr_) ptr_->Release();
        ptr_ = p;
    }

    [[nodiscard]] T* get() const noexcept { return ptr_; }
    [[nodiscard]] T** put() noexcept {
        reset();
        return &ptr_;
    }
    [[nodiscard]] void** put_void() noexcept {
        reset();
        return reinterpret_cast<void**>(&ptr_);
    }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    T* ptr_{nullptr};
};

class ComInitGuard {
public:
    ComInitGuard() noexcept {
        const HRESULT hr =
            ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (hr == S_OK || hr == S_FALSE) {
            should_uninit_ = true;
        }
        // RPC_E_CHANGED_MODE means COM is already initialized on this thread (MTA); leave intact.
    }
    ~ComInitGuard() noexcept {
        if (should_uninit_) {
            ::CoUninitialize();
        }
    }
    ComInitGuard(const ComInitGuard&) = delete;
    ComInitGuard& operator=(const ComInitGuard&) = delete;

private:
    bool should_uninit_{false};
};

class GdiplusGuard {
public:
    GdiplusGuard() noexcept {
        Gdiplus::GdiplusStartupInput input{};
        ok_ = (Gdiplus::GdiplusStartup(&token_, &input, nullptr) == Gdiplus::Ok);
    }
    ~GdiplusGuard() noexcept {
        if (ok_) {
            Gdiplus::GdiplusShutdown(token_);
        }
    }
    GdiplusGuard(const GdiplusGuard&) = delete;
    GdiplusGuard& operator=(const GdiplusGuard&) = delete;

    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    ULONG_PTR token_{0};
    bool ok_{false};
};

[[nodiscard]] ComPtr<IWICImagingFactory> create_wic_factory() noexcept {
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(::CoCreateInstance(kClsidWicImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  kIidIWicImagingFactory, factory.put_void()))) {
        return {};
    }
    return factory;
}

using D2D1CreateFactoryFn = HRESULT(WINAPI*)(
    D2D1_FACTORY_TYPE,
    REFIID,
    const D2D1_FACTORY_OPTIONS*,
    void**);

[[nodiscard]] D2D1CreateFactoryFn load_d2d1_create_factory() noexcept {
    static const D2D1CreateFactoryFn fn = []() noexcept -> D2D1CreateFactoryFn {
        HMODULE mod = ::LoadLibraryW(L"d2d1.dll");
        if (!mod) return nullptr;
        const FARPROC sym = ::GetProcAddress(mod, "D2D1CreateFactory");
        if (!sym) return nullptr;
        return std::bit_cast<D2D1CreateFactoryFn>(sym);
    }();
    return fn;
}

[[nodiscard]] HBITMAP create_top_down_argb_dib(int width, int height, void** out_bits) noexcept {
    if (width <= 0 || height <= 0) return nullptr;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen_dc = ::GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP hbm = ::CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screen_dc) ::ReleaseDC(nullptr, screen_dc);
    if (!hbm || !bits) {
        if (hbm) ::DeleteObject(hbm);
        return nullptr;
    }
    std::memset(bits, 0, static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U);
    if (out_bits) *out_bits = bits;
    return hbm;
}

[[nodiscard]] ComPtr<IWICBitmap> decode_png_icon(
    IWICImagingFactory& factory,
    std::string_view png) noexcept {
    if (!validate_png_icon(png)) return {};
    ComPtr<IStream> stream;
    stream.reset(::SHCreateMemStream(reinterpret_cast<const BYTE*>(png.data()),
                                     static_cast<UINT>(png.size())));
    if (!stream) return {};

    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(factory.CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad,
                                               decoder.put())) ||
        FAILED(decoder->GetFrame(0, frame.put()))) {
        return {};
    }
    UINT width = 0;
    UINT height = 0;
    if (FAILED(frame->GetSize(&width, &height)) || width == 0 || width > kMaxPngIconSide ||
        width != height) {
        return {};
    }
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory.CreateFormatConverter(converter.put())) ||
        FAILED(converter->Initialize(frame.get(), kGuidWicPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return {};
    }
    ComPtr<IWICBitmap> bitmap;
    if (FAILED(factory.CreateBitmapFromSource(converter.get(), WICBitmapCacheOnLoad, bitmap.put()))) {
        return {};
    }
    return bitmap;
}

[[nodiscard]] HBITMAP scale_png_icon(
    IWICImagingFactory& factory,
    IWICBitmap& bitmap,
    int size) noexcept {
    const UINT side = static_cast<UINT>(size);
    UINT width = 0;
    UINT height = 0;
    if (FAILED(bitmap.GetSize(&width, &height))) return nullptr;

    IWICBitmapSource* source = &bitmap;
    ComPtr<IWICBitmapScaler> scaler;
    if (width != side || height != side) {
        if (FAILED(factory.CreateBitmapScaler(scaler.put())) ||
            FAILED(scaler->Initialize(&bitmap, side, side, WICBitmapInterpolationModeFant))) {
            return nullptr;
        }
        source = scaler.get();
    }
    void* pixels = nullptr;
    HBITMAP dib = create_top_down_argb_dib(size, size, &pixels);
    if (!dib) return nullptr;
    const UINT stride = side * 4;
    if (FAILED(source->CopyPixels(nullptr, stride, stride * side, static_cast<BYTE*>(pixels)))) {
        ::DeleteObject(dib);
        return nullptr;
    }
    return dib;
}

// -----------------------------------------------------------------------------
// Primary Path: Direct2D 1.3 (ID2D1DeviceContext5) + WIC SVG rasterizer
// -----------------------------------------------------------------------------
[[nodiscard]] HBITMAP rasterize_svg_d2d(std::string_view svg_text, int width, int height) noexcept {
    if (width <= 0 || height <= 0 || svg_text.empty() ||
        svg_text.size() > static_cast<std::size_t>(std::numeric_limits<UINT>::max())) {
        return nullptr;
    }

    const D2D1CreateFactoryFn d2d_create_factory = load_d2d1_create_factory();
    if (!d2d_create_factory) return nullptr;

    ComInitGuard com_guard;

    const auto wic_factory = create_wic_factory();
    if (!wic_factory) return nullptr;

    ComPtr<IWICBitmap> wic_bitmap;
    if (FAILED(wic_factory->CreateBitmap(static_cast<UINT>(width), static_cast<UINT>(height),
                                         kGuidWicPixelFormat32bppPBGRA, WICBitmapCacheOnLoad,
                                         wic_bitmap.put())) ||
        !wic_bitmap) {
        return nullptr;
    }

    ComPtr<ID2D1Factory> d2d_factory;
    if (FAILED(d2d_create_factory(D2D1_FACTORY_TYPE_SINGLE_THREADED, kIidID2D1Factory, nullptr,
                                  d2d_factory.put_void())) ||
        !d2d_factory) {
        return nullptr;
    }

    D2D1_RENDER_TARGET_PROPERTIES rt_props{};
    rt_props.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
    rt_props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rt_props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    rt_props.dpiX = 96.0f;
    rt_props.dpiY = 96.0f;
    rt_props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
    rt_props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;

    ComPtr<ID2D1RenderTarget> render_target;
    if (FAILED(d2d_factory->CreateWicBitmapRenderTarget(wic_bitmap.get(), &rt_props,
                                                        render_target.put())) ||
        !render_target) {
        return nullptr;
    }

    ComPtr<ID2D1DeviceContext5> dc5;
    if (FAILED(render_target->QueryInterface(kIidID2D1DeviceContext5, dc5.put_void())) || !dc5) {
        return nullptr;
    }

    ComPtr<IStream> stream;
    stream.reset(::SHCreateMemStream(reinterpret_cast<const BYTE*>(svg_text.data()),
                                     static_cast<UINT>(svg_text.size())));
    if (!stream) return nullptr;

    D2D1_SIZE_F viewport{static_cast<FLOAT>(width), static_cast<FLOAT>(height)};
    ComPtr<ID2D1SvgDocument> svg_doc;
    if (FAILED(dc5->CreateSvgDocument(stream.get(), viewport, svg_doc.put())) || !svg_doc) {
        return nullptr;
    }

    D2D1_MATRIX_3X2_F transform{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    ComPtr<ID2D1SvgElement> root;
    svg_doc->GetRoot(root.put());
    if (root) {
        const bool has_viewbox = root->IsAttributeSpecified(L"viewBox") != FALSE;
        if (has_viewbox) {
            if (root->IsAttributeSpecified(L"width") != FALSE) {
                (void)root->RemoveAttribute(L"width");
            }
            if (root->IsAttributeSpecified(L"height") != FALSE) {
                (void)root->RemoveAttribute(L"height");
            }
            (void)svg_doc->SetViewportSize(viewport);
        } else {
            D2D1_SVG_LENGTH w_len{};
            D2D1_SVG_LENGTH h_len{};
            if (SUCCEEDED(root->GetAttributeValue(L"width", &w_len)) &&
                SUCCEEDED(root->GetAttributeValue(L"height", &h_len)) &&
                w_len.units == D2D1_SVG_LENGTH_UNITS_NUMBER &&
                h_len.units == D2D1_SVG_LENGTH_UNITS_NUMBER &&
                w_len.value > 0.0f && h_len.value > 0.0f) {
                (void)svg_doc->SetViewportSize(D2D1_SIZE_F{w_len.value, h_len.value});
                transform._11 = static_cast<FLOAT>(width) / w_len.value;
                transform._22 = static_cast<FLOAT>(height) / h_len.value;
            }
        }
    }

    dc5->BeginDraw();
    dc5->Clear(D2D1_COLOR_F{0.0f, 0.0f, 0.0f, 0.0f});
    dc5->SetTransform(transform);
    dc5->DrawSvgDocument(svg_doc.get());
    if (FAILED(dc5->EndDraw())) {
        return nullptr;
    }

    void* bits = nullptr;
    HBITMAP hbm = create_top_down_argb_dib(width, height, &bits);
    if (!hbm) return nullptr;

    const UINT stride = static_cast<UINT>(width) * 4U;
    const UINT buffer_size = stride * static_cast<UINT>(height);
    if (FAILED(wic_bitmap->CopyPixels(nullptr, stride, buffer_size, static_cast<BYTE*>(bits)))) {
        ::DeleteObject(hbm);
        return nullptr;
    }
    return hbm;
}

// -----------------------------------------------------------------------------
// Fallback Path: High-Quality GDI+ Anti-Aliased SVG Vector Parser/Rasterizer
// -----------------------------------------------------------------------------

constexpr float kPi = 3.14159265358979323846f;

[[nodiscard]] std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        const auto u = static_cast<unsigned char>(ch);
        out.push_back((u >= 'A' && u <= 'Z') ? static_cast<char>(u - 'A' + 'a') : ch);
    }
    return out;
}

[[nodiscard]] std::string_view trim_ws(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

[[nodiscard]] std::string decode_xml_entities(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.substr(i).starts_with("&lt;")) {
                out.push_back('<');
                i += 3;
                continue;
            }
            if (s.substr(i).starts_with("&gt;")) {
                out.push_back('>');
                i += 3;
                continue;
            }
            if (s.substr(i).starts_with("&amp;")) {
                out.push_back('&');
                i += 4;
                continue;
            }
            if (s.substr(i).starts_with("&quot;")) {
                out.push_back('"');
                i += 5;
                continue;
            }
            if (s.substr(i).starts_with("&apos;")) {
                out.push_back('\'');
                i += 5;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

struct XmlNode {
    std::string tag{};
    std::unordered_map<std::string, std::string> attrs{};
    std::vector<XmlNode> children{};
};

[[nodiscard]] std::optional<XmlNode> parse_svg_xml(std::string_view src) {
    if (src.size() >= 3 && static_cast<unsigned char>(src[0]) == 0xEF &&
        static_cast<unsigned char>(src[1]) == 0xBB && static_cast<unsigned char>(src[2]) == 0xBF) {
        src.remove_prefix(3);
    }

    std::vector<XmlNode> stack;
    std::optional<XmlNode> root;
    std::size_t pos = 0;

    while (pos < src.size()) {
        const std::size_t lt = src.find('<', pos);
        if (lt == std::string_view::npos) break;
        pos = lt;

        if (src.substr(pos, 4) == "<!--") {
            const std::size_t end = src.find("-->", pos + 4);
            if (end == std::string_view::npos) return std::nullopt;
            pos = end + 3;
            continue;
        }
        if (src.substr(pos, 2) == "<?") {
            const std::size_t end = src.find("?>", pos + 2);
            if (end == std::string_view::npos) return std::nullopt;
            pos = end + 2;
            continue;
        }
        if (src.substr(pos, 9) == "<![CDATA[") {
            const std::size_t end = src.find("]]>", pos + 9);
            if (end == std::string_view::npos) return std::nullopt;
            pos = end + 3;
            continue;
        }
        if (src.substr(pos, 2) == "<!") {
            const std::size_t end = src.find('>', pos + 2);
            if (end == std::string_view::npos) return std::nullopt;
            pos = end + 1;
            continue;
        }

        if (pos + 1 < src.size() && src[pos + 1] == '/') {
            const std::size_t gt = src.find('>', pos + 2);
            if (gt == std::string_view::npos) return std::nullopt;
            pos = gt + 1;
            if (!stack.empty()) {
                XmlNode finished = std::move(stack.back());
                stack.pop_back();
                if (stack.empty()) {
                    root = std::move(finished);
                } else {
                    stack.back().children.push_back(std::move(finished));
                }
            }
            continue;
        }

        ++pos;  // skip '<'
        const std::size_t tag_start = pos;
        while (pos < src.size() && !std::isspace(static_cast<unsigned char>(src[pos])) &&
               src[pos] != '>' && src[pos] != '/') {
            ++pos;
        }
        if (pos == tag_start) return std::nullopt;

        XmlNode node{};
        node.tag = to_lower_ascii(src.substr(tag_start, pos - tag_start));

        bool self_closing = false;
        while (pos < src.size()) {
            while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) {
                ++pos;
            }
            if (pos >= src.size()) return std::nullopt;
            if (src[pos] == '/') {
                self_closing = true;
                ++pos;
                if (pos < src.size() && src[pos] == '>') {
                    ++pos;
                    break;
                }
                return std::nullopt;
            }
            if (src[pos] == '>') {
                ++pos;
                break;
            }

            const std::size_t k_start = pos;
            while (pos < src.size() && !std::isspace(static_cast<unsigned char>(src[pos])) &&
                   src[pos] != '=' && src[pos] != '>' && src[pos] != '/') {
                ++pos;
            }
            std::string key = to_lower_ascii(src.substr(k_start, pos - k_start));
            while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) {
                ++pos;
            }
            std::string value;
            if (pos < src.size() && src[pos] == '=') {
                ++pos;
                while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) {
                    ++pos;
                }
                if (pos < src.size() && (src[pos] == '"' || src[pos] == '\'')) {
                    const char quote = src[pos++];
                    const std::size_t v_start = pos;
                    while (pos < src.size() && src[pos] != quote) {
                        ++pos;
                    }
                    value = decode_xml_entities(src.substr(v_start, pos - v_start));
                    if (pos < src.size()) ++pos;
                }
            }
            if (!key.empty()) {
                node.attrs[std::move(key)] = std::move(value);
            }
        }

        if (self_closing) {
            if (stack.empty()) {
                root = std::move(node);
            } else {
                stack.back().children.push_back(std::move(node));
            }
        } else {
            stack.push_back(std::move(node));
        }
    }

    while (!stack.empty()) {
        XmlNode finished = std::move(stack.back());
        stack.pop_back();
        if (stack.empty()) {
            root = std::move(finished);
        } else {
            stack.back().children.push_back(std::move(finished));
        }
    }
    return root;
}

[[nodiscard]] std::optional<float> parse_float_sv(std::string_view s) noexcept {
    s = trim_ws(s);
    if (s.empty()) return std::nullopt;
    std::string buf(s);
    char* end = nullptr;
    const float val = std::strtof(buf.c_str(), &end);
    if (end == buf.c_str() || !std::isfinite(val)) return std::nullopt;
    return val;
}

[[nodiscard]] std::optional<float> parse_length_or_pct(
    std::string_view s,
    float pct_ref,
    bool* is_pct = nullptr) noexcept {
    s = trim_ws(s);
    if (s.empty()) return std::nullopt;
    if (s.back() == '%') {
        if (is_pct) *is_pct = true;
        s.remove_suffix(1);
        if (const auto v = parse_float_sv(s)) {
            return (*v / 100.0f) * pct_ref;
        }
        return std::nullopt;
    }
    if (is_pct) *is_pct = false;
    if (s.ends_with("px")) s.remove_suffix(2);
    return parse_float_sv(s);
}

[[nodiscard]] std::vector<float> parse_number_list(std::string_view s) {
    std::vector<float> nums;
    const char* p = s.data();
    const char* const end = s.data() + s.size();
    while (p < end) {
        while (p < end &&
               (std::isspace(static_cast<unsigned char>(*p)) || *p == ',')) {
            ++p;
        }
        if (p >= end) break;
        char* next = nullptr;
        const float v = std::strtof(p, &next);
        if (next == p) {
            ++p;
            continue;
        }
        if (std::isfinite(v)) nums.push_back(v);
        p = next;
    }
    return nums;
}

[[nodiscard]] int hex_digit(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

struct RgbaColor {
    std::uint8_t r{0};
    std::uint8_t g{0};
    std::uint8_t b{0};
    std::uint8_t a{255};
};

[[nodiscard]] std::optional<RgbaColor> parse_svg_color(std::string_view raw) {
    const std::string lower = to_lower_ascii(trim_ws(raw));
    if (lower.empty() || lower == "none") return std::nullopt;
    if (lower == "transparent") return RgbaColor{0, 0, 0, 0};

    if (lower.front() == '#') {
        const std::string_view hex = std::string_view(lower).substr(1);
        if (hex.size() == 3 || hex.size() == 4) {
            const int r = hex_digit(hex[0]);
            const int g = hex_digit(hex[1]);
            const int b = hex_digit(hex[2]);
            const int a = (hex.size() == 4) ? hex_digit(hex[3]) : 15;
            if (r < 0 || g < 0 || b < 0 || a < 0) return std::nullopt;
            return RgbaColor{
                static_cast<std::uint8_t>(r * 17),
                static_cast<std::uint8_t>(g * 17),
                static_cast<std::uint8_t>(b * 17),
                static_cast<std::uint8_t>(a * 17),
            };
        }
        if (hex.size() == 6 || hex.size() == 8) {
            auto byte_at = [&](std::size_t off) -> int {
                const int hi = hex_digit(hex[off]);
                const int lo = hex_digit(hex[off + 1]);
                return (hi < 0 || lo < 0) ? -1 : ((hi << 4) | lo);
            };
            const int r = byte_at(0);
            const int g = byte_at(2);
            const int b = byte_at(4);
            const int a = (hex.size() == 8) ? byte_at(6) : 255;
            if (r < 0 || g < 0 || b < 0 || a < 0) return std::nullopt;
            return RgbaColor{
                static_cast<std::uint8_t>(r),
                static_cast<std::uint8_t>(g),
                static_cast<std::uint8_t>(b),
                static_cast<std::uint8_t>(a),
            };
        }
        return std::nullopt;
    }

    if (lower.starts_with("rgb(") || lower.starts_with("rgba(")) {
        const std::size_t open = lower.find('(');
        const std::size_t close = lower.rfind(')');
        if (open == std::string::npos || close == std::string::npos || close <= open) {
            return std::nullopt;
        }
        const auto vals = parse_number_list(
            std::string_view(lower).substr(open + 1, close - open - 1));
        if (vals.size() >= 3) {
            auto clamp_byte = [](float v) -> std::uint8_t {
                return static_cast<std::uint8_t>(std::clamp(std::lround(v), 0L, 255L));
            };
            const std::uint8_t a = (vals.size() >= 4)
                                       ? clamp_byte(vals[3] <= 1.0f ? vals[3] * 255.0f : vals[3])
                                       : 255;
            return RgbaColor{clamp_byte(vals[0]), clamp_byte(vals[1]), clamp_byte(vals[2]), a};
        }
        return std::nullopt;
    }

    struct NamedColor {
        std::string_view name;
        RgbaColor color;
    };
    static constexpr std::array<NamedColor, 26> kNamed = {{
        {"black",   {0, 0, 0, 255}},
        {"white",   {255, 255, 255, 255}},
        {"red",     {255, 0, 0, 255}},
        {"green",   {0, 128, 0, 255}},
        {"blue",    {0, 0, 255, 255}},
        {"yellow",  {255, 255, 0, 255}},
        {"orange",  {255, 165, 0, 255}},
        {"purple",  {128, 0, 128, 255}},
        {"gray",    {128, 128, 128, 255}},
        {"grey",    {128, 128, 128, 255}},
        {"silver",  {192, 192, 192, 255}},
        {"navy",    {0, 0, 128, 255}},
        {"teal",    {0, 128, 128, 255}},
        {"aqua",    {0, 255, 255, 255}},
        {"cyan",    {0, 255, 255, 255}},
        {"magenta", {255, 0, 255, 255}},
        {"fuchsia", {255, 0, 255, 255}},
        {"lime",    {0, 255, 0, 255}},
        {"maroon",  {128, 0, 0, 255}},
        {"olive",   {128, 128, 0, 255}},
        {"gold",    {255, 215, 0, 255}},
        {"crimson", {220, 20, 60, 255}},
        {"indigo",  {75, 0, 130, 255}},
        {"violet",  {238, 130, 238, 255}},
        {"pink",    {255, 192, 203, 255}},
        {"brown",   {165, 42, 42, 255}},
    }};
    for (const auto& entry : kNamed) {
        if (entry.name == lower) return entry.color;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> extract_url_id(std::string_view val) {
    val = trim_ws(val);
    if (!val.starts_with("url(")) return std::nullopt;
    const std::size_t hash = val.find('#', 4);
    const std::size_t close = val.rfind(')');
    if (hash == std::string_view::npos || close == std::string_view::npos || close <= hash + 1) {
        return std::nullopt;
    }
    return std::string(trim_ws(val.substr(hash + 1, close - hash - 1)));
}

void apply_svg_transform(Gdiplus::Matrix& target, std::string_view expr) {
    std::size_t pos = 0;
    while (pos < expr.size()) {
        while (pos < expr.size() &&
               (std::isspace(static_cast<unsigned char>(expr[pos])) || expr[pos] == ',')) {
            ++pos;
        }
        if (pos >= expr.size()) break;
        const std::size_t lp = expr.find('(', pos);
        if (lp == std::string_view::npos) break;
        const std::size_t rp = expr.find(')', lp + 1);
        if (rp == std::string_view::npos) break;

        const std::string op = to_lower_ascii(trim_ws(expr.substr(pos, lp - pos)));
        const auto args = parse_number_list(expr.substr(lp + 1, rp - lp - 1));
        pos = rp + 1;

        Gdiplus::Matrix m;
        if (op == "translate" && !args.empty()) {
            const float tx = args[0];
            const float ty = (args.size() >= 2) ? args[1] : 0.0f;
            m.Translate(tx, ty);
        } else if (op == "scale" && !args.empty()) {
            const float sx = args[0];
            const float sy = (args.size() >= 2) ? args[1] : sx;
            m.Scale(sx, sy);
        } else if (op == "rotate" && !args.empty()) {
            const float deg = args[0];
            if (args.size() >= 3) {
                m.RotateAt(deg, Gdiplus::PointF(args[1], args[2]));
            } else {
                m.Rotate(deg);
            }
        } else if (op == "skewx" && !args.empty()) {
            m.Shear(std::tan(args[0] * kPi / 180.0f), 0.0f);
        } else if (op == "skewy" && !args.empty()) {
            m.Shear(0.0f, std::tan(args[0] * kPi / 180.0f));
        } else if (op == "matrix" && args.size() >= 6) {
            m.SetElements(args[0], args[1], args[2], args[3], args[4], args[5]);
        } else {
            continue;
        }
        target.Multiply(&m, Gdiplus::MatrixOrderPrepend);
    }
}

struct GradientStop {
    float offset{0.0f};
    RgbaColor color{0, 0, 0, 255};
    float opacity{1.0f};
};

struct LinearGradientDef {
    std::string id{};
    std::string href{};
    float x1{0.0f};
    float y1{0.0f};
    float x2{1.0f};
    float y2{0.0f};
    bool object_bounding_box{true};
    std::string transform{};
    std::vector<GradientStop> stops{};
};

void parse_inline_style(
    std::string_view style_str,
    std::unordered_map<std::string, std::string>& out) {
    std::size_t pos = 0;
    while (pos < style_str.size()) {
        const std::size_t semi = style_str.find(';', pos);
        const std::string_view decl =
            (semi == std::string_view::npos) ? style_str.substr(pos)
                                             : style_str.substr(pos, semi - pos);
        const std::size_t colon = decl.find(':');
        if (colon != std::string_view::npos) {
            std::string k = to_lower_ascii(trim_ws(decl.substr(0, colon)));
            std::string v = std::string(trim_ws(decl.substr(colon + 1)));
            if (!k.empty()) out[std::move(k)] = std::move(v);
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
}

[[nodiscard]] std::unordered_map<std::string, std::string> merged_attrs(const XmlNode& node) {
    std::unordered_map<std::string, std::string> merged = node.attrs;
    if (const auto it = node.attrs.find("style"); it != node.attrs.end()) {
        parse_inline_style(it->second, merged);
    }
    return merged;
}

void collect_gradients(
    const XmlNode& node,
    std::unordered_map<std::string, LinearGradientDef>& grads) {
    if (node.tag == "lineargradient") {
        if (const auto it_id = node.attrs.find("id");
            it_id != node.attrs.end() && !it_id->second.empty()) {
            LinearGradientDef def{};
            def.id = it_id->second;
            if (const auto it = node.attrs.find("gradientunits"); it != node.attrs.end()) {
                def.object_bounding_box = (to_lower_ascii(it->second) != "userspaceonuse");
            }
            const float ref_len = def.object_bounding_box ? 1.0f : 100.0f;
            if (const auto it = node.attrs.find("x1"); it != node.attrs.end()) {
                bool is_pct = false;
                if (const auto v = parse_length_or_pct(it->second, ref_len, &is_pct)) {
                    def.x1 = (def.object_bounding_box && !is_pct && *v > 1.0f) ? (*v / 100.0f) : *v;
                }
            }
            if (const auto it = node.attrs.find("y1"); it != node.attrs.end()) {
                bool is_pct = false;
                if (const auto v = parse_length_or_pct(it->second, ref_len, &is_pct)) {
                    def.y1 = (def.object_bounding_box && !is_pct && *v > 1.0f) ? (*v / 100.0f) : *v;
                }
            }
            if (const auto it = node.attrs.find("x2"); it != node.attrs.end()) {
                bool is_pct = false;
                if (const auto v = parse_length_or_pct(it->second, ref_len, &is_pct)) {
                    def.x2 = (def.object_bounding_box && !is_pct && *v > 1.0f) ? (*v / 100.0f) : *v;
                }
            }
            if (const auto it = node.attrs.find("y2"); it != node.attrs.end()) {
                bool is_pct = false;
                if (const auto v = parse_length_or_pct(it->second, ref_len, &is_pct)) {
                    def.y2 = (def.object_bounding_box && !is_pct && *v > 1.0f) ? (*v / 100.0f) : *v;
                }
            }
            if (const auto it = node.attrs.find("gradienttransform"); it != node.attrs.end()) {
                def.transform = it->second;
            }
            for (const char* hk : {"href", "xlink:href"}) {
                if (const auto it = node.attrs.find(hk);
                    it != node.attrs.end() && it->second.starts_with("#")) {
                    def.href = it->second.substr(1);
                }
            }
            for (const auto& child : node.children) {
                if (child.tag != "stop") continue;
                const auto cattrs = merged_attrs(child);
                GradientStop st{};
                if (const auto it = cattrs.find("offset"); it != cattrs.end()) {
                    if (const auto off = parse_length_or_pct(it->second, 1.0f)) {
                        st.offset = std::clamp(*off, 0.0f, 1.0f);
                    }
                }
                if (const auto it = cattrs.find("stop-color"); it != cattrs.end()) {
                    if (const auto c = parse_svg_color(it->second)) st.color = *c;
                }
                if (const auto it = cattrs.find("stop-opacity"); it != cattrs.end()) {
                    if (const auto op = parse_float_sv(it->second)) {
                        st.opacity = std::clamp(*op, 0.0f, 1.0f);
                    }
                }
                def.stops.push_back(st);
            }
            std::sort(def.stops.begin(), def.stops.end(),
                      [](const GradientStop& a, const GradientStop& b) {
                          return a.offset < b.offset;
                      });
            grads[def.id] = std::move(def);
        }
    }
    for (const auto& child : node.children) {
        collect_gradients(child, grads);
    }
}

class PathDataReader {
public:
    explicit PathDataReader(std::string_view d) noexcept : d_(d) {}

    [[nodiscard]] bool read_command(char& cmd) noexcept {
        skip_sep();
        if (pos_ >= d_.size()) return false;
        const char c = d_[pos_];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            cmd = c;
            ++pos_;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool has_number() const noexcept {
        std::size_t p = pos_;
        while (p < d_.size() && (std::isspace(static_cast<unsigned char>(d_[p])) || d_[p] == ',')) {
            ++p;
        }
        if (p >= d_.size()) return false;
        const char c = d_[p];
        return (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
    }

    [[nodiscard]] bool read_number(float& out) noexcept {
        skip_sep();
        if (pos_ >= d_.size()) return false;
        const std::size_t start = pos_;
        if (d_[pos_] == '+' || d_[pos_] == '-') ++pos_;
        bool seen_digit = false;
        while (pos_ < d_.size() && d_[pos_] >= '0' && d_[pos_] <= '9') {
            seen_digit = true;
            ++pos_;
        }
        if (pos_ < d_.size() && d_[pos_] == '.') {
            ++pos_;
            while (pos_ < d_.size() && d_[pos_] >= '0' && d_[pos_] <= '9') {
                seen_digit = true;
                ++pos_;
            }
        }
        if (!seen_digit) {
            pos_ = start;
            return false;
        }
        if (pos_ < d_.size() && (d_[pos_] == 'e' || d_[pos_] == 'E')) {
            const std::size_t exp_pos = pos_;
            ++pos_;
            if (pos_ < d_.size() && (d_[pos_] == '+' || d_[pos_] == '-')) ++pos_;
            std::size_t exp_digits = 0;
            while (pos_ < d_.size() && d_[pos_] >= '0' && d_[pos_] <= '9') {
                ++pos_;
                ++exp_digits;
            }
            if (exp_digits == 0) pos_ = exp_pos;
        }
        std::string tmp(d_.substr(start, pos_ - start));
        char* end = nullptr;
        const float val = std::strtof(tmp.c_str(), &end);
        if (end == tmp.c_str() || !std::isfinite(val)) return false;
        out = val;
        return true;
    }

    [[nodiscard]] bool read_flag(bool& out) noexcept {
        skip_sep();
        if (pos_ >= d_.size()) return false;
        if (d_[pos_] == '0') {
            out = false;
            ++pos_;
            return true;
        }
        if (d_[pos_] == '1') {
            out = true;
            ++pos_;
            return true;
        }
        return false;
    }

private:
    void skip_sep() noexcept {
        while (pos_ < d_.size() &&
               (std::isspace(static_cast<unsigned char>(d_[pos_])) || d_[pos_] == ',')) {
            ++pos_;
        }
    }

    std::string_view d_;
    std::size_t pos_{0};
};

// Converts an SVG elliptical arc (x0, y0) -> (x1, y1) to cubic Bezier segments per SVG F.6.5/6.6.
void add_svg_arc_to_path(
    Gdiplus::GraphicsPath& path,
    float x0,
    float y0,
    float rx,
    float ry,
    float phi_deg,
    bool large_arc,
    bool sweep,
    float x1,
    float y1) {
    if (std::fabs(x1 - x0) < 1e-6f && std::fabs(y1 - y0) < 1e-6f) return;
    if (rx == 0.0f || ry == 0.0f) {
        path.AddLine(x0, y0, x1, y1);
        return;
    }

    rx = std::fabs(rx);
    ry = std::fabs(ry);
    const float phi = phi_deg * kPi / 180.0f;
    const float cos_phi = std::cos(phi);
    const float sin_phi = std::sin(phi);

    const float dx2 = (x0 - x1) * 0.5f;
    const float dy2 = (y0 - y1) * 0.5f;
    const float x1p = cos_phi * dx2 + sin_phi * dy2;
    const float y1p = -sin_phi * dx2 + cos_phi * dy2;

    float rx_sq = rx * rx;
    float ry_sq = ry * ry;
    const float x1p_sq = x1p * x1p;
    const float y1p_sq = y1p * y1p;

    const float lambda = x1p_sq / rx_sq + y1p_sq / ry_sq;
    if (lambda > 1.0f) {
        const float s = std::sqrt(lambda);
        rx *= s;
        ry *= s;
        rx_sq = rx * rx;
        ry_sq = ry * ry;
    }

    const float denom = rx_sq * y1p_sq + ry_sq * x1p_sq;
    float factor = 0.0f;
    if (denom > 1e-12f) {
        const float num = std::max(0.0f, rx_sq * ry_sq - denom);
        factor = std::sqrt(num / denom);
        if (large_arc == sweep) factor = -factor;
    }

    const float cxp = factor * (rx * y1p) / ry;
    const float cyp = factor * (-ry * x1p) / rx;
    const float cx = cos_phi * cxp - sin_phi * cyp + (x0 + x1) * 0.5f;
    const float cy = sin_phi * cxp + cos_phi * cyp + (y0 + y1) * 0.5f;

    auto vec_angle = [](float ux, float uy, float vx, float vy) -> float {
        const float dot = ux * vx + uy * vy;
        const float len = std::sqrt((ux * ux + uy * uy) * (vx * vx + vy * vy));
        if (len < 1e-12f) return 0.0f;
        const float cos_a = std::clamp(dot / len, -1.0f, 1.0f);
        float ang = std::acos(cos_a);
        if (ux * vy - uy * vx < 0.0f) ang = -ang;
        return ang;
    };

    const float ux = (x1p - cxp) / rx;
    const float uy = (y1p - cyp) / ry;
    const float vx = (-x1p - cxp) / rx;
    const float vy = (-y1p - cyp) / ry;

    const float theta1 = vec_angle(1.0f, 0.0f, ux, uy);
    float dtheta = vec_angle(ux, uy, vx, vy);
    if (!sweep && dtheta > 0.0f) dtheta -= 2.0f * kPi;
    if (sweep && dtheta < 0.0f) dtheta += 2.0f * kPi;

    const int segs = std::max(1, static_cast<int>(std::ceil(std::fabs(dtheta) / (kPi * 0.5f))));
    const float delta = dtheta / static_cast<float>(segs);

    auto map_pt = [&](float px, float py) -> Gdiplus::PointF {
        return Gdiplus::PointF(
            cx + cos_phi * (rx * px) - sin_phi * (ry * py),
            cy + sin_phi * (rx * px) + cos_phi * (ry * py));
    };

    for (int i = 0; i < segs; ++i) {
        const float t1 = theta1 + static_cast<float>(i) * delta;
        const float t2 = t1 + delta;
        const float alpha = (4.0f / 3.0f) * std::tan((t2 - t1) * 0.25f);

        const float cos1 = std::cos(t1);
        const float sin1 = std::sin(t1);
        const float cos2 = std::cos(t2);
        const float sin2 = std::sin(t2);

        const Gdiplus::PointF p0 = map_pt(cos1, sin1);
        const Gdiplus::PointF p1 = map_pt(cos1 - alpha * sin1, sin1 + alpha * cos1);
        const Gdiplus::PointF p2 = map_pt(cos2 + alpha * sin2, sin2 - alpha * cos2);
        const Gdiplus::PointF p3 = map_pt(cos2, sin2);
        path.AddBezier(p0, p1, p2, p3);
    }
}

void build_path_from_d(std::string_view d, Gdiplus::GraphicsPath& path) {
    PathDataReader reader(d);
    float cur_x = 0.0f;
    float cur_y = 0.0f;
    float start_x = 0.0f;
    float start_y = 0.0f;
    float last_c_x = 0.0f;
    float last_c_y = 0.0f;
    float last_q_x = 0.0f;
    float last_q_y = 0.0f;
    char prev_cmd = '\0';
    char cmd = '\0';

    while (true) {
        if (reader.read_command(cmd)) {
            if (cmd == 'Z' || cmd == 'z') {
                path.CloseFigure();
                cur_x = start_x;
                cur_y = start_y;
                prev_cmd = cmd;
                continue;
            }
        } else if (prev_cmd != '\0' && reader.has_number()) {
            if (prev_cmd == 'M') cmd = 'L';
            else if (prev_cmd == 'm') cmd = 'l';
            else cmd = prev_cmd;
        } else {
            break;
        }

        const bool rel = (cmd >= 'a' && cmd <= 'z');
        const char uc = static_cast<char>(std::toupper(static_cast<unsigned char>(cmd)));

        if (uc == 'M') {
            float x = 0.0f, y = 0.0f;
            if (!reader.read_number(x) || !reader.read_number(y)) break;
            if (rel && prev_cmd != '\0') {
                x += cur_x;
                y += cur_y;
            }
            path.StartFigure();
            cur_x = start_x = x;
            cur_y = start_y = y;
            prev_cmd = cmd;
        } else if (uc == 'L') {
            float x = 0.0f, y = 0.0f;
            if (!reader.read_number(x) || !reader.read_number(y)) break;
            if (rel) {
                x += cur_x;
                y += cur_y;
            }
            path.AddLine(cur_x, cur_y, x, y);
            cur_x = x;
            cur_y = y;
            prev_cmd = cmd;
        } else if (uc == 'H') {
            float x = 0.0f;
            if (!reader.read_number(x)) break;
            if (rel) x += cur_x;
            path.AddLine(cur_x, cur_y, x, cur_y);
            cur_x = x;
            prev_cmd = cmd;
        } else if (uc == 'V') {
            float y = 0.0f;
            if (!reader.read_number(y)) break;
            if (rel) y += cur_y;
            path.AddLine(cur_x, cur_y, cur_x, y);
            cur_y = y;
            prev_cmd = cmd;
        } else if (uc == 'C') {
            float x1 = 0, y1 = 0, x2 = 0, y2 = 0, x = 0, y = 0;
            if (!reader.read_number(x1) || !reader.read_number(y1) ||
                !reader.read_number(x2) || !reader.read_number(y2) ||
                !reader.read_number(x) || !reader.read_number(y)) {
                break;
            }
            if (rel) {
                x1 += cur_x;
                y1 += cur_y;
                x2 += cur_x;
                y2 += cur_y;
                x += cur_x;
                y += cur_y;
            }
            path.AddBezier(cur_x, cur_y, x1, y1, x2, y2, x, y);
            last_c_x = x2;
            last_c_y = y2;
            cur_x = x;
            cur_y = y;
            prev_cmd = cmd;
        } else if (uc == 'S') {
            float x2 = 0, y2 = 0, x = 0, y = 0;
            if (!reader.read_number(x2) || !reader.read_number(y2) ||
                !reader.read_number(x) || !reader.read_number(y)) {
                break;
            }
            if (rel) {
                x2 += cur_x;
                y2 += cur_y;
                x += cur_x;
                y += cur_y;
            }
            const char pu = static_cast<char>(std::toupper(static_cast<unsigned char>(prev_cmd)));
            const float x1 = (pu == 'C' || pu == 'S') ? (2.0f * cur_x - last_c_x) : cur_x;
            const float y1 = (pu == 'C' || pu == 'S') ? (2.0f * cur_y - last_c_y) : cur_y;
            path.AddBezier(cur_x, cur_y, x1, y1, x2, y2, x, y);
            last_c_x = x2;
            last_c_y = y2;
            cur_x = x;
            cur_y = y;
            prev_cmd = cmd;
        } else if (uc == 'Q') {
            float qx = 0, qy = 0, x = 0, y = 0;
            if (!reader.read_number(qx) || !reader.read_number(qy) ||
                !reader.read_number(x) || !reader.read_number(y)) {
                break;
            }
            if (rel) {
                qx += cur_x;
                qy += cur_y;
                x += cur_x;
                y += cur_y;
            }
            const float c1x = cur_x + (2.0f / 3.0f) * (qx - cur_x);
            const float c1y = cur_y + (2.0f / 3.0f) * (qy - cur_y);
            const float c2x = x + (2.0f / 3.0f) * (qx - x);
            const float c2y = y + (2.0f / 3.0f) * (qy - y);
            path.AddBezier(cur_x, cur_y, c1x, c1y, c2x, c2y, x, y);
            last_q_x = qx;
            last_q_y = qy;
            cur_x = x;
            cur_y = y;
            prev_cmd = cmd;
        } else if (uc == 'T') {
            float x = 0, y = 0;
            if (!reader.read_number(x) || !reader.read_number(y)) break;
            if (rel) {
                x += cur_x;
                y += cur_y;
            }
            const char pu = static_cast<char>(std::toupper(static_cast<unsigned char>(prev_cmd)));
            const float qx = (pu == 'Q' || pu == 'T') ? (2.0f * cur_x - last_q_x) : cur_x;
            const float qy = (pu == 'Q' || pu == 'T') ? (2.0f * cur_y - last_q_y) : cur_y;
            const float c1x = cur_x + (2.0f / 3.0f) * (qx - cur_x);
            const float c1y = cur_y + (2.0f / 3.0f) * (qy - cur_y);
            const float c2x = x + (2.0f / 3.0f) * (qx - x);
            const float c2y = y + (2.0f / 3.0f) * (qy - y);
            path.AddBezier(cur_x, cur_y, c1x, c1y, c2x, c2y, x, y);
            last_q_x = qx;
            last_q_y = qy;
            cur_x = x;
            cur_y = y;
            prev_cmd = cmd;
        } else if (uc == 'A') {
            float rx = 0, ry = 0, xrot = 0, x = 0, y = 0;
            bool large_arc = false, sweep = false;
            if (!reader.read_number(rx) || !reader.read_number(ry) ||
                !reader.read_number(xrot) || !reader.read_flag(large_arc) ||
                !reader.read_flag(sweep) || !reader.read_number(x) ||
                !reader.read_number(y)) {
                break;
            }
            if (rel) {
                x += cur_x;
                y += cur_y;
            }
            add_svg_arc_to_path(path, cur_x, cur_y, rx, ry, xrot, large_arc, sweep, x, y);
            cur_x = x;
            cur_y = y;
            prev_cmd = cmd;
        } else {
            break;
        }
    }
}

struct SvgStyle {
    bool fill_none{false};
    RgbaColor fill_color{0, 0, 0, 255};
    std::string fill_url{};

    bool stroke_none{true};
    RgbaColor stroke_color{0, 0, 0, 255};
    std::string stroke_url{};

    float stroke_width{1.0f};
    Gdiplus::LineCap line_cap{Gdiplus::LineCapFlat};
    Gdiplus::LineJoin line_join{Gdiplus::LineJoinMiter};
    Gdiplus::FillMode fill_mode{Gdiplus::FillModeWinding};
    float fill_opacity{1.0f};
    float stroke_opacity{1.0f};
    float group_opacity{1.0f};
    bool visible{true};
};

[[nodiscard]] SvgStyle derive_style(
    const SvgStyle& parent,
    const std::unordered_map<std::string, std::string>& attrs) {
    SvgStyle st = parent;
    if (const auto it = attrs.find("display");
        it != attrs.end() && to_lower_ascii(trim_ws(it->second)) == "none") {
        st.visible = false;
    }
    if (const auto it = attrs.find("visibility");
        it != attrs.end() && to_lower_ascii(trim_ws(it->second)) == "hidden") {
        st.visible = false;
    }
    if (const auto it = attrs.find("opacity"); it != attrs.end()) {
        if (const auto op = parse_float_sv(it->second)) {
            st.group_opacity = std::clamp(st.group_opacity * (*op), 0.0f, 1.0f);
        }
    }
    if (const auto it = attrs.find("fill-opacity"); it != attrs.end()) {
        if (const auto op = parse_float_sv(it->second)) {
            st.fill_opacity = std::clamp(*op, 0.0f, 1.0f);
        }
    }
    if (const auto it = attrs.find("stroke-opacity"); it != attrs.end()) {
        if (const auto op = parse_float_sv(it->second)) {
            st.stroke_opacity = std::clamp(*op, 0.0f, 1.0f);
        }
    }
    if (const auto it = attrs.find("fill"); it != attrs.end()) {
        const std::string val = to_lower_ascii(trim_ws(it->second));
        if (val == "none") {
            st.fill_none = true;
            st.fill_url.clear();
        } else if (const auto id = extract_url_id(it->second)) {
            st.fill_none = false;
            st.fill_url = *id;
        } else if (const auto col = parse_svg_color(it->second)) {
            st.fill_none = false;
            st.fill_url.clear();
            st.fill_color = *col;
        }
    }
    if (const auto it = attrs.find("stroke"); it != attrs.end()) {
        const std::string val = to_lower_ascii(trim_ws(it->second));
        if (val == "none") {
            st.stroke_none = true;
            st.stroke_url.clear();
        } else if (const auto id = extract_url_id(it->second)) {
            st.stroke_none = false;
            st.stroke_url = *id;
        } else if (const auto col = parse_svg_color(it->second)) {
            st.stroke_none = false;
            st.stroke_url.clear();
            st.stroke_color = *col;
        }
    }
    if (const auto it = attrs.find("stroke-width"); it != attrs.end()) {
        if (const auto w = parse_length_or_pct(it->second, 1.0f)) {
            st.stroke_width = std::max(0.0f, *w);
        }
    }
    if (const auto it = attrs.find("stroke-linecap"); it != attrs.end()) {
        const std::string v = to_lower_ascii(trim_ws(it->second));
        if (v == "round") st.line_cap = Gdiplus::LineCapRound;
        else if (v == "square") st.line_cap = Gdiplus::LineCapSquare;
        else st.line_cap = Gdiplus::LineCapFlat;
    }
    if (const auto it = attrs.find("stroke-linejoin"); it != attrs.end()) {
        const std::string v = to_lower_ascii(trim_ws(it->second));
        if (v == "round") st.line_join = Gdiplus::LineJoinRound;
        else if (v == "bevel") st.line_join = Gdiplus::LineJoinBevel;
        else st.line_join = Gdiplus::LineJoinMiter;
    }
    if (const auto it = attrs.find("fill-rule"); it != attrs.end()) {
        const std::string v = to_lower_ascii(trim_ws(it->second));
        st.fill_mode = (v == "evenodd") ? Gdiplus::FillModeAlternate : Gdiplus::FillModeWinding;
    }
    return st;
}

[[nodiscard]] Gdiplus::Color make_gdip_color(RgbaColor c, float opacity) noexcept {
    const float a = (static_cast<float>(c.a) / 255.0f) * std::clamp(opacity, 0.0f, 1.0f);
    const auto ab = static_cast<BYTE>(std::clamp(std::lround(a * 255.0f), 0L, 255L));
    return Gdiplus::Color(ab, c.r, c.g, c.b);
}

[[nodiscard]] std::unique_ptr<Gdiplus::Brush> create_paint_brush(
    const std::string& url_id,
    RgbaColor solid_color,
    float opacity,
    const Gdiplus::GraphicsPath& path,
    const std::unordered_map<std::string, LinearGradientDef>& grads) {
    if (url_id.empty()) {
        return std::make_unique<Gdiplus::SolidBrush>(make_gdip_color(solid_color, opacity));
    }

    auto it = grads.find(url_id);
    if (it == grads.end()) {
        return std::make_unique<Gdiplus::SolidBrush>(make_gdip_color(solid_color, opacity));
    }
    const LinearGradientDef* grad = &it->second;
    const std::vector<GradientStop>* stops = &grad->stops;
    if (stops->empty() && !grad->href.empty()) {
        if (const auto hit = grads.find(grad->href); hit != grads.end()) {
            stops = &hit->second.stops;
        }
    }
    if (stops->empty()) {
        return std::make_unique<Gdiplus::SolidBrush>(make_gdip_color(solid_color, opacity));
    }
    if (stops->size() == 1) {
        const auto& s = (*stops)[0];
        return std::make_unique<Gdiplus::SolidBrush>(make_gdip_color(s.color, opacity * s.opacity));
    }

    Gdiplus::PointF p1(grad->x1, grad->y1);
    Gdiplus::PointF p2(grad->x2, grad->y2);
    if (grad->object_bounding_box) {
        Gdiplus::RectF bounds{};
        path.GetBounds(&bounds);
        p1.X = bounds.X + grad->x1 * bounds.Width;
        p1.Y = bounds.Y + grad->y1 * bounds.Height;
        p2.X = bounds.X + grad->x2 * bounds.Width;
        p2.Y = bounds.Y + grad->y2 * bounds.Height;
    }

    const float dx = p2.X - p1.X;
    const float dy = p2.Y - p1.Y;
    if (dx * dx + dy * dy < 1e-6f) {
        const auto& last = stops->back();
        return std::make_unique<Gdiplus::SolidBrush>(
            make_gdip_color(last.color, opacity * last.opacity));
    }

    std::vector<Gdiplus::Color> colors;
    std::vector<Gdiplus::REAL> positions;
    colors.reserve(stops->size() + 2);
    positions.reserve(stops->size() + 2);

    if (stops->front().offset > 0.0f) {
        colors.push_back(make_gdip_color(stops->front().color, opacity * stops->front().opacity));
        positions.push_back(0.0f);
    }
    for (const auto& s : *stops) {
        colors.push_back(make_gdip_color(s.color, opacity * s.opacity));
        positions.push_back(s.offset);
    }
    if (stops->back().offset < 1.0f) {
        colors.push_back(make_gdip_color(stops->back().color, opacity * stops->back().opacity));
        positions.push_back(1.0f);
    }

    auto brush = std::make_unique<Gdiplus::LinearGradientBrush>(
        p1, p2, colors.front(), colors.back());
    if (brush->GetLastStatus() != Gdiplus::Ok) {
        return std::make_unique<Gdiplus::SolidBrush>(
            make_gdip_color(stops->front().color, opacity * stops->front().opacity));
    }
    brush->SetWrapMode(Gdiplus::WrapModeTileFlipXY);
    brush->SetInterpolationColors(colors.data(), positions.data(), static_cast<INT>(colors.size()));
    if (!grad->transform.empty()) {
        Gdiplus::Matrix gm;
        apply_svg_transform(gm, grad->transform);
        brush->SetTransform(&gm);
    }
    return brush;
}

void build_shape_path(
    const XmlNode& node,
    const std::unordered_map<std::string, std::string>& attrs,
    Gdiplus::GraphicsPath& path) {
    auto attr_f = [&](const char* k, float def = 0.0f) -> float {
        if (const auto it = attrs.find(k); it != attrs.end()) {
            if (const auto v = parse_length_or_pct(it->second, 100.0f)) return *v;
        }
        return def;
    };

    if (node.tag == "path") {
        if (const auto it = attrs.find("d"); it != attrs.end()) {
            build_path_from_d(it->second, path);
        }
    } else if (node.tag == "rect") {
        const float x = attr_f("x");
        const float y = attr_f("y");
        const float w = attr_f("width");
        const float h = attr_f("height");
        if (w <= 0.0f || h <= 0.0f) return;

        const bool has_rx = attrs.find("rx") != attrs.end();
        const bool has_ry = attrs.find("ry") != attrs.end();
        float rx = has_rx ? std::max(0.0f, attr_f("rx")) : 0.0f;
        float ry = has_ry ? std::max(0.0f, attr_f("ry")) : 0.0f;
        if (has_rx && !has_ry) ry = rx;
        if (has_ry && !has_rx) rx = ry;
        rx = std::min(rx, w * 0.5f);
        ry = std::min(ry, h * 0.5f);

        if (rx <= 0.0f || ry <= 0.0f) {
            path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        } else {
            const float dx = rx * 2.0f;
            const float dy = ry * 2.0f;
            path.StartFigure();
            path.AddArc(x + w - dx, y, dx, dy, 270.0f, 90.0f);
            path.AddArc(x + w - dx, y + h - dy, dx, dy, 0.0f, 90.0f);
            path.AddArc(x, y + h - dy, dx, dy, 90.0f, 90.0f);
            path.AddArc(x, y, dx, dy, 180.0f, 90.0f);
            path.CloseFigure();
        }
    } else if (node.tag == "circle") {
        const float cx = attr_f("cx");
        const float cy = attr_f("cy");
        const float r = attr_f("r");
        if (r > 0.0f) {
            path.AddEllipse(cx - r, cy - r, r * 2.0f, r * 2.0f);
        }
    } else if (node.tag == "ellipse") {
        const float cx = attr_f("cx");
        const float cy = attr_f("cy");
        const float rx = attr_f("rx");
        const float ry = attr_f("ry");
        if (rx > 0.0f && ry > 0.0f) {
            path.AddEllipse(cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
        }
    } else if (node.tag == "line") {
        const float x1 = attr_f("x1");
        const float y1 = attr_f("y1");
        const float x2 = attr_f("x2");
        const float y2 = attr_f("y2");
        path.AddLine(x1, y1, x2, y2);
    } else if (node.tag == "polygon" || node.tag == "polyline") {
        if (const auto it = attrs.find("points"); it != attrs.end()) {
            const auto nums = parse_number_list(it->second);
            if (nums.size() >= 4) {
                std::vector<Gdiplus::PointF> pts;
                pts.reserve(nums.size() / 2);
                for (std::size_t i = 0; i + 1 < nums.size(); i += 2) {
                    pts.emplace_back(nums[i], nums[i + 1]);
                }
                if (node.tag == "polygon") {
                    path.AddPolygon(pts.data(), static_cast<INT>(pts.size()));
                } else {
                    path.AddLines(pts.data(), static_cast<INT>(pts.size()));
                }
            }
        }
    }
}

void render_svg_node_gdip(
    Gdiplus::Graphics& g,
    const XmlNode& node,
    const SvgStyle& parent_style,
    const Gdiplus::Matrix& parent_xform,
    const std::unordered_map<std::string, LinearGradientDef>& grads) {
    if (node.tag == "defs" || node.tag == "lineargradient" || node.tag == "radialgradient" ||
        node.tag == "stop" || node.tag == "title" || node.tag == "desc" ||
        node.tag == "metadata") {
        return;
    }

    const auto attrs = merged_attrs(node);
    const SvgStyle style = derive_style(parent_style, attrs);
    if (!style.visible) return;

    Gdiplus::Matrix local_xform;
    Gdiplus::REAL elems[6]{};
    parent_xform.GetElements(elems);
    local_xform.SetElements(elems[0], elems[1], elems[2], elems[3], elems[4], elems[5]);
    if (const auto it = attrs.find("transform"); it != attrs.end()) {
        apply_svg_transform(local_xform, it->second);
    }

    if (node.tag == "svg" || node.tag == "g") {
        for (const auto& child : node.children) {
            render_svg_node_gdip(g, child, style, local_xform, grads);
        }
        return;
    }

    Gdiplus::GraphicsPath path(style.fill_mode);
    build_shape_path(node, attrs, path);
    if (path.GetPointCount() <= 0) return;

    g.SetTransform(&local_xform);

    if (!style.fill_none && node.tag != "line" && node.tag != "polyline") {
        const float eff_fill_op = style.fill_opacity * style.group_opacity;
        if (eff_fill_op > 0.0f) {
            auto brush = create_paint_brush(
                style.fill_url, style.fill_color, eff_fill_op, path, grads);
            g.FillPath(brush.get(), &path);
        }
    }

    if (!style.stroke_none && style.stroke_width > 0.0f) {
        const float eff_stroke_op = style.stroke_opacity * style.group_opacity;
        if (eff_stroke_op > 0.0f) {
            auto brush = create_paint_brush(
                style.stroke_url, style.stroke_color, eff_stroke_op, path, grads);
            Gdiplus::Pen pen(brush.get(), style.stroke_width);
            pen.SetLineCap(style.line_cap, style.line_cap, Gdiplus::DashCapFlat);
            pen.SetLineJoin(style.line_join);
            g.DrawPath(&pen, &path);
        }
    }
}

[[nodiscard]] HBITMAP rasterize_svg_gdiplus(std::string_view svg_text, int width, int height) {
    if (width <= 0 || height <= 0 || svg_text.empty()) return nullptr;
    const auto root = parse_svg_xml(svg_text);
    if (!root || root->tag != "svg") return nullptr;

    GdiplusGuard gdip;
    if (!gdip.ok()) return nullptr;

    std::unordered_map<std::string, LinearGradientDef> grads;
    collect_gradients(*root, grads);

    float vb_x = 0.0f;
    float vb_y = 0.0f;
    float vb_w = 48.0f;
    float vb_h = 48.0f;
    if (const auto it = root->attrs.find("viewbox"); it != root->attrs.end()) {
        const auto nums = parse_number_list(it->second);
        if (nums.size() >= 4 && nums[2] > 0.0f && nums[3] > 0.0f) {
            vb_x = nums[0];
            vb_y = nums[1];
            vb_w = nums[2];
            vb_h = nums[3];
        }
    } else {
        if (const auto it = root->attrs.find("width"); it != root->attrs.end()) {
            if (const auto w = parse_length_or_pct(it->second, static_cast<float>(width));
                w && *w > 0.0f) {
                vb_w = *w;
            }
        }
        if (const auto it = root->attrs.find("height"); it != root->attrs.end()) {
            if (const auto h = parse_length_or_pct(it->second, static_cast<float>(height));
                h && *h > 0.0f) {
                vb_h = *h;
            }
        }
    }

    Gdiplus::Bitmap canvas(width, height, PixelFormat32bppPARGB);
    if (canvas.GetLastStatus() != Gdiplus::Ok) return nullptr;

    Gdiplus::Graphics graphics(&canvas);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    graphics.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
    graphics.Clear(Gdiplus::Color(0, 0, 0, 0));

    const float sx = static_cast<float>(width) / vb_w;
    const float sy = static_cast<float>(height) / vb_h;
    const float scale = std::min(sx, sy);
    const float dx = (static_cast<float>(width) - vb_w * scale) * 0.5f;
    const float dy = (static_cast<float>(height) - vb_h * scale) * 0.5f;

    Gdiplus::Matrix root_xform;
    root_xform.Translate(dx, dy);
    root_xform.Scale(scale, scale);
    root_xform.Translate(-vb_x, -vb_y);

    const SvgStyle base_style{};
    render_svg_node_gdip(graphics, *root, base_style, root_xform, grads);

    Gdiplus::Rect lock_rect(0, 0, width, height);
    Gdiplus::BitmapData data{};
    if (canvas.LockBits(&lock_rect, Gdiplus::ImageLockModeRead, PixelFormat32bppPARGB, &data) !=
        Gdiplus::Ok) {
        return nullptr;
    }

    void* dst_bits = nullptr;
    HBITMAP hbm = create_top_down_argb_dib(width, height, &dst_bits);
    if (hbm && dst_bits) {
        const std::size_t row_bytes = static_cast<std::size_t>(width) * 4U;
        const auto* src = static_cast<const std::uint8_t*>(data.Scan0);
        auto* dst = static_cast<std::uint8_t*>(dst_bits);
        for (int y = 0; y < height; ++y) {
            std::memcpy(dst + static_cast<std::size_t>(y) * row_bytes,
                        src + static_cast<std::size_t>(y) * static_cast<std::size_t>(data.Stride),
                        row_bytes);
        }
    }
    canvas.UnlockBits(&data);
    return hbm;
}

}  // namespace

IconImageSet::IconImageSet(IconImageSet&& other) noexcept
    : toolbar_large(std::exchange(other.toolbar_large, nullptr)),
      toolbar_small(std::exchange(other.toolbar_small, nullptr)),
      list_small(std::exchange(other.list_small, nullptr)),
      app_icon_large(std::exchange(other.app_icon_large, nullptr)),
      app_icon_small(std::exchange(other.app_icon_small, nullptr)) {}

IconImageSet& IconImageSet::operator=(IconImageSet&& other) noexcept {
    if (this != &other) {
        destroy();
        toolbar_large = std::exchange(other.toolbar_large, nullptr);
        toolbar_small = std::exchange(other.toolbar_small, nullptr);
        list_small = std::exchange(other.list_small, nullptr);
        app_icon_large = std::exchange(other.app_icon_large, nullptr);
        app_icon_small = std::exchange(other.app_icon_small, nullptr);
    }
    return *this;
}

void IconImageSet::destroy() noexcept {
    if (toolbar_large) {
        ::ImageList_Destroy(toolbar_large);
        toolbar_large = nullptr;
    }
    if (toolbar_small) {
        ::ImageList_Destroy(toolbar_small);
        toolbar_small = nullptr;
    }
    if (list_small) {
        ::ImageList_Destroy(list_small);
        list_small = nullptr;
    }
    if (app_icon_large) {
        ::DestroyIcon(app_icon_large);
        app_icon_large = nullptr;
    }
    if (app_icon_small) {
        ::DestroyIcon(app_icon_small);
        app_icon_small = nullptr;
    }
}

HBITMAP rasterize_svg_to_hbitmap(std::string_view svg_text, int width, int height) {
    if (width <= 0 || height <= 0 || !validate_svg_document(svg_text)) {
        return nullptr;
    }
    if (HBITMAP d2d_bmp = rasterize_svg_d2d(svg_text, width, height)) {
        return d2d_bmp;
    }
    return rasterize_svg_gdiplus(svg_text, width, height);
}

HICON hbitmap_to_hicon(HBITMAP bmp, int width, int height) {
    if (!bmp || width <= 0 || height <= 0) return nullptr;

    std::vector<std::uint8_t> pixels(
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U, 0U);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen_dc = ::GetDC(nullptr);
    const int got = ::GetDIBits(screen_dc, bmp, 0, static_cast<UINT>(height), pixels.data(), &bmi,
                                DIB_RGB_COLORS);
    if (screen_dc) ::ReleaseDC(nullptr, screen_dc);
    if (got == 0) return nullptr;

    // Build a top-down 32bpp DIB copy and 1bpp AND mask (1 where alpha == 0) for CreateIconIndirect.
    void* color_bits = nullptr;
    HBITMAP color_dib = create_top_down_argb_dib(width, height, &color_bits);
    if (!color_dib || !color_bits) {
        if (color_dib) ::DeleteObject(color_dib);
        return nullptr;
    }
    std::memcpy(color_bits, pixels.data(), pixels.size());

    const std::size_t mask_stride = (static_cast<std::size_t>((width + 15) / 16)) * 2U;
    std::vector<std::uint8_t> mask_bits(mask_stride * static_cast<std::size_t>(height), 0U);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t px_off =
                (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(x)) *
                4U;
            if (pixels[px_off + 3] == 0U) {
                const std::size_t byte_idx =
                    static_cast<std::size_t>(y) * mask_stride + static_cast<std::size_t>(x / 8);
                mask_bits[byte_idx] |= static_cast<std::uint8_t>(0x80U >> (x % 8));
            }
        }
    }
    HBITMAP mask_bmp = ::CreateBitmap(width, height, 1, 1, mask_bits.data());
    if (!mask_bmp) {
        ::DeleteObject(color_dib);
        return nullptr;
    }

    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.xHotspot = 0;
    ii.yHotspot = 0;
    ii.hbmMask = mask_bmp;
    ii.hbmColor = color_dib;
    HICON icon = ::CreateIconIndirect(&ii);

    ::DeleteObject(mask_bmp);
    ::DeleteObject(color_dib);
    return icon;
}

IconImageSet build_icon_image_set(
    const IconPack& pack,
    int large_px,
    int small_tb_px,
    int list_px) {
    IconImageSet set{};
    constexpr auto count = static_cast<std::size_t>(IconId::Count);
    ComInitGuard com_guard;
    ComPtr<IWICImagingFactory> wic_factory;
    std::array<ComPtr<IWICBitmap>, count> png_bitmaps;
    std::array<decltype(png_bitmaps), kOpticalPngSizes.size()> optical_bitmaps;
    const auto has_pngs = [](const auto& slots) {
        return std::any_of(slots.begin(), slots.end(), [](const auto& png) { return !png.empty(); });
    };
    if (has_pngs(pack.pngs) ||
        std::any_of(pack.png_variants.begin(), pack.png_variants.end(), has_pngs)) {
        wic_factory = create_wic_factory();
        if (wic_factory) {
            for (std::size_t i = 0; i < count; ++i) {
                png_bitmaps[i] = decode_png_icon(*wic_factory.get(), pack.pngs[i]);
            }
            for (std::size_t j = 0; j < kOpticalPngSizes.size(); ++j) {
                const int size = kOpticalPngSizes[j];
                if (size != large_px && size != small_tb_px && size != list_px &&
                    size != std::max(16, large_px) && size != std::max(16, list_px)) {
                    continue;
                }
                for (std::size_t i = 0; i < count; ++i) {
                    optical_bitmaps[j][i] =
                        decode_png_icon(*wic_factory.get(), pack.png_variants[j][i]);
                }
            }
        }
    }
    auto make_bitmap = [&](std::size_t index, int size) -> HBITMAP {
        const auto variant = std::find(kOpticalPngSizes.begin(), kOpticalPngSizes.end(), size);
        if (variant != kOpticalPngSizes.end()) {
            const auto i = static_cast<std::size_t>(variant - kOpticalPngSizes.begin());
            const auto& png = optical_bitmaps[i][index];
            if (png) {
                if (HBITMAP bmp = scale_png_icon(*wic_factory.get(), *png.get(), size)) {
                    return bmp;
                }
            }
        }
        if (const auto& png = png_bitmaps[index]; png) {
            if (HBITMAP bmp = scale_png_icon(*wic_factory.get(), *png.get(), size)) {
                return bmp;
            }
        }
        return rasterize_svg_to_hbitmap(pack.svgs[index], size, size);
    };

    auto build_list = [&](int px) -> HIMAGELIST {
        const int sz = std::max(8, px);
        HIMAGELIST iml = ::ImageList_Create(sz, sz, ILC_COLOR32, static_cast<int>(count), 4);
        if (!iml) return nullptr;
        for (std::size_t i = 0; i < count; ++i) {
            HBITMAP bmp = make_bitmap(i, sz);
            if (!bmp) {
                bmp = create_top_down_argb_dib(sz, sz, nullptr);
            }
            if (!bmp) {
                ::ImageList_Destroy(iml);
                return nullptr;
            }
            const int index = ::ImageList_Add(iml, bmp, nullptr);
            ::DeleteObject(bmp);
            if (index == -1) {
                ::ImageList_Destroy(iml);
                return nullptr;
            }
        }
        return iml;
    };

    set.toolbar_large = build_list(large_px);
    set.toolbar_small = build_list(small_tb_px);
    set.list_small = build_list(list_px);

    constexpr auto app_index = static_cast<std::size_t>(IconId::App);
    const int app_lg_px = std::max(16, large_px);
    const int app_sm_px = std::max(16, list_px);

    if (HBITMAP lg_bmp = make_bitmap(app_index, app_lg_px)) {
        set.app_icon_large = hbitmap_to_hicon(lg_bmp, app_lg_px, app_lg_px);
        ::DeleteObject(lg_bmp);
    }
    if (HBITMAP sm_bmp = make_bitmap(app_index, app_sm_px)) {
        set.app_icon_small = hbitmap_to_hicon(sm_bmp, app_sm_px, app_sm_px);
        ::DeleteObject(sm_bmp);
    }
    return set;
}

}  // namespace archiver::gui

#endif  // _WIN32
