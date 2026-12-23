#!/bin/bash
# $1 first seed, $2 last seed, $3 set, then the variants
set -euo pipefail
first=$1 last=$2 set=$3
shift 3
export ONLY=''
case "$set" in low) ONLY='^L ' ;; busy) ONLY='^B ' ;; kept) ONLY='^N ' ;; path) ONLY='path -200' ;; esac
mkdir -p results
builds=()
for v in "$@"; do
  scratch/servo.sh "$v" "t/$v"
  python3 scratch/patch.py "t/$v"
  clang++ -std=c++17 -O2 "-It/$v" "t/$v/Tests/TestPtpServoScenarios.cpp" "t/$v/NetworkEngine/PTP/PtpServo.cpp" -o "t/$v/run" &
  builds+=($!)
done
for b in "${builds[@]}"; do wait "$b"; done
for v in "$@"; do for ((s=first; s<=last; s++)); do printf 't/%s/run %s %s > results/%s__%s.tsv\0' "$v" "$s" "$s" "$v" "$s"; done; done > jobs.txt
xargs -0 -P 4 -I{} bash -c '{}' < jobs.txt
