# flip_gate: check each frame before it is shown

The prevention side of GazeGuard. `mitigation/framerate_freeze/` is the mitigation and
is kept as it was, so the two can be referenced separately.

Every page flip is held until the detector has checked the frame it would
put on screen, so the verdict exists **before** scanout instead of ~90 ms
after it.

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

Any frame the detector could not judge against the frame shown before it is
**counted as a transition**. A slow or missing check can then cause a pause,
but can never let a flash through. That covers:

- frames whose check failed or came back late
- the first two frames after the detector starts, and after a resolution
  change: it skips both while it sets up
- the frame after an unverified frame, or after a failed flip: the detector's
  reference picture may be the wrong one

Those frames are also sent with `resync` set. The detector then skips the
comparison and restarts every pixel's transition state, because PRISM's
transitions are stateful and a missed frame can otherwise throw the state off
for longer than one frame. `proofs/` proves this is enough. The module and
`gate_detector` must be built together (module v0.4).

Choose the mode at load time, or switch it while loaded:

```bash
sudo insmod flip_gate.ko owner_uid=$(id -u) mode=window
echo spacing | sudo tee /sys/module/flip_gate/parameters/mode
```

## Settings window

```bash
python3 prevention/flip_gate/gazeguard_settings.py
```

It turns protection on and off, and changes the settings below. Each setting
shows, in plain language, what the current value does. Presets are
illustrative, not medical advice.

| Setting | Range | Stricter is |
| --- | --- | --- |
| how flashing is slowed (`mode`) | evenly (`spacing`) or in bursts (`window`) | - |
| minimum time between flashes (`spacing_ms`) | 170-1000 ms | higher |
| changes allowed per second (`window_n`) | 1-6 | lower |
| viewing distance | 20-60 cm | closer |
| high-luminance transitions (`-HDR`) | on / off | - |
| longest wait for a check (`deadline_ms`) | 15-100 ms | not a safety setting: lower means more pauses, higher means more delay |

- **No refresh rate is assumed.** A frame reaches the screen up to one
  refresh after the gate lets it go, and the throttle's margins cover that
  delay. The gate reads the display's refresh period on every flip
  (`refresh_us` in `/sys/kernel/flip_gate/status`), and raises the spacing to
  the floor for that rate if it is below it. The floor is 169.4 ms at 60 Hz,
  just over 170 ms at 50 Hz and 174 ms at 24 Hz; `status` shows the spacing
  actually in use. If the
  period cannot be read, the gate assumes 99 ms, the slowest display it
  handles. Variable refresh rate (FreeSync, G-Sync) is not supported.
- **Kernel settings apply on the next frame,** even while protection is
  running. The screen size, distance and high-luminance settings are read by
  `gate_detector` at startup, so changing them restarts it. That leaves the
  gate off for well under a second.
- **Screen size is detected** from the monitor's EDID (via `xrandr`), and
  rounded up past the EDID's 1 mm precision. Manual entry is offered only
  when a display does not report its size.
- **Nothing offered can make detection less strict than the guideline.** The
  luminance, red and area thresholds are not adjustable, because they are
  PRISM's proved constants.
- **The kernel refuses out-of-range values** (`-EINVAL`), whatever tool writes
  them. It also refuses `observe` from anyone but root, since that mode turns
  the throttle off.
- The kernel settings live in `/sys/kernel/flip_gate/{mode,spacing_ms,window_n,deadline_ms}`,
  owned by `owner_uid`, so the window needs no root. The detector settings
  (screen size, distance, high-luminance transitions) are passed to
  `gate_detector` when the window starts it. Settings are saved in
  `~/.config/gazeguard/settings.json`, and the detector's output goes to
  `~/.config/gazeguard/gate_detector.log`.

## Pieces

| File | Role |
| --- | --- |
| `flip_gate.c` | kernel module: holds the flip, copies the frame, waits for the verdict |
| `flip_gate_uapi.h` | frame and verdict structs shared with the detector |
| `../detector/detector.cpp` | the prevention detector (builds `gate_detector`): runs the PRISM core on each held frame and replies |
| `../detector/check_prism_core.sh` | verifies the detector's proof-carrying core and gamma table against PRISM's own source (`make -C ../detector check`) |
| `gazeguard_settings.py` | the settings window (tkinter) |
| `summarize.py` | turns `/proc/flip_gate_samples` into timing percentiles, and checks the six-per-second guarantee |
| `test/` | `make -C test`: the throttle guarantee, simulated with the module's own code; the detector's core checked against PRISM, and its per-frame output identical to a recorded reference on 412 test frames. No root needed. |

The prevention side is self-contained: it does not use anything under
`mitigation/`. Its detector carries its own copy of PRISM's proof-carrying
core and of the gamma table. `check_prism_core.sh` verifies both against
PRISM's own source, fetched from the PRISM artifact, allowing only the
deviations listed in the script itself. Run it after any change
to `detector.cpp`.

## Rules

- **`flip_gate` and `flip_intercept` cannot be loaded together.** Both
  redirect the same kernel function, and only one module may do that. Loading
  the second fails cleanly with `-EBUSY`.
- **`drm_fb_pixel_extractor` is not needed.** Unload it first
  (`sudo rmmod drm_fb_pixel_extractor`), so the measurements are the gate's
  alone. Since the fix in v2.2 it unloads cleanly; the version before it
  froze the machine on `rmmod`.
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

cd ~/Desktop/GazeGuard-master/prevention/flip_gate
make                                    # builds flip_gate.ko and ../detector/gate_detector
sudo insmod flip_gate.ko owner_uid=$(id -u)

../detector/gate_detector -size 27 -d 60 -lut ../detector/inverseGammaLUT.bin   # terminal 1: the gate is now live
# (-lut is needed when running from this folder; from the repo root it is found automatically)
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
