/// @file ClockSourceSetting.h
/// @brief What may steer the device clock ("clockSource" in streams.json).

#pragma once

#include <arpa/inet.h>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>

namespace AES67 {

struct ClockSourceSetting {
    enum class Kind {
        Automatic,  ///< PTP while it is followed, otherwise the first receive stream heard
        Ptp,        ///< PTP only
        Mac,        ///< nothing: the Mac's own clock
        Stream,     ///< one receive stream only
    };
    Kind kind{Kind::Automatic};
    std::string stream;  ///< Kind::Stream only: which one, as streamKey() names it

    bool usesPtp() const { return kind == Kind::Automatic || kind == Kind::Ptp; }
    bool usesStreams() const { return kind == Kind::Automatic || kind == Kind::Stream; }

    /// A receive stream's name in the setting, "239.69.1.1:5004". No two
    /// receive streams share an address and port, and it stays the same when
    /// the stream is removed and added again, unlike its ID.
    static std::string streamKey(const std::string& address, uint16_t port) {
        return address + ":" + std::to_string(port);
    }

    /// "auto", "ptp", "mac" or a streamKey(). nullopt for anything else.
    static std::optional<ClockSourceSetting> parse(const std::string& text) {
        if (text == "auto") return ClockSourceSetting{};
        if (text == "ptp") return ClockSourceSetting{Kind::Ptp, {}};
        if (text == "mac") return ClockSourceSetting{Kind::Mac, {}};
        const size_t colon = text.find(':');
        if (colon == std::string::npos) return std::nullopt;
        const std::string address = text.substr(0, colon);
        in_addr parsed{};
        const long port = std::strtol(text.c_str() + colon + 1, nullptr, 10);
        if (inet_pton(AF_INET, address.c_str(), &parsed) != 1 || port < 1 || port > 65535) return std::nullopt;
        // Compared as text with each stream's, so only the usual form will do
        const std::string key = streamKey(address, static_cast<uint16_t>(port));
        if (key != text) return std::nullopt;
        return ClockSourceSetting{Kind::Stream, key};
    }
};

} // namespace AES67
