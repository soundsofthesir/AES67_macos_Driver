/// @file TestStreamsFile.cpp
/// @brief What StreamManager knows about streams.json between loads and saves (#141).

#include "../NetworkEngine/StreamsFile.h"
#include "TestPorts.h"
#include "TestReport.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <new>
#include <string>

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

} // namespace

int main() {
    testSaveResult();
    testExceptionCountsAsFailedSave();
    testFileThatDidNotLoadIsNotSavedOver();
    testChangeByOthersIsSeen();

    std::filesystem::remove_all(TestSupport::laneTempPath("aes67_streamsfile_", "test"));
    return TestReport::finish();
}
