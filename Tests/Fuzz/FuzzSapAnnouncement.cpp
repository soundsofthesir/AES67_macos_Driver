// Fuzzes SAPListener::parseAnnouncement with SAP packets from the network,
// and feeds what it reads to the session table, as the listener would: the
// SDP goes on to the SDP parser, and deletions to the matching.

#include "../../NetworkEngine/Discovery/SAPListener.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const auto announcement =
        AES67::SAPListener::parseAnnouncement(reinterpret_cast<const char*>(data), size, "192.0.2.1");
    AES67::SAPSessionTable table;
    const auto now = AES67::SAPSessionTable::Clock::now();
    table.apply(announcement, now);
    // The same packet as a deletion, so both paths see every input
    auto deletion = announcement;
    deletion.deletion = true;
    table.apply(deletion, now);
    return 0;
}
