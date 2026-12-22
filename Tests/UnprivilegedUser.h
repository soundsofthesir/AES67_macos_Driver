//
// UnprivilegedUser.h
// AES67 macOS Driver
// Root can read any file, and CI runs the tests as root. While one of these
// exists, a process started as root runs as the user "nobody".
//

#pragma once

#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace AES67::TestSupport {

class UnprivilegedUser {
public:
    UnprivilegedUser() : wasRoot_(geteuid() == 0) {
        if (!wasRoot_) return;
        if (const passwd* nobody = getpwnam("nobody")) (void)!seteuid(nobody->pw_uid);
    }
    ~UnprivilegedUser() {
        // The tests after this one need root's rights back
        if (wasRoot_ && seteuid(0) != 0) {
            std::perror("FAIL: can't return to root");
            std::abort();
        }
    }
    UnprivilegedUser(const UnprivilegedUser&) = delete;
    UnprivilegedUser& operator=(const UnprivilegedUser&) = delete;

    /// As root, makes that user the owner of a file or directory.
    static bool give(const std::string& path) {
        if (geteuid() != 0) return true;
        const passwd* nobody = getpwnam("nobody");
        return nobody && chown(path.c_str(), nobody->pw_uid, static_cast<gid_t>(-1)) == 0;
    }

    /// Why this user can't show what happens to a file without read
    /// permission; empty when it can. A file it can't reach looks missing.
    std::string whyNotUsable(const std::string& path) const {
        if (geteuid() == 0) return "root can read any file, and its rights could not be dropped";
        struct stat st{};
        return stat(path.c_str(), &st) == 0 ? "" : "the user nobody can't reach " + path;
    }

private:
    const bool wasRoot_;
};

} // namespace AES67::TestSupport
