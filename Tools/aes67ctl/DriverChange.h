/// @file DriverChange.h
/// @brief The driver's own commands for a change that aes67ctl add or remove
/// has worked out on streams.json (#27, Docs/ControlChannel-Plan.md).

#pragma once

#include "Reload.h"
#include "../../NetworkEngine/Json.h"
#include "../../NetworkEngine/StreamConfig.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

struct DriverCommand {
    std::string name;
    JsonValue request;
};

/// The revision of the driver's list, if the driver takes "add" and "remove".
/// Read it before streams.json: then a change in between refuses the command.
std::optional<uint64_t> listRevision(const ReloadSources& sources);

/// The command that makes `after` of `before`, both as in streams.json. nullopt
/// if there is none that does exactly that: a stream is replaced, an entry to
/// remove has no ID of its own, or the driver would save a new stream in
/// another way than it is in `after`. Then aes67ctl writes the file itself.
std::optional<DriverCommand> commandFor(const std::vector<SavedStreamEntry>& before,
                                        const std::vector<SavedStreamEntry>& after, uint64_t revision);

}  // namespace Ctl
}  // namespace AES67
