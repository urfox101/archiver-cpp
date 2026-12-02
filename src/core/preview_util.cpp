#include "archiver/archive_ops.hpp"

#include <algorithm>
#include <cstdio>
#include <sstream>

namespace archiver {

namespace {

[[nodiscard]] bool is_valid_utf8(std::span<const std::uint8_t> data) noexcept {
    std::size_t i = 0;
    while (i < data.size()) {
        const std::uint8_t b0 = data[i];
        if (b0 == 0x00U) return false;
        if (b0 < 0x80U) {
            ++i;
        } else if ((b0 & 0xE0U) == 0xC0U) {
            if (i + 1 >= data.size() || (data[i + 1] & 0xC0U) != 0x80U) return false;
            const std::uint32_t cp = ((b0 & 0x1FU) << 6U) | (data[i + 1] & 0x3FU);
            if (cp < 0x80U) return false;
            i += 2;
        } else if ((b0 & 0xF0U) == 0xE0U) {
            if (i + 2 >= data.size() || (data[i + 1] & 0xC0U) != 0x80U ||
                (data[i + 2] & 0xC0U) != 0x80U) {
                return false;
            }
            const std::uint32_t cp =
                ((b0 & 0x0FU) << 12U) | ((data[i + 1] & 0x3FU) << 6U) | (data[i + 2] & 0x3FU);
            if (cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) return false;
            i += 3;
        } else if ((b0 & 0xF8U) == 0xF0U) {
            if (i + 3 >= data.size() || (data[i + 1] & 0xC0U) != 0x80U ||
                (data[i + 2] & 0xC0U) != 0x80U || (data[i + 3] & 0xC0U) != 0x80U) {
                return false;
            }
            const std::uint32_t cp = ((b0 & 0x07U) << 18U) | ((data[i + 1] & 0x3FU) << 12U) |
                                     ((data[i + 2] & 0x3FU) << 6U) | (data[i + 3] & 0x3FU);
            if (cp < 0x10000U || cp > 0x10FFFFU) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string decode_utf16(std::span<const std::uint8_t> data, bool little_endian) {
    std::string out;
    out.reserve(data.size());
    for (std::size_t i = 0; i + 1 < data.size(); i += 2) {
        const std::uint16_t u =
            little_endian
                ? static_cast<std::uint16_t>(data[i] | (static_cast<std::uint16_t>(data[i + 1]) << 8U))
                : static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[i]) << 8U) | data[i + 1]);
        if (u < 0x80U) {
            out.push_back(static_cast<char>(u));
        } else if (u < 0x800U) {
            out.push_back(static_cast<char>(0xC0U | (u >> 6U)));
            out.push_back(static_cast<char>(0x80U | (u & 0x3FU)));
        } else {
            out.push_back(static_cast<char>(0xE0U | (u >> 12U)));
            out.push_back(static_cast<char>(0x80U | ((u >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (u & 0x3FU)));
        }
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
    if (lower_name.ends_with(".svg") && is_valid_utf8(data)) {
        pc.kind = PreviewKind::Image;
        pc.mime_or_encoding = "image/svg+xml";
        pc.display_text.assign(reinterpret_cast<const char*>(data.data()), data.size());
        return pc;
    }

    // 2. Text (UTF-8 BOM, UTF-16 LE/BE BOM, plain valid UTF-8)
    if (data.size() >= 3 && data[0] == 0xEFU && data[1] == 0xBBU && data[2] == 0xBFU) {
        pc.kind = PreviewKind::Text;
        pc.mime_or_encoding = "UTF-8 (BOM)";
        const auto body = data.subspan(3);
        const std::size_t n = std::min(body.size(), kMaxTextPreviewBytes);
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
    if (is_valid_utf8(data)) {
        pc.kind = PreviewKind::Text;
        pc.mime_or_encoding = "UTF-8";
        const std::size_t n = std::min(data.size(), kMaxTextPreviewBytes);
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
