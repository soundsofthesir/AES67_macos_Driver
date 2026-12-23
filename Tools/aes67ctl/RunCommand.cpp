/// @file RunCommand.cpp
/// @brief Runs the command line tools that aes67ctl reads.

#include "RunCommand.h"
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <utility>

extern char** environ;

namespace AES67 {
namespace Ctl {

namespace {

/// Reads `fd` to its end. False if that takes until `deadline`.
bool readUntil(int fd, bool hasDeadline, std::chrono::steady_clock::time_point deadline, std::string& text) {
    char buffer[4096];
    for (;;) {
        if (hasDeadline) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0) return false;
            pollfd ready{fd, POLLIN, 0};
            const int count = poll(&ready, 1, static_cast<int>(left.count()));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return false;
        }
        const ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return true;
        text.append(buffer, static_cast<size_t>(n));
    }
}

}  // namespace

int run(const std::vector<std::string>& argv, std::string* output, std::chrono::milliseconds limit) {
    int pipeFds[2];
    if (pipe(pipeFds) != 0) return -1;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&actions, pipeFds[0]);
    posix_spawn_file_actions_addclose(&actions, pipeFds[1]);

    std::vector<char*> args;
    for (const auto& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);

    const auto deadline = std::chrono::steady_clock::now() + limit;
    pid_t pid = 0;
    const int spawned = posix_spawn(&pid, args[0], &actions, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pipeFds[1]);
    if (spawned != 0) {
        close(pipeFds[0]);
        return -1;
    }
    std::string text;
    const bool isRead = readUntil(pipeFds[0], limit.count() > 0, deadline, text);
    close(pipeFds[0]);
    if (output) *output = std::move(text);
    int status = 0;
    if (!isRead) {
        // Not waited for: one that hangs in the kernel doesn't end before that lets it go
        kill(pid, SIGKILL);
        waitpid(pid, &status, WNOHANG);
        return -1;
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

}  // namespace Ctl
}  // namespace AES67
