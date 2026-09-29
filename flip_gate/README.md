# flip_gate: check each frame before it is shown

The prevention side of GazeGuard. `framerate_freeze/` is the mitigation and
is kept as it was, so the two can be referenced separately.

Every page flip is held until the detector has checked the frame it would
put on screen, so the verdict exists **before** scanout instead of ~90 ms
after it. Background and measurements are in `docs/realtime-progress.md`.

## What happens to a flashing frame: `mode`

Frames in which the detector finds **no flash transition always go out at
once**. Only frames with a transition can be slowed, and only as far as the
mode requires.

| `mode` | Rule for frames with a transition | During continuous flashing | Longest pause |
| --- | --- | --- | --- |
| `spacing` (default) | at least `spacing_ms` (200) after the previous one | steady ~5 updates/s | 200 ms |
| `window` | up to 6 per second at once; the 7th waits until the oldest of the 6 is over a second old | 6 quick changes, then still for ~0.8 s, each second | ~1 s |
| `observe` | never slowed (measurement only) | full rate | none |

Both throttles keep the screen at or under 6 transitions in any one second,
PRISM's criterion. `window` matches it exactly. `spacing` is stricter: it
also spreads flashes out, far below the 15-20 Hz band.

The screen stays usable in both. During a hold the previous picture stays up
and the pointer keeps moving, but the whole screen pauses, so clicks land
when the frame goes out.

A frame whose check failed or came back late is **counted as a
transition**. A slow check can then cause a pause, but can never let a flash
through. So is the first frame after the detector starts, which has nothing
to be compared with.

Choose the mode at load time, or switch it while loaded:

```bash
sudo insmod flip_gate.ko owner_uid=$(id -u) mode=window
echo spacing | sudo tee /sys/module/flip_gate/parameters/mode
```

## Pieces

| File | Role |
| --- | --- |
| `flip_gate.c` | kernel module: holds the flip, copies the frame, waits for the verdict |
| `flip_gate_uapi.h` | frame and verdict structs shared with the detector |
| `gate_detector.cpp` | runs the PRISM core on each held frame and replies |
| `check_core_copy.sh` | verifies the copied detection loop still matches `combined_prism.cpp` |
| `summarize.py` | turns `/proc/flip_gate_samples` into timing percentiles, and checks the six-per-second guarantee |
| `test/` | `make -C test`: the throttle guarantee, simulated with the module's own code; and detection in `gate_detector` identical to `combined_prism.cpp` on 412 test frames. No root needed. |

`gate_detector` does not copy the proof-carrying core. It `#include`s
`Combined/combined_prism.cpp`, so there is one copy of it. Only the per-frame
loop body is copied; run `check_core_copy.sh` after any change to either file.

## Rules

- **`flip_gate` and `flip_intercept` cannot be loaded together.** Both
  redirect the same kernel function, and only one module may do that. Loading
  the second fails cleanly with `-EBUSY`.
- **`drm_fb_pixel_extractor` is not needed.** Unload it first
  (`sudo rmmod drm_fb_pixel_extractor`), so the measurements are the gate's
  alone. Since the fix in v2.2 it unloads cleanly; the version before it
  froze the machine on `rmmod` (`docs/fb-extractor-unload-freeze.md`).
- The gate is live **only while `gate_detector` runs**. Ending the detector
  (Enter, Ctrl-C, or it crashing) releases any held flip and turns the gate
  off at once.
- A flip waits at most `deadline_ms` (default 40, maximum 100) for its
  verdict. After 30 misses in a row the gate turns itself off.
- A throttle hold is capped at 1.1 s, and ends at once if the detector
  exits.
- `rmmod flip_gate` is refused while the detector is attached. Stop the
  detector first.

## Running it

For the first run, have a way into the machine from another computer (SSH).
If the desktop stops responding, run `pkill gate_detector` from there.

```bash
sudo rmmod flip_intercept               # safe to unload
sudo rmmod drm_fb_pixel_extractor       # if loaded; safe since v2.2

cd ~/Desktop/GazeGuard-master/flip_gate
make                                    # builds flip_gate.ko and gate_detector
sudo insmod flip_gate.ko owner_uid=$(id -u)

./gate_detector -size 24 -d 60          # terminal 1: the gate is now live
# terminal 2: play a flashing video for ~20 s, then pause or close it and
# check the screen is back to normal at once. Press Enter in terminal 1.

./summarize.py                          # timings per flip
cat /sys/kernel/flip_gate/status        # counters
cp /proc/flip_gate_samples ~/flip_gate_run1.txt   # keep the raw data

sudo rmmod flip_gate
```

## Reading the results

`summarize.py` prints:

- **flips/s**: compare against ~56 with nothing loaded and ~32 with the old
  capture module.
- **checked in time**: the share of flips whose verdict arrived before the
  deadline. The goal is 100%.
- **the hold, split into stages**: waiting for rendering, copying, and the
  detector. The total is the latency added to each frame.
- **throttle**: how many frames counted as transitions, how many were held
  back, and for how long.
- **most transitions in any 1 s**: the guarantee, checked on the recorded
  release times. It must never exceed 6.

`cat /sys/kernel/flip_gate/status` shows the mode, and counters for
`counted`, `paced` (held back), `unverified` (counted because the check
failed) and `capped` (hit the 1.1 s limit; should stay 0).

Outcomes other than `ok` mean the frame was not verified. It is still shown,
but counted as a transition, so the throttle treats it as risky:

| Outcome | Meaning |
| --- | --- |
| `late` | the detector missed the deadline |
| `detached` | no detector, or it exited while the flip waited |
| `busy` | the detector was still reading the slot this frame needed |
| `unsupported` | format, tiling or size this version does not handle |
| `render_timeout` | the GPU had not finished drawing within the deadline |
| `partial` | a page of the buffer was missing |
| `nofb` | the framebuffer id did not resolve |
