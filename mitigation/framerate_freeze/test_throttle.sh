#!/bin/bash
# Throttle mode: delay each flip, then let it complete. Present stays in flip
# mode, so there should be no mode-change flick and no Xorg warnings.
#
# Run ONLY with an SSH session open from another machine.
#   sudo ./test_throttle.sh 200 3000     <- start here: 200ms hold, 3s window
set -u
DELAY=${1:-200}; WINDOW=${2:-3000}; COUNT=${3:-2000}
SYS=/sys/kernel/flip_intercept
L=$HOME/.local/share/xorg/Xorg.0.log
[ -d "$SYS" ] || { echo "not loaded: sudo insmod flip_intercept.ko"; exit 1; }
if [ "$DELAY" -gt 500 ] || [ "$WINDOW" -lt 1000 ]; then
    echo "usage: $0 <delay_ms 1-500> <window_ms 1000-15000> [count]"; exit 2
fi
g(){ awk -v k="$1" '$1==k{print $2}' $SYS/status; }
i0=$(g intercepted); c0=$(g completed); n0=$(g noslot)
w0=$(grep -c 'Present-flip:.*failed' "$L" 2>/dev/null || echo 0)
u0=$(grep -c 'Present-unflip:.*failed' "$L" 2>/dev/null || echo 0)
t0=$(date +%s.%N)
echo ">>> throttle: ${DELAY}ms per flip, ${WINDOW}ms window"
echo "throttle $COUNT $DELAY $WINDOW" > $SYS/arm
sleep $(echo "scale=2; $WINDOW/1000 + 1" | bc)
t1=$(date +%s.%N); echo 1 > $SYS/disarm 2>/dev/null
held=$(( $(g intercepted) - i0 )); done_=$(( $(g completed) - c0 )); noslot=$(( $(g noslot) - n0 ))
w1=$(grep -c 'Present-flip:.*failed' "$L" 2>/dev/null || echo 0)
u1=$(grep -c 'Present-unflip:.*failed' "$L" 2>/dev/null || echo 0)
secs=$(echo "scale=3; $t1-$t0" | bc)
fps=$(echo "scale=2; if ($secs>0) $held/$secs else 0" | bc)
echo
echo "  flips held          : $held over ${secs}s"
echo "  completed (allowed) : $done_"
echo "  no passthrough slot : $noslot        <- must be 0"
echo "  presentation rate   : ${fps} fps"
echo "  max transitions/s   : ${fps}   (criterion: harmful above 6)"
echo "  new Xorg flip warns : $((w1-w0))      <- should be 0 now"
echo "  new Xorg unflip     : $((u1-u0))      <- should be 0 (no mode change = no flick)"
echo
echo "NOW ANSWER: was there still a flick? did it slow smoothly? input responsive?"
