/// @file PtpServo.h
/// @brief From PTP timestamps to a model of the master's clock in host time.

#pragma once

#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "PtpUnqueuedLine.h"

namespace AES67 {
namespace Ptp {

/// Estimates the master's clock as a line in host time, from Sync (t1, t2)
/// and Delay_Req (t3, t4) exchanges. Host times are kernel receive and send
/// times in nanoseconds; master times are PTP nanoseconds plus corrections.
///
/// Network queueing only ever delays a packet, so each Sync lies on or below
/// the true line (minus the path delay). The estimate rests on the upper
/// convex hull of recent Syncs: unqueued packets lie on it, so a few of them
/// fix frequency and phase however much the rest are delayed. The slope is
/// the chord between the hull's vertices nearest a quarter and three
/// quarters of the way across the window (a long baseline, so timestamp
/// noise barely tilts it; the hull edge over the mean time when the hull is
/// too sparse), and the line at that slope rests on the hull. The path delay
/// comes from the least-queued Delay_Req over a long history (it is stable),
/// as long as that exchange is believable: a delay above zero, and not alone
/// far below every other exchange and the current path delay. One that is
/// alone lowers the path delay by at most delayLonePullNs below the
/// least-queued of the rest, so one forged reply moves it by at most that or
/// half the isolation margin, whichever is more. After a line that
/// was too high it can be more: see delayLonePullNs. An exchange once used with another near
/// it stays used after that one leaves the history, until it leaves too
/// (#331) or, measured again, reads far lower than before or far from that
/// other one, if that is still in the history (#362). Once locked it falls
/// only a little per second, and a new timeline of the same master keeps it
/// as a floor until it has its own history. Delay_Resps are not
/// authenticated, so these bound what forged ones can do (#149); a sustained
/// forgery still walks it down at the capped rate (#312).
/// Until the first lock each is measured against the newest line; from then
/// on, against the line when it arrived, so a later change of slope cannot
/// rewrite it. Only where the line proves to have been too high does it
/// change. When Syncs leave the hull, a step is followed or a gap is over, the
/// exchanges since then are measured again. When, with no gap, the line comes
/// down by more than hullLiftNs with one Sync, those in the window are raised
/// by as much: a step it missed has then left the middle of the window
/// (#339, #367).
///
/// Lock is judged independently of the estimate: by how well it predicts
/// each new Sync before that Sync is used, and by how few Syncs had to be
/// rejected. A real network delivers a good share of Syncs unqueued, so many
/// predictions are close; garbage leaves only the odd one on the line, so
/// "how many are good" is the test, not "is the best one good". Acquiring
/// lock also needs the last few estimates to agree with the current one: a
/// young line can predict well enough while it is still being corrected. A
/// Sync the master repeats within repeatGapNs gives one estimate, not several.
/// Holding lock is judged more leniently than acquiring it. A jump in the
/// master's time (a new grandmaster epoch) is confirmed by consecutive
/// agreeing Syncs, then starts a new timeline (generation). Syncs above the
/// line can only be a jump up; one alone, too small to be a step candidate,
/// is a broken timestamp and is dropped (spikeThresholdNs). One nearer the
/// line that sits alone above the Syncs around it leaves the hull
/// (hullLiftNs). So does one well above the line the unqueued Syncs lie on,
/// where there are enough of those to show it, and that before the first lock
/// too (UnqueuedLine). Several nearer the line are a small step up, if the line
/// before them was sound: it is followed on the same timeline, at the same
/// rate (upStepSyncs). Syncs below it, by however much, may be
/// queueing, so a jump down also needs a Delay_Req that moved down with them.
/// A small one needs three that moved by the same amount as the Syncs, and is
/// then followed on the same timeline, at the same rate (smallDownDelays).
/// When the master does not answer Delay_Reqs, or has stopped, Syncs far
/// below the line confirm a jump down on their own, once they have stayed
/// there for syncOnlyStepDownSeconds from the first of them (so also after a
/// gap in the Syncs); steady queueing over stepThresholdNs that lasts longer
/// can then pass for one. A line
/// further from the host clock's rate than any real clock could be never
/// locks.
///
/// After a gap in the Syncs, few of them may be left in the window, and a line
/// on few Syncs is easily tilted. So the Syncs from before the gap are kept
/// longer than the window, until enough new ones have come or those show that
/// the line from before the gap is wrong (gapKeepSyncs, #342). With few Syncs
/// on one side of the gap and enough on the other, the way across the window
/// is measured without it. The chord could otherwise end on one of those few,
/// which may all be queued (listHeard). When those from before the gap go and
/// the new ones agree with their line, the line keeps its rate until the new
/// ones fill most of the window (gapKeepRateNs). After a long gap the servo also
/// stops being Locked while the new Syncs don't agree with the line from
/// before it.
///
/// Holdover keeps a locked line when the master goes (its Announces time
/// out) or its Syncs stop; an unlocked line is never held over. Holdover
/// ends on the first accepted Sync, judged as a held lock (back to Locked
/// unless the line no longer predicts), on a confirmed step, or after
/// holdoverLimitSeconds, when the line is dropped and a new timeline begins.
///
/// state_ has one writer, transitionTo(). Within a state, these phases
/// change what the next Sync does: no line yet (before the first Sync of a
/// timeline), a step pending (Syncs off the line await confirmation), a
/// step down suspected (Syncs below the line await a Delay_Req), and
/// recovery from congestion (Syncs above the line are not yet read as a
/// step up). Deterministic and not thread-safe.
class Servo {
public:
    struct Config {
        double windowSeconds{64.0};      // Syncs used for the estimate
        // At most this many Syncs are kept for each second of the window, so a
        // flood of them can't grow memory, or the work for each Sync, without
        // end (#346). A quarter more than the fastest Sync rate PTP profiles
        // use, 128 per second; AES67 allows up to 16. When more come, the
        // oldest go first and the history gets shorter than the window. The
        // servo is not Locked while it is shorter than minSpanSeconds
        double maxSyncsPerSecond{160.0};
        size_t minSamples{8};            // before lock can be declared
        double minSpanSeconds{8.0};
        // The hull may rise this far above the chord the slope is taken from;
        // further, and an end of the chord is a queued Sync
        double maxChordSagNs{25000};
        size_t delaySamples{64};         // Delay_Req exchanges kept for the path delay: it is
                                         // stable, and a long history all but ensures an unqueued one
        // An exchange that would lower the path delay by more than this (a
        // fraction of the delay, plus timestamp noise) is used only with
        // another within this of it. Queueing spreads exchanges upward, so
        // unqueued ones come in company; one alone far below the rest is a
        // forged or broken Delay_Resp (#149). Judged only on this many
        // exchanges: a short history, on a jittery path, can hold just one
        // unqueued exchange
        double delayIsolationFraction{0.1};
        double delayIsolationNs{10000};
        size_t delayIsolationHistory{32};
        // Such a lone exchange still lowers the path delay, to at most this
        // below the next exchange up (#314). On a busy path the unqueued
        // exchanges are the lone ones: with every queued Delay_Req held at
        // least a queueing floor Q, waiting for a second would leave the path
        // delay, and so the phase, Q / 2 high. With this it is at most
        // Q / 2 - delayLonePullNs high.
        //
        // Once two low exchanges are in the history together, near each
        // other, both are confirmed: each is used outright from then on, also
        // after the other leaves the history, until it leaves itself (#331).
        // The path delay falls at the capped rate, so after a short overlap
        // it is still high when the older one leaves; without this the newer
        // one was then judged alone and the path delay went back up to
        // Q / 2 - delayLonePullNs high, every time. So when unqueued
        // exchanges come more often than once per delaySamples exchanges
        // (delaySamples - 1 or fewer apart, so that two share the history),
        // the path delay comes down to them and stays there, for any Q. Only
        // fixed path delays are confirmed: from the first lock, when each
        // exchange's delay is fixed against the line as it arrived. Before
        // that they are re-measured against each new line, and a pair then
        // need not be a pair later. An exchange measured again later, when the
        // line turns out to have been wrong, keeps its confirmation unless it
        // then reads lower by more than the margin above: one forged reply
        // could otherwise be confirmed on the old line and used outright on
        // the new one. The other exchange may be the one that read low, on a
        // line that was too high. So when either is measured again while both
        // are in the history, they must still be within the margin of each
        // other, or neither stays confirmed by the other (#362).
        //
        // What is left: the first lone exchange on such a path, or one
        // delaySamples or more exchanges after the last, still leaves the
        // path delay up to Q / 2 - delayLonePullNs high (over the 100 us lock
        // threshold once Q is over 300 us) until a second one comes. A genuine lone exchange
        // looks the same as one forged reply, and pulling further would let a
        // forged one move the path delay further. Only authenticated
        // Delay_Resps would tell them apart (#312).
        //
        // One forged reply moves the path delay by at most the larger of this
        // and half the isolation margin above (0.1 x the path delay plus
        // 5 us, 35 us at 300 us): far below the rest it is skipped and pulls
        // by this, and nearer it is used, as before #314. Confirmation does
        // not add to that: an exchange is confirmed only when it is used and
        // another lies within the margin of it, and a skipped one never is.
        // Two forged replies near each other are used outright, as they were
        // before; confirmation keeps the later one used after the earlier
        // leaves, and only the capped fall holds them back. A chain of forged
        // replies, each within the margin of the one before while that one is
        // still in the history, walks the path delay down at the capped rate,
        // as it did before #331 (#312).
        //
        // The exception is a line that was too high for a while: around a
        // small step up (upStepSyncs), followed or missed, after early
        // timestamps, or after a gap. Exchanges measured against that line
        // read low. A forged reply near one of those, or near the path delay
        // they gave, is used outright. When the servo finds the line was
        // wrong, it measures the exchanges since then again, and those that
        // confirmed each other must still agree. If one then reads far higher,
        // the reply is compared with the lowest exchange that is not alone, not
        // only with the path delay (#362). What is left are exchanges never
        // measured again: those from before the Sync that showed the line
        // wrong, and all of them after a missed step, until the line comes down
        // to the Syncs from after it (#339, #356). In simulation, with one low
        // reply around a step of 0.15 to 0.45 ms up and 1 Sync in 40 early, the
        // reply moved the path delay by more than 55 us while Locked in 16 of
        // 30,720 runs at 8 Sync/s and 292 of 30,720 at 1 Sync/s, by up to
        // 294 us. That was before a line that comes down raised the exchanges:
        // it took a like case from 2 to 0 and from 27 to 11 of 2,400 runs.
        // Without early Syncs it is rare: 10 of 61,440 runs at
        // 1 Sync/s, counting new seeds and those the rule was chosen on. With
        // a rate change after a gap instead it was 75 of 17,280 at 1 Sync/s
        // and 1,529 of 17,280 at 0.5 Sync/s, also while Locked. No bound is
        // known.
        //
        // Half the default lock threshold. It stays the same when ptp.json
        // changes the threshold: at the lowest one, 50 us, it is all of it
        double delayLonePullNs{50000};
        // Once locked, the path delay falls by at most this per second (a
        // fraction of it, plus timestamp noise): a forged ramp can't walk it
        // down faster. It rises at once, as queueing never lowers a delay.
        // Per second of our own Delay_Req send times, not per exchange: the
        // master sets the Delay_Req rate, so a forger could otherwise speed
        // the walk by asking for more exchanges (#313). An exchange after a
        // longer gap counts as at most delayMaxFallGapSeconds
        double delayMaxFallFraction{0.02};
        double delayMaxFallNs{1000};
        double delayMaxFallGapSeconds{2.0};
        size_t lockHistory{16};          // predictions judged to acquire lock
        double lockThresholdNs{100000};  // a good prediction is within 100 us
        double lockGoodFraction{0.25};   // of recent predictions that must be good
        // And the estimate (line plus path delay) has stopped moving: each of
        // the last lockHistory estimates puts the newest Sync within this of
        // where the current one does. Few Syncs (1 per second) leave a young
        // line that predicts well enough but is still being corrected
        double lockAgreementNs{50000};
        // Once locked, judged over a longer history at twice the threshold:
        // receive delays on macOS come in bursts (CPU wake-ups), which can
        // spoil a second's worth of Syncs while the estimate stays good
        size_t holdHistory{64};
        double holdGoodFraction{0.125};
        // A Sync this far above the line is a step candidate even on a young
        // line. This far below, it is one on a young line, and on a settled
        // line only as a step down is (or when Delay_Reqs go unanswered)
        double stepThresholdNs{10e6};
        // Consecutive step candidates agree when they differ by less than
        // this, plus the queueing the path has shown when queueing can't
        // explain the candidates themselves
        double stepAgreementNs{1e6};
        // Queueing only delays a Sync, so a Sync this far above the line can't be
        // queueing: a step candidate on its own
        double positiveStepThresholdNs{0.5e6};
        // A step down is suspected when this many Syncs in a row are this far
        // below the line, and confirmed when a Delay_Req sent after them lands
        // below every earlier one: queueing only ever moves Delay_Reqs up
        size_t downStepSamples{3};
        double downStepThresholdNs{0.5e6};
        size_t downStepBaselineDelays{16};  // earlier Delay_Reqs needed for that comparison
        // Delay_Req intervals without an answer before the master counts as
        // not answering them, and the Syncs alone decide a step down
        size_t delayReceiptTimeout{4};
        double minDelayReceiptTimeoutSeconds{4.0};
        // Without that comparison, Syncs must stay below the line this long,
        // from the first Sync below it, before they can confirm a step down: longer than a receive queueing
        // episode, which ends with them back on the line
        double syncOnlyStepDownSeconds{4.0};
        // Recent Syncs with a median this far below the line mean receive
        // queueing; after it, Syncs above the line may be the line catching up
        size_t stepBiasSamples{8};
        double negativeStepBiasNs{1e6};
        size_t stepConfirmSamples{3};    // consecutive agreeing candidates confirm a step
        // Candidates that arrive together count once (#193). Three Syncs of
        // one burst agree with each other, and would confirm a step. The new
        // line through them, microseconds apart, would take its slope from
        // timestamp noise, and the next Sync would then look like another
        // step. So one closer to the last candidate than this fraction of the
        // average gap between the Syncs in the window (its longest gap left
        // out), or of the interval they carry if shorter, does not add to the
        // count. Repeated Syncs shorten that average: with each sent 4 times
        // it nears a quarter of the master's interval once the window holds
        // many bursts, and is less before. It works only once the window
        // holds Syncs from more than two intervals: until then only
        // repeatGapNs does this. No Sync on the line is refused for its
        // spacing: the last of a burst may be the one on time. 0: off
        double stepBurstIntervals{0.25};
        // A Sync sent, and received, less than this after another is the
        // master repeating it, not the next one (#341): about a quarter of
        // the shortest Sync interval, 1/128 s. It is measured from the first
        // Sync of the group. Syncs that the network holds and then delivers
        // together were sent an interval apart, so they are not repeats,
        // unless their correction carries the wait. Repeats travel together,
        // so they can't confirm what the first one says: together they count
        // once as a step candidate and once among the estimates that must
        // agree to acquire lock, and give no rate while they are all there
        // is. They are one neighbour of another Sync and none of each other,
        // leave the hull together if all are early, and count once toward a
        // small step (#469). The histories that judge a held lock, rejected
        // Syncs and a large step down still count each of them: counting them
        // once there made some simulated cases better and others worse.
        // Repeats further apart than this count as Syncs of their own.
        // 0: off
        double repeatGapNs{2e6};
        // A Sync this far above the line, once the line has two Syncs, and
        // not a step candidate, is held until the next Sync (#192). Queueing
        // never puts a Sync above the line, so one there is a broken
        // timestamp or the line catching up: a young line still being
        // corrected, or one that rested on queued Syncs, when a step up is
        // not judged. Catching up repeats: if the next Sync is this far above
        // too, both are used. If not, the held one was alone and is dropped:
        // on the hull it would lift the line for a whole window. The same as
        // positiveStepThresholdNs, the most a settled line is ever below an
        // unqueued Sync without that being a step candidate. 0: off
        double spikeThresholdNs{0.5e6};
        // Nearer the line than that, a broken timestamp goes onto the hull.
        // The line would rest on it for a whole window (#337). Where enough
        // Syncs are unqueued to show the line they lie on, one more than
        // earlyNs above that line leaves the hull, before the first lock too.
        // See UnqueuedLine
        UnqueuedLine::Config unqueuedLine{};
        // Trying the lines through the highest Syncs costs more than the rest
        // of a Sync, so when none is right, not again for this long
        double unqueuedSearchNs{1e9};
        // Syncs nearer that line, or where there are too few unqueued ones to
        // show it, are judged against the Syncs around them, from the first
        // lock of a timeline on. Before it there is no checked line to judge
        // against.
        // A Sync is judged if it arrived more than hullLiftNs from the line
        // as it stood then, above or below. When the timeline first locks,
        // the Syncs already within hullLiftNs of the line count as arrived on
        // it, unless one is a hull vertex alone at its height, or is more than
        // that above the line of the unqueued Syncs. An early timestamp on a
        // queued Sync can land just above the line: a wider limit lets several
        // of them lift it one after the other.
        // A judged Sync leaves the hull when all of these hold:
        // - fewer than hullSupportSyncs Syncs within hullNeighbourSyncs Sync
        //   intervals of it lie within hullOutlierNs of its height;
        // - it is more than hullLiftNs above the line fitted without it,
        //   plus hullSlopeErrorPpm of the time to its furthest neighbour on
        //   either side (a refit of a sparse hull can tilt by a ppm or two);
        // - it is more than hullMinLiftNs above that line, if it is newer
        //   than hullNewSyncs Sync intervals or arrived below the line. A new
        //   one may be the first of a small step up, and lifted that little
        //   the line is still good enough to be Locked on. One that arrived
        //   below is most likely queued, but may be an early timestamp that
        //   came while the line was too high;
        // - that line has at least hullLineSyncs Syncs within hullOutlierNs
        //   of it.
        // So a Sync that arrived on the line is never left out, however many
        // Syncs come in below it. A Sync left out comes back once enough
        // Syncs at its height arrive near it. A step up under
        // positiveStepThresholdNs starts no new timeline. When it is not
        // recognised as one (upStepSyncs), the Syncs from before it tilt the
        // line between the two heights until they leave the window (#339).
        // 0: off
        double hullOutlierNs{40000};
        double hullNeighbourSyncs{16.0};    // in Sync intervals: a span of time, not a count of Syncs
        size_t hullMaxNeighbourSyncs{256};  // either side, so a flood of Syncs costs no more than this
        size_t hullSupportSyncs{2};
        size_t hullLineSyncs{6};
        double hullSlopeErrorPpm{2.0};
        double hullLiftNs{25000};
        double hullNewSyncs{8.0};  // in Sync intervals
        // The default lockThresholdNs, written out: g++ 13 crashes on a
        // reference to it here. It stays the same when ptp.json changes the
        // threshold. At 50 us, a new Sync can lift the line by twice the
        // threshold, as far as a held lock still takes a Sync as good. At
        // 250 us, a new Sync can leave the hull while the line it lifts is
        // still within the threshold
        double hullMinLiftNs{100000};
        // A step up under positiveStepThresholdNs (#339). Queueing never puts a
        // Sync above the line, so several above it in a short time mean that
        // the master's time moved up, or that the line was too low. The line
        // from before the first of them tells which: it is trusted only if it
        // rests on a pile of unqueued Syncs (trustedLine). A line that is
        // tilted, or rests on queued Syncs, has no such pile. Nor is it
        // trusted while a Sync in the window is left out. Where timestamps
        // come early now and then, that is nearly always. The line of the
        // unqueued Syncs (UnqueuedLine) is used then, if one is known and the
        // Syncs span at least half a window.
        //
        // From the first Sync more than hullLiftNs above a trusted line, each
        // Sync is measured against that line. One more than upStepMinNs above
        // it counts for a step. One within hullLiftNs of it counts half as
        // much against. The servo stops being Locked once those for it reach
        // upStepSyncs, plus one for each Sync in the last window that was
        // above the line without a step, or that is left out as early if
        // those are more: where timestamps come early now and then, two close
        // together are no step.
        //
        // They must also be at least upStepShare of all Syncs since the first
        // of them. After a step, every unqueued Sync counts for it. After a
        // small change down, no Sync reaches the old line any more, so none
        // counts against a step up. At 8 Sync/s, enough early timestamps then
        // come in half a minute to look like one. Shares of 3% to 8% did about
        // equally well in simulation.
        //
        // The step is followed once upStepPileSyncs of them lie within
        // hullOutlierNs of each other. The Syncs from before it are dropped,
        // and the line keeps its rate from before the step until the new
        // Syncs give a trusted line of their own, which takes at least half a
        // window, or fill nine tenths of the window. The
        // servo is Locked again when it has passed the test to acquire lock.
        //
        // Not followed this way: a step of upStepMinNs or less, and one that comes
        // while neither line is trusted, nor was lately (trustMemorySyncs).
        // Delay_Reqs can still show that one (upDelays). If they don't, the
        // Syncs from before it tilt the line until they leave the window.
        // 0 upStepSyncs: off
        size_t upStepSyncs{3};
        size_t upStepPileSyncs{3};
        double upStepShare{0.05};
        double upStepMinNs{120000};
        // A step is at its full height at once. After a change of rate the
        // Syncs rise a little at a time. So one of the Syncs in the first half
        // of the time since the first must be at least this fraction as high
        // as the highest
        double upStepEarlyFraction{0.8};
        // A step up that the Syncs alone can't show, most often because too few
        // are unqueued for a trusted line, or some came early. A step raises
        // the Delay_Reqs by the same amount, the unqueued ones too, and
        // queueing seldom holds all of those. So the Syncs are also measured
        // against the servo's own line when that is not trusted, once it has
        // half a window of Syncs. The step is followed, as above, when all of these hold for the Syncs since one
        // of the first few above the line:
        // - upStepPileSyncs of them agree on a height of more than
        //   upStepMinNs, and those are spread over upDelaysSpanSeconds or
        //   more. After a change of rate, or on a tilted line, the later ones
        //   are higher. With 8 s instead of 16, more steps were found, but
        //   Syncs held for 30 s of every minute were then taken for one more
        //   often;
        // - none of them is higher, or one where early timestamps are about;
        // - they are upStepShare of the Syncs or more, and one in the first
        //   half of the time is about as high (upStepEarlyFraction);
        // - no Sync before them was between the line and that height, or one
        //   where early timestamps are about;
        // - so many Delay_Reqs were sent since that upDelaysExpected of them
        //   should be lower than the step allows, going by those from before,
        //   and at most upDelaysLow of that number are;
        // - upDelaysNear Delay_Reqs are where the lowest from before would be
        //   after the step.
        // At 32 Sync/s or more the limit of 512 Syncs is too short for this.
        // 0 upDelaysNear: off
        size_t upDelaysNear{2};
        double upDelaysExpected{8.0};
        double upDelaysLow{0.1};
        double upDelaysSpanSeconds{16.0};
        // The pile: this many Syncs at most trustBandNs below the line, and
        // trustExcessSyncs more than in the band of the same width below
        // that. Queued Syncs spread out, so they fill both bands alike. With 6
        // instead of 8, 3 of 2320 quiet simulated runs at 1 Sync/s lost lock
        // for 15 s or more with nothing wrong
        double trustBandNs{20000};
        size_t trustSyncs{8};
        size_t trustExcessSyncs{2};
        size_t trustOlderSyncs{2};   // of them in the older half of the window, and
        size_t trustNewestSyncs{1};  // in its newest third: a pile at one end lets the line tilt
        // A gap longer than this fraction of the window leaves the line
        // untrusted (#342)
        double trustMaxGapFraction{0.125};
        // A sound line often has too few unqueued Syncs for the pile for a
        // while, most of all at 1 Sync/s, and a Sync left out leaves it
        // untrusted for a whole window. So when neither line can be used, a
        // step up is measured from the last trusted one, for this many Sync
        // intervals and at most a window. That time starts again while the
        // servo's own line stays within hullLiftNs of it over the window, and
        // would be trusted but for the Syncs left out. A step up that was
        // suspected for half a window and not followed ends it: the line is
        // then most likely wrong. So does a gap longer than
        // trustMaxGapFraction: the rate may have changed in it. At 8 Sync/s a
        // whole window did harm: after a rise of the path delay, more runs
        // followed a step that was not there. 0: off
        double trustMemorySyncs{64.0};
        // A step down under downStepThresholdNs (#367). Its Syncs look the same
        // as queued ones. A Delay_Req tells: queueing never makes one come
        // back lower than the unqueued ones before it, and a step down lowers
        // it by the step. So the servo looks for Syncs and Delay_Reqs that
        // moved down by the same amount.
        //
        // From the last Sync on a line it trusts, each Sync is measured against
        // that line, until one is on it again or smallDownWindows windows have
        // passed. The line may be the servo's own, that of the unqueued Syncs,
        // or the last trusted one, as for a small step up. When none can be
        // used just then, the servo tries again with each Sync below the line.
        // The step is the height of the highest Sync since some moment, so
        // none is above that.
        // It is followed when all of these hold:
        // - it is more than smallDownMinNs;
        // - there are so many Syncs since that moment that smallDownExpected
        //   of them should have been on the line, going by the share of them
        //   that was before. This is what tells a chance run of queued Syncs;
        // - smallDownPile of them lie within hullOutlierNs of that height, one
        //   of them in the newer half of the time. After a change of rate the
        //   later ones are lower;
        // - few Syncs came between the line and that height before that
        //   moment: at most as many as should hold smallDownFalling on the
        //   line. After a change of rate they go down through all heights;
        // - smallDownDelays Delay_Reqs sent since then moved by that amount,
        //   within hullOutlierNs, compared with the lowest two that agree
        //   from before. One alone may be a forged or broken Delay_Resp;
        // - the rest of the Delay_Reqs moved too: at least smallDownDelayShare
        //   of as many as the ones from before lead to expect are near the
        //   lowest, and as many are below where the lowest were. If nearly
        //   all Delay_Reqs are held for some time, one that is not held looks
        //   like a step down, but the rest stay where they were.
        // With one such Delay_Req the servo stops being Locked. The timeline
        // and the rate are kept, as after a small step up.
        //
        // A Sync above the line itself is an early timestamp, and is not looked
        // at. Where early timestamps are about, smallDownEarlySyncs more, or
        // upStepShare of the Syncs, may be above that height.
        //
        // Not followed: a step of smallDownMinNs or less, one that comes while
        // there is no such line, and any with no Delay_Resps. At 32 Sync/s or
        // more, the limit of 512 Syncs is too short for three unqueued
        // Delay_Reqs. Syncs that are
        // held while three Delay_Resps claim the same amount too little pass
        // for a step. So can a sudden fall of the master's rate: at 1 Sync/s
        // and -5 ppm, a step was followed in 114 of 320 simulated runs.
        // With two Delay_Reqs in place of three, a step that was not there was
        // followed in 23 of 1440 simulated runs at 8 Sync/s in which the
        // network held Syncs by as much as it always held nearly all
        // Delay_Reqs. With three it was 4. 0 smallDownDelays: off
        size_t smallDownDelays{3};
        double smallDownExpected{3.0};
        double smallDownFalling{3.0};
        size_t smallDownPile{3};
        double smallDownMinNs{120000};
        double smallDownDelayShare{0.5};
        double smallDownWindows{0.75};
        size_t smallDownEarlySyncs{1};
        // After a gap in the Syncs (#342), from the first lock of a timeline
        // on. A gap is longer than three Sync intervals and than a sixteenth
        // of the window: at 1 Sync/s just over 4 s from one Sync to the next,
        // so 3 lost in a row can be one. Syncs older than the window are then
        // kept, the newest first, as many as make nine tenths of a window with
        // those in it, not counting gaps. None is kept past two windows, and
        // none past one window any more once:
        // - this many Syncs have come since the latest gap; or
        // - the newest gapContradictSyncs Syncs all lie further below the line
        //   from before the gap than gapLineNs, plus gapLinePpm of the time
        //   since the gap began. Then the master's time or rate, or the path,
        //   most likely changed in the gap. Queueing can look the same, more
        //   often the fewer Syncs come unqueued. Only Syncs since the gap
        //   count for this. When gaps come in a row, with fewer than
        //   gapKeepSyncs Syncs from one to the next, those since the first of
        //   them count: there may never be enough since the last.
        //
        // The Delay_Reqs sent since the gap began were measured against a line
        // that may have been too high, which makes the path delay too low.
        // They are measured again when the new Syncs take over: once there are
        // gapKeepSyncs of them, or none from before the gap is left. With gaps
        // in a row, all since the first of them are. When the newest Syncs show
        // the line wrong, those sent since the Sync before them are moved to
        // the new line at once, and a gap after that starts afresh.
        //
        // The line's slope: a gap is left out of the way across the window
        // while it has fewer than gapContradictSyncs Syncs on one side and at
        // least gapKeepSyncs on the other (listHeard). This also starts with
        // the first lock, but then goes for every gap in the window, so also
        // for one from before that lock.
        //
        // 0 gapKeepSyncs: off, and the settings below with it. All of them
        // count a Sync and its repeats once (repeatGapNs)
        size_t gapKeepSyncs{24};
        size_t gapContradictSyncs{16};
        double gapLineNs{75000};
        double gapLinePpm{1.0};
        // Once gapKeepSyncs have come, the Syncs from before the gap go, and
        // the new ones may be too few for a rate: if only one or two of them
        // were unqueued, the line tilts. So the line keeps the rate it had
        // just before that, if the highest of the newest gapContradictSyncs
        // Syncs is within this of the line from before the gap. The rate is
        // free again nine tenths of a window after the gap, or once the newest
        // gapContradictSyncs Syncs all lie more than gapLineNs below the line.
        // Another gap in that time doesn't make it longer. Syncs left out as
        // early count here too: without them it was no better in simulation.
        // It is not kept if the new ones came within minSpanSeconds, as at 4 Syncs/s and
        // more: enough others follow soon, and in simulation keeping the rate
        // helped as often as it harmed. 0: off
        double gapKeepRateNs{25000};
        // After a gap of at least this fraction of the window, the servo is
        // not Locked while gapMissSyncs Syncs or more have come and none was
        // within the limit above of the line from before the gap, nor once
        // gapAboveSyncs were above it by more than that. When a Sync comes that
        // near (if not too many were above), it goes back to Locked as from
        // holdover. It can also lock again, by the test to acquire lock, once
        // the new Syncs take over or show the line wrong. A shorter gap that
        // comes before any Sync near the line doesn't end this: the servo
        // waits on for one, or counts on to gapMissSyncs. Only the Syncs above
        // the line are counted afresh. If one had come near and the servo
        // waited because of those above, the shorter gap ends the wait. On
        // their own, shorter gaps start no wait: they can come every few
        // seconds, and at 1 Sync/s the servo could stay unlocked from one to
        // the next, for 2 minutes in one simulated run
        double gapWaitFraction{0.5};
        size_t gapMissSyncs{4};
        size_t gapAboveSyncs{2};
        double maxRejectedFraction{0.25};
        double maxRateErrorPpm{500.0};     // a line further from the host clock is not a real clock
        // Sync intervals without a Sync before Locked drops to Holdover. The
        // interval is the one the master's Syncs carry (setSyncInterval), or
        // the median of the latest gaps between them if that is longer; the
        // average over the window when they carry none. A Sync and its
        // repeats count once in both (#358)
        size_t syncReceiptTimeout{3};
        double minSyncReceiptTimeoutSeconds{1.0};
        double holdoverLimitSeconds{60.0};  // then the line is dropped and a new timeline begins
    };

    enum class State { Acquiring, Locked, Holdover };

    /// The master's clock as a line through an anchor in host time.
    struct Estimate {
        uint64_t hostAnchorNs{0};
        uint64_t masterAnchorNs{0};
        double rate{1.0};  // master nanoseconds per host nanosecond

        uint64_t masterAt(uint64_t hostNs) const;
    };

    Servo() : Servo(Config{}) {}
    explicit Servo(Config config);

    /// A Sync: received at host time t2, sent at master time t1.
    /// @param correctionNs Sync plus Follow_Up correction fields.
    void onSync(uint64_t hostReceiveNs, uint64_t masterSendNs, double correctionNs);

    /// A Delay_Req: sent at host time t3, received at master time t4.
    /// @param correctionNs The Delay_Resp correction field (subtracted from t4).
    /// @return false if the exchange does not count toward the path delay (yet):
    /// a delay of zero or less, or alone far below every other exchange (one
    /// alone may still lower the path delay, by at most delayLonePullNs below
    /// the least-queued of the rest; one confirmed is never alone, unless,
    /// measured again, it reads far lower than before).
    bool onDelay(uint64_t hostSendNs, uint64_t masterReceiveNs, double correctionNs);

    const Config& config() const { return config_; }
    double lockThresholdNs() const { return config_.lockThresholdNs; }

    /// The master has gone: keep a locked line until it (or another) returns.
    void holdover(uint64_t hostNowNs);

    /// The Sync interval the master's Syncs carry (logMessageInterval), which
    /// times out a silent master in place of the window's average interval.
    /// Clamped to 1/128 s to 16 s; the unspecified value (127) is ignored.
    void setSyncInterval(int8_t logInterval);

    /// How far a Sync is from the line, as onSync would judge it, without
    /// using it: t1 - E(t2), zero when unqueued, negative by its queueing.
    /// Empty unless the line is Locked or held over.
    std::optional<double> lockedLineError(uint64_t hostReceiveNs, uint64_t masterSendNs, double correctionNs) const;

    /// A Delay_Req exchange against the same line, without using it:
    /// t4 - E(t3), twice the path delay plus its queueing. Empty unless the
    /// line is Locked or held over.
    std::optional<double> lockedLineDelayResidual(uint64_t hostSendNs, uint64_t masterReceiveNs,
                                                  double correctionNs) const;

    /// A Sync's receive time, and its send time with the corrections added.
    struct SyncTimes {
        uint64_t hostReceiveNs{0};
        uint64_t masterSendNs{0};
    };
    /// Whether the later Sync is the master repeating the earlier one: sent
    /// and received within repeatGapNs of it.
    bool repeats(const SyncTimes& later, const SyncTimes& earlier) const;

    /// The same grandmaster by another path (another sender): keep the line,
    /// lock and generation, but forget the Delay_Req history, which measured
    /// the old path, and the step detection, which compared the old path's
    /// Syncs. pathDelayNs is carried over as the path delay and as its floor
    /// until the new path has a history of its own, as on restart(). The
    /// caller decides whether the line may be kept (TimeReceiver::keptPathDelay).
    void changePath(double pathDelayNs);

    /// Apply the Sync receipt timeout and the holdover limit. Call regularly.
    void tick(uint64_t hostNowNs);

    /// Forget everything (a different master); starts a new generation.
    void reset();

    /// A new timeline of the same master (a step in its time, or holdover
    /// ran out): a new generation, keeping the path delay as a floor until
    /// the new timeline has locked with a history of its own (#149).
    void restart();

    State state() const { return state_; }
    uint32_t generation() const { return generation_; }
    double pathDelayNs() const { return pathDelayNs_; }
    size_t syncsKept() const { return samples_.size(); }
    std::optional<Estimate> estimate() const;

private:
    struct Sample {
        uint64_t host;
        uint64_t master;
        bool outlier{false};  // too early, or alone above the line: kept in the window, not on the hull (#337)
        // Signed distance above the line when the Sync came. Infinity until
        // the timeline's first lock, also for Syncs a confirmed step re-adds
        double arrivalNs{std::numeric_limits<double>::infinity()};
        bool repeated{false};  // the master sent it before, less than repeatGapNs ago (#341)
        // Taken as on the line, until the line of the unqueued Syncs can
        // tell: near the line at the first lock, when that one was not known,
        // or the second in a row above that one (#337)
        bool assumedOnLine{false};
    };
    struct HullPoint {
        double x;      // host - h0
        double heard;  // the same, less the gaps listHeard leaves out
        double y;      // master - p0
        size_t index;  // into samples_
    };
    using Fit = UnqueuedLine::Line;  // from h0_ and p0_
    struct DelayPair {
        uint64_t hostSend;
        uint64_t masterReceive;
        // t4 - E(t3), fixed against the line as it stood when the pair
        // arrived (accurate near its recent end); until the servo has
        // first locked, re-measured against each new line. Measured again
        // when a Sync that was on that line is left out of the hull (#337),
        // and raised when the line falls (#339, #367): a line too high makes
        // the delay too low
        std::optional<double> twiceDelay;
        uint64_t measuredAtNs{0};  // the newest Sync's host time when twiceDelay was fixed
        uint64_t lastMeasuredAtNs{0};  // the same, or when it was last measured again (#362)
        // Used with another low exchange near it: never skipped as alone
        // while it stays in the history (#331) and does not read far lower
        // than it did then, which is kept here (#339)
        std::optional<double> confirmedTwiceDelay;
        uint64_t confirmedByHostSend{0};  // hostSend of that other exchange, the latest if there were several
    };
    struct TwiceDelay {
        double value;
        size_t index;  // into delays_
    };
    struct LineSnapshot {
        uint64_t hostOrigin;
        uint64_t masterOrigin;
        double slope;
        double intercept;
    };
    struct RecentSync {
        Sample sample;
        double error;       // against the line before it
        LineSnapshot line;  // the line before it
    };
    struct HeldSync {
        Sample sample;
        double error;  // against the line before it
    };
    struct DownStep {
        LineSnapshot line;      // fitted before the first Sync below it
        uint64_t cutoffHostNs;  // the last Sync on the line: Delay_Reqs sent before are the baseline
        uint64_t firstBelowHostNs;  // the first Sync below it
        std::optional<double> baselineMinNs;
    };

    // The line the unqueued Syncs lie on, as the last refit found it (#337)
    struct Unqueued {
        LineSnapshot line;
        std::vector<size_t> early;  // into samples_, in order: those that came too early
        size_t waiting;             // as in UnqueuedLine::Early
    };

    // A step up that is suspected (#339), from the first Sync above the line
    struct UpStep {
        struct Counted {
            Sample sample;
            double aboveNs;  // above the line
            bool counts;     // false: in the same burst as the one before (#193)
        };
        LineSnapshot line;  // before that Sync
        std::vector<Counted> syncs;
        size_t counted{0};  // of them
        size_t above{0};    // by more than upStepMinNs
        size_t onLine{0};   // within hullLiftNs
        bool rising{false}; // a little at a time, as after a change of rate
        std::optional<double> heightNs;  // where enough of them agree
    };

    // The servo's line when it was last trusted
    struct TrustedLine {
        LineSnapshot line;
        uint64_t atNs;  // the newest Sync then
    };

    // The unqueued Delay_Reqs, against a line
    struct UnqueuedDelays {
        double residualNs;  // the lowest that has another near it
        std::vector<double> all;  // the residuals of all, lowest first
    };

    // A step up that Delay_Reqs have to show too (#339). counted, rising and
    // so on are not used
    struct UpStepWithDelays {
        UpStep step;
        UnqueuedDelays before;  // those from before the first of its Syncs
    };

    // The Syncs since the last one on the line, while none is on it (#367)
    struct SmallDownStep {
        LineSnapshot line;    // before the first of them
        uint64_t lastOnNs;    // the last Sync on it
        double onLineShare;   // of the Syncs in the window then
        UnqueuedDelays before;
        bool earlySyncs;      // the window held some then
        std::vector<UpStep::Counted> syncs{};
        bool suspected{false};
        size_t first{0};      // the first of syncs since the step, once confirmed
        std::optional<double> heightNs{};  // of the step, below zero, once confirmed
    };

    // A gap in the Syncs, until gapKeepSyncs have come since (#342). A Sync
    // and its repeats count once (#341)
    struct SyncGap {
        // The Syncs from before it: they hold the line, or none is left, or
        // the new ones showed their line wrong
        enum class Old { Hold, Gone, Wrong };
        LineSnapshot line;         // from before it
        uint64_t startNs;          // the last Sync before it
        uint64_t remeasureFromNs;  // startNs, or that of the first of several gaps in a row
        bool waits;                // it is long, or came after a long one and before a Sync near the line
        Old old{Old::Hold};
        size_t syncs{0};           // since it
        size_t syncsInRow{0};      // since the first of several gaps in a row
        // Until one came within gapToleranceNs of the line. Those before a
        // shorter gap count on, as gapMissSyncs or more if the servo waited
        size_t missed{0};
        size_t above{0};           // above the line by more than gapToleranceNs
        bool reached{false};       // one came within gapToleranceNs of the line
        bool wasHeld{false};       // the line was held until the servo had to wait
    };

    // The only writer of state_. False, with nothing changed, for a
    // transition that is not allowed (Holdover other than from Locked, so
    // also Holdover again)
    bool transitionTo(State next);
    bool stepPending() const { return !stepCandidates_.empty(); }
    bool downStepSuspected() const { return downStep_.has_value(); }
    bool recoveringFromCongestion() const { return congestionRecoveryCooldown_ > 0; }

    void startTimeline();
    // An accepted Sync, with how far it was from the line (none before the first line)
    void accept(const Sample& sample, std::optional<double> error);
    void markRejected();
    bool spike(double error) const;  // far enough above the line to be held
    void addSample(const Sample& sample);
    double gapLimitNs() const;  // a time without Syncs longer than this is a gap
    void startGap(uint64_t lastSyncNs, bool isLong);
    bool gapHolds() const { return gap_ && gap_->old == SyncGap::Old::Hold; }  // the line rests on Syncs from before it
    // Call with the new Sync in samples_, before dropOldSyncs. When enough
    // Syncs have come since a gap: from when to measure Delay_Reqs again
    std::optional<uint64_t> trackGap();
    double gapToleranceNs() const;  // how far from the line before the gap a Sync may be
    // Where the newest count Syncs begin in samples_, counting a Sync and its
    // repeats once. 0 also when there are fewer
    size_t newestSyncs(size_t count) const;
    // The first and the last of a Sync and its repeats. Indices into samples_
    std::pair<size_t, size_t> withRepeats(size_t index) const;
    // The highest of the Syncs from this index on, above the line from before the gap
    double highestFrom(size_t index) const;
    // Delay_Reqs sent since then, measured again: against the line from before
    // the gap moved down to the new Syncs, or where the new line puts them higher.
    // The second also once a kept rate is released. Call updatePathDelay after it
    void lowerDelaysAfterGap(uint64_t sinceHostNs);
    void raiseDelays(uint64_t sinceHostNs);
    // The refit for this Sync put the line lower there, by more than hullLiftNs:
    // those of the Delay_Reqs in the window that were measured while it was too high
    // read too low. A line can come down in pieces, so each is measured against the
    // line from before this one and that from before the first, fallingFrom_, both
    // moved down to where the line is now. The highest counts, but the second adds
    // no more than kEarlierPiecesNs. The fall is over once the Sync of its last piece
    // has left the window. One from before the line was lifted can come out too
    // high, by up to the fall
    void raiseDelaysAsLineFell(const LineSnapshot& before, const Sample& newest);
    void raiseDelay(DelayPair& delay, double twiceDelay);  // if that is higher
    void keepRateAfterGap();     // when the Syncs from before it go, if the new ones agree with the line
    void releaseRateAfterGap();  // once the new ones fill the window, or show the line wrong
    size_t maxSyncs() const;  // the most samples_ may hold
    bool cutShort() const;    // by that limit, to less than minSpanSeconds
    // Those over maxSyncs(), the oldest first, whatever else is said here.
    // Then those older than the window, unless kept after a gap. That goes on for
    // those since the gap when none from before it is left, until there are
    // gapKeepSyncs of them: with a slow master they take longer than a window.
    // When the last from before the gap goes: from when to measure Delay_Reqs
    // again
    std::optional<uint64_t> dropOldSyncs();
    bool waitsAfterGap() const;  // not Locked until the new Syncs agree with the line, or replace it
    void refit();
    void listWindow();  // sets windowSyncs_ and windowHeard_
    void listHeard();   // the latter
    // The line through samples_ other than outliers, and other than skip and
    // its repeats, resting on their upper convex hull, which is left in hull_.
    // Only during a refit: it reads windowSyncs_ and windowHeard_
    Fit fitLine(size_t skip);
    std::optional<double> buildHull(size_t skip);  // sets hull_. The mean heard time of its Syncs, or empty for none
    // Sets unqueued_. before: that line, or the servo's own, at the last refit
    void findUnqueuedLine(const LineSnapshot& before);
    bool cameEarly(size_t index) const;  // by the line of the unqueued Syncs
    void leaveOutEarly();                // those leave the hull
    // This Sync leaves the hull, and its repeats that are early by the line
    // without all of them. True if some of them stay
    bool leaveOutWithRepeats(size_t index, const Fit& without);
    void judgeOutliers();  // Syncs alone above the line leave the hull, and come back with company
    // Path delays measured since then, again, against the line as it is now
    void remeasureDelays(uint64_t sinceHostNs);
    // Two exchanges that confirmed each other may be far apart once measured
    // again. While both are in the history, neither then stays confirmed by
    // the other (#362). Call updatePathDelay after it
    void dropBrokenConfirmations();
    bool delayFarBelow(double below, double above) const;  // by more than the isolation margin
    void updateNeighbourReach();     // hullNeighbourSyncs Sync intervals, for neighbourRange and isNew
    bool isNew(size_t index) const;  // under hullNewSyncs Sync intervals old
    void markOnTheLockedLine();      // at a timeline's first lock: Syncs on the line count as arrived on it
    // Whether a line fitted without the Sync skip and its repeats has hullLineSyncs Syncs
    // within hullOutlierNs of it
    bool restsOnEnoughSyncs(size_t skip, const Fit& fit) const;
    double residual(size_t index, const Fit& fit) const;  // above the line, in ns
    // The neighbours of a Sync: within hullNeighbourSyncs Sync intervals, at most
    // hullMaxNeighbourSyncs either side. Indices into samples_, [from, to]
    std::pair<size_t, size_t> neighbourRange(size_t index) const;
    // How far above the line without it a Sync must be to leave the hull:
    // hullLiftNs, plus hullSlopeErrorPpm of the time to its furthest
    // neighbour on either side. At least hullMinLiftNs for a new Sync, or
    // one that arrived below the line
    double outlierToleranceNs(size_t index) const;
    size_t agreeingNeighbours(size_t index, const Fit& fit) const;
    double envelopeOffsetAt(uint64_t hostNs) const;  // E(h) - p0, in ns
    // newExchange: called for a new Delay_Req exchange, the only time the
    // path delay may fall once locked. False if the newest exchange is not used
    bool updatePathDelay(bool newExchange);
    double secondsSincePreviousExchange() const;  // from our own send times, at most delayMaxFallGapSeconds
    // Whether a Sync at hostNs came in the same burst as the last step candidate
    bool inBurstOfLastCandidate(uint64_t hostNs) const;
    bool repeats(const Sample& later, const Sample& earlier) const;
    double burstGapNs() const;  // Syncs closer together than this came in one burst. 0: too few Syncs to tell
    // Whether the line rests on a pile of unqueued Syncs spread over the
    // window, so that it is neither tilted nor resting on queued ones. False
    // with a Sync left out, unless allowLeftOut
    bool trustedLine(const Fit& fit, bool allowLeftOut = false) const;
    bool remembersTrustedLine(uint64_t nowNs) const;  // lastTrusted_ is known and not too old
    // Whether the servo's line is still the last trusted one, but for the Syncs left out
    bool confirmsLastTrusted() const;
    // The line to measure a Sync above it from: the servo's own, that of the
    // unqueued Syncs, or the last trusted one. Empty when none can be used
    std::optional<LineSnapshot> lineBelow(const Sample& sample, double error);
    void trackUpStep(const Sample& sample, double error);
    void judgeUpStep();         // whether the Syncs above the line rise, and at what height they agree
    void endUpStepSuspicion();  // not a step: its Syncs above the line came alone
    bool upStepSuspected() const;
    bool upStepConfirmed() const { return upStepSuspected() && upStep_->heightNs.has_value(); }
    // The highest height that upStepPileSyncs of these share. Sorts them, highest first
    std::optional<double> agreedHeight(std::vector<double>& heights) const;
    void trackUpStepWithDelays(const Sample& sample, double error);
    std::optional<UpStepWithDelays> startUpStepWithDelays(const Sample& sample, double error) const;
    void judgeUpStepWithDelays();
    // The height of a step that came just before this one of the Syncs, if they
    // and the Delay_Reqs show one
    std::optional<double> stepHeightFrom(size_t first, bool earlySyncs) const;
    // Whether the Delay_Reqs sent since then came back higher by this much
    bool delaysRoseBy(double height, uint64_t sinceHostNs) const;
    bool upStepWithDelaysConfirmed() const { return upWithDelays_ && upWithDelays_->step.heightNs; }
    // Keeps the timeline, or starts a new one over positiveStepThresholdNs
    void followUpStep(const UpStep& step);
    void trackSmallDownStep(const Sample& sample, double error);
    // The newest Sync on this line, if it came within smallDownWindows windows
    // and no long gap came after it. An index into samples_
    std::optional<size_t> lastOnLine(const LineSnapshot& line) const;
    // With the Syncs since the last one on a trusted line. Empty unless there
    // is such a line and this Sync is below it
    std::optional<SmallDownStep> startSmallDownStep(const Sample& sample, double error) const;
    // Those sent before then. Empty when there are too few to tell
    std::optional<UnqueuedDelays> unqueuedDelays(const LineSnapshot& line, uint64_t beforeHostNs) const;
    void judgeSmallDownStep();
    // Delay_Reqs that moved by height with the Syncs since then. 0 when the
    // rest did not
    size_t delaysMovedBy(double height, uint64_t sinceHostNs) const;
    void followSmallDownStep();  // keeps the timeline, or starts a new one over downStepThresholdNs
    // After a small step: keeps the timeline and the line's rate, on these
    // Syncs only. Move the Delay_Reqs from before the step first. Those
    // measured since remeasureFromNs are measured again
    void moveLine(double slope, const std::vector<Sample>& since, uint64_t remeasureFromNs);
    void releaseSlope();  // once the Syncs since a small step give a trusted line
    double syncIntervalNs() const;   // the one Syncs carry, or recentSyncGapNs if that is longer
    // The median of the latest gaps between accepted Syncs. withRepeats:
    // those between a Sync and its repeats too
    double recentSyncGapNs(bool withRepeats = true) const;
    double averageSyncGapNs() const;  // over the window, counting a Sync and its repeats once
    bool settled() const;  // enough Syncs, over a long enough span, to trust the line
    bool agrees() const;   // the recent estimates all agree with the current one
    double observedQueueingNs() const;  // the most any recent accepted Sync was held up
    bool delayReqsAnswered(uint64_t hostNowNs) const;  // enough of them, and recently
    bool congested() const;  // the median of recent errors is well below the line
    void trackDownStep();
    bool downStepEvidence() const;  // a Delay_Req moved down too, ruling out Sync queueing
    static double syncResidual(const LineSnapshot& line, const Sample& sample);  // above the line
    static double delayResidual(const LineSnapshot& line, const DelayPair& delay);
    void judgeLock();

    const Config config_;

    std::deque<Sample> samples_;
    std::deque<DelayPair> delays_;
    std::deque<double> predictionErrors_;  // t1 - E(t2) before each accepted Sync, newest last
    std::deque<Estimate> estimates_;       // after each accepted Sync, newest last
    std::deque<RecentSync> recent_;        // newest last
    std::optional<DownStep> downStep_;     // while a step down is suspected
    std::optional<UpStep> upStep_;         // while a small step up is suspected
    std::optional<UpStepWithDelays> upWithDelays_;  // while Syncs come above a line that may not be trusted
    std::optional<SmallDownStep> smallDown_;  // while no Sync comes on the line
    std::optional<TrustedLine> lastTrusted_;  // on this timeline, since the last small step
    std::deque<uint64_t> loneAbove_;       // host times of Syncs above the line that were no step
    // The rate kept when the Syncs from before a gap went (gapKeepRateNs)
    struct KeptRate {
        double slope;
        uint64_t sinceNs;  // the first Sync after the gap
    };
    std::optional<KeptRate> keptRate_;
    std::optional<LineSnapshot> fallingFrom_;  // the line before it began to come down, see raiseDelaysAsLineFell
    uint64_t fellAtNs_{0};                     // the Sync with which it last did
    std::optional<double> heldSlope_;      // after a small step: the rate from before it
    size_t congestionRecoveryCooldown_{0};  // Syncs on the line still needed after queueing
    std::deque<bool> rejected_;            // per Sync received
    std::vector<Sample> stepCandidates_;
    std::optional<HeldSync> heldSpike_;    // a Sync above the line, until the next one decides
    std::optional<Sample> burstStart_;     // the last accepted Sync that was not a repeat (#341)
    std::optional<Sample> receivedStart_;  // the last Sync received that was not a repeat, used or not (#469)
    std::optional<SyncGap> gap_;           // after a gap in the Syncs

    // The line E(h) = p0 + intercept + slope * (h - h0): the master's time at
    // host h, less the path delay
    bool haveLine_{false};
    uint64_t h0_{0};
    uint64_t p0_{0};
    double slope_{1.0};
    double intercept_{0.0};
    double pathDelayNs_{0.0};

    uint64_t lastSyncNs_{0};       // host receive time of the latest Sync
    std::optional<double> syncIntervalNs_;  // from the master's Syncs, when they carry one
    uint64_t holdoverSinceNs_{0};
    bool lockedOnce_{false};  // on this timeline: from then on, path delays are fixed
    std::optional<double> pathDelayFloorNs_;  // kept from the timeline before, until this one has its own
    double lonePullNs_{0.0};  // how far a lone exchange lowered the last path delay measured
    bool delayRemeasuredHigher_{false};  // an exchange read far higher when measured again, since the last path delay
    std::vector<TwiceDelay> twiceDelays_;  // updatePathDelay's working list, reserved for delaySamples
    // fitLine's working list: the hull of its last fit. After refit, the
    // line's hull; judgeOutliers' trial fits without one Sync overwrite it.
    // Not kept between Syncs: each refit builds it anew
    std::vector<HullPoint> hull_;
    std::vector<HullPoint> hullPoints_;            // buildHull's working list
    std::vector<UnqueuedLine::Sync> windowSyncs_;  // samples_ from h0_ and p0_, as of the last refit
    std::vector<double> windowHeard_;              // HullPoint::heard of each of them
    std::optional<Unqueued> unqueued_;    // empty when not known, or when no Sync can have come too early
    std::optional<uint64_t> searchedNs_;  // the last search for it that found none
    uint64_t cameAboveNs_{0};             // the last Sync that came above the line, or the first lock
    uint64_t firstLockNs_{0};             // of this timeline
    std::vector<size_t> outlierCandidates_;   // judgeOutliers' working list: indices into samples_
    double neighbourReachNs_{0.0};            // set by updateNeighbourReach

    State state_{State::Acquiring};
    uint32_t generation_{1};
};

} // namespace Ptp
} // namespace AES67
