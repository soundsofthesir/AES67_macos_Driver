#!/bin/bash
# $1 variant, $2 where: the servo of that variant. nofix is HEAD without the change in raiseDelays
set -euo pipefail
mkdir -p "$2"
case "$1" in main) c=4831deb3 ;; p534) c=10da2ba1 ;; *) c=HEAD ;; esac
git archive "$c" NetworkEngine/PTP | tar -x -C "$2"
git archive HEAD Tests | tar -x -C "$2"
if [ "$1" = nofix ]; then
  python3 - "$2/NetworkEngine/PTP/PtpServo.cpp" <<'P'
import sys
p = sys.argv[1]; s = open(p).read()
for a in ('        if (delayFarBelow(*d.twiceDelay, again)) delayRemeasuredHigher_ = true;\n        d.twiceDelay = again;\n    }\n    dropBrokenConfirmations();\n',):
    assert s.count(a) == 1; s = s.replace(a, '        d.twiceDelay = again;\n    }\n')
open(p, 'w').write(s)
P
fi
