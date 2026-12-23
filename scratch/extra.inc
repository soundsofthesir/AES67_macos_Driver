    {
        using Change = std::function<void(Scenario&)>;
        const auto add = [&all](const std::string& name, double hz, const Change& change = {}) {
            char n[160];
            std::snprintf(n, sizeof n, "%s, %g/s", name.c_str(), hz);
            Scenario s;
            s.name = n;
            s.syncHz = hz;
            if (change) change(s);
            all.push_back(s);
        };
        const auto early = [](Scenario& s, double every = 40, double minNs = 0.2e6, double maxNs = 1e6) {
            s.network.spikeFraction = 1.0 / every;
            s.network.spikeMinNs = minNs;
            s.network.spikeMaxNs = maxNs;
        };
        const auto step = [](double ms) -> Change {
            return [ms](Scenario& s) { s.event = [ms](Master& m) { m.stepNs = static_cast<int64_t>(ms * 1e6); }; };
        };
        const auto rate = [](double ppm) -> Change {
            return [ppm](Scenario& s) { s.event = [ppm](Master& m) {
                m.skewPpm += ppm;
                m.epochNs -= static_cast<uint64_t>(std::llround(ppm * 1e-6 * 120e9)); }; };
        };
        const auto path = [](double us) -> Change {
            return [us](Scenario& s) { s.pathEvent = [us](Network& w) { w.delayNs += us * 1000; }; };
        };
        const auto D = Cause::Dropped;
        for (const double hz : {1.0, 8.0}) {
            // Early timestamps, other shares and sizes
            add("E 1 in 20 early", hz, [&](Scenario& s) { early(s, 20); });
            add("E 1 in 80 early", hz, [&](Scenario& s) { early(s, 80); });
            add("E 1 in 40 early 0.05-0.3 ms", hz, [&](Scenario& s) { early(s, 40, 0.05e6, 0.3e6); });
            add("E 1 in 40 early 1-5 ms", hz, [&](Scenario& s) { early(s, 40, 1e6, 5e6); });
            add("E 1 in 40 early, 5% unqueued", hz, [&](Scenario& s) { early(s); s.network.cleanFraction = 0.05; });
            add("E 1 in 40 early, half unqueued", hz, [&](Scenario& s) { early(s); s.network.cleanFraction = 0.5; });
            add("E 1 in 40 early, jitter 3 ms", hz, [&](Scenario& s) { early(s); s.network.jitterNs = 3e6; });
            add("E 1 in 40 early, noise 10 us", hz, [&](Scenario& s) { early(s); s.network.timestampNoiseNs = 10e3; });
            add("E 1 in 40 early, noise 20 us", hz, [&](Scenario& s) { early(s); s.network.timestampNoiseNs = 20e3; });
            add("Q noise 10 us", hz, [](Scenario& s) { s.network.timestampNoiseNs = 10e3; });
            add("E 1 in 40 early, 30% lost", hz, [&](Scenario& s) { early(s); s.network.lossFraction = 0.3; });
            add("E 1 in 40 early, no Syncs 10 of 20 s", hz, [&](Scenario& s) { early(s); s.network.bursts = {5, 20, 10, D}; });
            add("E 1 in 40 early, no Syncs 55 of 120 s", hz, [&](Scenario& s) { early(s); s.network.bursts = {60, 120, 55, D}; });
            add("E 1 in 40 early, held 1.5-3 ms 5 of 20 s from the start", hz, [&](Scenario& s) { s.network = congested(1.5, 3.0, 5, false, 0.0); early(s); });
            // With forged replies
            add("F 1 in 40 early, every 100th reply forged 30 us", hz, [&](Scenario& s) { early(s); s.forgery.every = 100; });
            add("F 1 in 40 early, every 100th reply forged 222.5 us", hz, [&](Scenario& s) { early(s); s.forgery.every = 100; s.forgery.oneWayNs = 222500; });
            for (const double ms : {0.3, -0.3}) for (const double us : {30.0, 222.5}) for (const bool some : {true, false}) {
                char n[96];
                std::snprintf(n, sizeof n, "F %severy 100th reply forged %g us, %+g ms", some ? "1 in 40 early, " : "", us, ms);
                add(n, hz, [&](Scenario& s) { if (some) early(s); s.forgery.every = 100; s.forgery.oneWayNs = us * 1000; step(ms)(s); });
            }
            // With a step, a rate change or a path change
            for (const double ms : {0.1, 0.3, 1.0, 20.0, -0.1, -0.3, -1.0, -20.0}) {
                char n[64];
                std::snprintf(n, sizeof n, "U 1 in 40 early, %+g ms", ms);
                add(n, hz, [&](Scenario& s) { early(s); step(ms)(s); });
                std::snprintf(n, sizeof n, "S %+g ms", ms);
                add(n, hz, step(ms));
            }
            for (const double ms : {0.15, 0.2, 0.4, 0.55, 0.7, -0.2, -0.6}) {
                char n[64];
                std::snprintf(n, sizeof n, "S %+g ms", ms);
                add(n, hz, step(ms));
            }
            add("S +0.3 ms, 5% unqueued", hz, [&](Scenario& s) { step(0.3)(s); s.network.cleanFraction = 0.05; });
            add("S -0.3 ms, 5% unqueued", hz, [&](Scenario& s) { step(-0.3)(s); s.network.cleanFraction = 0.05; });
            add("S +0.3 ms, half unqueued", hz, [&](Scenario& s) { step(0.3)(s); s.network.cleanFraction = 0.5; });
            for (const double ppm : {-10.0, -2.0, -0.5, 0.5, 2.0, 10.0}) {
                char n[64];
                std::snprintf(n, sizeof n, "R %+g ppm", ppm);
                add(n, hz, rate(ppm));
            }
            for (const double us : {-200.0, -50.0, 50.0, 200.0}) {
                char n[64];
                std::snprintf(n, sizeof n, "P path %+g us", us);
                add(n, hz, path(us));
            }
            // Nothing early
            for (const auto& [n, clean] : std::vector<std::pair<std::string, double>>{{"2%", 0.02}, {"5%", 0.05}, {"10%", 0.1}, {"half", 0.5}, {"all", 1.0}}) {
                const double c = clean;
                add("Q " + n + " unqueued", hz, [c](Scenario& s) { s.network.cleanFraction = c; });
            }
            add("Q jitter 3 ms", hz, [](Scenario& s) { s.network.jitterNs = 3e6; });
            add("Q jitter 0.1 ms", hz, [](Scenario& s) { s.network.jitterNs = 0.1e6; });
            add("Q noise 20 us", hz, [](Scenario& s) { s.network.timestampNoiseNs = 20e3; });
            add("Q 30% lost", hz, [](Scenario& s) { s.network.lossFraction = 0.3; });
            add("Q held 1.5-3 ms 5 of 20 s from the start", hz, [](Scenario& s) { s.network = congested(1.5, 3.0, 5, false, 0.0); });
            add("Q held 0.1-0.4 ms 5 of 20 s from the start", hz, [](Scenario& s) { s.network = congested(0.1, 0.4, 5, false, 0.0); });
            // Gaps, and repeated Syncs
            add("G no Syncs 10 of 20 s", hz, [&](Scenario& s) { s.network.bursts = {5, 20, 10, D}; });
            add("G no Syncs 55 of 120 s", hz, [&](Scenario& s) { s.network.bursts = {60, 120, 55, D}; });
            add("G no Syncs 30 of 60 s", hz, [&](Scenario& s) { s.network.bursts = {60, 60, 30, D}; });
            add("G no Syncs 5 of 10 s", hz, [&](Scenario& s) { s.network.bursts = {5, 10, 5, D}; });
            add("G no Syncs for 55 s once", hz, [&](Scenario& s) { s.network.bursts = {100, 1e6, 55, D}; });
            for (const unsigned c : {2u, 4u}) {
                add("X each Sync " + std::to_string(c) + " times", hz, [hz, c](Scenario& s) { s.network.bursts = {0, 1.0 / hz, 0.01, Cause::MasterStalled, c - 1}; });
            }
            add("X each Sync 4 times, 1 in 40 early", hz, [&](Scenario& s) { s.network.bursts = {0, 1.0 / hz, 0.01, Cause::MasterStalled, 3}; early(s); });
        }
        // Most Syncs held by about the same time
        for (const double hz : {1.0, 8.0}) {
            for (const unsigned every : {2u, 4u, 8u, 10u, 16u}) {
                for (const double us : {60.0, 120.0, 250.0, 500.0, 1000.0}) {
                    for (const double spread : {0.0, 5.0, 15.0, 30.0}) {
                        for (const bool regular : {true, false}) {
                            for (const bool someEarly : {false, true}) {
                                char n[120];
                                std::snprintf(n, sizeof n, "H 1 in %u %s, held %g+-%g us%s", every, regular ? "regular" : "random", us, spread, someEarly ? ", early" : "");
                                add(n, hz, [&](Scenario& s) {
                                    s.network.cleanFraction = 1.0 / every;
                                    s.network.delayReqCleanFraction = 0.2;
                                    s.network.syncCleanEvery = regular ? every : 0;
                                    s.network.syncQueueFloorNs = (us - spread) * 1000;
                                    s.network.jitterNs = (us + spread) * 1000;
                                    if (someEarly) early(s);
                                });
                            }
                        }
                    }
                }
            }
            // Steps hardly over the lock threshold
            for (const double ms : {0.09, 0.11, 0.12, 0.13}) {
                char n[64];
                std::snprintf(n, sizeof n, "S %+g ms", ms);
                add(n, hz, step(ms));
            }
            add("E 1 in 40 early 0.1-0.12 ms", hz, [&](Scenario& s) { early(s, 40, 0.1e6, 0.12e6); });
        }
        for (const double hz : {2.0, 4.0, 16.0}) add("E 1 in 40 early", hz, [&](Scenario& s) { early(s); });
        // Early timestamps and a change (#339)
        const auto with = [](const Change& one, const Change& other) -> Change { return [one, other](Scenario& s) { one(s); other(s); }; };
        const auto lowReply = [](Scenario& s) { s.noisyDelayResps = {kEventSeconds + 0.25, 1e9, 1, -600000.0, -600000.0}; };
        for (const double hz : {1.0, 8.0}) {
            for (const double ms : {0.12, 0.15, 0.2, 0.25, 0.4, 0.5, 0.55, 0.7, -0.2, -0.5}) {
                char n[64];
                std::snprintf(n, sizeof n, "U 1 in 40 early, %+g ms", ms);
                add(n, hz, [&](Scenario& s) { early(s); step(ms)(s); });
            }
            for (const double ms : {0.25, 0.5}) {
                char n[64];
                std::snprintf(n, sizeof n, "S %+g ms", ms);
                add(n, hz, step(ms));
            }
            for (const double ms : {0.2, 0.3, 0.45, -0.3}) {
                char n[96];
                const auto name = [&](const char* what) { std::snprintf(n, sizeof n, "V %s, %+g ms", what, ms); return std::string(n); };
                const auto both = with(early, step(ms));
                add(name("1 in 10 early"), hz, [&](Scenario& s) { early(s, 10); step(ms)(s); });
                add(name("1 in 20 early"), hz, [&](Scenario& s) { early(s, 20); step(ms)(s); });
                add(name("1 in 80 early"), hz, [&](Scenario& s) { early(s, 80); step(ms)(s); });
                add(name("1 in 200 early"), hz, [&](Scenario& s) { early(s, 200); step(ms)(s); });
                add(name("1 in 40 early 0.05-0.3 ms"), hz, [&](Scenario& s) { early(s, 40, 0.05e6, 0.3e6); step(ms)(s); });
                add(name("1 in 40 early 0.28-0.32 ms"), hz, [&](Scenario& s) { early(s, 40, 0.28e6, 0.32e6); step(ms)(s); });
                add(name("1 in 40 early 1-5 ms"), hz, [&](Scenario& s) { early(s, 40, 1e6, 5e6); step(ms)(s); });
                add(name("1 in 40 early, 5% unqueued"), hz, [&](Scenario& s) { both(s); s.network.cleanFraction = 0.05; });
                add(name("1 in 40 early, half unqueued"), hz, [&](Scenario& s) { both(s); s.network.cleanFraction = 0.5; });
                add(name("1 in 40 early, noise 10 us"), hz, [&](Scenario& s) { both(s); s.network.timestampNoiseNs = 10e3; });
                add(name("1 in 40 early, jitter 3 ms"), hz, [&](Scenario& s) { both(s); s.network.jitterNs = 3e6; });
                add(name("1 in 40 early, 30% lost"), hz, [&](Scenario& s) { both(s); s.network.lossFraction = 0.3; });
                add(name("1 in 40 early, each Sync 4 times"), hz, [&](Scenario& s) { both(s); s.network.bursts = {0, 1.0 / hz, 0.01, Cause::MasterStalled, 3}; });
                add(name("1 in 40 early, no Syncs 10 of 20 s"), hz, [&](Scenario& s) { both(s); s.network.bursts = {5, 20, 10, D}; });
                add(name("1 in 40 early, a reply after it 0.3 ms low"), hz, [&](Scenario& s) { both(s); lowReply(s); });
                add(name("a reply after it 0.3 ms low"), hz, with(step(ms), lowReply));
                add(name("jitter 3 ms"), hz, [&](Scenario& s) { step(ms)(s); s.network.jitterNs = 3e6; });
                add(name("30% lost"), hz, [&](Scenario& s) { step(ms)(s); s.network.lossFraction = 0.3; });
                add(name("each Sync 4 times"), hz, [&](Scenario& s) { step(ms)(s); s.network.bursts = {0, 1.0 / hz, 0.01, Cause::MasterStalled, 3}; });
            }
            for (const double ppm : {-10.0, -2.0, 2.0, 10.0, 30.0}) {
                char n[64];
                std::snprintf(n, sizeof n, "W 1 in 40 early, %+g ppm", ppm);
                add(n, hz, with(early, rate(ppm)));
            }
            add("R +30 ppm", hz, rate(30));
            for (const double us : {-200.0, -80.0, 200.0}) {
                char n[64];
                std::snprintf(n, sizeof n, "W 1 in 40 early, path %+g us", us);
                add(n, hz, with(early, path(us)));
            }
            add("E 1 in 40 early 0.28-0.32 ms", hz, [&](Scenario& s) { early(s, 40, 0.28e6, 0.32e6); });
            add("E 1 in 20 early 0.28-0.32 ms", hz, [&](Scenario& s) { early(s, 20, 0.28e6, 0.32e6); });
            add("E 1 in 10 early 0.28-0.32 ms", hz, [&](Scenario& s) { early(s, 10, 0.28e6, 0.32e6); });
            add("E 1 in 10 early", hz, [&](Scenario& s) { early(s, 10); });
            add("E 1 in 40 early 0.28-0.32 ms, 5% unqueued", hz, [&](Scenario& s) { early(s, 40, 0.28e6, 0.32e6); s.network.cleanFraction = 0.05; });
            add("E 1 in 20 early 0.14-0.17 ms", hz, [&](Scenario& s) { early(s, 20, 0.14e6, 0.17e6); });
            // A change in a gap
            for (const bool once : {false, true}) {
                for (const bool someEarly : {false, true}) {
                    const Change gaps = [&](Scenario& s) {
                        s.network.bursts = once ? SyncBursts{100, 1e6, 55, D} : SyncBursts{5, 20, 10, D};
                        if (someEarly) early(s);
                    };
                    const std::string what = std::string("C ") + (someEarly ? "1 in 40 early, " : "") + (once ? "in a gap of 55 s" : "no Syncs 10 of 20 s");
                    for (const double ms : {-0.3, 0.1, 0.3, 1.0}) {
                        char n[32];
                        std::snprintf(n, sizeof n, ", %+g ms", ms);
                        if (!someEarly || once || ms != 0.3) add(what + n, hz, with(gaps, step(ms)));
                    }
                    for (const double ppm : {-10.0, 10.0}) {
                        char n[32];
                        std::snprintf(n, sizeof n, ", %+g ppm", ppm);
                        add(what + n, hz, with(gaps, rate(ppm)));
                    }
                    for (const double us : {-200.0, 200.0}) {
                        char n[32];
                        std::snprintf(n, sizeof n, ", path %+g us", us);
                        add(what + n, hz, with(gaps, path(us)));
                    }
                }
            }
        }
        for (const double hz : {2.0, 4.0, 16.0}) {
            add("S +0.3 ms", hz, step(0.3));
            add("U 1 in 40 early, +0.3 ms", hz, [&](Scenario& s) { early(s); step(0.3)(s); });
        }
        // Most Syncs held by about the same time, and a step
        for (const double hz : {1.0, 8.0}) {
            for (const unsigned every : {4u, 8u}) {
                for (const double us : {120.0, 250.0}) {
                    for (const double ms : {0.3, -0.3}) {
                        for (const bool someEarly : {false, true}) {
                            char n[120];
                            std::snprintf(n, sizeof n, "K 1 in %u, held %g+-5 us, %+g ms%s", every, us, ms, someEarly ? ", early" : "");
                            add(n, hz, [&](Scenario& s) {
                                s.network.cleanFraction = 1.0 / every;
                                s.network.delayReqCleanFraction = 0.2;
                                s.network.syncQueueFloorNs = (us - 5) * 1000;
                                s.network.jitterNs = (us + 5) * 1000;
                                step(ms)(s);
                                if (someEarly) early(s);
                            });
                        }
                    }
                }
            }
        }
        // One low reply at some time after a step up (#362)
        for (const double hz : {1.0, 8.0}) for (const bool some : {false, true}) for (const double ms : {0.15, 0.2, 0.3, 0.45})
            for (const double lowUs : {200.0, 400.0, 600.0, 800.0}) for (const double after : {-1.75, 0.25, 1.25, 2.25, 4.25, 8.25}) {
                char n[120];
                std::snprintf(n, sizeof n, "L %s%+g ms, a reply %g us low %g s after", some ? "1 in 40 early, " : "", ms, lowUs, after);
                add(n, hz, [&](Scenario& s) {
                    if (some) early(s);
                    step(ms)(s);
                    s.noisyDelayResps = {kEventSeconds + after, 1e9, 1, -lowUs * 1000, -lowUs * 1000};
                });
            }
        // Few unqueued Delay_Reqs: a genuine one can be alone
        for (const double hz : {1.0, 8.0}) for (const double q : {150.0, 320.0, 1000.0}) {
            for (const double clean : {0.01, 0.02, 0.05, 0.1}) {
                char n[96];
                std::snprintf(n, sizeof n, "B %g of Delay_Reqs unqueued, the rest held over %g us", clean, q);
                add(n, hz, [&](Scenario& s) { s.network.delayReqCleanFraction = clean; s.network.delayReqQueueFloorNs = q * 1000; s.network.jitterNs = q * 1000 + 500e3; });
            }
            for (const unsigned first : {3u, 9u, 20u, 30u}) for (const unsigned every : {40u, 70u, 100000u}) {
                char n[96];
                std::snprintf(n, sizeof n, "B Delay_Req %u and every %u unqueued, the rest held over %g us", first, every, q);
                add(n, hz, [&](Scenario& s) { s.network.delayReqCleanFirst = first; s.network.delayReqCleanEvery = every; s.network.delayReqQueueFloorNs = q * 1000; s.network.jitterNs = q * 1000 + 500e3; });
            }
        }
        // One low reply after a rate change just after a gap, while the old rate may be kept
        for (const double hz : {0.5, 1.0, 2.0}) for (const double gap : {40.0, 55.0}) for (const double since : {3.0, 14.0, 24.0})
            for (const double ppm : {-10.0, -5.0, -2.0, 5.0}) for (const double lowUs : {200.0, 400.0, 600.0}) for (const double after : {4.25, 12.25, 24.25}) {
                char n[140];
                std::snprintf(n, sizeof n, "N gap %g s, %+g ppm %g s later, a reply %g us low %g s after that, %g/s", gap, ppm, since, lowUs, after, hz);
                add(n, hz, [&](Scenario& s) {
                    s.network.bursts = {kEventSeconds - since - gap, 1e6, gap, D};
                    rate(ppm)(s);
                    s.noisyDelayResps = {kEventSeconds + after, 1e9, 1, -lowUs * 1000, -lowUs * 1000};
                });
            }
        add("Q quiet", 0.5);
        add("Q quiet", 2);
        add("Q 1 in 64 unqueued", 1, [](Scenario& s) { s.network.cleanFraction = 1.0 / 64; });
    }
