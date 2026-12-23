/// @file DriverChange.h
/// @brief The driver's own commands for a change that aes67ctl add or remove
/// has worked out on streams.json (#27, Docs/ControlChannel-Plan.md).

#pragma once

#include "Reload.h"
#include "../../NetworkEngine/Json.h"
#include "../../NetworkEngine/StreamConfig.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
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

/// A change that `add` or `remove` has worked out on streams.json.
struct StreamsChange {
    std::vector<SavedStreamEntry> before;
    std::vector<SavedStreamEntry> after;
    std::function<void()> print;  ///< says what was done
};

/// Works the change out on the streams in the file. nullopt, with a message, if
/// it can't be made. `mayBeDone`: the driver was asked for it already, and
/// didn't say whether it did it.
using ChangeMaker = std::function<std::optional<StreamsChange>(std::vector<SavedStreamEntry> saved, bool mayBeDone)>;

/// What changeStreams() does on this Mac. Each says itself what goes wrong.
/// Tests pass their own.
struct ChangeSteps {
    std::function<std::optional<uint64_t>()> revision;  ///< as listRevision()
    std::function<bool()> lock;                         ///< keeps others from changing the file
    std::function<void()> unlock;
    std::function<std::optional<std::vector<SavedStreamEntry>>()> load;
    std::function<bool(const std::vector<SavedStreamEntry>&)> save;
    /// Says if a stream in the list can stop the device's sound for a moment
    std::function<void(const std::vector<SavedStreamEntry>&)> warn;
    std::function<ReloadAnswer(const DriverCommand&)> ask;
    std::function<bool(const ReloadAnswer&)> finish;  ///< after a change that the driver made and saved
    /// Has the driver use the saved file. Only `warns` if that wasn't done before
    std::function<bool(const std::vector<SavedStreamEntry>&, bool warns)> apply;
};

/// Makes the change and has the driver use it, unless `applies` is false. The
/// driver makes it itself if it can. Otherwise, or if it refuses, this writes
/// the file and `apply` does the rest: that also takes a file that was edited
/// by hand, a stream that replaces another and a rate that needs a restart.
/// `out` gets the driver's reason then. A stream that the driver added but
/// couldn't save goes into the file with the ID it runs with.
/// @return whether it was done
bool changeStreams(const ChangeMaker& make, bool applies, const ChangeSteps& steps, std::ostream& out);

/// What `remove` took out.
struct Removal {
    size_t count{0};
    std::vector<SavedStreamEntry> left;
};

/// The change that removes every stream on `group`, noted in `removal` too,
/// which must outlive it. Without a stream there it can't be made, except that
/// the driver may have removed it already.
ChangeMaker removalOf(const std::string& group, Removal& removal, std::ostream& out, std::ostream& err);

}  // namespace Ctl
}  // namespace AES67
