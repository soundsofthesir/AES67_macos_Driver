#!/usr/bin/env python3
"""Load test results (#289) as a Markdown table, and all runs as one JSON file.

Usage: load-test-summary.py OUT_JSON KERNEL_LOG RESULT_JSON...
Prints the table; a run that wrote no JSON is listed as missing. KERNEL_LOG is
"log show --style ndjson" output with the kernel's messages about dropping
packets from a full input queue (#309), listed under the run they fall in.
"""
import json
import re
import sys
from datetime import datetime

COLUMNS = [
    ("Streams each way", lambda r: r["streams"]),
    ("Stream threads", lambda r: threads(r)),
    ("Packet time (us)", lambda r: packet_us(r)),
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
    ("Kernel drops", lambda r: known(r["kernelDrops"])),
    ("Loopback queue drops", lambda r: known(r.get("loopbackQueueDrops"))),
    ("Queue drops in the kernel log", lambda r: known(r["kernelLogQueueDrops"])),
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


def known(value):
    """A value that could not be read is unknown, never 0."""
    return "unknown" if value is None else value


def kernel_messages(path):
    """(Unix time, text) of each message, or None if the log was not read to its end."""
    messages = []
    finished = False
    try:
        with open(path, encoding="utf-8") as f:
            for line in filter(str.strip, f):
                entry = json.loads(line)
                if "eventMessage" in entry:
                    time = datetime.strptime(entry["timestamp"], "%Y-%m-%d %H:%M:%S.%f%z").timestamp()
                    messages.append((time, entry["eventMessage"].strip()))
                elif entry.get("finished") == 1:
                    finished = True
    except (OSError, ValueError, KeyError):
        return None
    return messages if finished else None


def dropped(messages):
    """The packets the messages say were dropped, or None if one doesn't say."""
    counts = [re.search(r"(\d+) packets dropped", text) for _, text in messages]
    return sum(int(count[1]) for count in counts) if all(counts) else None


def print_kernel_messages(runs, messages, missing):
    """The two limits, then the kernel's messages by the run they fall in.

    The measured time of the `missing` runs, which wrote no JSON, is unknown, so
    a message that falls in no other run may be from one of them.
    """
    print()
    for name, key in (("rcvq_burst_limit", "rcvqBurstLimit"), ("rcvq_trim_pct", "rcvqTrimPct")):
        values = sorted({str(known(run.get(key))) for run in runs}) or ["unknown"]
        print(f"- `net.link.generic.system.{name}`: {', '.join(values)}")
    if messages is None:
        print("- Kernel messages about a full input queue: unknown, the log could not be read")
        return
    print(f"- Kernel messages about a full input queue: {len(messages)}")
    elsewhere = "outside the measured time"
    if missing:
        elsewhere = f"case unknown, may be from one with no result ({', '.join(missing)})"
    for time, text in messages:
        during = [label(run) for run in runs if run["startedUnix"] <= time <= run["endedUnix"]]
        print(f"  - {during[0] if during else elsewhere}: `{text}`")


def threads(run):
    """The stream threads' policy, and their computation when it was set (#309)."""
    policy = run.get("streamPriority", "time-constraint")
    computation = run.get("streamComputationUs", 0)
    return f"{policy}, {computation} us" if computation else policy


def packet_us(run):
    """The packet time of every stream, 1 ms in results from before it could be set (#540)."""
    return run.get("packetUs", 1000)


def label(run):
    """How a run is named outside the table: its streams, their threads' policy and a short packet time."""
    packets = "" if packet_us(run) == 1000 else f", {packet_us(run)} us packets"
    return f'{run["streams"]} streams, {threads(run)}{packets}'


def main():
    out_path, log_path, paths = sys.argv[1], sys.argv[2], sys.argv[3:]
    messages = kernel_messages(log_path)
    runs = []
    missing = []
    print("| " + " | ".join(name for name, _ in COLUMNS) + " |")
    print("|" + "---|" * len(COLUMNS))
    for path in paths:
        try:
            with open(path, encoding="utf-8") as f:
                run = json.load(f)
        except (OSError, ValueError) as error:
            print(f"| {path}: no result ({error}) |" + " |" * (len(COLUMNS) - 1))
            missing.append(path)
            continue
        run["kernelLogQueueDrops"] = None if messages is None else dropped(
            [m for m in messages if run["startedUnix"] <= m[0] <= run["endedUnix"]])
        runs.append(run)
        print("| " + " | ".join(str(value(run)) for _, value in COLUMNS) + " |")
    print_kernel_messages(runs, messages, missing)
    errors = [f"{label(r)}: {e}" for r in runs for e in r["errors"]]
    if errors:
        print()
        for error in errors:
            print(f"- {error}")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(runs, f, indent=2)


if __name__ == "__main__":
    main()
