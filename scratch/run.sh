#!/bin/bash
# $1 first seed, $2 last seed, $3 set (low or wide), then the variants
set -euo pipefail
first=$1 last=$2 set=$3
shift 3
here="$PWD"
export ONLY=''
case "$set" in low) ONLY='^L ' ;; path) ONLY='path -200' ;; busy) ONLY='^B ' ;; esac
mkdir -p results
builds=()
for v in "$@"; do
  mkdir -p "t/$v"
  servo="$BASE"
  case "$v" in fix*) servo=HEAD ;; esac
  git archive "$servo" NetworkEngine/PTP | tar -x -C "t/$v"
  git archive "$BASE" Tests | tar -x -C "t/$v"
  python3 "$here/scratch/variants.py" "$v" "t/$v"
  python3 "$here/scratch/patch.py" "t/$v"
  clang++ -std=c++17 -O2 "-It/$v" "t/$v/Tests/TestPtpServoScenarios.cpp" "t/$v/NetworkEngine/PTP/PtpServo.cpp" -o "t/$v/run" &
  builds+=($!)
done
for b in "${builds[@]}"; do wait "$b"; done
for v in "$@"; do for ((s=first; s<=last; s++)); do printf 't/%s/run %s %s > results/%s__%s.tsv\0' "$v" "$s" "$s" "$v" "$s"; done; done > jobs.txt
time xargs -0 -P 4 -I{} bash -c '{}' < jobs.txt
# Nothing to compare with, so nothing to trace
[ -x t/base/run ] || exit 0
trace() {  # name, seed
  local n
  n=$(echo "$1_$2" | tr -c 'A-Za-z0-9_+.\n-' '-')
  for v in $TRACED; do ONLY="=$1" TRACE=1 "t/$v/run" "$2" "$2" > "results/$n.$v.trace"; done
  if [ "$set" = low ]; then ONLY="=$1" TRACE=1 NOREPLY=1 t/base/run "$2" "$2" > "results/$n.noreply.trace"; fi
}
if [ "$set" = low ]; then
  # The worst run of each seed on which the reply moved the path delay too far
  cat results/base__*.tsv | awk -F'\t' '$18 > 55 {print $18 "\t" $2 "\t" $1}' | sort -rn > worst.txt
  awk -F'\t' '{k = $2 ($3 ~ /8\/s$/)} !seen[k]++ {print $3 "\t" $2}' worst.txt | sort -t'	' -k1,1r | head -14 > traced.txt
elif [ "$set" = path ]; then
  { cat results/nolast__*.tsv; echo "="; cat results/base__*.tsv; } | awk -F'\t' '
    /^=/ {second = 1; next}
    !second {wrong[$1 "\t" $2] = $6; next}
    $6 > wrong[$1 "\t" $2] + 0.9 {print $1 "\t" $2}' | head -8 > traced.txt
else
  : > traced.txt
fi
while IFS=$'\t' read -r name seed; do trace "$name" "$seed"; done < traced.txt
