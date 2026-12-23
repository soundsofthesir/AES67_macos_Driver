# Adds scenarios, columns, settings from CFG and a trace to a copy of the suite. argv: checkout dir
import re, sys
d=sys.argv[1]
def edit(p,reps):
    s=open(p).read()
    for a,b in reps:
        assert s.count(a)==1,(p,s.count(a),a); s=s.replace(a,b)
    open(p,'w').write(s)
h=d+'/NetworkEngine/PTP/PtpServo.h'
edit(h,[('\nprivate:\n','\npublic:\n')])
cfg=open(h).read().split('struct Config {')[1].split('\n    };')[0]
cfg=re.sub(r'//.*','',cfg)
fields=re.findall(r'\b(?:double|size_t|bool)\s+(\w+)\{',cfg)
import os
nested=[]
u=d+'/NetworkEngine/PTP/PtpUnqueuedLine.h'
if os.path.exists(u):
    body=re.sub(r'//.*','',open(u).read().split('struct Config {')[1].split('\n    };')[0])
    nested=re.findall(r'\b(?:double|size_t|bool)\s+(\w+)\{',body)
p=d+'/Tests/TestPtpServoScenarios.cpp'
setters=''.join(f'        if (key == "u.{f}") {{ c.unqueuedLine.{f} = static_cast<decltype(c.unqueuedLine.{f})>(value); continue; }}\n' for f in nested)
setters+=''.join(f'        if (key == "{f}") {{ c.{f} = static_cast<decltype(c.{f})>(value); continue; }}\n' for f in fields)
edit(p,[
 ('Result run(const Scenario& s, uint32_t seed) {\n','''Servo::Config chosenConfig() {
    Servo::Config c;
    const char* text = std::getenv("CFG");
    std::string rest = text ? text : "";
    while (!rest.empty()) {
        const size_t comma = rest.find(',');
        const std::string item = rest.substr(0, comma);
        rest = comma == std::string::npos ? "" : rest.substr(comma + 1);
        if (item.find('=') == std::string::npos) continue;
        const std::string key = item.substr(0, item.find('='));
        const double value = std::atof(item.substr(item.find('=') + 1).c_str());
'''+setters+'''        std::fprintf(stderr, "unknown setting %s\\n", key.c_str());
        std::exit(2);
    }
    return c;
}

// One line each time something changes: state, Syncs left out, wrong or not
void trace(Simulation& sim, double t, const Run& m) {
    static std::string last;
    static double lastT = 0;
    Servo& v = sim.servo;
    const double off = m.phaseErrorNs / 1e3;
    std::string key = std::string(stateName(m.state)) + (std::fabs(off) > 100 ? "W" : std::fabs(off) > 30 ? "w" : "");
    for (const auto& s : v.samples_) if (s.outlier) key += std::to_string(s.host) + ",";
    if (v.upStep_) key += "s" + std::to_string(v.upStep_->above) + (v.upStep_->rising ? "r" : "") + (v.upStep_->heightNs ? "h" : "");
    key += v.unqueued_ ? "u" : "n";
    for (const auto& d : v.delays_) if (d.twiceDelay && *d.twiceDelay < 530e3) key += std::to_string(d.hostSend) + ":" + std::to_string(int(*d.twiceDelay / 20e3)) + (d.confirmedTwiceDelay ? "c" : "");
    if (key == last && t > lastT && t - lastT < 10) return;
    last = key; lastT = t;
    std::printf("T %.3f %s phase %.1f rate %.2f delay %.1f lone %.1f n %zu |", t, stateName(m.state), off, m.rateErrorPpm, m.pathDelayNs / 1e3 - 300, v.lonePullNs_ / 1e3, v.samples_.size());
    const auto age = [&](uint64_t host) { return double(host) / 1e9; };
    const auto height = [&](const auto& s) { return 300 - double(int64_t(sim.master().at(s.host) - s.master)) / 1e3; };
    size_t out = 0, in = 0;
    double lowest = 1e9;
    for (const auto& s : v.samples_) if (s.outlier) { ++out; lowest = std::min(lowest, height(s)); }
    std::printf(" out %zu (lowest %.0f) last %.0f%s", out, out ? lowest : 0.0, height(v.samples_.back()), v.samples_.back().outlier ? "o" : "");
    std::printf(" | hull");
    v.buildHull(v.samples_.size());
    for (auto h = v.hull_.rbegin(); h != v.hull_.rend() && ++in <= 4; ++h) std::printf(" %.0f:%.0f", age(v.samples_[h->index].host), height(v.samples_[h->index]));
    if (v.unqueued_) std::printf(" | line %.0f waiting %zu", v.syncResidual(v.unqueued_->line, v.samples_.back()) - height(v.samples_.back()) * 1e3, v.unqueued_->waiting);
    if (v.upStep_) std::printf(" | step above %zu on %zu lone %zu%s height %.0f", v.upStep_->above, v.upStep_->onLine, v.loneAbove_.size(), v.upStep_->rising ? " rising" : "", v.upStep_->heightNs.value_or(0) / 1e3);
    else std::printf(" | lone %zu", v.loneAbove_.size());
    if (v.heldSlope_) std::printf(" | held slope");
    if (v.upStep_) std::printf(" (from %.1f)", age(v.upStep_->syncs.front().sample.host));
    std::printf(" | low");
    for (const auto& d : v.delays_) if (d.twiceDelay && *d.twiceDelay < 530e3) {
        std::printf(" %.1f@%.1f:%.0f", age(d.hostSend), age(d.measuredAtNs), *d.twiceDelay / 1e3);
        if (d.confirmedTwiceDelay) std::printf("c%.0f", *d.confirmedTwiceDelay / 1e3);
    }
    std::printf("\\n");
}

Result run(const Scenario& s, uint32_t seed) {
    static const bool traced = std::getenv("TRACE") != nullptr;
'''),
 ('Simulation sim(Master{}, s.network, s.syncHz, seed);','Simulation sim(Master{}, s.network, s.syncHz, seed, chosenConfig());'),
 ('        const Run m = sim.measure();\n        if (m.state != Servo::State::Locked) continue;\n','        const Run m = sim.measure();\n        if (traced) trace(sim, t, m);\n        if (m.state != Servo::State::Locked) continue;\n'),
 ('    uint32_t restarts{0};\n','    uint32_t restarts{0};\n    double firstLockEver{999};\n    double longestUnlocked{0};\n    double lowestDelayUs{0};\n    double maxWarmupUs{0};\n    double movedUs{0};\n    double movedLockedUs{0};\n    double twinWrong{0};\n'),
 ('    sim.noisyDelayResps = s.noisyDelayResps;\n','    sim.noisyDelayResps = s.noisyDelayResps;\n    std::optional<Simulation> twin;\n    if (std::getenv("NOREPLY")) sim.noisyDelayResps = {};\n    if (s.noisyDelayResps.count == 1) { twin.emplace(sim); twin->noisyDelayResps = {}; }\n'),
 ('            s.event(sim.master());\n','            if (twin) { twin->runUntil(kEventSeconds - kSampleSeconds); s.event(twin->master()); }\n            s.event(sim.master());\n'),
 ('        if (r.firstLockSeconds < 0) r.firstLockSeconds = t;\n','        if (r.firstLockSeconds < 0) r.firstLockSeconds = t;\n        r.maxWarmupUs = std::max(r.maxWarmupUs, std::fabs(m.phaseErrorNs / 1000.0 - s.expectedPhaseBiasUs));\n'),
 ('    sim.runUntil(kWarmupSeconds);\n','    if (r.firstLockSeconds >= 0) r.firstLockEver = r.firstLockSeconds;\n    double unlockedSince = -1;\n    sim.runUntil(kWarmupSeconds);\n'),
 ('        ++samples;\n','''        ++samples;
        if (twin) {
            twin->runUntil(t);
            const Run w = twin->measure();
            const double moved = (std::min(w.pathDelayNs, sim.network().delayNs) - m.pathDelayNs) / 1e3;
            r.movedUs = std::max(r.movedUs, moved);
            if (m.state == Servo::State::Locked) r.movedLockedUs = std::max(r.movedLockedUs, moved);
            if (w.state == Servo::State::Locked && std::fabs(w.phaseErrorNs) > 1e5) r.twinWrong += kSampleSeconds;
        }
        if (traced) trace(sim, t, m);
        if (m.state == Servo::State::Locked) {
            r.firstLockEver = std::min(r.firstLockEver, t);
            unlockedSince = -1;
            r.lowestDelayUs = std::min(r.lowestDelayUs, (m.pathDelayNs - sim.network().delayNs) / 1000.0);
        } else if (r.firstLockEver < 999) {
            if (unlockedSince < 0) unlockedSince = t;
            r.longestUnlocked = std::max(r.longestUnlocked, t + kSampleSeconds - unlockedSince);
        }
'''),
])
edit(d+'/Tests/PtpServoSimulation.h',[
 ('held + noise()), t1);','held + noise()) - static_cast<uint64_t>(early(leaves)), t1);'),
])
extra=open(sys.path[0]+'/extra.inc').read()+'''    return all;
}

}  // namespace'''
s=open(p).read()
a='''    return all;
}

}  // namespace'''
assert s.count(a)==1; s=s.replace(a,extra)
i=s.index('int main(int argc')
s=s[:i]+'''int main(int, char** argv) {
    // ONLY: names separated by |, each a part of the scenario's name, or ^ and the start of it, or = and all of it
    std::vector<std::string> only;
    if (const char* text = std::getenv("ONLY")) {
        std::string rest = text;
        while (!rest.empty()) {
            const size_t bar = rest.find('|');
            only.push_back(rest.substr(0, bar));
            rest = bar == std::string::npos ? "" : rest.substr(bar + 1);
        }
    }
    for (const Scenario& s : scenarios()) {
        const bool chosen = (only.empty() && s.name.rfind("H ", 0) != 0 && s.name.rfind("L ", 0) != 0 && s.name.rfind("B ", 0) != 0) || std::any_of(only.begin(), only.end(), [&s](const std::string& o) {
            if (o[0] == '=') return s.name == o.substr(1);
            return o[0] == '^' ? s.name.rfind(o.substr(1), 0) == 0 : s.name.find(o) != std::string::npos;
        });
        if (!chosen) continue;
        for (unsigned long seed = std::strtoul(argv[1], nullptr, 10); seed <= std::strtoul(argv[2], nullptr, 10); ++seed) {
            if (std::getenv("TRACE")) std::printf("S %s seed %lu\\n", s.name.c_str(), seed);
            const Result r = run(s, static_cast<uint32_t>(seed));
            // Which limits are missed: r restarts, l locked, w wrong, p phase, f rate, o other
            std::string miss;
            for (const std::string& f : failures(r, s.limits)) {
                miss += f.find("restarts") != std::string::npos ? "r" : f.find("of the time") != std::string::npos ? "l"
                      : f.find("final phase") != std::string::npos ? "p" : f.find("final rate") != std::string::npos ? "f"
                      : f.find("Locked but over") != std::string::npos ? "w" : "o";
            }
            std::printf("%s\\t%lu\\t%u\\t%u\\t%.4f\\t%.3f\\t%.2f\\t%.2f\\t%.4f\\t%.3f\\t%.3f\\t%.3f\\t%.3f\\t%.2f\\t%.2f\\t%s\\t%.2f\\t%.2f\\t%.3f\\n", s.name.c_str(), seed,
                        r.warmupRestarts, r.restarts, r.lockedFraction, r.wrongWhileLockedSeconds, r.worstWhileLockedUs, r.finalPhaseUs,
                        r.finalRatePpm, r.firstLockEver, r.wrongInWarmupSeconds, r.pathDelaySettleSeconds, r.longestUnlocked,
                        r.lowestDelayUs, r.maxWarmupUs, miss.empty() ? "-" : miss.c_str(), r.movedUs, r.movedLockedUs, r.twinWrong);
        }
    }
}
'''
open(p,'w').write(s)
