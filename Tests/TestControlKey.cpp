//
// TestControlKey.cpp
// AES67 macOS Driver
// The key file (#27): what it is like, and which directories get none. Works
// in a directory of its own below /private/tmp.
//

#include "../NetworkEngine/Control/ControlKey.h"
#include "../NetworkEngine/Control/ControlRequests.h"
#include <grp.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

using namespace AES67::Control;

namespace {

int checksPassed = 0;
int checksFailed = 0;

#define CHECK(condition, message)                                              \
    do {                                                                       \
        if (condition) {                                                       \
            ++checksPassed;                                                    \
        } else {                                                               \
            ++checksFailed;                                                    \
            std::cerr << "  FAIL: " << message << " (" << __FILE__ << ":"      \
                      << __LINE__ << ")" << std::endl;                         \
        }                                                                      \
    } while (0)

std::string root;

struct stat statOf(const std::string& path) {
    struct stat info {};
    CHECK(lstat(path.c_str(), &info) == 0, path << " should be there");
    return info;
}

std::string contentsOf(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

/// A directory as the installer makes it, but owned by the user who runs the test.
std::string makeDirectory(const std::string& name, mode_t mode = kKeyAccess.directoryMode) {
    const std::string path = root + "/" + name;
    CHECK(mkdir(path.c_str(), 0700) == 0 && chmod(path.c_str(), mode) == 0, "can't make " << path);
    return path;
}

/// What the installer gives it, with the group that files here get.
KeyAccess access() { return {statOf(root).st_gid, kKeyAccess.directoryMode, kKeyAccess.fileMode}; }

void allowEveryone(const std::string& path, const char* rights) {
    const std::string command = std::string("/bin/chmod +a 'everyone allow ") + rights + "' '" + path + "'";
    CHECK(std::system(command.c_str()) == 0, "the access control list should be set");
}

void expectNone(const std::string& what, const std::string& directory, const KeyAccess& wanted, uid_t owner,
                const std::string& reason) {
    const NewKey made = writeNewKey(directory, wanted, owner);
    CHECK(made.key.empty() && made.problem.find(reason) != std::string::npos,
          what << " should give no key: " << made.problem);
    CHECK(::access((directory + "/" + kKeyFileName).c_str(), F_OK) != 0, what << ": no key file is left");
}

void testKeyFile() {
    std::cout << "A new key at each load, in a file for its owner and group only" << std::endl;
    const std::string directory = makeDirectory("good");
    const NewKey first = writeNewKey(directory, access(), geteuid());
    CHECK(first.problem.empty() && isKey(first.key), "there should be a key: " << first.problem);
    const std::string path = directory + "/" + kKeyFileName;
    CHECK(contentsOf(path) == first.key, "the file has it");
    const struct stat info = statOf(path);
    CHECK(S_ISREG(info.st_mode) && (info.st_mode & 07777) == 0640 && info.st_uid == geteuid() &&
              info.st_gid == access().group,
          "the file's mode is " << std::oct << (info.st_mode & 07777) << std::dec);
    CHECK(writeNewKey(directory, access(), geteuid()).key != first.key && contentsOf(path) != first.key,
          "the next load has another one");
}

void testUmask() {
    std::cout << "The umask doesn't decide the mode" << std::endl;
    const std::string directory = makeDirectory("umask");
    for (const mode_t mask : {0777, 0}) {
        const mode_t before = umask(mask);
        const NewKey made = writeNewKey(directory, access(), geteuid());
        umask(before);
        CHECK(isKey(made.key), "there should be a key: " << made.problem);
        CHECK((statOf(directory + "/" + kKeyFileName).st_mode & 07777) == 0640, "with the mode it should have");
    }
}

void testWrongDirectories() {
    std::cout << "A directory that isn't as the installer made it gets no key" << std::endl;
    const uid_t me = geteuid();
    expectNone("a missing directory", root + "/missing", access(), me, "can't be opened");
    expectNone("another owner", makeDirectory("owner"), access(), me + 1, "owner is " + std::to_string(me));
    KeyAccess otherGroup = access();
    ++otherGroup.group;
    expectNone("another group", makeDirectory("group"), otherGroup, me, "group is ");
    for (const mode_t mode : {0700, 0755, 0751, 0770, 01750}) {
        expectNone("another mode", makeDirectory("mode" + std::to_string(mode), mode), access(), me, "mode is ");
    }

    const std::string listed = makeDirectory("list");
    allowEveryone(listed, "list,search,file_inherit,read");
    expectNone("an access control list", listed, access(), me, "access control list");

    const std::string target = makeDirectory("target");
    CHECK(symlink(target.c_str(), (root + "/link").c_str()) == 0, "can't make a link");
    expectNone("a link", root + "/link", access(), me, "can't be opened");
    std::ofstream(root + "/file") << "x";
    expectNone("a file", root + "/file", access(), me, "can't be opened");
}

void testOldKeyFiles() {
    std::cout << "What is in place of the key file is replaced, and its target left alone" << std::endl;
    const std::string directory = makeDirectory("old");
    const std::string path = directory + "/" + kKeyFileName;
    const std::string victim = root + "/victim";
    std::ofstream(victim) << "mine";
    chmod(victim.c_str(), 0644);

    const auto expectReplaced = [&](const char* what) {
        const NewKey made = writeNewKey(directory, access(), geteuid());
        CHECK(isKey(made.key) && contentsOf(path) == made.key && S_ISREG(statOf(path).st_mode) &&
                  statOf(path).st_nlink == 1,
              what << " should be replaced: " << made.problem);
        CHECK(contentsOf(victim) == "mine" && (statOf(victim).st_mode & 07777) == 0644,
              what << ": what it pointed to stays as it was");
    };
    CHECK(symlink(victim.c_str(), path.c_str()) == 0, "can't make a link");
    expectReplaced("a link");
    CHECK(unlink(path.c_str()) == 0 && link(victim.c_str(), path.c_str()) == 0, "can't make a hard link");
    expectReplaced("a hard link");
    allowEveryone(path, "read");
    expectReplaced("a file with an access control list");
    CHECK(unlink(path.c_str()) == 0 && mkdir(path.c_str(), 0700) == 0, "can't make a directory");
    const NewKey none = writeNewKey(directory, access(), geteuid());
    CHECK(none.key.empty() && !none.problem.empty(), "a directory can't be replaced, so there is no key");
}

void testKeyDirectory() {
    std::cout << "The directory is next to a redirected streams.json" << std::endl;
    setenv("AES67_CONFIG_PATH", "/somewhere/else/streams.json", 1);
    CHECK(keyDirectory() == "/somewhere/else/control", keyDirectory());
    unsetenv("AES67_CONFIG_PATH");
    CHECK(keyDirectory() == "/Library/Application Support/AES67Driver/control", keyDirectory());
}

void testPlannedAccess() {
    std::cout << "Administrators can read it, and no other user" << std::endl;
    const struct group* const admin = getgrnam("admin");
    CHECK(admin && admin->gr_gid == kKeyAccess.group, "the group is admin");
    CHECK(kKeyAccess.directoryMode == 0750 && kKeyAccess.fileMode == 0640, "read-only for the group, nothing for others");
}

} // namespace

int main() {
    std::cout << "=== Control key tests (#27) ===" << std::endl;
    std::string path = "/private/tmp/aes67_controlkey_XXXXXX";
    if (!mkdtemp(path.data())) {
        std::cerr << "can't make a directory in /private/tmp" << std::endl;
        return 1;
    }
    root = path;
    testPlannedAccess();
    testKeyFile();
    testUmask();
    testWrongDirectories();
    testOldKeyFiles();
    testKeyDirectory();
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
