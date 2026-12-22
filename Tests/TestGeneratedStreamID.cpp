//
// TestGeneratedStreamID.cpp
// AES67 macOS Driver
// StreamID::generate() makes random version 4 UUIDs (RFC 9562) that differ
// from each other (#124, #323)
//

#include "../Shared/Types.h"
#include <cstddef>
#include <iostream>
#include <set>
#include <string>

using AES67::StreamID;

namespace {

int failures = 0;

void expect(bool condition, const std::string& what) {
    if (condition) return;
    ++failures;
    std::cerr << "FAIL: " << what << std::endl;
}

bool oneOf(char c, const std::string& allowed) { return allowed.find(c) != std::string::npos; }

// 8-4-4-4-12 hex digits, with the version and variant digits of a version 4 UUID
bool isVersion4Text(const std::string& text) {
    const std::string pattern = "xxxxxxxx-xxxx-4xxx-Vxxx-xxxxxxxxxxxx";
    if (text.size() != pattern.size()) return false;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const bool fits = pattern[i] == 'x'   ? oneOf(text[i], "0123456789abcdefABCDEF")
                          : pattern[i] == 'V' ? oneOf(text[i], "89abAB")
                                              : text[i] == pattern[i];
        if (!fits) return false;
    }
    return true;
}

} // namespace

int main() {
    constexpr size_t kCount = 5000;
    std::set<StreamID> seen;
    for (size_t i = 0; i < kCount; ++i) {
        const StreamID id = StreamID::generate();
        const std::string text = id.toString();
        expect(!id.isNull(), "a generated ID is not null");
        expect(isVersion4Text(text), text + " is a version 4 UUID");
        expect(StreamID(text) == id, text + " reads back as the same ID");
        seen.insert(id);
    }
    expect(seen.size() == kCount, "all generated IDs differ (" + std::to_string(seen.size()) + " of " +
                                      std::to_string(kCount) + " do)");

    std::cout << (failures == 0 ? "All passed" : "Failed") << std::endl;
    return failures == 0 ? 0 : 1;
}
