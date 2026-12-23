// Scratch: gaps in the Syncs, one CSV line per run (#342)
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include "PtpServoSimulation.h"
using namespace PtpServoSim;
using Cause = SyncBursts::Cause;
struct Cond { std::string group, name; Network n; std::function<void(Simulation&)> event{}; double at{0}; double driftPpmPerS{0}; };
struct Variant { std::string name; Servo::Config c; };
struct R { double wrong{0}, worst{0}, locked{0}, longest{0}, pathLow{0}; unsigned restarts{0}; };
static void addRate(Simulation& s, double ppm) {
    const uint64_t before = s.master().at(s.nowNs()); s.master().skewPpm += ppm; s.master().epochNs += before - s.master().at(s.nowNs());
}
static R run(const Cond& c, double hz, uint32_t seed, const Servo::Config& cfg) {
    Simulation s(Master{}, c.n, hz, seed, cfg);
    s.logSyncInterval = static_cast<int8_t>(std::lround(-std::log2(hz)));
    R r; int k = 0, lk = 0; uint32_t gen = 0; bool done = false; double out = 0;
    for (double t = 0.25; t <= 480; t += 0.25) {
        if (c.event && !done && t > c.at) { c.event(s); done = true; }
        if (c.driftPpmPerS != 0) addRate(s, c.driftPpmPerS * 0.25);
        s.runUntil(t);
        s.servo.tick(s.nowNs());
        if (t <= 60) { gen = s.servo.generation(); continue; }
        const Run m = s.measure();
        ++k;
        if (m.state == Servo::State::Acquiring) { out += 0.25; r.longest = std::max(r.longest, out); } else out = 0;
        if (m.state != Servo::State::Locked) continue;
        ++lk;
        const double off = std::fabs(m.phaseErrorNs) / 1000;
        r.pathLow = std::max(r.pathLow, (s.network().delayNs - m.pathDelayNs) / 1000);
        r.worst = std::max(r.worst, off);
        if (off > 100) r.wrong += 0.25;
    }
    r.locked = 100.0 * lk / k; r.restarts = s.servo.generation() - gen;
    return r;
}
struct Pat { double start, every, len; const char* name; };
static std::vector<Cond> conds() {
    std::vector<Cond> cs;
    const std::vector<Pat> pats = {{65,10,5,"5/10"},{65,20,10,"10/20"},{65,30,5,"5/30"},{65,40,10,"10/40"},{65,20,15,"15/20"},{70,60,30,"30/60"},{70,60,50,"50/60"},{70,120,55,"55/120"},{150,1e6,20,"20 once"},{150,1e6,40,"40 once"},{150,1e6,55,"55 once"}};
    const Network q;
    const auto with = [&](auto f) { Network n = q; f(n); return n; };
    const auto early = [](Network& n) { n.spikeFraction = 1 / 40.0; n.spikeMinNs = 0.2e6; n.spikeMaxNs = 1e6; };
    const auto held = [&](unsigned every, double us) { return with([&](Network& n) { n.syncCleanEvery = every; n.syncQueueFloorNs = us * 1e3; n.jitterNs = (us + 20) * 1e3; }); };
    const std::vector<std::pair<std::string, Network>> nets = {
        {"quiet", q}, {"50% unq", with([](Network& n) { n.cleanFraction = .5; })}, {"10% unq", with([](Network& n) { n.cleanFraction = .1; })}, {"5% unq", with([](Network& n) { n.cleanFraction = .05; })},
        {"early40", with(early)}, {"30% lost", with([](Network& n) { n.lossFraction = .3; })}, {"jitter 3ms", with([](Network& n) { n.jitterNs = 3e6; })}, {"jitter 150us", with([](Network& n) { n.jitterNs = 150e3; })},
        {"noise 10", with([](Network& n) { n.timestampNoiseNs = 10000; })}, {"copies 4", with([](Network& n) { n.copies = 4; })},
        {"held4 120", held(4, 120)}, {"held8 120", held(8, 120)}, {"held4 250", held(4, 250)}, {"held8 250", held(8, 250)}};
    const Pat none{0,0,0,"no gaps"};
    const auto gaps = [](Network n, const Pat& p) { if (p.every > 0) n.bursts = {p.start, p.every, p.len, Cause::Dropped}; return n; };
    for (const auto& [nn, n] : nets) {
        const std::string g = nn.rfind("held", 0) == 0 ? "held" : nn == "quiet" ? "plain" : "net";
        for (const Pat& p : pats) cs.push_back({g, std::string(p.name) + " " + nn, gaps(n, p)});
        cs.push_back({"nogap", "no gaps " + nn, n});
    }
    for (const Pat& p : pats) for (double sec : {5.0, 8.0, 12.0, 16.0}) {  // Syncs after the gap all queued
        if (p.every - p.len < sec) continue;
        Network n = gaps(q, p); n.congestion = {p.start + p.len, p.every, sec, 120e3, 350e3, true};
        cs.push_back({"queuedafter", std::string(p.name) + " queued " + std::to_string((int)sec), n});
    }
    const auto step = [](double ms) { return [ms](Simulation& s) { s.master().stepNs = static_cast<int64_t>(std::llround(ms * 1e6)); }; };
    const auto rate = [](double ppm) { return [ppm](Simulation& s) { addRate(s, ppm); }; };
    const auto path = [](double us) { return [us](Simulation& s) { s.network().delayNs += us * 1e3; }; };
    for (const Pat& p : pats) for (int where = 0; where < 2; ++where) {
        double b = p.start; while (b < 145) b += p.every > 1e5 ? 1e9 : p.every;
        if (p.every > 1e5) b = p.start;
        const double at = where == 0 ? b + p.len / 2 : b + p.len + 3;
        const std::string w = where == 0 ? " in gap " : " after gap ";
        const Network n = gaps(q, p);
        char v[40];
        for (double ms : {.3, -.3, .1, -.1}) { std::snprintf(v, 40, "%+gms", ms); cs.push_back({"step", p.name + w + v, n, step(ms), at}); }
        for (double ppm : {10., -10., 2., -2., 1., -1.}) { std::snprintf(v, 40, "%+gppm", ppm); cs.push_back({std::fabs(ppm) < 5 ? "smallrate" : "rate", p.name + w + v, n, rate(ppm), at}); }
        for (double us : {200., -200.}) { std::snprintf(v, 40, "path%+gus", us); cs.push_back({"path", p.name + w + v, n, path(us), at}); }
    }
    for (const Pat& p : pats) for (double d : {.01, -.01, .003, -.003}) { char v[40]; std::snprintf(v, 40, " drift%+g", d); Cond c{"drift", std::string(p.name) + v, gaps(q, p)}; c.driftPpmPerS = d; cs.push_back(c); }
    (void)none;
    return cs;
}
int main(int argc, char** argv) {
    if (argc < 7) return 2;
    const double hz = std::atof(argv[1]);
    const unsigned first = std::atoi(argv[2]), seeds = std::atoi(argv[3]), shard = std::atoi(argv[4]), shards = std::atoi(argv[5]);
    std::vector<Variant> vs; std::ifstream in(argv[6]); std::string line;
    while (std::getline(in, line)) {
        std::istringstream ss(line); Variant v; if (!(ss >> v.name)) continue; std::string kv;
        while (ss >> kv) { const auto e = kv.find('='); const std::string k = kv.substr(0, e); const double x = std::atof(kv.c_str() + e + 1);
(void)x; return 3; }
        vs.push_back(v);
    }
    size_t index = 0;
    for (const Cond& c : conds()) {
        if (index++ % shards != shard) continue;
        const size_t total = seeds * vs.size(); std::vector<R> rs(total); std::atomic<size_t> next{0}; std::vector<std::thread> ts;
        for (unsigned w = 0; w < 4; ++w) ts.emplace_back([&] { for (size_t i; (i = next++) < total;) rs[i] = run(c, hz, first + i / vs.size(), vs[i % vs.size()].c); });
        for (auto& t : ts) t.join();
        for (size_t i = 0; i < total; ++i) { const R& r = rs[i];
            std::printf("%s;%g;%s;%s;%u;%.2f;%.1f;%.1f;%.2f;%.2f;%u\n", vs[i % vs.size()].name.c_str(), hz, c.group.c_str(), c.name.c_str(), first + (unsigned)(i / vs.size()), r.wrong, r.worst, r.pathLow, r.locked, r.longest, r.restarts); }
        std::fflush(stdout);
    }
}
