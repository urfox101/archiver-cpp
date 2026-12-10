#include "archiver/archive_ops.hpp"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <sstream>

namespace archiver {

namespace {

// Unicode 3-7 well-formed byte sequences: returns the sequence length for lead byte
// b0 (0 if b0 cannot start one) and the allowed range of the second byte.
[[nodiscard]] std::size_t utf8_sequence(std::uint8_t b0, std::uint8_t& lo, std::uint8_t& hi) noexcept {
    lo = 0x80U;
    hi = 0xBFU;
    if (b0 < 0x80U) return 1;
    if (b0 >= 0xC2U && b0 <= 0xDFU) return 2;
    if (b0 >= 0xE0U && b0 <= 0xEFU) {
        if (b0 == 0xE0U) lo = 0xA0U;  // no overlong forms
        if (b0 == 0xEDU) hi = 0x9FU;  // no surrogates
        return 3;
    }
    if (b0 >= 0xF0U && b0 <= 0xF4U) {
        if (b0 == 0xF0U) lo = 0x90U;  // no overlong forms
        if (b0 == 0xF4U) hi = 0x8FU;  // nothing above U+10FFFF
        return 4;
    }
    return 0;
}

struct Utf8Scan {
    std::size_t valid{0};        // length of the longest well-formed prefix
    bool incomplete_tail{false};  // the rest is a well-formed but unfinished sequence
};

// NUL is treated as binary, as before.
[[nodiscard]] Utf8Scan scan_utf8(std::span<const std::uint8_t> data) noexcept {
    std::size_t i = 0;
    while (i < data.size()) {
        const std::uint8_t b0 = data[i];
        if (b0 == 0x00U) return {i, false};
        std::uint8_t lo = 0;
        std::uint8_t hi = 0;
        const std::size_t n = utf8_sequence(b0, lo, hi);
        if (n == 0) return {i, false};
        for (std::size_t k = 1; k < n; ++k) {
            if (i + k >= data.size()) return {i, true};
            const std::uint8_t b = data[i + k];
            const bool ok = (k == 1) ? (b >= lo && b <= hi) : ((b & 0xC0U) == 0x80U);
            if (!ok) return {i, false};
        }
        i += n;
    }
    return {data.size(), false};
}

// Displayable UTF-8 length of `data`, or nullopt if it is not text. An unfinished
// final sequence is dropped only when the bytes were cut off (`cut`).
[[nodiscard]] std::optional<std::size_t> utf8_text_length(
    std::span<const std::uint8_t> data, bool cut) noexcept {
    const Utf8Scan scan = scan_utf8(data);
    if (scan.valid == data.size() || (cut && scan.incomplete_tail)) return scan.valid;
    return std::nullopt;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80U) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800U) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp < 0x10000U) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

// Decodes UTF-16 to well-formed UTF-8: surrogate pairs become one code point and a
// lone surrogate becomes U+FFFD. A trailing odd byte is ignored.
[[nodiscard]] std::string decode_utf16(std::span<const std::uint8_t> data, bool little_endian) {
    const auto unit_at = [&](std::size_t i) {
        return little_endian
                   ? static_cast<std::uint16_t>(data[i] | (static_cast<std::uint16_t>(data[i + 1]) << 8U))
                   : static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[i]) << 8U) | data[i + 1]);
    };
    std::string out;
    out.reserve(data.size());
    for (std::size_t i = 0; i + 1 < data.size(); i += 2) {
        const std::uint16_t u = unit_at(i);
        if (u >= 0xD800U && u <= 0xDBFFU && i + 3 < data.size()) {
            const std::uint16_t low = unit_at(i + 2);
            if (low >= 0xDC00U && low <= 0xDFFFU) {
                append_utf8(out, 0x10000U + ((static_cast<std::uint32_t>(u) - 0xD800U) << 10U) +
                                     (static_cast<std::uint32_t>(low) - 0xDC00U));
                i += 2;
                continue;
            }
        }
        append_utf8(out, (u >= 0xD800U && u <= 0xDFFFU) ? 0xFFFDU : u);
    }
    return out;
}

}  // namespace

std::string format_hex_dump(std::span<const std::uint8_t> data, std::size_t max_bytes) {
    const std::size_t limit = std::min(data.size(), max_bytes);
    std::ostringstream oss;
    char buf[32]{};
    for (std::size_t off = 0; off < limit; off += 16) {
        std::snprintf(buf, sizeof(buf), "%08zx  ", off);
        oss << buf;
        for (std::size_t j = 0; j < 16; ++j) {
            if (off + j < limit) {
                std::snprintf(buf, sizeof(buf), "%02x ", data[off + j]);
                oss << buf;
            } else {
                oss << "   ";
            }
            if (j == 7) oss << ' ';
        }
        oss << " |";
        for (std::size_t j = 0; j < 16 && off + j < limit; ++j) {
            const std::uint8_t c = data[off + j];
            oss << ((c >= 0x20U && c < 0x7FU) ? static_cast<char>(c) : '.');
        }
        oss << "|\n";
    }
    return oss.str();
}

PreviewContent classify_preview(
    std::span<const std::uint8_t> data,
    std::string_view entry_name,
    bool truncated) {
    PreviewContent pc{};
    pc.truncated = truncated;

    // 1. Image signatures (PNG, JPEG, SVG)
    if (data.size() >= 8 && data[0] == 0x89U && data[1] == 0x50U && data[2] == 0x4EU &&
        data[3] == 0x47U && data[4] == 0x0DU && data[5] == 0x0AU && data[6] == 0x1AU &&
        data[7] == 0x0AU) {
        pc.kind = PreviewKind::Image;
        pc.mime_or_encoding = "image/png";
        return pc;
    }
    if (data.size() >= 3 && data[0] == 0xFFU && data[1] == 0xD8U && data[2] == 0xFFU) {
        pc.kind = PreviewKind::Image;
        pc.mime_or_encoding = "image/jpeg";
        return pc;
    }
    const std::string lower_name = detail::ascii_lower(entry_name);
    if (lower_name.ends_with(".svg") && utf8_text_length(data, truncated).has_value()) {
        pc.kind = PreviewKind::Image;
        pc.mime_or_encoding = "image/svg+xml";
        const std::size_t n = *utf8_text_length(data, truncated);
        pc.display_text.assign(reinterpret_cast<const char*>(data.data()), n);
        return pc;
    }

    // 2. Text (UTF-8 BOM, UTF-16 LE/BE BOM, plain valid UTF-8)
    if (data.size() >= 3 && data[0] == 0xEFU && data[1] == 0xBBU && data[2] == 0xBFU &&
        utf8_text_length(data.subspan(3), truncated).has_value()) {
        pc.kind = PreviewKind::Text;
        pc.mime_or_encoding = "UTF-8 (BOM)";
        const auto body = data.subspan(3);
        const std::size_t cap = std::min(body.size(), kMaxTextPreviewBytes);
        const std::size_t n = *utf8_text_length(body.subspan(0, cap), true);
        pc.display_text.assign(reinterpret_cast<const char*>(body.data()), n);
        pc.truncated = pc.truncated || (body.size() > kMaxTextPreviewBytes);
        return pc;
    }
    if (data.size() >= 2 && data[0] == 0xFFU && data[1] == 0xFEU) {
        pc.kind = PreviewKind::Text;
        pc.mime_or_encoding = "UTF-16 LE";
        const auto body = data.subspan(2);
        const std::size_t n = std::min(body.size(), kMaxTextPreviewBytes);
        pc.display_text = decode_utf16(body.subspan(0, n), true);
        pc.truncated = pc.truncated || (body.size() > kMaxTextPreviewBytes);
        return pc;
    }
    if (data.size() >= 2 && data[0] == 0xFEU && data[1] == 0xFFU) {
        pc.kind = PreviewKind::Text;
        pc.mime_or_encoding = "UTF-16 BE";
        const auto body = data.subspan(2);
        const std::size_t n = std::min(body.size(), kMaxTextPreviewBytes);
        pc.display_text = decode_utf16(body.subspan(0, n), false);
        pc.truncated = pc.truncated || (body.size() > kMaxTextPreviewBytes);
        return pc;
    }
    if (utf8_text_length(data, truncated).has_value()) {
        pc.kind = PreviewKind::Text;
        pc.mime_or_encoding = "UTF-8";
        // Cut the display on a code-point boundary.
        const std::size_t n =
            *utf8_text_length(data.subspan(0, std::min(data.size(), kMaxTextPreviewBytes)), true);
        pc.display_text.assign(reinterpret_cast<const char*>(data.data()), n);
        pc.truncated = pc.truncated || (data.size() > kMaxTextPreviewBytes);
        return pc;
    }

    // 3. Binary fallback -> hex dump
    pc.kind = PreviewKind::Hex;
    pc.mime_or_encoding = "application/octet-stream";
    pc.display_text = format_hex_dump(data);
    return pc;
}

}  // namespace archiver
