//
// ReadFile.h
// AES67 macOS Driver
// Reads a whole file, up to a size limit.
//

#pragma once

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace AES67 {

/// readFileUpTo()'s error for a pipe, a device or a socket. No errno has this value.
constexpr int kNotRegularFile = -1;

/// Reads the file into `contents`, unless it holds more than `maxBytes`: a
/// file that is far too big must not use up the memory of the Core Audio
/// driver host (#160). Stops at the limit rather than asking for the size
/// first, because a device such as /dev/zero has none.
/// @param extraFlags for open(), such as O_NOFOLLOW. With O_NONBLOCK only a
/// regular file is read: a pipe without a writer would look like an empty file.
/// @return 0, or the errno of what failed; EFBIG for a file over the limit,
/// kNotRegularFile for one that O_NONBLOCK refuses.
inline int readFileUpTo(const std::string& path, size_t maxBytes, std::string& contents, int extraFlags = 0) {
    contents.clear();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | extraFlags);
    if (fd < 0) return errno;
    int error = 0;
    if ((extraFlags & O_NONBLOCK) != 0) {
        struct stat info {};
        if (fstat(fd, &info) != 0) {
            error = errno;
        } else if (S_ISDIR(info.st_mode)) {
            error = EISDIR;
        } else if (!S_ISREG(info.st_mode)) {
            error = kNotRegularFile;
        }
    }
    char buffer[4096];
    while (error == 0) {
        const ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) error = errno;
        if (n <= 0) break;
        if (static_cast<size_t>(n) > maxBytes - contents.size()) {
            error = EFBIG;
            break;
        }
        contents.append(buffer, static_cast<size_t>(n));
    }
    close(fd);
    if (error != 0) contents.clear();
    return error;
}

/// What a readFileUpTo() error means, for a message.
inline std::string readErrorText(int error, size_t maxBytes) {
    if (error == EFBIG) return "it is larger than the limit of " + std::to_string(maxBytes) + " bytes";
    if (error == kNotRegularFile) return "it isn't a regular file";
    return std::strerror(error);
}

} // namespace AES67
