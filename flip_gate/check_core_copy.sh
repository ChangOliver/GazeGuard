#!/bin/bash
# Verify that the regions copied into gate_detector.cpp are identical to
# combined_prism.cpp, ignoring leading whitespace only:
#   431-516  the per-frame detection loop body
#   555-582  option parsing and inverse gamma LUT loading
cd "$(dirname "$0")"
status=0
for range in 431-516 555-582; do
    a=${range%-*}; b=${range#*-}
    orig=$(sed -n "${a},${b}p" ../Combined/combined_prism.cpp | sed 's/^[[:space:]]*//')
    copy=$(sed -n "/BEGIN COPY combined_prism.cpp:${range}\$/,/END COPY/p" gate_detector.cpp \
           | sed '1d;$d' | sed 's/^[[:space:]]*//')
    if [ -n "$copy" ] && diff <(echo "$orig") <(echo "$copy"); then
        echo "OK: combined_prism.cpp:${range} matches"
    else
        echo "MISMATCH: combined_prism.cpp:${range}" >&2
        status=1
    fi
done
exit $status
