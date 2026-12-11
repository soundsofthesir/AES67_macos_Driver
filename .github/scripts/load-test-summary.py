#!/usr/bin/env python3
"""Load test results (#289) as a Markdown table, and all runs as one JSON file.

Usage: load-test-summary.py OUT_JSON RESULT_JSON...
Prints the table; a run that wrote no JSON is listed as missing.
"""
import json
import sys

COLUMNS = [
    ("Streams each way", lambda r: r["streams"]),
    ("Stream threads", lambda r: threads(r)),
    ("Seconds", lambda r: round(r["seconds"])),
    ("CPU % of one core", lambda r: f'{r["cpuPercent"]:.1f}'),
    ("Sent", lambda r: r["txSent"]),
    ("Received", lambda r: r["rxReceived"]),
    ("Lost", lambda r: r["rxLost"]),
    ("Late", lambda r: r["rxLate"]),
    ("Malformed", lambda r: r["rxMalformed"]),
    ("Early", lambda r: r["rxEarlyDrops"]),
    ("Foreign", lambda r: r["rxForeignDrops"]),
    ("Re-anchors", lambda r: r["rxReanchors"]),
    ("Timestamp resyncs", lambda r: r["rxTimestampResyncs"]),
    ("TX skipped", lambda r: r["txSkipped"]),
    ("TX restarts", lambda r: r["txTimelineRestarts"]),
    ("IO underruns", lambda r: r["ioUnderruns"]),
    ("Kernel drops", lambda r: r["kernelDrops"]),
    ("Time-constraint threads", lambda r: f'{r["timeConstraintStreamThreads"]} of {r["streamThreads"]}'),
    ("TX wake late p99 / max (us)", lambda r: f'{r["txWakeLateP99Us"]} / {r["txWakeLateMaxUs"]}'),
    ("TX after sendto p99 / max (us)", lambda r: f'{r["txSentLateP99Us"]} / {r["txSentLateMaxUs"]}'),
    ("RX arrival late p99 / max (us)", lambda r: f'{r["rxArrivalLateP99Us"]} / {r["rxArrivalLateMaxUs"]}'),
    ("Sendto to arrival p99 / max (us)", lambda r: f'{r["rxTransitP99Us"]} / {r["rxTransitMaxUs"]}'),
    ("Arrived a link offset late", lambda r: r["rxArrivalLateLinkOffset"]),
    ("Late in transit / by mapping", lambda r: f'{r["rxLateInTransit"]} / {r["rxLateByMapping"]}'),
    ("Re-anchors shared / private", lambda r: f'{r["rxSharedReanchors"]} / {r["rxPrivateReanchors"]}'),
    ("Unmatched / before sendto returned", lambda r: f'{r["rxUnmatched"]} / {r["rxBeforeSendReturned"]}'),
]


def threads(run):
    """The stream threads' policy, and their computation when it was set (#309)."""
    policy = run.get("streamPriority", "time-constraint")
    computation = run.get("streamComputationUs", 0)
    return f"{policy}, {computation} us" if computation else policy


def label(run):
    """How a run is named outside the table: its streams and their threads' policy."""
    return f'{run["streams"]} streams, {threads(run)}'



def main():
    out_path, paths = sys.argv[1], sys.argv[2:]
    runs = []
    print("| " + " | ".join(name for name, _ in COLUMNS) + " |")
    print("|" + "---|" * len(COLUMNS))
    for path in paths:
        try:
            with open(path, encoding="utf-8") as f:
                run = json.load(f)
        except (OSError, ValueError) as error:
            print(f"| {path}: no result ({error}) |" + " |" * (len(COLUMNS) - 1))
            continue
        runs.append(run)
        print("| " + " | ".join(str(value(run)) for _, value in COLUMNS) + " |")
    errors = [f"{label(r)}: {e}" for r in runs for e in r["errors"]]
    if errors:
        print()
        for error in errors:
            print(f"- {error}")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(runs, f, indent=2)


if __name__ == "__main__":
    main()
