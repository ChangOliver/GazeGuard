# PRISM CPU core port notes

Notes for `Combined/combined_prism.cpp`, kept out of the source at the
author's request. Line numbers refer to that file as of this commit.

## Provenance

The detection algorithm is copied from PRISM's CPU implementation
(`PRISM/CPU_version/main.cpp` in the PRISM artifact) and is formally
specified and proved in PRISM's `rocq/` directory:

| File | Covers |
| --- | --- |
| `luminance_new.v` | sRGB gamma expansion, relative luminance, Michelson contrast, `is_flash` |
| `redflash.v` | linear RGB to CIE XYZ to CIE 1976 UCS, `red_ratio`, `is_red_flash` |
| `flash_area_new.v` | `flash_area_threshold`, the minimum safe area |
| `flash_frequency.v` | `respects_flash_rate`, the seven-transition bound |
| `VideoProcessor.v` | executable boolean predicates, transition extraction |

**Any change to the copied region invalidates these proofs and they would
have to be redone.** Change plumbing only.

### Proof-carrying region

Copied from PRISM and not to be modified:

- `struct Frame` (line 40)
- `struct TemporalTransitionEvent` (line 69)
- `inverseGammaFast` (line 112)
- `calcLumColor` (line 130)
- `checkLumColThresh` (line 177)
- the event/window/threshold block (lines 482-501)
- the `NTHREADS`, `pixelDensity` and `minSafeArea` macros

Everything else is frame acquisition and reporting.

### Deviations from verbatim

All three are non-semantic. Verified by diffing the extracted core against
PRISM's original: every arithmetic expression, threshold and branch is
byte-identical.

1. `calcLumColor` and `checkLumColThresh` read `resolution_h`,
   `resolution_w` and the frame from `ThreadData` instead of file-scope
   globals. PRISM takes fixed `-h`/`-w` and never resizes, so its workers
   can safely read globals; live capture can resize concurrently, and
   reading globals there caused a use-after-free (see commit `482e2a7`).
2. The frame row pointers are `const`-qualified, because the frame is now a
   shared immutable snapshot rather than a private decode buffer.
3. `auto *frame_Row = frame.ptr<Vec3f>(i);` was dropped from
   `checkLumColThresh`. PRISM declares it and never reads it.

## Frame source

PRISM reads a video file with `cv::VideoCapture` at the container's constant
frame rate. This reads live frames from the DRM framebuffer extractor module
via `/proc/drm_fb_raw`, with geometry from `/proc/drm_fb_pixels`.

`readFramebufferInfo` (line 271) parses each `Capture N:` block and selects
the largest with pixel data. Taking the last block instead latches onto the
256x256 Intel cursor plane as soon as the mouse moves, because
`drm_fb_proc_show` prints captures in raw ring-buffer index order.

The core indexes `pixel[2]`, `pixel[1]`, `pixel[0]` as r, g, b over a BGR
`Mat` scaled 0..255 -- what `VideoCapture` plus `convertTo(CV_32FC3)`
yields. `convertBGR0toBGR` must preserve that layout and range exactly.

## The inverse gamma LUT is part of the proven model

`Combined/inverseGammaLUT.bin` (256 little-endian floats) is vendored from
PRISM. `luminance_new.v` is stated over the **sRGB piecewise** curve:

    x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4)

The file matches that to 5e-8. The detector this replaced used
`pow(x, 2.2)`, which is a different curve -- deviating by up to 0.0085
overall and about 3.8x in shadows (at index 10: 0.00304 vs 0.00080). It is
not a substitute.

## Integration decisions

Chosen by the author, 2026-09-14.

### Timestamps: real monotonic capture time

PRISM computes `frameIndex / fps`. A live source has no constant rate, so
each frame is stamped with `steady_clock` at capture.
`flash_frequency.v` treats event times abstractly as ordered timestamps, so
truthful monotonic stamps instantiate it. Synthetic `frameIndex / 60.0`
would misreport elapsed time whenever capture jitters or drops frames, and
so under-count the flash rate.

### Dropped frames: count and report

`flash_frequency.v` assumes a **dense** event stream -- the
`FramePairTransitionFlags` interface carries one tuple per adjacent frame
pair, *including* `(false, false)` observations. A live source cannot
guarantee that, so gaps are counted and printed in the `sampling integrity`
block rather than ignored.

**Important caveat.** `frames missed by detector` counts frames the capture
thread published and the detector skipped. It **cannot** see frames the
display showed that capture never sampled, because the module's kprobe
fires on `drm_framebuffer_init` -- framebuffer creation -- not on page
flip. The gap against the displayed sequence is therefore unmeasured. At
roughly 53 Hz against a 60 Hz display the detector is aliasing, and
under-sampling causes false negatives: a bright-dark-bright transition
inside two displayed frames can alias to no transition at all. A zero in
that field does not mean the dense precondition held.

### After an alert: latch, never reset

PRISM's loop does `break` once both flags are set; it is a batch analyser.
A monitor must continue, so `hasFlash`/`hasRed` latch for the end-of-run
summary and **no counter is reset**. The one-second window ages out on its
own, which is what PRISM does.

The detector this replaced zeroed `freqLum`, `freqCol` and the whole window
on every alert. That blinded it for up to a second afterwards, and zeroing a
sliding window mid-stream is a state transition the proofs do not model.

Reporting cadence is separate from state. The alert fires on the live
predicate `freqLum > 6 || freqCol > 6`, which rises and falls with the
window, so reporting is continuous while risk persists and stops when the
flashing stops. Nothing the proofs constrain is touched by that.

## Capture pacing

The original capture loop slept a full frame interval *after* doing the
capture work, so the period was the sum of the two. Measured per frame at
1920x1080:

| Stage | Cost |
| --- | --- |
| `/proc/drm_fb_raw` read (8.3 MB) | 10.48 ms |
| BGR0 to BGR scalar loop | 2.89 ms |
| `convertTo(CV_32FC3)` | 3.04 ms |
| total | 16.42 ms |

Sleeping another 16 ms on top gave a ~32 ms period. Deadline pacing
(`sleep_until`) took the measured rate from 27.6 to 52.7 events/s.

Remaining headroom to reach 60 Hz, all outside the proven core:

- fuse BGR0 to float in a single pass, saving roughly 3 ms (the
  `combined_no_opencv.cpp` variant already does this)
- stop re-parsing `/proc/drm_fb_pixels` on every frame; geometry rarely
  changes
- the 10.5 ms read dominates and would need an mmap-style kernel interface
  rather than `read()`

## Sampling rate is not latency

Two different problems, often conflated:

- **Sampling rate** limits temporal resolution -- whether a transition is
  visible at all. Failure mode is false negatives. This is a detection
  correctness issue.
- **Latency** is the delay from scanout to verdict. Failure mode is late
  mitigation. This is an actuation issue, and is the ~60 ms / four-frame
  figure discussed in `README.md`.

They share a root cause in the capture path but need different fixes. The
figures above are throughput, **not** latency; end-to-end latency has not
been measured. Doing so properly means timestamping at
`drm_framebuffer_init` in the module and carrying that through to the
verdict.

## Not yet verified

- The detector has never been observed firing on genuine flashing content.
  The core is byte-verified against PRISM, so the arithmetic is sound, but
  the wiring has only been exercised on ordinary desktop content (plus
  `-size -1`, which forces `minSafeArea` to 0 and makes ordinary motion
  qualify -- that confirmed the reporting path, not the detection maths).
  A `-video <path>` test input would allow cross-checking against PRISM's
  own `results.csv` baseline without displaying photosensitive content.
- End-to-end latency, as above.
