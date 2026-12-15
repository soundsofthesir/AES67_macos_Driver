//
// LogText.h
// AES67 macOS Driver
// Makes text from the network fit for a log line.
//

#pragma once

#include <algorithm>
#include <cstddef>
#include <string>

namespace AES67 {

/// Text from the network for a log line: at most `limit` bytes, with each
/// byte of a control character replaced by '?'. UTF-8 names stay readable.
inline std::string forLog(const std::string& text, size_t limit) {
    size_t length = std::min(text.size(), limit);
    // Don't cut a UTF-8 character in half
    while (length > 0 && length < text.size() && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80) --length;
    std::string out = text.substr(0, length);
    for (size_t i = 0; i < out.size(); ++i) {
        const auto byte = static_cast<unsigned char>(out[i]);
        const auto previous = i > 0 ? static_cast<unsigned char>(text[i - 1]) : 0;
        // 0x80 to 0x9F is a control character alone or after 0xC2 (U+0080 to
        // U+009F), and part of a letter after any other byte from 0x80 up
        const bool c1 = byte >= 0x80 && byte <= 0x9F && (previous < 0x80 || previous == 0xC2);
        if (byte < 0x20 || byte == 0x7F || c1) out[i] = '?';
        if (c1 && previous == 0xC2) out[i - 1] = '?';
    }
    if (length < text.size()) out += "...";
    return out;
}

} // namespace AES67
