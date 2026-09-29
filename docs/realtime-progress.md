# Real-time detection: measurements and progress

Work resumed 2026-09-26 after being deferred on 2026-09-14. The goal is no
longer faster mitigation. It is a verdict **before the frame is scanned out**,
so that a harmful frame can be stopped rather than covered up afterwards.

The first version of the flip gate is in `flip_gate/` (built 2026-09-28,
measured 2026-09-28/29). It checks every frame before its flip completes, but
always lets the frame through. Nothing outside `flip_gate/` has been changed:
the mitigation (`framerate_freeze/`, `overlay_userspace/`) and the detector
(`Combined/`) are untouched.

## Summary

- The capture module is what caps the display at ~30 Hz. Its hook holds Xorg
  for ~20 ms per framebuffer. With it unloaded, the same clip flips at ~56/s.
- Today's detector misses 17% (fullscreen) to 45% (windowed) of the frames
  actually flipped to the screen, because framebuffer creation is not one per
  flip.
- Windowed playback still goes through page flips, so Present's copy fallback
  was not observed. That was the main threat to gating at the flip.
- The detection arithmetic is ~7 ms per 1080p frame. A verdict before scanout
  fits inside one 60 Hz refresh, at roughly 11.5 ms.
- **Measured with the flip gate:** every frame is checked before it reaches
  the screen. At full CPU speed, 100% of verdicts arrived in time, with a
  median hold of 14.5-15.4 ms and p95 16-17 ms. Throughput matches no gate at
  all (54.5 vs 55.3 flips/s), and this held with YouTube in a browser too. In
  `powersave`, about a quarter of frames take ~37 ms, which costs smoothness
  but not coverage.

## Measurements

Machine: i5-8400 (6 cores, no SMT), UHD 630, one 1920x1080 display. Xorg with
the `modesetting` driver, GNOME Shell on X11.

### Cost of the capture hook

From the printk timestamps of 203,323 captures in `/var/log/kern.log`
(kernel 5.15.0-139). The time runs from "Intercepted framebuffer init" to
"Successfully captured", and is spent inside Xorg's framebuffer-creation
ioctl with preemption disabled.

| Step | Typical (85%) | Slow (15%) |
| --- | --- | --- |
| free and allocate the pixel buffer | 1.2 ms | 2.5 ms |
| allocate the detiling buffer | 0.8 ms | 1.7 ms |
| copy from the GEM pages | 1.4 ms | 2.4 ms |
| X-tile detiling, byte by byte | 18.2 ms | 38.3 ms |
| total | **21.8 ms** | **45.2 ms** |

Over all captures: min 19.3, p50 20.9, p95 49.2, max 65.9 ms.

Spacing between consecutive framebuffer creations (gaps under 1 s, n=200,545):
min 20.4, p50 33.4, p75 61.1 ms. No two framebuffers were ever created closer
together than the hook takes to run, and the median is exactly two refreshes.

The 2026-09-28 runs below (kernel 5.15.0-191) reproduced the hook cost: p50
19.7-20.2 ms, max 50.9-54.6 ms.

### Flip rate with and without the capture module

2026-09-28, kernel 5.15.0-191. A 60 s, 1920x1080, 60 fps `testsrc2` clip,
which moves but does not flash, played with `ffplay` (`-fs` for fullscreen).
Flips were counted with `flip_intercept`'s `seen` counter, and captures by
counting "Intercepted framebuffer init" lines in `kern.log`. Each run lasted
20 s.

| Capture module | Window | Flips/s | Captures/s | Flipped frames captured |
| --- | --- | --- | --- | --- |
| not loaded | fullscreen | **55.3** | - | - |
| not loaded | windowed | **57.2** | - | - |
| loaded | fullscreen | 32.0 | 26.5 | 83% |
| loaded | windowed | 37.0 | 20.5 | 55% |

An earlier fullscreen run with the module loaded, before the reboot on
kernel -139, gave 25.8 flips/s and 20.5 captures/s (79%).

### Detector cost per frame

A scratch benchmark calling the verbatim core from a copy of
`combined_prism.cpp`, with only `NTHREADS` made overridable. The input is
synthetic 1920x1080 frames alternating full black and full white, the worst
case, since every pixel is a harmful transition. 60 iterations.

| Stage | 24 threads (p50 / p95) | 6 threads (p50 / p95) |
| --- | --- | --- |
| BGR0 to BGR + `convertTo` | 3.89 / 4.21 ms | 3.89 / 4.19 ms |
| `calcLumColor`, including thread spawn/join | 3.80 / 5.92 ms | 3.44 / 4.55 ms |
| `checkLumColThresh`, including thread spawn/join | 3.40 / 3.73 ms | 3.08 / 3.69 ms |
| `Frame(rows, cols)` reallocation | 0.85 / 10.09 ms | 0.84 / 9.94 ms |
| total | 11.96 / 25.12 ms | 11.48 / 21.37 ms |

Spawning and joining the threads costs 0.38 ms at 24 threads and 0.08 ms at 6.
The reallocation spikes are most likely fresh pages being faulted in.

### Detiling can be ~1 ms

A userspace replica of `convert_tiled_to_linear` took 7.58 ms p50 on an 8.3 MB
X-tiled buffer. The same layout copied as 512-byte rows (one `memcpy` per tile
row) took 0.99 ms, with byte-identical output. The kernel is slower than the
replica (18 ms above), but the row form has no per-byte work to be slow at.

## What the measurements change

### The 30 Hz ceiling is self-inflicted

The earlier reading was that framebuffer creation happens at ~30 Hz against a
60 Hz display, so about half the displayed frames are never sampled. The flip
test shows the display itself runs at ~30 Hz while the module is loaded. The
hook stalls Xorg for more than a refresh period on every framebuffer, so each
flip lands on every second vblank. Unloaded, the display runs at ~56 Hz.

### Frames are missed, but not for the reason assumed

Flips outnumber framebuffer creations, so hooking `drm_framebuffer_init`
cannot see every frame that reaches the screen. The likely cause is Xorg
reusing framebuffers it has already created for a buffer. That is unverified.
Whatever the cause, the fix is to capture at the flip itself.

The aliasing item in `open-items.md` is therefore real, and larger than
thought: up to 45% of flipped frames are never examined.

### Where the ~90 ms went, and what a gate needs

| Component | Today | Gated at the flip |
| --- | --- | --- |
| capture hook | ~22 ms, preemption off | ~1 ms (row detile) |
| waiting in the ring for the userspace poll | ~27 ms | 0 (the detector is woken) |
| `read()` of 8.3 MB from `/proc` | ~10 ms | 0 (shared memory) |
| conversion + detection | ~13 ms, plus reallocation spikes | ~10.5 ms |
| waiting for the second frame of a transition | 17-34 ms | 0 (the previous frame is already analysed) |
| verdict | ~90 ms after display | ~11.5 ms before display |

The earlier "~49 ms waiting for the poll" included the hook's own ~22 ms,
because the capture timestamp is taken when the hook starts.

## Design direction: the flip waits for the verdict

`flip_intercept` has already shown that holding a page flip and then letting
it complete is clean on this Xorg. Instead of a fixed 200 ms hold, hold each
flip until its frame has been checked:

1. Look up the framebuffer being flipped to, and wait for its render fences.
   The display would wait for these anyway, so this costs nothing, and it
   closes a race the current hook has: it reads the buffer at creation time,
   before rendering is guaranteed to be finished.
2. Detile into memory shared with the detector, and wake it.
3. The detector compares the frame against the one on screen and replies.
4. Safe: the flip completes. Harmful: apply the harm policy (open decision).

The first build checks and measures but always lets the frame through. It
answers whether every frame can be checked in time at ~60 fps, without
committing to a harm policy. It would replace the capture module's hook
entirely, and would carry a watchdog that disarms the gate if the detector
stops answering.

A later version replaces the blocking hold with a dma-fence in the buffer's
reservation object. The display engine then waits for the verdict the way it
waits for rendering, so Xorg is not stalled, and the same mechanism covers
atomic commits and therefore Wayland.

## Flip gate, first version: results

Measured 2026-09-28/29 on kernel 5.15.0-191 with `flip_gate/` (always
allows). `drm_fb_pixel_extractor` and `flip_intercept` were not loaded. Each
run is separated out of `/proc/flip_gate_samples` by `summarize.py`. "While
playing" excludes the idle desktop, which redraws about every 0.6 s. The
flip-rate baseline with no gate is 55.3/s (the fullscreen clip, see above).

| Run | Content | CPU governor | Flips/s while playing | One refresh apart | Checked in time | Hold p50 | Hold p95 | Risk frames |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | YouTube, browser | powersave | 28.1 | 14% | 98.9% (9 late) | 20.8 ms | 38.0 ms | 269 |
| A | `test60.mp4`, ffplay fullscreen | powersave | 42.4 | 72% | 99.8% (2 late) | 14.4 ms | 37.0 ms | 0 |
| B | `test60.mp4`, ffplay fullscreen | performance | **54.5** | **93%** | **100%** | **14.5 ms** | **16.0 ms** | 0 |
| 4 | YouTube, browser | performance | 36.6 | 38% | **100%** | **15.4 ms** | **17.0 ms** | 478 |

The hold is the delay added to each frame, from the flip request to the flip
being issued: render wait + detile/copy + detector verdict + the flip call.
At full CPU speed the parts were 0-1 ms render wait, ~1.5-1.7 ms copy, and
~12.3-12.8 ms detector (p50).

The YouTube video contained flashing, confirmed by the author, so the risk
frames in runs 1 and 4 are true detections. The non-flashing test pattern
produced none.

### Findings

- **Coverage.** Every flipped frame was examined before it was shown. The only
  unverified frames are the `late` ones (at most 1.1%, all in `powersave`),
  which were released after the 40 ms deadline. There were no `unsupported`,
  `partial`, `busy`, `nofb` or `render_timeout` outcomes, and no failed flip
  ioctls.
- **The slow case is CPU clock speed.** In `powersave`, holds are bimodal:
  about 15 ms, or about 34-37 ms. In the slow mode the kernel's plain copy is
  also ~2.7x slower (4.3 vs 1.6 ms), and that copy has nothing to do with
  the detector code, so the machine is slower rather than the detector.
  Idle-desktop flips, when the CPU is at its lowest clock, always fall in the
  slow mode. With the `performance` governor, the slow mode disappears, for
  both the clip and the browser.
- **Browser load does not matter at full speed.** Run 4 (YouTube,
  performance) matches run B (clip, performance). The `chrt` real-time
  priority experiment was therefore not needed.
- **Throughput.** A hold under one refresh keeps 60 fps content at 60 fps (run
  B: 54.5/s, 93% of flips one refresh apart). A hold over 33 ms drops 30 fps
  content to 20 fps (run 1: 168 of 719 flips were three refreshes apart).
  Frames skipped this way are never shown, so they are never unchecked.
- **Latency cost.** About 15 ms, or one refresh, per frame at full speed. The
  capture module's path gave a verdict ~90 ms *after* display.

### Cost of keeping the CPU fast

Not yet measured. The `performance` governor applies to the whole machine,
all the time, which conflicts with the goal that the system should not
interfere with normal use. The gate's own CPU use is larger: roughly 40 ms of
CPU time per frame across the 6 cores, so ~40% of the CPU while the screen
changes at 60 fps, and near zero on an idle desktop. The options, to be
compared by energy (RAPL), are: stay in `powersave` and accept dropped frames;
raise the energy-performance preference only while the detector is attached;
or the whole-machine governor.

### Consequence for the paper

Under a flip gate, the transition from frame N-1 to frame N is judged before N
is shown. The criterion is a rate (more than six transitions per second), so
no single transition is harmful, and the gate only has to refuse the seventh.
The displayed stream can then satisfy `respects_flash_rate` by construction,
rather than being mitigated after the fact.

## Mitigation latency with the fixed capture module

Measured 2026-09-29, kernel 5.15.0-191, `drm_fb_pixel_extractor` v2.2 (see
`fb-extractor-unload-freeze.md`), CPU in `powersave`. The probe is
`epilepsy_monitor`'s pipeline with timestamps added:

- the same capture loop and conversion, called from `combined_prism.cpp`
- the same published-latest handoff
- detection through `gate_detector.cpp`'s verbatim copy of the loop body

Its one addition is an extra read of `/proc/drm_fb_pixels` per iteration, to
get each capture's kernel timestamp. Ages are measured from framebuffer
creation, which precedes display, so they are upper bounds on the delay
after the frame reached the screen. The probe is
`fb_extractor/test/latency_probe.cpp` (`make -C fb_extractor/test
latency_probe`).

Age of a **new** frame, in ms since its framebuffer was created (p50 / p95):

| Stage | Old module (2026-09-14, all reads) | Test clip, ffplay | Flashing YouTube video |
| --- | --- | --- | --- |
| capture info read | 48.9 / 323.6 | 8.3 / 15.4 | 9.0 / 16.1 |
| after `/proc/drm_fb_raw` read | 50.6 / 325.8 | 9.5 / 16.7 | 10.7 / 17.7 |
| after pixel conversion | 57.2 / 335.7 | 13.4 / 22.1 | 15.3 / 24.5 |
| **verdict ready** | not measured (~65 est.) | **23.9 / 30.8** | **25.9 / 48.6** |

| | Old module | Test clip | YouTube |
| --- | --- | --- | --- |
| `/proc/drm_fb_raw` read, 8.3 MB (p50) | 10.48 ms | 1.10 ms | 1.1 ms |
| new captures per second | ~30 | 41.8 (idle at start and end) | 33.9 (30 fps video) |
| duplicate reads | 55% | 32% | 44% |
| risk frames / transition frames | - | 0 / 6 | 1,199 / 532 |

The old 2026-09-14 figures were taken on a near-idle desktop and count every
read. The "all reads" version of the new clip run gives p50 12.0 / 13.1 /
17.9 ms for the three stages, so both definitions tell the same story.

Findings:

- **The verdict is ~24-26 ms after framebuffer creation**, against ~65 ms
  before. Most of the gain is the ~49 ms a frame used to wait before the
  detector picked it up, now ~9 ms. Captures now arrive at the content rate,
  because the module no longer stalls Xorg.
- **The `/proc` read fell from 10.5 ms to 1.1 ms.** The copy was never slow.
  The read waited on `capture_mutex`, which the old handler held through its
  ~20 ms byte-by-byte detile.
- **The alarm still needs seven transitions.** In the YouTube run, the first
  transition's framebuffer was created 179 ms before the risk verdict, with 7
  transitions in between. That wait is the mitigation's design, not overhead.
  The overlay's own reaction (`overlay_guard` polls every 50 ms, then maps
  its window) is not included.
- The first YouTube run (0 risk frames) was the wrong video, and is
  discarded.

For the paper's comparison, per frame: the mitigation has its verdict ~25 ms
after the framebuffer is created, which is around display, and reacts only
after seven transitions. `flip_gate` has its verdict ~15 ms before display,
and acts from the first transition.

## Open decisions

1. ~~Harm policy at the gate.~~ **Decided 2026-09-29:** throttle, so the
   screen stays usable and the video can be closed, rather than frozen. Both
   candidates were built into `flip_gate` behind `mode`:
   - `spacing` (**default**): a transition frame goes out at least
     `spacing_ms` (200) after the previous one
   - `window`: up to six per second go out at once, and the 7th waits until
     the oldest of the six is over a second old

   The author tried both on a flashing video and preferred `spacing`.
   `window` is kept for reference. Frames without a transition are never
   delayed. Unverified frames count as transitions. A simulation of the
   module's own release function (600 random runs, plus fixed 30/60 fps
   cases) never showed more than six transitions in any second, in either
   mode (`make -C flip_gate/test pace`). The author's observation: at
   200 ms, the flashing still feels noticeable, though acceptable. Making
   this adjustable is in `open-items.md`.

   **Overlay: considered and rejected, 2026-09-29.** Bringing the
   mitigation's grey overlay into the gate (modes overlay / throttle / both,
   as `overlay_guard` has) was scoped and dropped:
   - *It cannot cover a held frame.* The overlay is an X window, so it has
     to be drawn by Xorg and reach the screen through a page flip. While the
     gate holds a flip, Xorg is paused inside it, so the overlay can only
     appear a few frames after the gate asks for it.
   - *It adds no safety.* The throttle already bounds the displayed stream
     from the first transition. Overlay alone would let the frames before the
     cover appears through at full rate, which is less safe. Overlay plus
     throttle is only as safe as the throttle.
   - *It is less usable and less transparent.* It hides all content and
     needs Escape and a cooldown, whereas under the throttle the user sees
     the screen and can close the video.
   - What it would offer, hiding flashing entirely, is better served by a
     user-chosen larger spacing (see "User-adjustable settings" in
     `open-items.md`).
   - Revisited as a *localized* overlay over only the flashing region, which
     would let the rest of the screen run at full rate: "Localized overlay
     over the flashing region" in `open-items.md`.

   A related finding from the scoping: **the detector's risk alert is not a
   reliable signal while the throttle is active.** A held flip pauses Xorg,
   so the video's in-between frames are dropped and never reach the
   detector, and it sees at most ~5 transitions a second, under the alert
   threshold. Anything that needs to know "content is flashing" under the
   throttle should use the kernel's `paced` counter instead.

   `observe` mode is kept for measurement.
2. **Keeping the CPU fast.** See "Cost of keeping the CPU fast" above.
   Undecided, pending energy measurements.
3. **Missed deadline.** Show the frame and count it as unverified (what the
   first version does), or hold it up to a bound.
4. **Event timestamps.** Stamp events at display time rather than capture
   time, and consult the predicate before releasing a frame. The
   proof-carrying code is unchanged, but what it is instantiated over
   changes, which may need a short lemma.
5. ~~Module layout.~~ **Decided:** prevention lives in its own module,
   `flip_gate/`, separate from the mitigation's `flip_intercept`, so the two
   can be referenced independently. They cannot be loaded at the same time,
   because both redirect `drm_mode_page_flip_ioctl`. The per-frame detection
   loop is copied from `combined_prism.cpp`, not refactored out of it, so the
   mitigation's detector is untouched. `check_core_copy.sh` verifies the copy
   is textually identical. A differential test fed the same 412 frames
   through both and produced identical per-frame counts, events and alerts
   (2,239 lines): `make -C flip_gate/test equiv`.

## Incident: unloading the capture module froze the machine

2026-09-28. `sudo rmmod drm_fb_pixel_extractor` on the live desktop froze the
display and needed a hard reboot. The kernel log continues with normal
captures up to the freeze and then stops. The module's "unloading" message
never reached disk, so the cause is undetermined.

The prime suspect is the hook sleeping in atomic context: it takes
`capture_mutex`, and calls `vmalloc`/`vfree`, from a kprobe pre-handler with
preemption disabled. This is unconfirmed. Full write-up:
`fb-extractor-unload-freeze.md`.

**Resolved 2026-09-29:** the fixed module (v2.2) moves the copy onto a
workqueue and unloads cleanly. With it, the display runs at 58 flips/s on
the same clip. See `fb-extractor-unload-freeze.md`. At the time, the
workaround was: do not unload `drm_fb_pixel_extractor` on a live desktop;
reboot instead.
Loading it is fine, and so is unloading `flip_intercept`.

The reboot came up on kernel 5.15.0-191 (previously -139). Both modules were
rebuilt against it. It is still the 5.15 series, so the pinned-kernel
assumptions hold.

## Superseded claims elsewhere

Not yet edited, pending the author's review:

- `prism-port-notes.md`, "Throughput: roughly half the displayed frames are
  never captured". The display itself is slowed to ~30 Hz. Separately, 17-45%
  of flipped frames are missed.
- `prism-port-notes.md`, "The first harmful transition can never be
  prevented". This does not hold for a gate at the flip; see above.
- `open-items.md`, "Capture tracks content rate rather than the panel". It
  tracks framebuffer creation, which is neither.

## Not yet measured

- why flips outnumber framebuffer creations (framebuffer reuse is a guess)
- the copy-fallback rate with players other than `ffplay`, and with
  unredirected fullscreen windows
- the detector budget under heavy GPU load (a game, say): the iGPU shares
  memory bandwidth. Browser video decoding did not slow it (run 4).
- the energy cost of keeping the CPU fast (RAPL), for each option
- the copy-fallback rate with the browser in windowed mode: runs 1 and 4 were
  fullscreen, and the `seen` vs `gated` counters were not compared
- two displays: 3840x1080 would roughly double the ~11.5 ms
