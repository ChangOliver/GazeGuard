#!/bin/bash
# Sample both presentation paths over N seconds. Run while the flashing
# video is genuinely playing fullscreen.
N=${1:-10}
flips(){ awk '/^seen/{print $2}' /sys/kernel/flip_intercept/status; }
atomics(){ echo 0; }   # flip_intercept hooks the legacy path only
newest(){ grep "Timestamp:" /proc/drm_fb_pixels | awk '{print $2}' | sort -n | tail -1; }
f0=$(flips); a0=$(atomics)
declare -A SEEN
end=$((SECONDS+N))
while [ $SECONDS -lt $end ]; do SEEN["$(newest)"]=1; sleep 0.02; done
f1=$(flips); a1=$(atomics)
printf "over %ss:\n" "$N"
printf "  page_flip_ioctl   %6d  -> %6.1f/s\n" $((f1-f0)) "$(echo "scale=2;($f1-$f0)/$N"|bc)"
printf "  distinct captures %6d  -> %6.1f/s   (what the detector can see)\n" "${#SEEN[@]}" "$(echo "scale=2;${#SEEN[@]}/$N"|bc)"
