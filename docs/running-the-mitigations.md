# Running the mitigations

Three ways to run the pipeline: **overlay**, **throttle** (the frame-rate
freeze), or **both**. All three are driven by the same supervisor,
`overlay_userspace/overlay_guard`, which reads the detector's stdout, passes
every line through unchanged, and acts when it sees the risk marker.

Run everything from the repository root. The detector looks for
`inverseGammaLUT.bin` relative to the working directory, and
`Combined/inverseGammaLUT.bin` is one of the paths it tries.

## 1. Build

Once, or after editing a source file.

```bash
g++ -O2 -std=c++17 -o epilepsy_monitor Combined/combined_prism.cpp $(pkg-config --cflags --libs opencv4) -lpthread
```

```bash
gcc -O2 -Wall -o overlay_userspace/overlay_guard overlay_userspace/overlay_guard.c -lX11
```

```bash
make -C fb_extractor && make -C framerate_freeze
```

## 2. Load the kernel modules

The capture module is needed for every mode. It exports `/proc/drm_fb_raw`
mode 0644, so the detector itself runs unprivileged.

```bash
sudo insmod fb_extractor/drm_fb_pixel_extractor.ko
```

The interception module is needed only for `throttle` and `both`. Loading it
with `owner_uid` chowns `arm` and `disarm` to you, so the supervisor does not
need `sudo` — which matters, because `sudo` would reset the environment and
break the overlay's X connection.

```bash
sudo insmod framerate_freeze/flip_intercept.ko owner_uid=$(id -u)
```

Check both landed:

```bash
lsmod | grep -E 'drm_fb_pixel_extractor|flip_intercept'; ls /proc/drm_fb_raw /sys/kernel/flip_intercept/
```

## 3. Run

### Overlay only

Covers the screen with a full-screen grey window the moment risk is reported.
Needs an X display; run it from a terminal in your graphical session, not over
SSH.

```bash
./overlay_userspace/overlay_guard --mitigation overlay -- ./epilepsy_monitor -size 24 -d 60
```

This is the default, so `--mitigation overlay` can be omitted.

### Frame freeze only

Holds each page flip in the kernel, dropping presentation to roughly 4 fps.
The content stays visible and the machine stays usable — input is not
stalled. This mode never opens a display, so it works over SSH and needs
neither `DISPLAY` nor `XAUTHORITY`.

```bash
./overlay_userspace/overlay_guard --mitigation throttle -- ./epilepsy_monitor -size 24 -d 60
```

Requires `flip_intercept` loaded. Without it the supervisor prints a warning
once and keeps monitoring rather than failing.

### Both

The overlay covers immediately; the throttle holds the rate underneath it.

```bash
./overlay_userspace/overlay_guard --mitigation both -- ./epilepsy_monitor -size 24 -d 60
```

### Rehearsing without covering the screen

`--dry-run` logs every decision it would make, opens no X window, and writes
no sysfs. Useful for checking the trigger behaviour against a clip before
letting it take over the display.

```bash
./overlay_userspace/overlay_guard --mitigation both --dry-run -- ./epilepsy_monitor
```

### Pipe form

Also supported, and equivalent for detection purposes:

```bash
./epilepsy_monitor -size 24 -d 60 | ./overlay_userspace/overlay_guard --mitigation both
```

The spawn form (`-- ./epilepsy_monitor`) is preferred: the supervisor owns the
child, so Ctrl-C stops both, and the detector's closing summary is relayed
rather than lost.

## 4. Getting out

**Escape** dismisses, and it is grabbed from the X server, so it works
whichever window has focus. That matters — a terminal Ctrl-C only arrives if
the terminal has focus, which it will not while a video player is in front.

With `both`, Escape is progressive:

1. first press clears the **overlay**; the throttle keeps the presentation
   rate below the harmful threshold, so the screen is usable and still safe —
   enough to close the offending content.
2. second press releases the **throttle**.

Each layer snoozes independently, so dismissing one does not silence the
other. Persistent flashing is covered again after the cooldown.

**Ctrl-C** quits outright and releases everything.

In `throttle` mode there is no X connection and therefore no Escape grab; use
Ctrl-C, or just wait — the throttle releases itself when the episode ends.

## 5. If the display gets stuck

The throttle is a dead-man's switch. The supervisor arms the kernel with a
3-second watchdog and refreshes it while risk persists, so if the supervisor
dies, is killed, or hangs, the throttle clears itself within 3 seconds. It
cannot outlive the process that asked for it.

To clear it by hand, from another terminal or over SSH:

```bash
echo 1 | sudo tee /sys/kernel/flip_intercept/disarm
```

(`sudo` is unnecessary if the module was loaded with your `owner_uid`, but
the form above works either way.)

```bash
sudo rmmod flip_intercept
```

To see what the module is doing:

```bash
cat /sys/kernel/flip_intercept/status
```

## 6. Dials

| Option | Default | Meaning |
| --- | --- | --- |
| `--mitigation` | `overlay` | `overlay`, `throttle`, or `both` |
| `--throttle-ms` | 200 | hold per flip; >=167 caps presentation at 6 fps |
| `--min-engaged-ms` | 3000 | minimum throttle duration; bounds toggling |
| `--cooldown-ms` | 10000 | snooze after a dismissal |
| `--gray` | 128 | overlay fill, 0-255 (0 black, 255 white) |
| `--hold-ms` | 1000 | quiet period that counts as an episode ending |
| `--marker` | `*** EPILEPSY RISK DETECTED! ***` | detector line meaning risk |
| `--dry-run` | off | log decisions, touch nothing |

Detector options: `-size <screen_inches>`, `-d <viewing_distance_cm>`,
`-lut <path>`, `-HDR`. Defaults are 24 and 60, so bare `./epilepsy_monitor`
is the same as `-size 24 -d 60`.

`--min-engaged-ms` is a comfort-versus-coverage tradeoff that has not been
tuned against a range of content; see `open-items.md`.

## 7. Troubleshooting

| Symptom | Cause |
| --- | --- |
| `Cannot open X display` | running over SSH, or `DISPLAY` unset. Use `--mitigation throttle`, which needs no display. |
| `cannot write /sys/kernel/flip_intercept/arm` | module not loaded, or loaded without `owner_uid=$(id -u)` |
| No detections at all | capture module not loaded; check `/proc/drm_fb_raw` exists and `cat /proc/drm_fb_pixels` reports a sane resolution |
| Detector exits immediately | `inverseGammaLUT.bin` not found — run from the repository root, or pass `-lut Combined/inverseGammaLUT.bin` |
| Escape does nothing | `--mitigation throttle` grabs no keys, by design |

See `flip-interception-scope.md` for why the throttle works the way it does,
and `prism-port-notes.md` for the detector itself.
