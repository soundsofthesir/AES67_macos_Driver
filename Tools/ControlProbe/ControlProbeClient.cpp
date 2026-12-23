//
// ControlProbeClient.cpp
// AES67 macOS Driver - issue #27, step 0 of Docs/ControlChannel-Plan.md
//
// Runs the ten checks of step 0 against the installed probe driver, and
// prints one plain text result:
//
//   sudo AES67ControlProbeClient [--skip-slow | --yes] | tee control-probe-result.txt
//
// It asks before item 7. --skip-slow leaves that item out, and --yes runs it,
// both without a question.
//
// It needs root only to act as three accounts: the administrator who ran
// sudo, "nobody" as a user without rights, and root itself. This process
// never calls Core Audio. Each check runs in a new process, in the account it
// is about. The result has no user name, computer name or serial number.
//
// How to run it: Docs/Spikes/S5-Control-Channel.md
//

#include "ControlProbe.h"
#include "ControlProbeWorker.h"
#include <fcntl.h>
#include <grp.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

extern char** environ;

namespace {

using namespace ControlProbe;

constexpr gid_t kAdminGroup = 80;
constexpr uint64_t kRepeats = 10000;
// A leak of every 4 KB value would come to 40 MB or more
constexpr double kMemoryLimitMB = 4.0;
constexpr double kMinTickValues = 10.0;  // item 8 reads for 12 s, and the value changes each second
constexpr double kSlowCallMs = 500.0;     // a call that waited for the slow getter takes up to 2000
constexpr double kPlaybackGapMs = 200.0;  // the longest usual buffer is 4096 frames, 93 ms at 44.1 kHz

struct Accounts {
    std::string root = "0";
    std::string admin;
    std::string nobody;
};

/// What a worker printed
struct Values {
    std::map<std::string, std::string> map;

    std::string operator[](const std::string& key) const {
        const auto found = map.find(key);
        if (found != map.end()) return found->second;
        return has("account") ? "couldn't switch account" : "no answer";
    }
    bool has(const std::string& key) const { return map.count(key) != 0; }
    bool ok(const std::string& key) const { return (*this)[key] == "ok"; }
    double number(const std::string& key) const {
        const auto found = map.find(key);
        return found == map.end() ? 0.0 : strtod(found->second.c_str(), nullptr);
    }
};

/// A copy of this program that runs one part of the test
class Worker {
public:
    Worker(const std::string& account, unsigned limitSeconds, const std::vector<std::string>& args) {
        char path[PATH_MAX];
        uint32_t size = sizeof(path);
        int ends[2];
        if (_NSGetExecutablePath(path, &size) != 0 || pipe(ends) != 0) return;
        fcntl(ends[0], F_SETFD, FD_CLOEXEC);
        fcntl(ends[1], F_SETFD, FD_CLOEXEC);

        std::vector<std::string> all{path, "--worker", account, std::to_string(limitSeconds)};
        all.insert(all.end(), args.begin(), args.end());
        std::vector<char*> argv;
        for (std::string& arg : all) argv.push_back(arg.data());
        argv.push_back(nullptr);

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO);
        if (posix_spawn(&pid_, path, &actions, nullptr, argv.data(), environ) != 0) pid_ = -1;
        posix_spawn_file_actions_destroy(&actions);
        close(ends[1]);
        output_ = fdopen(ends[0], "r");
    }
    ~Worker() { finish(); }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    /// Reads up to the worker's "ready" line. False if it ended before that.
    bool waitUntilReady() {
        while (readLine()) {
            if (values_.has("ready")) return true;
        }
        return false;
    }

    /// Waits for the end of the worker, which its own time limit guarantees
    const Values& finish() {
        while (readLine()) {}
        if (output_) fclose(output_);
        output_ = nullptr;
        if (pid_ > 0) {
            while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        }
        pid_ = -1;
        return values_;
    }

private:
    bool readLine() {
        char* line = nullptr;
        size_t capacity = 0;
        const ssize_t length = output_ ? getline(&line, &capacity, output_) : -1;
        if (length > 0) {
            std::string text(line, static_cast<size_t>(length));
            if (text.back() == '\n') text.pop_back();
            const size_t equals = text.find('=');
            if (equals != std::string::npos) values_.map[text.substr(0, equals)] = text.substr(equals + 1);
        }
        free(line);
        return length > 0;
    }

    pid_t pid_ = -1;
    FILE* output_ = nullptr;
    Values values_;
};

Values run(const std::string& account, unsigned limitSeconds, const std::vector<std::string>& args) {
    Worker worker(account, limitSeconds, args);
    return worker.finish();
}

enum class Verdict { pass, fail, notTested };

struct Item {
    std::string title;
    Verdict verdict = Verdict::notTested;
    std::vector<std::string> lines;

    void check(bool passed) { verdict = passed ? Verdict::pass : Verdict::fail; }
    void add(const std::string& line) { lines.push_back(line); }
};

/// The verdict of an item with several parts. One wrong answer fails it.
/// Without one, a part that gave no answer leaves it not tested.
class Parts {
public:
    void add(bool answered, bool good) {
        failed_ = failed_ || (answered && !good);
        missing_ = missing_ || !answered;
    }
    Verdict verdict() const {
        return failed_ ? Verdict::fail : missing_ ? Verdict::notTested : Verdict::pass;
    }

private:
    bool failed_ = false;
    bool missing_ = false;
};

const char* verdictName(Verdict verdict) {
    return verdict == Verdict::pass ? "PASS" : verdict == Verdict::fail ? "FAIL" : "NOT TESTED";
}

std::string fixed(double value, int decimals) {
    char text[64];
    snprintf(text, sizeof(text), "%.*f", decimals, value);
    return text;
}

bool startsWith(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

void progress(const std::string& text) { fprintf(stderr, "%s\n", text.c_str()); }

// --- The items, as numbered in the plan ---

Item texts(const Accounts& accounts) {
    Item item{"Text of 1 KB, 64 KB and 1 MB arrives whole"};
    const Values values = run(accounts.admin, 60, {"texts"});
    Parts reads;
    Parts all;
    for (const FixedText& text : kFixedTexts) {
        const std::string size = std::to_string(text.bytes);
        reads.add(values.has("read." + size), values.ok("read." + size));
        all.add(values.has("read." + size), values.ok("read." + size));
        all.add(values.has("write." + size), values.ok("write." + size));
        item.add(size + " bytes: read " + values["read." + size] + " (" + values["readms." + size] +
                 " ms), write and read back " + values["write." + size] + " (" + values["writems." + size] + " ms)");
    }
    item.add(std::string("Reading alone: ") + verdictName(reads.verdict()));
    item.verdict = all.verdict();
    return item;
}

void accountItems(const Accounts& accounts, Item& access, Item& identity) {
    access.title = "A normal user and an administrator can read and write";
    identity.title = "The driver sees the client's process ID, and its error reaches the client";
    Parts accessParts;
    Parts identityParts;
    const std::pair<const char*, std::string> users[] = {{"Administrator", accounts.admin},
                                                         {"Account nobody", accounts.nobody}};
    for (const auto& [name, account] : users) {
        const Values values = run(account, 60, {"account"});
        accessParts.add(values.has("read"), values.ok("read"));
        accessParts.add(values.has("write"), values.ok("write"));
        access.add(std::string(name) + ": read " + values["read"] + ", write and read back " + values["write"]);
        // "unknown" means that the driver saw no write from this account. If
        // the refused request didn't reach the driver, the error isn't the
        // driver's.
        identityParts.add(values.has("writerpid") && values["writerpid"] != "unknown", values["writerpid"] == "own");
        const bool errorCame = values["refuse"] == "error 'pbno'";
        identityParts.add(errorCame || values["refusereached"] == "yes", errorCame);
        identity.add(std::string(name) + ": process ID on a write: " + values["writerpid"] +
                     ", on a read: " + values["readerpid"]);
        identity.add(std::string(name) + ": the driver refused a write with 'pbno', the client got: " +
                     values["refuse"] + " (request reached the driver: " + values["refusereached"] + ")");
    }
    access.verdict = accessParts.verdict();
    identity.verdict = identityParts.verdict();
}

Item listener(const Accounts& accounts) {
    Item item{"A change reaches a listener in another process"};
    const std::string text = "listener test " + std::to_string(getpid());
    Worker listening(accounts.admin, 40, {"listen", "text", "5", text});
    const bool ready = listening.waitUntilReady();
    const Values written = run(accounts.nobody, 40, {"write", "text", text});
    const Values& heard = listening.finish();
    item.add("Listener: " + heard["listen"] + ", write: " + written["write"] + ", notifications: " +
             heard["notifications"]);
    if (!ready || !written.ok("write") || !heard.has("notifications")) return item;
    const double seenAt = heard.number("seenat");
    if (seenAt > 0.0) {
        item.add("The listener read the new value " + fixed((seenAt - written.number("at")) / 1e6, 1) +
                 " ms after the write began");
    }
    item.check(heard.number("notifications") > 0.0 && seenAt > 0.0);
    return item;
}

/// Memory of Core Audio's own daemon in bytes, 0 if it can't be read
double coreAudioMemory() {
    std::vector<pid_t> pids(8192);
    const int count = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    for (int i = 0; i < count && i < static_cast<int>(pids.size()); ++i) {
        char name[64] = {};
        if (proc_name(pids[static_cast<size_t>(i)], name, sizeof(name)) <= 0 || strcmp(name, "coreaudiod") != 0) {
            continue;
        }
        rusage_info_v2 usage{};
        if (proc_pid_rusage(pids[static_cast<size_t>(i)], RUSAGE_INFO_V2, reinterpret_cast<rusage_info_t*>(&usage)) ==
            0) {
            return static_cast<double>(usage.ri_phys_footprint);
        }
    }
    return 0.0;
}

Item memory(const Accounts& accounts) {
    Item item{"Memory after 10,000 reads and 10,000 writes of 4 KB"};
    // Buffers that are made once and kept are not a leak
    run(accounts.admin, 150, {"repeat", "write", "500"});
    run(accounts.admin, 150, {"repeat", "read", "500"});

    Parts all;
    for (const char* name : {"read", "write"}) {
        const std::string kind = name;
        const Values stateBefore = run(accounts.admin, 60, {"state"});
        const double daemon = coreAudioMemory();
        const Values values = run(accounts.admin, 150, {"repeat", kind, std::to_string(kRepeats)});
        const Values stateAfter = run(accounts.admin, 60, {"state"});
        const double daemonAfter = coreAudioMemory();

        const double host = stateBefore.number("memory");
        const double hostAfter = stateAfter.number("memory");
        const bool fresh = stateBefore["fresh"] == "yes" && stateAfter["fresh"] == "yes";
        const double done = values.number("done");
        const double growth = (hostAfter - host) / 1048576.0;
        Parts part;
        part.add(fresh && host > 0.0 && hostAfter > 0.0 && done >= static_cast<double>(kRepeats),
                 values["errors"] == "0" && growth < kMemoryLimitMB && (kind == "read" || values.ok("last")));
        if (part.verdict() != Verdict::pass) all.add(part.verdict() == Verdict::fail, false);
        item.add(values["done"] + " " + kind + "s in " + fixed(values.number("ms") / 1000.0, 1) + " s, " +
                 values["errors"] + " errors" + (kind == "write" ? ", last text: " + values["last"] : ""));
        item.add("  Driver host: " + fixed(host / 1048576.0, 1) + " MB before, " +
                 fixed(hostAfter / 1048576.0, 1) + " MB after, " +
                 fixed(done > 0.0 ? (hostAfter - host) / done : 0.0, 0) + " bytes for each " + kind);
        item.add(daemon > 0.0 && daemonAfter > 0.0
                     ? "  coreaudiod: " + fixed(daemon / 1048576.0, 1) + " MB before, " +
                           fixed(daemonAfter / 1048576.0, 1) + " MB after (not judged, other apps use it too)"
                     : "  coreaudiod: not measured");
        if (!fresh) item.add("  The driver's memory wasn't read fresh, so it isn't judged");
        item.add("  This part alone: " + std::string(verdictName(part.verdict())));
    }
    item.add("Passes if the driver host grows by less than " + fixed(kMemoryLimitMB, 0) + " MB each time");
    item.verdict = all.verdict();
    return item;
}

Item keyFiles(const Accounts& accounts, const Values& state) {
    Item item{"The driver can write the key file, and only the right accounts can read it"};
    struct Case {
        const char* name;
        const char* path;
        std::string written;
        const char* mode;
        const char* admin;  // what an administrator should get
    };
    const Case cases[] = {{"Mode 0600", kRootKeyPath, state["rootkey"], "mode=600", "denied"},
                          {"Mode 0640, group admin", kAdminKeyPath, state["adminkey"], "gid=80 mode=640", "read"}};
    Parts parts;
    for (const Case& test : cases) {
        const Values root = run(accounts.root, 10, {"readfile", test.path});
        const Values admin = run(accounts.admin, 10, {"readfile", test.path});
        const Values nobody = run(accounts.nobody, 10, {"readfile", test.path});
        parts.add(true, startsWith(test.written, "ok") && contains(test.written, test.mode));
        parts.add(root.has("file"), root["file"] == "read");
        parts.add(admin.has("file"), admin["file"] == test.admin);
        parts.add(nobody.has("file"), nobody["file"] == "denied");
        item.add(std::string(test.name) + ": driver: " + test.written + "; root: " + root["file"] +
                 ", administrator: " + admin["file"] + ", account nobody: " + nobody["file"]);
    }
    // Without a report from the driver there is nothing to judge
    if (state.has("adminkey") && !state["adminkey"].empty()) item.verdict = parts.verdict();
    return item;
}

void addWatch(Item& item, const char* name, const Values& values) {
    item.add(std::string(name) + ": longest call to other devices " + values["otherms"] + " ms (" +
             values["othererrors"] + " errors), to the probe " + values["probems"] + " ms");
    if (values["sound"] == "yes") {
        item.add(std::string(name) + ": silence to the default output, longest wait between buffers " +
                 values["gapms"] + " ms, " + values["jumps"] + " jumps, " + values["overloads"] + " overloads");
    } else {
        item.add(std::string(name) + ": sound not tested, " + values["sound"]);
    }
}

Item slowGetter(const Accounts& accounts) {
    Item item{"A getter that takes 2 seconds doesn't hold up other apps"};
    const Values before = run(accounts.admin, 40, {"watch", "3"});
    Worker watching(accounts.admin, 40, {"watch", "5"});
    const bool ready = watching.waitUntilReady();
    const Values slow = run(accounts.admin, 40, {"slow"});
    const Values during = watching.finish();
    addWatch(item, "Before", before);
    addWatch(item, "During", during);
    item.add("The slow read: " + slow["status"] + " after " + slow["ms"] + " ms");

    if (!ready || !before.has("otherms") || !slow.ok("status") || slow.number("ms") < kSlowSeconds * 1000.0 * 0.9) {
        return item;
    }
    // Both workers read the same clock. A watch that never ended has no end time.
    const double watchStart = during.number("start");
    const double watchEnd = during.number("end");
    const double slowStart = slow.number("start");
    const double slowEnd = slow.number("end");
    const auto seconds = [watchStart](double time) { return fixed((time - watchStart) / 1e9, 2) + " s"; };
    item.add("Times from the start of the watch: the slow read began at " + seconds(slowStart) + " and ended at " +
             seconds(slowEnd) + ", the watch ended at " + (during.has("end") ? seconds(watchEnd) : "no answer"));
    if (!during.has("start") || slowEnd <= watchStart || (during.has("end") && slowStart >= watchEnd)) {
        item.add("The slow read wasn't during the watch");
        return item;
    }
    const bool inside = slowStart >= watchStart && slowEnd <= watchEnd;

    const bool callsHeldUp = !during.has("otherms") || during.number("otherms") > kSlowCallMs;
    const bool soundHeldUp = during["sound"] == "yes" &&
                             (during.number("jumps") > before.number("jumps") ||
                              during.number("overloads") > before.number("overloads") ||
                              during.number("gapms") > kPlaybackGapMs || during.number("callbacks") <= 0.0);
    if (callsHeldUp || soundHeldUp) {
        item.verdict = Verdict::fail;
    } else if (!inside) {
        item.add("Only a part of the slow read was during the watch, so this isn't a pass");
    } else if (during["othererrors"] != "0") {
        item.add("Calls to other devices failed, so their times don't count as a pass");
    } else if (before["sound"] == "yes" && during["sound"] == "yes") {
        item.verdict = Verdict::pass;
    } else {
        item.add("Only the calls were tested, so this isn't a full pass");
    }
    return item;
}

Item changingValue(const Accounts& accounts) {
    Item item{"A value that changes without a notification is read fresh"};
    const Values values = run(accounts.admin, 40, {"tick", "12"});
    item.add(values["reads"] + " reads in 12 s, " + values["errors"] + " errors, " + values["values"] +
             " different values, " + values["old"] + " reads got an old one (up to " + values["oldest"] +
             " s old)");
    if (values.number("reads") <= 0.0) return item;
    if (values["old"] != "0" || values["errors"] != "0") {
        item.verdict = Verdict::fail;
    } else if (values.number("values") >= kMinTickValues) {
        item.verdict = Verdict::pass;
    } else {
        item.add("Fewer than " + fixed(kMinTickValues, 0) + " different values, too few to judge");
    }
    return item;
}

/// One process writes `text` while another account listens and reads.
/// `notifies` says whether the driver sends a notification for this text.
Verdict spyOnWrite(const Accounts& accounts, Item& item, const std::string& text, bool notifies) {
    Worker spying(accounts.nobody, 40, {"listen", "request", "5", text, "poll"});
    const bool ready = spying.waitUntilReady();
    const Values written = run(accounts.admin, 40, {"write", "request", text});
    const Values& spied = spying.finish();

    const bool seen = spied.number("seenat") > 0.0;
    const bool readAfterwards = written["arrived"] == "yes" && spied.number("goodreads") > 0.0 &&
                                spied.number("lastgoodread") > written.number("arrivedby");
    const std::string name = notifies ? "With a notification" : "Without a notification";
    item.add(name + ": write: " + written["write"] + ", reached the driver: " + written["arrived"] +
             ", the writer read its own value back: " + written["own"]);
    item.add("  The other client: " + spied["notifications"] + " notifications, " + spied["goodreads"] +
             " good reads, " + spied["otherreads"] + " failed or unexpected, good reads after the write arrived: " +
             (readAfterwards ? "yes" : "no") + ", saw a written value: " +
             (seen ? "yes" : spied.has("seenat") ? "no" : "no answer"));
    if (seen) return Verdict::fail;
    const bool heard = !notifies || spied.number("notifications") > 0.0;
    const bool clean = spied["otherreads"] == "0";
    return ready && spied.has("seenat") && readAfterwards && heard && clean ? Verdict::pass : Verdict::notTested;
}

Item otherClient(const Accounts& accounts) {
    Item item{"Another client can't see a value that a client wrote"};
    const std::string text = "private test " + std::to_string(getpid());
    const Verdict loud = spyOnWrite(accounts, item, text, true);
    const Verdict quiet = spyOnWrite(accounts, item, kQuietPrefix + text, false);
    if (loud == Verdict::fail || quiet == Verdict::fail) {
        item.verdict = Verdict::fail;
    } else if (loud == Verdict::pass && quiet == Verdict::pass) {
        item.verdict = Verdict::pass;
    }
    return item;
}

Item machService(const Accounts& accounts, const Values& state) {
    Item item{"The driver host reaches a Mach service of ours"};
    const std::string client = run(accounts.admin, 15, {"ping"})["ping"];
    const std::string driver = state["service"];
    item.add("From the driver: " + (driver.empty() ? "no result yet" : driver));
    item.add("From this client, to show that the service runs: " + (startsWith(client, "ok") ? "ok" : client));
    if (startsWith(driver, "ok")) {
        item.verdict = Verdict::pass;
    } else if (startsWith(client, "ok") && state.has("service") && !driver.empty()) {
        item.verdict = Verdict::fail;
    }
    return item;
}

// --- Setup and output ---

/// False, with a message, unless an administrator started this with sudo
bool findAccounts(Accounts& accounts) {
    const char* sudoUser = getenv("SUDO_UID");
    const uid_t uid = sudoUser ? static_cast<uid_t>(strtoul(sudoUser, nullptr, 10)) : 0;
    if (geteuid() != 0 || uid == 0) {
        progress("Run this with sudo, from an administrator account.");
        return false;
    }
    const passwd* user = getpwuid(uid);
    const std::string name = user ? user->pw_name : "";
    const int group = user ? static_cast<int>(user->pw_gid) : 0;
    std::vector<int> groups(1024);
    int count = static_cast<int>(groups.size());
    if (!user || getgrouplist(name.c_str(), group, groups.data(), &count) < 0 ||
        std::find(groups.begin(), groups.begin() + count, static_cast<int>(kAdminGroup)) == groups.begin() + count) {
        progress("The account that runs sudo must be an administrator of this Mac.");
        return false;
    }
    accounts.admin = std::to_string(uid);
    const passwd* nobody = getpwnam("nobody");
    if (!nobody) {
        progress("This Mac has no account called nobody.");
        return false;
    }
    accounts.nobody = std::to_string(nobody->pw_uid);
    return true;
}

/// What to do with item 7, which can hold up the sound of other apps
enum class SlowItem { ask, run, skip };

bool askForSlowGetter() {
    if (!isatty(STDIN_FILENO)) {
        progress("Item 7 is skipped: there is no terminal to ask in. --yes runs it.");
        return false;
    }
    fprintf(stderr,
            "\nItem 7 makes one Core Audio call take 2 seconds. That can hold up the sound of\n"
            "other apps for that time, once. It also plays silence to the default output for\n"
            "about 10 seconds. Don't run it during a recording or a show.\n"
            "Run item 7? (y/N): ");
    char answer[16] = {};
    return fgets(answer, sizeof(answer), stdin) && (answer[0] == 'y' || answer[0] == 'Y');
}

std::string systemValue(const char* name) {
    char text[128] = {};
    size_t size = sizeof(text) - 1;
    return sysctlbyname(name, text, &size, nullptr, 0) == 0 ? text : "unknown";
}

void printResult(const std::array<Item, 10>& items) {
    char date[32] = {};
    const time_t now = time(nullptr);
    struct tm local{};
    if (localtime_r(&now, &local)) strftime(date, sizeof(date), "%Y-%m-%d", &local);

    printf("Control channel probe (#27, step 0)\n");
    printf("Date: %s. macOS %s (%s), %s.\n", date, systemValue("kern.osproductversion").c_str(),
           systemValue("kern.osversion").c_str(), systemValue("hw.machine").c_str());
    int counts[3] = {};
    for (size_t i = 0; i < items.size(); ++i) {
        const Item& item = items[i];
        ++counts[static_cast<size_t>(item.verdict)];
        printf("\n%zu. %s: %s\n", i + 1, verdictName(item.verdict), item.title.c_str());
        for (const std::string& line : item.lines) printf("   %s\n", line.c_str());
    }
    printf("\n%d passed, %d failed, %d not tested\n", counts[0], counts[1], counts[2]);
}

int runAll(SlowItem slowItem) {
    Accounts accounts;
    if (!findAccounts(accounts)) return 1;
    const bool withSlow = slowItem == SlowItem::run || (slowItem == SlowItem::ask && askForSlowGetter());

    progress("\nThis takes about a minute, and up to 10 if Core Audio is slow.");
    const Values state = run(accounts.admin, 60, {"state"});
    if (state["device"] == "missing") {
        progress("Core Audio doesn't have the probe's device, so nothing was tested.\n"
                 "Install the probe first. If you did, say so in the issue: that is a result too.");
        return 1;
    }

    std::array<Item, 10> items;
    progress("Items 1 to 4: text, accounts, errors, listener");
    items[0] = texts(accounts);
    accountItems(accounts, items[1], items[2]);
    items[3] = listener(accounts);
    progress("Item 5: 20,000 calls");
    items[4] = memory(accounts);
    progress("Item 6: key files");
    items[5] = keyFiles(accounts, state);
    items[6] = Item{"A getter that takes 2 seconds doesn't hold up other apps"};
    if (withSlow) {
        progress("Item 7: slow getter");
        items[6] = slowGetter(accounts);
    } else {
        items[6].add("Skipped");
    }
    progress("Items 8 to 10: changing value, other clients, Mach service\n");
    items[7] = changingValue(accounts);
    items[8] = otherClient(accounts);
    items[9] = machService(accounts, state);

    printResult(items);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.size() == 1 && args[0] == "--service") ControlProbe::runService();
    if (args.size() >= 4 && args[0] == "--worker") {
        const std::vector<std::string> task(args.begin() + 3, args.end());
        return ControlProbe::runWorker(args[1], static_cast<unsigned>(strtoul(args[2].c_str(), nullptr, 10)), task);
    }
    if (args.empty()) return runAll(SlowItem::ask);
    if (args.size() == 1 && args[0] == "--skip-slow") return runAll(SlowItem::skip);
    if (args.size() == 1 && args[0] == "--yes") return runAll(SlowItem::run);
    fprintf(stderr, "Usage: sudo %s [--skip-slow | --yes]\n", argv[0]);
    return 2;
}
