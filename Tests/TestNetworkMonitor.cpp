//
// TestNetworkMonitor.cpp
// AES67 macOS Driver
// Interface state for a stream's interface setting, and the monitor that
// reports when it changes (address, link, interface index, or which interface
// "auto" means). The monitor tests use a scripted state provider: real
// interfaces cannot be changed from a test.
//

#include "../NetworkEngine/NetworkMonitor.h"
#include "../NetworkEngine/NetworkInterfaceDetection.h"
#include "FakeInterfaces.h"
#include "TestSkip.h"
#include "TestWait.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace AES67;
using State = NetworkInterfaceDetection::InterfaceState;

namespace {

#ifdef __APPLE__
constexpr const char* kLoopback = "lo0";
#else
constexpr const char* kLoopback = "lo";
#endif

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

void testCurrentStateOfRealInterfaces() {
    std::cout << "Interface state resolves names, addresses and auto" << std::endl;
    const auto loopback = NetworkInterfaceDetection::currentState(kLoopback);
    CHECK(loopback && loopback->name == kLoopback && loopback->index > 0 && loopback->ipv4 == "127.0.0.1" && loopback->running,
          "the loopback interface should resolve to itself, its index and 127.0.0.1");
    const auto byAddress = NetworkInterfaceDetection::currentState("127.0.0.1");
    CHECK(byAddress && byAddress->name == kLoopback, "an IPv4 address should resolve to the interface holding it");
    CHECK(!NetworkInterfaceDetection::currentState("en99"), "a missing interface has no state");
    CHECK(!NetworkInterfaceDetection::currentState("192.0.2.1"), "an address no interface holds has no state");
    const auto automatic = NetworkInterfaceDetection::currentState("");
    const auto autoWord = NetworkInterfaceDetection::currentState("auto");
    CHECK(automatic.has_value() == autoWord.has_value() && (!automatic || automatic->name == autoWord->name),
          "\"\" and \"auto\" both mean the same interface");
}

// #603: a stream set to an interface's second address was announced with the first
void testASecondAddressIsKept() {
    std::cout << "#603: an interface named by its second address keeps that address" << std::endl;
    using Detection = NetworkInterfaceDetection;
    const TestSupport::FakeAddresses fake({"192.168.1.5", "10.0.0.5"});
    const std::string& name = fake.interfaceName();
    CHECK(Detection::resolveIPv4Address("10.0.0.5") == "10.0.0.5", "the second address is the one announced");
    CHECK(Detection::resolveIPv4Address("192.168.1.5") == "192.168.1.5", "the first one still is too");
    CHECK(Detection::resolveIPv4Address(name) == "192.168.1.5", "a name gives the first address, as before");
    CHECK(Detection::resolveIPv4Address("10.0.0.6").empty(), "an address the Mac doesn't have gives none");

    unsigned index = 0;
    std::string description;
    CHECK(Detection::socketInterfaceIndex("10.0.0.5", "239.69.99.1", index, description) &&
              index == if_nametoindex(name.c_str()) && description == name + " 10.0.0.5",
          "the log names the address given (" << description << ")");
    std::string used = "old";
    CHECK(Detection::socketInterfaceIndex("10.0.0.5", "239.69.99.1", index, description, &used) && used == name,
          "an address gives its interface's name (" << used << ")");
    CHECK(!Detection::socketInterfaceIndex("10.0.0.6", "239.69.99.1", index, description, &used) && used.empty(),
          "and none if no interface has it");

    CHECK(Detection::sendAddress("10.0.0.5").s_addr == inet_addr("10.0.0.5"), "packets are sent from that address");
    for (const std::string& setting : {name, std::string("auto"), std::string()}) {
        CHECK(Detection::sendAddress(setting).s_addr == 0, "with '" << setting << "' the kernel picks the address");
    }
}

// #119: joins and sends went by the routing table while announcements and the
// monitor took the first en* interface. The route to 127.0.0.1 is lo0 on any
// Mac, which is never the first en* one.
void testAutoFollowsTheRoute() {
    std::cout << "#119: \"auto\" is the interface that routes the destination, everywhere" << std::endl;
    using Detection = NetworkInterfaceDetection;
    for (const char* setting : {"", "auto"}) {
        const auto state = Detection::currentState(setting, "127.0.0.1");
        CHECK(state && state->name == kLoopback, "the state is that of the interface with the route");
        CHECK(Detection::resolveIPv4Address(setting, "127.0.0.1") == "127.0.0.1", "and so is the announced address");
    }
    const auto named = Detection::currentState(kLoopback, "239.69.99.1");
    CHECK(named && named->name == kLoopback, "a named interface is used whatever the route");

    unsigned index = 99;
    std::string description;
    CHECK(Detection::socketInterfaceIndex("auto", "127.0.0.1", index, description) && index == 0,
          "a unicast destination is left to the routing table");
    std::string used = "old";
    CHECK(Detection::socketInterfaceIndex("auto", "127.0.0.1", index, description, &used) && used.empty(),
          "so no interface is named for it");
    const std::string group = "239.69.99.1";
    const auto watched = Detection::currentState("auto", group);
    if (!watched) {
        TestSkip::skip("no interface for a multicast group");
        return;
    }
    CHECK(Detection::socketInterfaceIndex("auto", group, index, description) && index == watched->index,
          "a group is joined and sent to on the interface that is watched (" << index << ", " << watched->index << ")");
    CHECK(Detection::socketInterfaceIndex("", group, index, description, &used) && used == watched->name,
          "and has its name (" << used << ")");
    const auto routed = Detection::routedInterface(group);
    CHECK(!routed || *routed == *watched, "which is the one that routes it");
}

// Monitors on several threads resolve interfaces at once. inet_ntoa's single
// static buffer let one lookup read another's address: a change that never
// happened, so streams and PTP restarted for nothing.
void testCurrentStateIsThreadSafe() {
    std::cout << "Interface state is resolved correctly from several threads at once" << std::endl;
    const auto other = NetworkInterfaceDetection::currentState("auto");
    if (!other || other->ipv4.empty() || other->ipv4 == "127.0.0.1") {
        TestSkip::skip("no other interface with an IPv4 address");
        return;
    }
    std::atomic<bool> stop{false};
    std::vector<std::thread> contenders;
    for (int i = 0; i < 3; ++i) {
        contenders.emplace_back([&stop] {
            while (!stop.load()) {
                NetworkInterfaceDetection::currentState("auto");
            }
        });
    }
    int wrong = 0;
    for (int i = 0; i < 20000; ++i) {
        const auto loopback = NetworkInterfaceDetection::currentState(kLoopback);
        if (!loopback || loopback->ipv4 != "127.0.0.1") {
            ++wrong;
        }
    }
    stop = true;
    for (auto& contender : contenders) {
        contender.join();
    }
    CHECK(wrong == 0, "lo0 always reads 127.0.0.1 while " << other->name << " is resolved concurrently (" << wrong
                                                           << " wrong in 20000)");
}

// Scripted interface states, changed by the test
class FakeNetwork {
public:
    void set(const std::string& setting, std::optional<State> state) {
        std::lock_guard<std::mutex> lock(mutex_);
        states_[setting] = std::move(state);
    }
    std::optional<State> get(const std::string& setting) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = states_.find(setting);
        return it == states_.end() ? std::nullopt : it->second;
    }

private:
    std::mutex mutex_;
    std::map<std::string, std::optional<State>> states_;
};

class ChangeLog {
public:
    void add(const std::string& setting) {
        std::lock_guard<std::mutex> lock(mutex_);
        changes_.push_back(setting);
    }
    std::vector<std::string> take() {
        std::lock_guard<std::mutex> lock(mutex_);
        auto changes = changes_;
        changes_.clear();
        return changes;
    }
    size_t size() {
        std::lock_guard<std::mutex> lock(mutex_);
        return changes_.size();
    }

private:
    std::mutex mutex_;
    std::vector<std::string> changes_;
};

State state(const std::string& name, unsigned index, const std::string& ipv4, bool running = true) {
    return State{name, index, ipv4, running};
}

// Several 20 ms polls with nothing changing. Only used where nothing should
// be reported: a slow machine can only make such a check pass.
void settle() { std::this_thread::sleep_for(std::chrono::milliseconds(120)); }

// Waits until the log holds count changes, then a few more polls, so a
// duplicate report on a following poll is still caught
void awaitChanges(ChangeLog& log, size_t count) {
    TestWait::waitUntil([&] { return log.size() >= count; });
    settle();
}

void testMonitorReportsChanges() {
    std::cout << "The monitor reports each change of a watched interface, once" << std::endl;
    FakeNetwork network;
    network.set("en0", state("en0", 4, "10.46.75.146"));
    network.set("en1", state("en1", 5, "192.168.1.20"));
    ChangeLog log;
    NetworkMonitor::Config config;
    config.interval = std::chrono::milliseconds(20);
    config.provider = [&](const std::string& setting, const std::string&) { return network.get(setting); };
    NetworkMonitor monitor(config, [&](const std::string& setting, const std::string&) { log.add(setting); });
    monitor.watch("en0");
    monitor.watch("en1");
    monitor.watch("en0");  // watching twice is harmless

    settle();
    CHECK(log.take().empty(), "nothing is reported while nothing changes");

    network.set("en0", state("en0", 4, "10.46.75.200"));  // DHCP gave a new address
    awaitChanges(log, 1);
    CHECK(log.take() == std::vector<std::string>{"en0"}, "a new address is reported, for that interface only");

    // Each step waits for its report: a poll that came after both steps
    // would see no change at all
    network.set("en0", state("en0", 4, "10.46.75.200", false));  // link down (Wi-Fi roam)
    awaitChanges(log, 1);
    network.set("en0", state("en0", 4, "10.46.75.200", true));   // and back up
    awaitChanges(log, 2);
    CHECK(log.take().size() == 2, "link down and link up are each reported");

    network.set("en0", std::nullopt);                      // adapter unplugged
    awaitChanges(log, 1);
    network.set("en0", state("en0", 9, "10.46.75.200"));   // replugged with a new index
    awaitChanges(log, 2);
    CHECK(log.take().size() == 2, "an interface disappearing and returning (new index) is reported");
}

void testMonitorFollowsAuto() {
    std::cout << "The monitor follows which interface \"auto\" means" << std::endl;
    FakeNetwork network;
    network.set("", state("en1", 5, "192.168.1.20"));  // Wi-Fi is primary
    ChangeLog log;
    NetworkMonitor::Config config;
    config.interval = std::chrono::milliseconds(20);
    config.provider = [&](const std::string& setting, const std::string&) { return network.get(setting); };
    NetworkMonitor monitor(config, [&](const std::string& setting, const std::string&) { log.add(setting); });
    monitor.watch("");
    network.set("", state("en0", 4, "10.46.75.146"));  // Ethernet plugged in, now primary
    awaitChanges(log, 1);
    CHECK(log.take() == std::vector<std::string>{""}, "a different primary interface is reported for \"auto\"");
}

// #119: two groups can be routed by different interfaces
void testMonitorFollowsEachRoute() {
    std::cout << "#119: with \"auto\" each destination's route is watched on its own" << std::endl;
    FakeNetwork network;  // by destination here
    network.set("239.1.1.1", state("en0", 4, "10.46.75.146"));
    network.set("239.2.2.2", state("en7", 9, "192.168.1.20"));
    ChangeLog log;
    NetworkMonitor::Config config;
    config.interval = std::chrono::milliseconds(20);
    config.provider = [&](const std::string&, const std::string& destination) { return network.get(destination); };
    NetworkMonitor monitor(config,
                           [&](const std::string&, const std::string& destination) { log.add(destination); });
    monitor.watch("", "239.1.1.1");
    monitor.watch("", "239.2.2.2");
    monitor.watch("", "239.2.2.2");  // a second stream on the group

    network.set("239.2.2.2", state("en7", 9, "192.168.1.21"));
    awaitChanges(log, 1);
    CHECK(log.take() == std::vector<std::string>{"239.2.2.2"}, "a change is reported for the group routed there only");

    monitor.unwatch("", "239.2.2.2");
    network.set("239.2.2.2", state("en7", 9, "192.168.1.22"));
    awaitChanges(log, 1);
    CHECK(log.take() == std::vector<std::string>{"239.2.2.2"}, "still watched for the other stream");

    monitor.unwatch("", "239.2.2.2");
    network.set("239.2.2.2", state("en7", 9, "192.168.1.23"));
    settle();
    CHECK(log.take().empty(), "not watched once no stream is left on it");
}

// A handler that throws used to escape the monitor's thread and terminate
// the driver host (#71). The monitor keeps running and reports the change
// again on its next poll.
void testMonitorSurvivesAThrowingHandler() {
    std::cout << "#71: a handler that throws neither stops the monitor nor loses the change" << std::endl;
    FakeNetwork network;
    network.set("en0", state("en0", 4, "10.46.75.146"));
    ChangeLog log;
    std::atomic<int> throwsLeft{1};
    NetworkMonitor::Config config;
    config.interval = std::chrono::milliseconds(20);
    config.provider = [&](const std::string& setting, const std::string&) { return network.get(setting); };
    NetworkMonitor monitor(config, [&](const std::string& setting, const std::string&) {
        if (throwsLeft.fetch_sub(1) > 0) {
            throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        }
        log.add(setting);
    });
    monitor.watch("en0");

    network.set("en0", state("en0", 4, "10.46.75.200"));
    awaitChanges(log, 1);
    CHECK(log.take() == std::vector<std::string>{"en0"}, "the change is reported again once the handler succeeds");

    network.set("en0", state("en0", 4, "10.46.75.201"));
    awaitChanges(log, 1);
    CHECK(log.take() == std::vector<std::string>{"en0"}, "and later changes are still reported, once");
}

// A state lookup that throws (getifaddrs out of memory) escaped the monitor's
// thread and terminated the driver host (#113). The monitor keeps polling.
void testMonitorSurvivesAThrowingLookup() {
    std::cout << "#113: a state lookup that throws does not stop the monitor" << std::endl;
    FakeNetwork network;
    network.set("en0", state("en0", 4, "10.46.75.146"));
    ChangeLog log;
    std::atomic<bool> failing{false};
    NetworkMonitor::Config config;
    config.interval = std::chrono::milliseconds(20);
    config.provider = [&](const std::string& setting, const std::string&) {
        if (failing.load()) {
            throw std::bad_alloc();
        }
        return network.get(setting);
    };
    NetworkMonitor monitor(config, [&](const std::string& setting, const std::string&) { log.add(setting); });
    monitor.watch("en0");

    failing = true;
    settle();  // several polls throw
    failing = false;
    network.set("en0", state("en0", 4, "10.46.75.200"));
    awaitChanges(log, 1);
    CHECK(log.take() == std::vector<std::string>{"en0"}, "a change after the failures is still reported, once");
}

void testMonitorStopsPromptly() {
    std::cout << "The monitor stops promptly" << std::endl;
    NetworkMonitor::Config config;
    config.interval = std::chrono::seconds(10);
    const auto start = std::chrono::steady_clock::now();
    {
        NetworkMonitor monitor(config, [](const std::string&, const std::string&) {});
        monitor.watch(kLoopback);
    }
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500),
          "destruction should not wait out the polling interval");
}

} // namespace

int main() {
    testCurrentStateOfRealInterfaces();
    testASecondAddressIsKept();
    testAutoFollowsTheRoute();
    testCurrentStateIsThreadSafe();
    testMonitorReportsChanges();
    testMonitorFollowsAuto();
    testMonitorFollowsEachRoute();
    testMonitorSurvivesAThrowingHandler();
    testMonitorSurvivesAThrowingLookup();
    testMonitorStopsPromptly();

    std::cout << "\nNetwork monitor: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return TestSkip::exitCode(checksFailed);
}
