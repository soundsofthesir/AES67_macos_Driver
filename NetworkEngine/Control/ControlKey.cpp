//
// ControlKey.cpp
// AES67 macOS Driver
//

#include "ControlKey.h"
#include "ControlRequests.h"
#include <fcntl.h>
#include <sys/acl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace AES67::Control {

namespace {

constexpr mode_t kModeBits = 07777;

class OpenFile {
public:
    explicit OpenFile(int fd) : fd_(fd) {}
    ~OpenFile() {
        if (fd_ >= 0) close(fd_);
    }
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;
    int fd() const { return fd_; }
    bool isOpen() const { return fd_ >= 0; }

private:
    const int fd_;
};

std::string failed(const char* what) { return std::string(what) + ": " + std::strerror(errno); }

/// Why `fd` isn't as it should be, or "" if it is.
std::string whyNotSafe(int fd, uid_t owner, gid_t group, mode_t mode) {
    struct stat info {};
    if (fstat(fd, &info) != 0) return failed("it can't be checked");
    const auto differs = [](const char* what, unsigned is, unsigned wanted, const char* format) {
        std::array<char, 96> text{};
        std::snprintf(text.data(), text.size(), format, what, is, wanted);
        return std::string(text.data());
    };
    if (info.st_uid != owner) return differs("owner", info.st_uid, owner, "its %s is %u, not %u");
    if (info.st_gid != group) return differs("group", info.st_gid, group, "its %s is %u, not %u");
    if ((info.st_mode & kModeBits) != mode) {
        return differs("mode", info.st_mode & kModeBits, mode, "its %s is %04o, not %04o");
    }
    // Without a list this gives null and ENOENT. A list can let others in, whatever the mode is
    errno = 0;
    if (acl_t list = acl_get_fd_np(fd, ACL_TYPE_EXTENDED)) {
        acl_free(list);
        return "it has an access control list";
    }
    return errno == ENOENT ? "" : failed("its access control list can't be checked");
}

/// Removes the list a new file can have from its directory.
bool clearAccessList(int fd) {
    acl_t none = acl_init(1);
    if (!none) return false;
    const bool cleared = acl_set_fd_np(fd, none, ACL_TYPE_EXTENDED) == 0;
    const int error = errno;
    acl_free(none);
    errno = error;
    return cleared;
}

std::string randomKey() {
    std::array<unsigned char, kKeyCharacters / 2> bytes{};
    arc4random_buf(bytes.data(), bytes.size());
    constexpr const char* kDigits = "0123456789abcdef";
    std::string key;
    key.reserve(kKeyCharacters);
    for (const unsigned char byte : bytes) {
        key += kDigits[byte >> 4];
        key += kDigits[byte & 15];
    }
    return key;
}

/// "" once `text` is in the new file, otherwise why not.
std::string fill(int fd, const std::string& text, uid_t owner, const KeyAccess& access) {
    if (!clearAccessList(fd)) return failed("the key file's access control list can't be removed");
    // Not left to open(), whose mode depends on the umask
    if (fchmod(fd, access.fileMode) != 0) return failed("the key file's mode can't be set");
    if (const std::string problem = whyNotSafe(fd, owner, access.group, access.fileMode); !problem.empty()) {
        return "the key file isn't safe: " + problem;
    }
    const ssize_t written = write(fd, text.data(), text.size());
    if (written < 0) return failed("the key can't be written");
    return static_cast<size_t>(written) == text.size() ? "" : "the key can't be written as a whole";
}

} // namespace

std::string keyDirectory() {
    const char* const config = std::getenv("AES67_CONFIG_PATH");
    if (!config || !*config) return "/Library/Application Support/AES67Driver/control";
    const std::string path = config;
    const size_t slash = path.rfind('/');
    return (slash == std::string::npos ? "" : path.substr(0, slash + 1)) + "control";
}

NewKey writeNewKey(const std::string& directory, const KeyAccess& access, uid_t owner) {
    const auto none = [&](const std::string& problem) { return NewKey{"", directory + ": " + problem}; };

    // Everything below goes through this descriptor, so a directory put in its
    // place later changes nothing
    const OpenFile folder(open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!folder.isOpen()) return none(failed("it can't be opened"));
    if (const std::string problem = whyNotSafe(folder.fd(), owner, access.group, access.directoryMode);
        !problem.empty()) {
        return none(problem);
    }

    // A new file, not the old one again: that could be a link, or belong to someone else
    if (unlinkat(folder.fd(), kKeyFileName, 0) != 0 && errno != ENOENT) {
        return none(failed("the old key can't be removed"));
    }
    const OpenFile file(openat(folder.fd(), kKeyFileName, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!file.isOpen()) return none(failed("the key file can't be made"));
    std::string key = randomKey();
    if (const std::string problem = fill(file.fd(), key, owner, access); !problem.empty()) {
        unlinkat(folder.fd(), kKeyFileName, 0);
        return none(problem);
    }
    return {std::move(key), ""};
}

} // namespace AES67::Control
