/// @file Args.cpp
/// @brief aes67ctl's command line.

#include "Args.h"

namespace AES67 {
namespace Ctl {

std::optional<CommandOptions> optionsOf(const std::string& command) {
    static const std::map<std::string, CommandOptions> kCommands = {
        {"doctor", {0, {"--interface", "--group"}, {}}},
        {"setup",
         {0,
          {"--interface", "--send", "--receive", "--send-channels", "--receive-channels", "--port", "--ttl",
           "--ptp-domain", "--latency"},
          {"--keep", "--ptp-hybrid", "--no-ptp-hybrid", "--ptp-grandmaster", "--no-ptp-grandmaster", "--no-ptp", "--no-default-output", "--no-restart"}}},
        {"add",
         {2,
          {"--interface", "--channels", "--first-channel", "--port", "--ttl", "--name", "--session", "--seconds",
           "--payload-type", "--encoding", "--rate", "--packet-time"},
          {"--no-restart"}}},
        {"remove", {1, {}, {"--no-restart"}}},
        {"browse", {0, {"--interface", "--seconds"}, {"--json"}}},
        {"list", {}},
        {"sdp", {1, {}, {}}},
        {"reload", {}},
        {"restart", {}},
        {"status", {}},
        {"keepalive", {}},
        {"version", {}},
        {"--version", {}},
    };
    const auto it = kCommands.find(command);
    if (it == kCommands.end()) return std::nullopt;
    return it->second;
}

std::optional<Args> parseArgs(const CommandOptions& allowed, const std::vector<std::string>& words, std::string* error) {
    const auto fail = [error](const std::string& message) {
        if (error) *error = message;
        return std::nullopt;
    };
    const auto isOption = [&allowed](const std::string& word) {
        return allowed.values.count(word) > 0 || allowed.flags.count(word) > 0;
    };
    Args args;
    for (size_t i = 0; i < words.size(); ++i) {
        const std::string& word = words[i];
        if (word.rfind("--", 0) != 0) {
            if (args.positional.size() == allowed.maxPositional) return fail("unexpected argument: " + word);
            args.positional.push_back(word);
        } else if (allowed.flags.count(word)) {
            args.flags.insert(word);
        } else if (!allowed.values.count(word)) {
            const std::string name = word.substr(0, word.find('='));
            if (allowed.values.count(name)) return fail("put a space, not =, between " + name + " and its value");
            return fail("unknown option: " + word);
        } else if (i + 1 == words.size() || isOption(words[i + 1])) {
            return fail(word + " needs a value");
        } else {
            args.values[word].push_back(words[++i]);
        }
    }
    return args;
}

std::optional<double> decimalNumber(const std::string& text) {
    const size_t point = text.find('.');
    if (text.size() > 10 || text.find_first_of("0123456789") == std::string::npos ||
        text.find_first_not_of("0123456789.") != std::string::npos || text.find('.', point + 1) != std::string::npos) {
        return std::nullopt;
    }
    return std::stod(text);
}

}  // namespace Ctl
}  // namespace AES67
