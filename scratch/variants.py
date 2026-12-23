# argv: name, checkout dir. Changes the servo in it
import sys
name, d = sys.argv[1:]
p = d + '/NetworkEngine/PTP/PtpServo.cpp'
s = open(p).read()
def r(a, b):
    global s
    assert s.count(a) == 1, (s.count(a), a)
    s = s.replace(a, b)
def reference(only_when_risen):
    r('''            d.twiceDelay = nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend);
            d.lastMeasuredAtNs = samples_.back().host;
        }
    }
    dropBrokenConfirmations();
''', '''            const double before = *d.twiceDelay;
            d.twiceDelay = nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend);
            d.lastMeasuredAtNs = samples_.back().host;
            rose = rose || delayFarBelow(before, *d.twiceDelay);
        }
    }
    dropBrokenConfirmations();
    if (!rose) return;
    std::vector<double> all;
    for (const DelayPair& d : delays_) if (d.twiceDelay && *d.twiceDelay > 0.0) all.push_back(*d.twiceDelay);
    if (all.size() < config_.delayIsolationHistory) return;
    std::sort(all.begin(), all.end());
    for (size_t i = 0; i + 1 < all.size(); ++i) {
        if (delayFarBelow(all[i], all[i + 1])) continue;
        lonePullNs_ = std::max(lonePullNs_, all[i] / 2.0 - pathDelayNs_);
        break;
    }
''')
    r('void Servo::remeasureDelays(uint64_t sinceHostNs) {\n', 'void Servo::remeasureDelays(uint64_t sinceHostNs) {\n    bool rose = %s;\n' % ('false' if only_when_risen else 'true'))
if name == 'rose': reference(True)
elif name == 'always': reference(False)
elif name == 'noref': r('far(twice[used].value, twice[used + 1].value) && far(twice[used].value, unpulled)', 'far(twice[used].value, twice[used + 1].value)'); r('        const double unpulled = 2.0 * (pathDelayNs_ + lonePullNs_);\n', '')
elif name == 'nodrop': r('    for (DelayPair& d : delays_) {\n        if (!d.confirmedTwiceDelay || !d.twiceDelay) continue;', '    for (DelayPair& d : delays_) {\n        if (d.hostSend || !d.confirmedTwiceDelay || !d.twiceDelay) continue;')
elif name == 'nolast': r('    for (DelayPair& d : delays_) d.measuredAtNs = d.lastMeasuredAtNs;\n', '')
elif name == 'fixuq':
    r('        newest = d.twiceDelay ? *d.twiceDelay : nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend);\n',
      '        newest = d.twiceDelay ? *d.twiceDelay : nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend);\n'
      '        if (!d.twiceDelay && unqueued_) newest = std::max(newest, delayResidual(unqueued_->line, d));\n')
    r('            d.twiceDelay = nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend);\n',
      '            d.twiceDelay = nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend);\n'
      '            if (unqueued_) d.twiceDelay = std::max(*d.twiceDelay, delayResidual(unqueued_->line, d));\n')
else: assert name in ('base', 'fix')
open(p, 'w').write(s)
