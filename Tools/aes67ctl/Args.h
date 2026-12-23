/// @file Args.h
/// @brief aes67ctl's command line: which options each command has.

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::vector<std::string>> values;
    std::set<std::string> flags;

    bool has(const std::string& flag) const { return flags.count(flag) > 0; }
    std::string value(const std::string& key, const std::string& fallback = "") const {
        const auto it = values.find(key);
        return it == values.end() ? fallback : it->second.back();
    }
    std::vector<std::string> all(const std::string& key) const {
        const auto it = values.find(key);
        return it == values.end() ? std::vector<std::string>{} : it->second;
    }
};

/// What may follow a command.
struct CommandOptions {
    size_t maxPositional{0};
    std::set<std::string> values;  ///< options that take a value
    std::set<std::string> flags;   ///< options that don't
};

/// nullopt for a command aes67ctl doesn't have.
std::optional<CommandOptions> optionsOf(const std::string& command);

/// The words after the command. nullopt with `error` set for an option the
/// command doesn't have, one argument too many, or an option without its
/// value, also when another of the command's options is in the value's place.
std::optional<Args> parseArgs(const CommandOptions& allowed, const std::vector<std::string>& words, std::string* error);

/// "0.125" as a number: digits with at most one point. nullopt for anything
/// else, such as a sign, an exponent or more than 10 characters.
std::optional<double> decimalNumber(const std::string& text);

}  // namespace Ctl
}  // namespace AES67
