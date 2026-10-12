#!/bin/bash
# Verify that this detector's proof-carrying core is PRISM's, up to the
# deviations documented in docs/prism-port-notes.md, and that the inverse
# gamma table is byte-identical to PRISM's.
#
# PRISM's source is fetched from its artifact into prism-src/ (git-ignored).
# Each documented deviation is applied to PRISM's text below, one line per
# deviation, and the result must then match this file exactly (comments and
# whitespace aside). Any other difference fails the check.
set -u
cd "$(dirname "$0")"
URL=https://anonymous.4open.science/api/repo/PRISM-B6D7/file/PRISM
mkdir -p prism-src
for f in CPU_version/main.cpp inverseGammaLUT.bin; do
    out=prism-src/$(basename $f)
    [ -s "$out" ] || curl -sSfL --retry 3 -o "$out" "$URL/$f" || { echo "cannot fetch PRISM $f"; exit 2; }
done

python3 - prism-src/main.cpp detector.cpp <<'PY'
import re, sys
prism, ours = (open(p).read() for p in sys.argv[1:3])

def block(text, start, end_line=None):
    i = text.index(start)
    if end_line:
        j = text.index(end_line, i) + len(end_line)
        return text[i:j]
    lines, depth, out = text[i:].split('\n'), 0, []
    for ln in lines:                     # through the matching closing brace
        out.append(ln)
        depth += ln.count('{') - ln.count('}')
        if depth == 0 and '}' in ln:
            break
    return '\n'.join(out)

def norm(s):
    s = re.sub(r'//[^\n]*', '', s)
    return [ln.strip() for ln in s.split('\n') if ln.strip()]

# The documented deviations (docs/prism-port-notes.md), applied to PRISM.
DEVIATIONS = {
    'calcLumColor': [
        # 1. frame and resolution read from ThreadData, not file-scope globals
        ('int index = threadData->index; // thread number',
         'int index = threadData->index; // thread number\n'
         'const Mat& frame = *threadData->framePtr;\n'
         'const int resolution_h = threadData->resolution_h;\n'
         'const int resolution_w = threadData->resolution_w;'),
        # 2. the frame is a shared immutable snapshot, so rows are const
        ('Vec3f *pixelRow = frame.ptr<Vec3f>(i);', 'const Vec3f *pixelRow = frame.ptr<Vec3f>(i);'),
        ('Vec3f &pixel = pixelRow[j];', 'const Vec3f &pixel = pixelRow[j];'),
    ],
    'checkLumColThresh': [
        ('int index = threadData->index; // thread number',
         'int index = threadData->index; // thread number\n'
         'const int resolution_h = threadData->resolution_h;\n'
         'const int resolution_w = threadData->resolution_w;'),
        # 3. an unused local, declared and never read in PRISM, dropped
        ('auto *frame_Row = frame.ptr<Vec3f>(i);', ''),
    ],
    'event block': [
        # live capture: the area threshold is a variable, not a macro call
        ('f[1].harmfulLumCount > minSafeArea;', 'f[1].harmfulLumCount > minSafe;'),
        ('f[1].harmfulColCount > minSafeArea;', 'f[1].harmfulColCount > minSafe;'),
        # live capture: real monotonic timestamps instead of frameIndex / fps
        ('const double currentTime = static_cast<double>(frameIndex) / fps;',
         'const double currentTime = ts;'),
        # reporting counter, read only by the end-of-run summary
        ('oneSecEvents.push_back({currentTime, lumTransition, colTransition});',
         'oneSecEvents.push_back({currentTime, lumTransition, colTransition});\neventsEmitted++;'),
    ],
}

REGIONS = [
    ('NTHREADS macro',          '#define NTHREADS', '\n'),
    ('pixelDensity macro',      '#define pixelDensity', '\n'),
    ('minSafeArea macro',       '#define minSafeArea', '\n'),
    ('Frame',                   'struct Frame {', None),
    ('TemporalTransitionEvent', 'struct TemporalTransitionEvent {', None),
    ('inverseGammaFast',        'inline float inverseGammaFast', None),
    ('calcLumColor',            'void* calcLumColor', None),
    ('checkLumColThresh',       'void* checkLumColThresh', None),
    ('event block',             '/* Each accepted, area-qualified transition', 'if (freqCol > 6) hasRed = true;'),
]

failed = 0
for name, start, end in REGIONS:
    p, o = block(prism, start, end), block(ours, start, end)
    for a, b in DEVIATIONS.get(name, []):
        assert a in p, f'{name}: documented deviation not found in PRISM: {a!r}'
        p = p.replace(a, b)
    if norm(p) == norm(o):
        print(f'OK   {name}')
    else:
        failed += 1
        print(f'FAIL {name}')
        import difflib
        for d in difflib.unified_diff(norm(p), norm(o), 'PRISM (with documented deviations)', 'this detector', lineterm='', n=1):
            print('     ' + d)
sys.exit(1 if failed else 0)
PY
status=$?
if cmp -s prism-src/inverseGammaLUT.bin inverseGammaLUT.bin; then
    echo "OK   inverseGammaLUT.bin identical to PRISM's"
else
    echo "FAIL inverseGammaLUT.bin differs from PRISM's"; status=1
fi
[ $status -eq 0 ] && echo "PASS: the proof-carrying core is PRISM's, up to the documented deviations" || echo "FAIL"
exit $status
