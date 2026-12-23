/// @file TestStreamsFile.cpp
/// @brief What StreamManager knows about streams.json between loads and saves (#141),
/// and the lock between processes that change it (#515).

#include "../NetworkEngine/ConfigLock.h"
#include "../NetworkEngine/StreamsFile.h"
#include "TestPorts.h"
#include "TestReport.h"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <new>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace AES67;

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

/// Another process that runs `work`, which returns whether it went well and
/// calls the function it is given once this process may go on.
class OtherProcess {
public:
    using Work = std::function<bool(const std::function<void()>& ready)>;

    explicit OtherProcess(const Work& work) {
        int ends[2];
        if (pipe(ends) != 0) return;
        pid_ = fork();
        if (pid_ == 0) {
            close(ends[0]);
            const bool ok = work([&] { (void)!write(ends[1], "r", 1); });
            _exit(ok ? 0 : 1);
        }
        close(ends[1]);
        char byte = 0;
        ready_ = read(ends[0], &byte, 1) == 1;
        close(ends[0]);
    }
    ~OtherProcess() { kill(); }
    OtherProcess(const OtherProcess&) = delete;
    OtherProcess& operator=(const OtherProcess&) = delete;

    bool ready() const { return ready_; }

    /// Waits for its end. Whether `work` went well.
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
bool holdForever(const std::string& path, const std::function<void()>& ready) {
    const ConfigLock lock(path, std::chrono::seconds(30));
    if (lock.state() != ConfigLock::State::Held) return false;
    ready();
    for (;;) pause();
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

void testTwoProcessesKeepEachOthersStreams() {
    std::cout << "Two processes that add streams at the same time keep each other's" << std::endl;
    constexpr int kEach = 10;
    const std::string path = newPath();
    const auto addAll = [&path](const std::string& prefix) {
        bool ok = true;
        for (int i = 0; i < kEach; ++i) ok = addEntry(path, prefix + std::to_string(i)) && ok;
        return ok;
    };
    OtherProcess other([&](const std::function<void()>& ready) {
        ready();
        return addAll("other-");
    });
    check(other.ready(), "the other process runs");
    check(addAll("own-"), "every add works here");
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
    StreamsFile file;
    check(save(file, "Before"), "the first save works");
    OtherProcess other([&path](const std::function<void()>& ready) {
        const ConfigLock lock(path, std::chrono::seconds(30));
        if (lock.state() != ConfigLock::State::Held) return false;
        ready();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        return StreamConfigManager::writeFileAtomically(path,
                                                        R"({"version": "1.0", "latencyMs": 4.5, "streams": []})");
    });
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
    OtherProcess other([&path](const std::function<void()>& ready) { return holdForever(path, ready); });
    check(other.ready(), "the other process has the lock");
    check(ConfigLock(path, std::chrono::milliseconds(0)).state() == ConfigLock::State::Busy, "nobody else gets it");
    other.kill();
    check(ConfigLock(path, std::chrono::milliseconds(0)).state() == ConfigLock::State::Held, "until it is dead");
    StreamsFile file;
    check(save(file, "After"), "then a save works: " + file.lastSave().problem);
}

void testSaveGivesUpOnAStuckProcess() {
    std::cout << "A save fails, with the reason, if a process never lets go" << std::endl;
    const std::string path = newPath();
    const std::string before = fileWithEntry("Before");
    writeFile(path, before);
    OtherProcess other([&path](const std::function<void()>& ready) { return holdForever(path, ready); });
    check(other.ready(), "the other process has the lock");

    StreamsFile file;
    check(file.load().entries.size() == 1 && file.isOurs(), "the streams still load");
    bool copied = false;
    const auto start = std::chrono::steady_clock::now();
    check(!file.save([&] {
              copied = true;
              return contentsWithEntry("Over");
          }) && !copied,
          "the save is refused before the streams are copied");
    check(std::chrono::steady_clock::now() - start >= ConfigLock::kDriverWait, "after the whole wait");
    check(file.lastSave().status == Status::Failed &&
              file.lastSave().problem.find("another program is changing " + path) == 0,
          "with the reason: " + file.lastSave().problem);
    check(readFile(path) == before, "and the file stays as it is");

    other.kill();
    check(save(file, "Over"), "once it has let go, a save works: " + file.lastSave().problem);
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

int main() {
    testSaveResult();
    testExceptionCountsAsFailedSave();
    testFileThatDidNotLoadIsNotSavedOver();
    testChangeByOthersIsSeen();
    testTwoProcessesKeepEachOthersStreams();
    testSaveWaitsForAnotherProcess();
    testLockOfDeadProcessIsFree();
    testSaveGivesUpOnAStuckProcess();
    testDirectoryThatCannotBeLocked();

    std::filesystem::remove_all(TestSupport::laneTempPath("aes67_streamsfile_", "test"));
    return TestReport::finish();
}
