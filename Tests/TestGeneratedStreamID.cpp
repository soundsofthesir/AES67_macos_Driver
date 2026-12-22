//
// TestGeneratedStreamID.cpp
// AES67 macOS Driver
// StreamID::generate() makes random version 4 UUIDs (RFC 9562) that differ
// from each other (#124, #323)
//

#include "../Shared/Types.h"
#include "TestReport.h"
#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

using AES67::StreamID;
using AES67::TestReport::problem;

namespace {

std::vector<StreamID> makeIDs(size_t count) {
    std::vector<StreamID> ids(count);
    std::generate(ids.begin(), ids.end(), StreamID::generate);
    return ids;
}

bool isVersion4Text(const std::string& text) {
    // V is the variant digit, x any hex digit; the rest stands for itself
    const std::string layout = "xxxxxxxx-xxxx-4xxx-Vxxx-xxxxxxxxxxxx";
    return std::equal(text.begin(), text.end(), layout.begin(), layout.end(), [](char actual, char wanted) {
        const auto isIn = [actual](const std::string& digits) { return digits.find(actual) != std::string::npos; };
        if (wanted == 'x') return isIn("0123456789abcdefABCDEF");
        if (wanted == 'V') return isIn("89abAB");
        return actual == wanted;
    });
}

void checkTextLayout(const std::vector<StreamID>& ids) {
    for (const StreamID& id : ids) {
        const std::string text = id.toString();
        if (!isVersion4Text(text)) problem("not the text of a version 4 UUID: " + text);
    }
}

void checkTextGivesTheIDBack(const std::vector<StreamID>& ids) {
    for (const StreamID& id : ids) {
        const StreamID reread(id.toString());
        if (reread != id) problem(id.toString() + " was read back as " + reread.toString());
    }
}

void checkNoneIsNull(const std::vector<StreamID>& ids) {
    const auto nulls = std::count_if(ids.begin(), ids.end(), [](const StreamID& id) { return id.isNull(); });
    if (nulls != 0) problem(std::to_string(nulls) + " null ID(s) generated");
}

void checkNoDuplicates(std::vector<StreamID> ids) {
    std::sort(ids.begin(), ids.end());
    const auto twin = std::adjacent_find(ids.begin(), ids.end());
    if (twin != ids.end()) problem("generated more than once: " + twin->toString());
}

} // namespace

int main() {
    const std::vector<StreamID> ids = makeIDs(5000);
    checkTextLayout(ids);
    checkTextGivesTheIDBack(ids);
    checkNoneIsNull(ids);
    checkNoDuplicates(ids);
    return AES67::TestReport::finish();
}
