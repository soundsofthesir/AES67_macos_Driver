//
// LogText.h
// AES67 macOS Driver
// Makes text from the network fit for a log line, or for an app to show.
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

/// `text` without line and paragraph separators (U+2028, U+2029) and the marks
/// that change the direction of what follows (U+202A to U+202E, U+2066 to
/// U+2069). They can make a name look like another one in an app.
inline std::string withoutHiddenMarks(std::string text) {
    constexpr size_t kMarkBytes = 3;
    for (size_t at = text.find('\xE2'); at != std::string::npos; at = text.find('\xE2', at)) {
        const std::string mark = text.substr(at, kMarkBytes);
        if ((mark >= "\xE2\x80\xA8" && mark <= "\xE2\x80\xAE") || (mark >= "\xE2\x81\xA6" && mark <= "\xE2\x81\xA9")) {
            text.erase(at, kMarkBytes);
            // The bytes on both sides can be a mark now
            at -= std::min(at, kMarkBytes - 1);
        } else {
            ++at;
        }
    }
    return text;
}

/// Text from the network for a reason that an app shows: forLog() without those marks.
inline std::string forUser(const std::string& text, size_t limit) { return forLog(withoutHiddenMarks(text), limit); }

} // namespace AES67
