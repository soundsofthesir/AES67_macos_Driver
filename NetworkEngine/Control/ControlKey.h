//
// ControlKey.h
// AES67 macOS Driver
// The key that a request to change the driver must have, and the file that
// holds it (Docs/ControlChannel-Plan.md, "Who may change streams"). macOS only.
//

#pragma once

#include <sys/types.h>
#include <string>

namespace AES67::Control {

/// Who can read the key. The installer makes the directory like this
/// (Installer/scripts/configure-driver).
struct KeyAccess {
    gid_t group;
    mode_t directoryMode;
    mode_t fileMode;
};
/// The driver, root and the Mac's administrators, but not guests or standard
/// users. Group 80 is admin.
inline constexpr KeyAccess kKeyAccess{80, 0750, 0640};

/// The directory for the key: "control" next to the streams.json that
/// AES67_CONFIG_PATH names, if that is set, otherwise the one the installer makes.
std::string keyDirectory();

/// The key's file in keyDirectory().
inline constexpr const char* kKeyFileName = "key";

struct NewKey {
    std::string key;      ///< empty if there is none
    std::string problem;  ///< why there is none, for the log. It never has the key in it
};

/// Makes a new key and writes it to `directory`, in place of the old one. The
/// directory must have the owner, the group and the mode it should have, and
/// no access control list, and must not be a link. Otherwise someone else could
/// read the key, so there is none.
/// @param owner who must own the directory: the account this runs as. Another one only in tests
NewKey writeNewKey(const std::string& directory, const KeyAccess& access, uid_t owner);

} // namespace AES67::Control
