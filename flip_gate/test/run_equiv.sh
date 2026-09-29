#!/bin/bash
# Feed the same frames through combined_prism.cpp's detectionThread and through
# gate_detector's evaluate(), and diff every per-frame result: harmful counts,
# events, alerts, geometry messages, and the final latched flags.
cd "$(dirname "$0")"
./equiv_ref > equiv_ref.out 2>&1 &
./equiv_gate > equiv_gate.out 2>&1
wait
F='^(FRAME|Detector geometry|\*\*\*|Flash detected|Red pattern|Harmful (luminance|color) count|latched:)'
grep -E "$F" equiv_ref.out > equiv_ref.cmp
grep -E "$F" equiv_gate.out > equiv_gate.cmp
if ! grep -q "QUIESCENT yes" equiv_ref.out; then
    echo "FAIL: reference did not finish each frame before the next; raise its sleep"; exit 1
fi
if diff equiv_ref.cmp equiv_gate.cmp > /dev/null; then
    echo "PASS: $(grep -c '^FRAME' equiv_ref.cmp) frames, $(wc -l < equiv_ref.cmp) lines identical;" \
         "$(grep -c 'Flash detected: 1' equiv_ref.out) flash and $(grep -c 'Red pattern detected: 1' equiv_ref.out) red alerts;" \
         "$(grep latched: equiv_ref.out)"
else
    echo "FAIL: outputs differ"; diff equiv_ref.cmp equiv_gate.cmp | head -20; exit 1
fi
