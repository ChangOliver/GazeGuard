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

Raising the userspace sample rate beyond this point does **not** help, for
the reason measured below: the module produces new captures at about 30 Hz,
so polling faster only re-reads the same snapshot. An earlier version of
these notes recommended chasing 60 Hz by fusing the conversion pass and
caching the geometry parse. That advice was wrong and has been removed.

## Sampling rate is not latency

Two different problems, often conflated:

- **Sampling rate** limits temporal resolution -- whether a transition is
  visible at all. Failure mode is false negatives. This is a detection
  correctness issue.
- **Latency** is the delay from scanout to verdict. Failure mode is late
  mitigation. This is an actuation issue, and is the ~60 ms / four-frame
  figure discussed in `README.md`.

They share a root cause in the capture path but need different fixes. Both
are measured below.

## Measured throughput and latency

No kernel change was needed to measure this. The module already records
`capture->timestamp = ktime_get_ns()` and prints it per capture, and
`ktime_get_ns()` shares the `CLOCK_MONOTONIC` epoch with userspace, so the
age of a capture is directly computable from `/proc/drm_fb_pixels`.

300 samples at 1920x1080, near-idle desktop. All values in milliseconds:

| | min | p50 | p95 | max |
| --- | --- | --- | --- | --- |
| age when info read | 19.74 | 48.86 | 323.56 | 510.74 |
| age after `/proc/drm_fb_raw` read | 21.38 | 50.55 | 325.79 | 513.92 |
| age after pixel conversion | 25.83 | 57.21 | 335.74 | 526.47 |
| interval between new captures | 29.15 | 33.91 | 300.55 | 517.47 |

Duplicate reads, meaning the newest capture timestamp was unchanged from the
previous poll: **166 of 300, or 55.3%**.

**These figures are workload-dependent.** The desktop was near-idle during
the run, which is what the 300 ms p95 and 517 ms max reflect. Under
fullscreen video the compositor may create framebuffers at 60 Hz, which
would change the inter-arrival figure substantially. Re-run the probe under
the actual flashing test content before citing any of this.

### Throughput: roughly half the displayed frames are never captured

The module snapshots pixels when `drm_framebuffer_init` fires, which is
framebuffer *creation*, not frame *display*. The two are unrelated events.
Measured creation rate is about 30 Hz against a 60 Hz display, so
approximately half of what the viewer sees is never sampled at all.

Polling faster cannot recover those frames -- the data does not exist to be
read, which is why 55% of reads return a snapshot already seen. Fixing this
requires changing what the module hooks, from `drm_framebuffer_init` to the
page-flip / vblank path. That is the same hook `framerate_freeze` needs and
currently misses, per the note in `VM_SETUP.md` that the compositor uses
atomic page flips rather than the legacy ioctl.

The duplicate reads are themselves harmless to detection. Re-reading an
identical frame yields no transition in either channel, and a
`(false, false)` event increments nothing when pushed and decrements
nothing when evicted; the window is time-based, so duplicates do not evict
real events early either. They only inflate the `events emitted` counter,
which therefore overstates how much distinct content was actually examined.

### Latency: a verdict is roughly 90 ms behind the content

Median age of pixels by the time they are converted and usable is 57 ms,
made up of roughly 49 ms waiting in the kernel ring for userspace to poll,
10 ms copying 8.3 MB out of `/proc` with `read()`, and 6 ms converting the
pixel format. Detection then needs a *second* frame to observe a
transition, adding another capture interval of about 34 ms.

The root cause is that the interface is pull-based: nothing signals that a
frame arrived, so userspace polls and then copies 8.3 MB through a proc
file.

Note the module's timestamp is taken at framebuffer creation, which
precedes scanout, so these ages are an upper bound on true
scanout-to-verdict latency. Measuring that exactly would require hooking
the page flip.

### Consequence for mitigation

At ~90 ms the frame has been on screen for several refreshes, so blocking
it is not possible. Masking or overlay after the fact is the only option,
which matches the conclusion already recorded in `README.md`.

### Consequence for detection: the aliasing band is the worst one

Sampling at ~30 Hz reliably catches slow flashing in the 3-10 Hz range,
where transitions are far enough apart. But photosensitive sensitivity
peaks around 15-20 Hz, and a 15 Hz flash has transitions roughly every
33 ms -- almost exactly the measured sampling interval -- so it can alias to
no observed change.

This makes the throughput gap a **potential false-negative source precisely
in the band where risk is highest**, not merely a performance concern. It
should be stated as a known limitation of the current capture path.

## Open problem: real-time detection

Deferred deliberately, 2026-09-14. The tool is being made functional and
usable first; real-timeness is intended as a separate contribution.

To revisit:

- change the module's trigger from `drm_framebuffer_init` to the page-flip
  or vblank path, so captures track displayed frames rather than buffer
  allocation
- replace the pull-based 8.3 MB `read()` with something push-based or
  mmap-backed, to remove the ~49 ms polling wait and the ~10 ms copy
- quantify the aliasing false-negative rate in the 15-20 Hz band, ideally
  against synthetic content at known frequencies
- re-measure everything above under the real flashing workload rather than
  a near-idle desktop

## Verification status

Verified:

- the copied core is byte-identical to PRISM's, checked by diffing the
  extracted region; see "Deviations from verbatim" above
- no data races, over a 25 s ThreadSanitizer run
- end-to-end detection on genuine flashing content, confirmed manually by
  the author on 2026-09-14
- throughput and latency, as measured above, on a near-idle desktop

Not verified:

- true scanout-to-verdict latency. The figures above start from framebuffer
  creation, which precedes scanout, so they are an upper bound.
- behaviour under the real flashing workload rather than a near-idle
  desktop. The capture inter-arrival figure in particular is expected to
  change.
- the aliasing false-negative rate in the 15-20 Hz band.
