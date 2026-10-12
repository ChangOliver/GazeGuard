#!/bin/bash
# Run the prevention detector's evaluate() over the deterministic test frames
# and compare every per-frame result (harmful counts, events, alerts, geometry
# messages, final latched flags) with equiv_expected.txt.
#
# equiv_expected.txt was recorded on 2026-10-12 from the mitigation detector's
# unmodified detectionThread (then Combined/combined_prism.cpp), at a point
# where the prevention detector matched it on all 2,239 lines. It pins the
# behaviour without depending on the mitigation code, which may be removed.
cd "$(dirname "$0")"
./equiv_gate > equiv_gate.out 2>&1
F='^(FRAME|Detector geometry|\*\*\*|Flash detected|Red pattern|Harmful (luminance|color) count|latched:)'
grep -E "$F" equiv_gate.out > equiv_gate.cmp
if diff equiv_expected.txt equiv_gate.cmp > /dev/null; then
    echo "PASS: $(grep -c '^FRAME' equiv_expected.txt) frames, $(wc -l < equiv_expected.txt) lines identical to the recorded reference;" \
         "$(grep -c 'Flash detected: 1' equiv_gate.out) flash and $(grep -c 'Red pattern detected: 1' equiv_gate.out) red alerts;" \
         "$(grep latched: equiv_gate.out)"
else
    echo "FAIL: output differs from equiv_expected.txt"; diff equiv_expected.txt equiv_gate.cmp | head -20; exit 1
fi
