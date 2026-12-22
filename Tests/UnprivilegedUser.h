//
// UnprivilegedUser.h
// AES67 macOS Driver
// Root can read any file, and CI runs the tests as root. While one of these
// exists, a process started as root runs as the user "nobody".
//

#pragma once

#include <pwd.h>
#include <unistd.h>

namespace AES67::TestSupport {

class UnprivilegedUser {
public:
    UnprivilegedUser() : wasRoot_(geteuid() == 0) {
        if (!wasRoot_) return;
        if (const passwd* nobody = getpwnam("nobody")) (void)!seteuid(nobody->pw_uid);
    }
    ~UnprivilegedUser() {
        if (wasRoot_) (void)!seteuid(0);
    }
    UnprivilegedUser(const UnprivilegedUser&) = delete;
    UnprivilegedUser& operator=(const UnprivilegedUser&) = delete;

    /// False when root's rights could not be dropped.
    bool active() const { return geteuid() != 0; }

private:
    const bool wasRoot_;
};

} // namespace AES67::TestSupport
