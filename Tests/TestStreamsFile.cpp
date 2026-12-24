/// @file TestStreamsFile.cpp
/// @brief What StreamManager knows about streams.json between loads and saves (#141),
/// and the lock between processes that change it (#515).
///
/// This binary runs itself again as the other process. A forked copy of it that
/// goes on without exec can crash, for example when it logs (#664).

#include "../NetworkEngine/ConfigLock.h"
#include "../NetworkEngine/StreamsFile.h"
#include "TestPorts.h"
#include "TestReport.h"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <new>
#include <optional>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace AES67;

extern char** environ;

namespace {

using Status = StreamsFile::SaveResult::Status;

void check(bool holds, const std::string& description) {
    if (!holds) TestReport::problem(description);
}

std::string readFile(const std::string& path) {
    std::ifstream file(path);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void writeFile(const std::string& path, const std::string& contents) {
    std::ofstream(path) << contents;
}

/// The path of a streams.json that doesn't exist yet, in an empty directory.
/// A StreamsFile made after this call uses it.
std::string newPath() {
    const std::string dir = TestSupport::laneTempPath("aes67_streamsfile_", "test");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = dir + "/streams.json";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
    return path;
}

/// A file with one entry that can't be read as a stream, but is kept.
std::string fileWithEntry(const std::string& name) {
    return R"({"version": "1.0", "streams": [{"note": ")" + name + "\"}]}";
}

StreamsFile::Contents contentsWithEntry(const std::string& name) {
    StreamsFile::Contents contents;
    contents.notLoaded.push_back(JsonValue::object().add("note", JsonValue::string(name)));
    return contents;
}

bool save(StreamsFile& file, const std::string& name) {
    return file.save([&] { return contentsWithEntry(name); });
}

void testSaveResult() {
    std::cout << "The result of the last save is kept" << std::endl;
    const std::string path = newPath();
    StreamsFile file;
    check(file.lastSave().status == Status::None && !file.isOurs(), "nothing is known at first");
    check(file.load().status == LoadedStreamConfig::Status::Missing && file.isOurs(), "a missing file holds nothing else");
    check(file.lastSave().status == Status::None, "a load is no save");
    check(save(file, "One") && file.lastSave().status == Status::Saved, "a save that works says so");
    check(readFile(path).find("One") != std::string::npos, "and the file has it");

    // A directory in the file's place: reading it fails, as root too
    std::filesystem::remove(path);
    std::filesystem::create_directory(path);
    check(!save(file, "Two") && file.lastSave().status == Status::Failed, "a save that fails says so");
    check(file.lastSave().problem.find("can't read " + path) == 0, "and why: " + file.lastSave().problem);
    check(file.isOurs(), "we still hold what the file had");

    std::filesystem::remove(path);
    check(save(file, "Three"), "the next save works");
    check(file.lastSave().status == Status::Saved && file.lastSave().problem.empty(), "and replaces the result");

    writeFile(path, "{");
    check(!save(file, "Four"), "a damaged file isn't saved over");
    check(file.lastSave().problem.find(path + " ") == 0, "and is named: " + file.lastSave().problem);
    check(readFile(path) == "{", "it stays as it is");
}

void testExceptionCountsAsFailedSave() {
    std::cout << "A save ended by an exception doesn't keep the result of the one before" << std::endl;
    newPath();
    StreamsFile file;
    check(save(file, "One"), "the first save works");
    bool thrown = false;
    try {
        file.save([]() -> StreamsFile::Contents { throw std::bad_alloc(); });
    } catch (const std::bad_alloc&) {
        thrown = true;
    }
    check(thrown, "the caller gets the exception");
    check(file.lastSave().status == Status::Failed && !file.lastSave().problem.empty(), "and the save counts as failed");
}

void testFileThatDidNotLoadIsNotSavedOver() {
    std::cout << "A file that didn't load is not saved over until it is loaded or gone" << std::endl;
    const std::string path = newPath();
    writeFile(path, "{");
    StreamsFile file;
    check(file.load().status == LoadedStreamConfig::Status::Corrupt && !file.isOurs(), "a damaged file isn't ours");

    const std::string repaired = fileWithEntry("Repaired");
    writeFile(path, repaired);
    bool copied = false;
    check(!file.save([&] {
              copied = true;
              return contentsWithEntry("Over");
          }) && !copied,
          "a save is refused before the streams are copied");
    check(file.lastSave().status == Status::Failed &&
              file.lastSave().problem.find(path + " could not be loaded") == 0,
          "with the reason: " + file.lastSave().problem);
    check(readFile(path) == repaired, "and the repaired file stays");

    check(file.load().entries.size() == 1 && file.isOurs(), "once it loads it is ours");
    check(file.lastSave().status == Status::Failed, "the load doesn't change how the save ended");
    check(save(file, "Over"), "and it can be saved over");

    writeFile(path, "{");
    file.load();
    std::filesystem::remove(path);
    check(save(file, "New") && file.isOurs(), "a file that is gone can be written again");
}

void testChangeByOthersIsSeen() {
    std::cout << "A change someone else makes to the file is seen until it is loaded" << std::endl;
    const std::string path = newPath();
    StreamsFile file;
    check(file.changedSinceUse(), "before the first load there is nothing to compare with");
    file.load();
    check(!file.changedSinceUse(), "a file that is still missing hasn't changed");
    check(save(file, "Ours") && !file.changedSinceUse(), "our own save is no change");

    const std::string ours = readFile(path);
    const std::string edited = fileWithEntry("Edited");
    writeFile(path, edited);
    check(file.changedSinceUse(), "an edit is");
    file.load();
    check(!file.changedSinceUse(), "until the file is loaded");

    std::filesystem::remove(path);
    check(file.changedSinceUse(), "so is a removal");
    std::filesystem::create_directory(path);
    check(file.changedSinceUse(), "and a file that can't be read");
    check(!save(file, "Failed"), "a save over that fails");
    std::filesystem::remove(path);
    writeFile(path, edited);
    check(!file.changedSinceUse(), "and we still know what the file held before it");
    writeFile(path, ours);
    check(file.changedSinceUse(), "an older text of ours is a change too");

    writeFile(path, "{");
    file.load();
    check(!file.changedSinceUse(), "a damaged file is remembered as well");
    writeFile(path, edited);
    check(file.changedSinceUse(), "so its repair is seen");
}

constexpr int kReport = 3;  // the other process's descriptor for its "ready"
std::string ownProgram;

/// Tells the test that it may go on. Only in the other process.
void reportReady() { (void)!write(kReport, "r", 1); }

/// This program as another process, which does `work` on `path`: see runOther().
class OtherProcess {
public:
    OtherProcess(std::string work, std::string path) {
        int ends[2];
        if (pipe(ends) != 0) return;
        posix_spawn_file_actions_t files;
        posix_spawn_file_actions_init(&files);
        posix_spawn_file_actions_addclose(&files, ends[0]);
        posix_spawn_file_actions_adddup2(&files, ends[1], kReport);
        char* const arguments[] = {ownProgram.data(), work.data(), path.data(), nullptr};
        if (posix_spawn(&pid_, ownProgram.c_str(), &files, nullptr, arguments, environ) != 0) pid_ = -1;
        posix_spawn_file_actions_destroy(&files);
        close(ends[1]);
        char byte = 0;
        ready_ = read(ends[0], &byte, 1) == 1;
        close(ends[0]);
    }
    ~OtherProcess() { kill(); }
    OtherProcess(const OtherProcess&) = delete;
    OtherProcess& operator=(const OtherProcess&) = delete;

    bool ready() const { return ready_; }

    /// Waits for its end. Whether its work went well.
    bool finish() {
        int status = 1;
        if (pid_ <= 0) return false;
        while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
        pid_ = -1;
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }

    void kill() {
        if (pid_ <= 0) return;
        ::kill(pid_, SIGKILL);
        finish();
    }

private:
    pid_t pid_{-1};
    bool ready_{false};
};

/// Holds the lock on `path` until it is killed.
bool holdForever(const std::string& path) {
    const ConfigLock lock(path, std::chrono::seconds(30));
    if (lock.state() != ConfigLock::State::Held) return false;
    reportReady();
    for (;;) pause();
}

/// Replaces the file while it has the lock, some time after it got that.
bool saveSlowly(const std::string& path) {
    const ConfigLock lock(path, std::chrono::seconds(30));
    if (lock.state() != ConfigLock::State::Held) return false;
    reportReady();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    return StreamConfigManager::writeFileAtomically(path, R"({"version": "1.0", "latencyMs": 4.5, "streams": []})");
}

/// Adds an entry as aes67ctl does: lock, read, change, replace.
bool addEntry(const std::string& path, const std::string& name) {
    const ConfigLock lock(path, std::chrono::seconds(60));
    if (lock.state() != ConfigLock::State::Held) return false;
    const std::string text = readFile(path);
    std::vector<JsonValue> entries;
    for (const auto& entry : StreamConfigManager::fromJSON(text).value_or(std::vector<SavedStreamEntry>{})) {
        entries.push_back(entry.raw);
    }
    entries.push_back(JsonValue::object().add("note", JsonValue::string(name)));
    // Long enough for the other process to read the old file, if it could
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return StreamConfigManager::writeFileAtomically(
        path, StreamConfigManager::toJSON({}, entries, StreamConfigManager::fileSettings(text)));
}

constexpr int kEach = 10;

bool addAll(const std::string& path, const std::string& prefix) {
    bool ok = true;
    for (int i = 0; i < kEach; ++i) ok = addEntry(path, prefix + std::to_string(i)) && ok;
    return ok;
}

/// What the other process does. Whether it went well.
bool runOther(const std::string& work, const std::string& path) {
    if (work == "hold") return holdForever(path);
    if (work == "save") return saveSlowly(path);
    if (work != "add") return false;
    reportReady();
    return addAll(path, "other-");
}

void testTwoProcessesKeepEachOthersStreams() {
    std::cout << "Two processes that add streams at the same time keep each other's" << std::endl;
    const std::string path = newPath();
    OtherProcess other("add", path);
    check(other.ready(), "the other process runs");
    check(addAll(path, "own-"), "every add works here");
    check(other.finish(), "and there");

    const std::string text = readFile(path);
    for (int i = 0; i < kEach; ++i) {
        for (const char* prefix : {"own-", "other-"}) {
            const std::string name = prefix + std::to_string(i);
            check(text.find('"' + name + '"') != std::string::npos, name + " is kept");
        }
    }
}

void testSaveWaitsForAnotherProcess() {
    std::cout << "A save waits for a process that is changing the file, and keeps its settings" << std::endl;
    const std::string path = newPath();
    // Far longer than the other process needs, also on a busy machine. A save
    // that didn't wait would be replaced by the other process's file
    StreamsFile file(std::chrono::minutes(2));
    check(save(file, "Before"), "the first save works");
    OtherProcess other("save", path);
    check(other.ready(), "the other process has the lock");
    check(save(file, "Ours"), "the save works: " + file.lastSave().problem);
    check(other.finish(), "and so does the other process's");
    const std::string text = readFile(path);
    check(text.find("Ours") != std::string::npos, "the file has what was saved last");
    check(text.find("4.5") != std::string::npos, "and the setting the other process wrote");
}

void testLockOfDeadProcessIsFree() {
    std::cout << "A process that dies with the lock doesn't keep it" << std::endl;
    const std::string path = newPath();
    OtherProcess other("hold", path);
    check(other.ready(), "the other process has the lock");
    check(ConfigLock(path, std::chrono::milliseconds(0)).state() == ConfigLock::State::Busy, "nobody else gets it");
    other.kill();
    check(ConfigLock(path, std::chrono::milliseconds(0)).state() == ConfigLock::State::Held, "until it is dead");
    StreamsFile file;
    check(save(file, "After"), "then a save works: " + file.lastSave().problem);
}

/// How many lines `work` logs that contain `text`. Only the stand-in for
/// os_log that Linux uses writes to stderr: nullopt on macOS.
std::optional<int> linesLogged(const std::string& text, const std::function<void()>& work) {
#ifdef __APPLE__
    (void)text;
    work();
    return std::nullopt;
#else
    const std::string path = TestSupport::laneTempPath("aes67_streamsfile_", "log");
    std::fflush(stderr);
    const int before = dup(STDERR_FILENO);
    const int log = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    dup2(log, STDERR_FILENO);
    close(log);
    work();
    std::fflush(stderr);
    dup2(before, STDERR_FILENO);
    close(before);

    const std::string logged = readFile(path);
    std::filesystem::remove(path);
    std::cerr << logged;
    int lines = 0;
    for (size_t at = logged.find(text); at != std::string::npos; at = logged.find(text, at + text.size())) ++lines;
    return lines;
#endif
}

void testUnknownDirectionIsNamed() {
    std::cout << "#623: a direction the driver doesn't know is logged, and its stream still loads" << std::endl;
    const std::string path = newPath();
    const auto linesFor = [&path](const std::string& direction) {
        SDPSession sdp;
        sdp.sessionName = "Mix";
        sdp.connectionAddress = "239.69.1.1";
        sdp.port = 5004;
        sdp.numChannels = 2;
        sdp.direction = direction;
        ChannelMapping mapping;
        mapping.streamID = StreamID::generate();
        mapping.streamName = "Mix";
        mapping.streamChannelCount = 2;
        mapping.deviceChannelCount = 2;
        writeFile(path, StreamConfigManager::toJSON({StreamConfigManager::createConfig(sdp, mapping)}));
        StreamsFile file;
        const std::string warning = "stream 'Mix' has the unknown direction \"" + direction + "\"";
        return linesLogged(warning, [&] {
            const auto entries = file.load().entries;
            check(entries.size() == 1 && entries[0].config && entries[0].config->sdp.direction == direction,
                  direction + " loads as it is written");
        });
    };
    for (const char* direction : {"sendOnly", "send", ""}) {
        check(linesFor(direction).value_or(1) == 1, "\"" + std::string(direction) + "\" is logged once");
    }
    for (const char* direction : {"recvonly", "sendonly", "sendrecv", "inactive"}) {
        check(linesFor(direction).value_or(0) == 0, std::string(direction) + " is known");
    }
}

void testSaveGoesOnWithoutLockOfStuckProcess() {
    std::cout << "A save goes on without the lock if a process never lets go" << std::endl;
    constexpr std::chrono::milliseconds kWait{200};
    const std::string path = newPath();
    writeFile(path, fileWithEntry("Before"));
    OtherProcess other("hold", path);
    check(other.ready(), "the other process has the lock");

    StreamsFile file(kWait);
    check(file.load().entries.size() == 1 && file.isOurs(), "the streams still load");
    const std::string warning = "streams are saved without a lock: another program is changing " + path;
    const auto whileHeld = linesLogged(warning, [&] {
        const auto start = std::chrono::steady_clock::now();
        check(save(file, "First"), "the save works: " + file.lastSave().problem);
        check(std::chrono::steady_clock::now() - start >= kWait, "after the whole wait");
        check(readFile(path).find("First") != std::string::npos, "and the file has it");
        check(save(file, "Second") && readFile(path).find("Second") != std::string::npos, "so does the next");
    });
    check(whileHeld.value_or(1) == 1, "two saves without the lock are logged once");

    other.kill();
    const auto onceFree = linesLogged(warning, [&] { check(save(file, "Third"), "a save with the lock works"); });
    check(onceFree.value_or(0) == 0, "and logs nothing");

    OtherProcess next("hold", path);
    check(next.ready(), "another process has the lock");
    const auto heldAgain = linesLogged(warning, [&] { check(save(file, "Fourth"), "a save works again"); });
    check(heldAgain.value_or(1) == 1, "and is logged, as it is a new problem");
}

void testDirectoryThatCannotBeLocked() {
    std::cout << "A directory that isn't there can't be locked, and a save makes it" << std::endl;
    const std::string path = newPath();
    std::filesystem::remove_all(std::filesystem::path(path).parent_path());
    const ConfigLock lock(path, std::chrono::seconds(30));
    check(lock.state() == ConfigLock::State::Unavailable && lock.problem().find("can't open ") == 0,
          "the reason is known at once: " + lock.problem());
    StreamsFile file;
    check(save(file, "First"), "the first save works: " + file.lastSave().problem);
    size_t files = 0;
    for ([[maybe_unused]] const auto& entry :
         std::filesystem::directory_iterator(std::filesystem::path(path).parent_path())) {
        ++files;
    }
    check(files == 1, "and leaves only streams.json");
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3) return runOther(argv[1], argv[2]) ? 0 : 1;
    ownProgram = argv[0];

    testSaveResult();
    testExceptionCountsAsFailedSave();
    testFileThatDidNotLoadIsNotSavedOver();
    testChangeByOthersIsSeen();
    testTwoProcessesKeepEachOthersStreams();
    testSaveWaitsForAnotherProcess();
    testLockOfDeadProcessIsFree();
    testUnknownDirectionIsNamed();
    testSaveGoesOnWithoutLockOfStuckProcess();
    testDirectoryThatCannotBeLocked();

    std::filesystem::remove_all(TestSupport::laneTempPath("aes67_streamsfile_", "test"));
    return TestReport::finish();
}
