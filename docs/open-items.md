# Open items

Everything outstanding, in one place, with pointers to the detail. Read this
first when coming back to the project after a break.

Nothing here is a blocker for the tool as it stands: the detector works, both
mitigations work, and the layered dismissal works. These are the things that
are known-unfinished, known-unmeasured, or known-wrong-but-tolerated.

## Correctness

### Torn reads from /proc/drm_fb_raw

`drm_fb_raw_read()` chooses which capture to serve **on every `read()` call**,
holding `capture_mutex` only for that call. An 8.3 MB frame may take several
reads, so if the ring rotates between them, bytes from two different captures
are spliced into a single frame - one that was never on screen.

The detector's `bytes_read < expected_size` guard only catches *short* reads.
If each served capture happens to be large enough at that offset, the read
completes with mixed content and nothing notices.

**Status: possible, unconfirmed.** libstdc++ may well satisfy an 8 MB request
in one `read()` syscall, in which case the mutex covers the whole copy and no
tearing can occur. That was never verified.

*Settling it:* `strace -e trace=read` the detector and count `read()` calls
per frame against `/proc/drm_fb_raw`. One call per frame means the issue does
not exist in practice.

*Fixing it, if real:* pin the chosen capture for the lifetime of an open
(per-file private data), or expose a generation counter userspace can
re-check after reading.

### Aliasing in the 15-20 Hz band

Sampling below the content rate can alias a flash to no observed change, and
photosensitive sensitivity peaks at 15-20 Hz - the worst possible band for
this. Capture tracks content rate rather than the panel, so this is not the
blanket problem an early idle-desktop measurement suggested, but the
false-negative rate has never been quantified. See `prism-port-notes.md`.

**Update 2026-09-28:** measured to be larger than this. With a 60 fps clip,
only 83% (fullscreen) and 55% (windowed) of flipped frames were captured.
Capture tracks framebuffer creation, not flips. See `realtime-progress.md`.

### Capture hook sleeps in atomic context; unloading froze the machine

`handler_drm_framebuffer_init` takes `capture_mutex`, and calls `vmalloc` and
`vfree`, from a kprobe pre-handler that runs with preemption disabled. On
2026-09-28, `rmmod drm_fb_pixel_extractor` on the live desktop froze the
display and needed a hard reboot; the cause was never logged.

**Status: fixed and verified 2026-09-29.** The copy moved out of the
handler onto a workqueue. With the fixed module, `rmmod` unloads cleanly and
the display runs at 58 flips/s. The fix matters because the mitigation stays
in the paper and the artifact as the comparison for `flip_gate`. That the
sleeping handler caused the freeze is supported, not proven. Details are in
`fb-extractor-unload-freeze.md`.

## Real-time behaviour

**Work resumed 2026-09-26.** Current measurements, the flip-gate design and
the open decisions are in `realtime-progress.md`. Where the items below
disagree with it, that file is newer.

### Detection latency (~90 ms)

Deferred deliberately as a separate contribution. Roughly 59 ms of the 90 ms
is interface overhead rather than physics: ~49 ms waiting for userspace to
poll and ~10 ms copying 8.3 MB from `/proc`. Replacing the pull-based read
with something mmap-backed or push-based removes most of it. The capture hook
itself does not need to move. See `prism-port-notes.md`.

### True scanout-to-verdict latency is unmeasured

The figures start from framebuffer creation, which precedes scanout, so they
are an **upper bound** on the real delay. Measuring the actual value needs a
hook on the page flip carried through to the verdict.

## Prevention

### fb_id substitution

Refusing a page flip is measured not to prevent display - Present falls back
to copying. **Substitution is a different matter and remains untested:**
rewriting `fb_id` so the flip points at a safe buffer makes the flip
*succeed*, so Present never falls back.

Deliberately left open for a later iteration. Known caveats: substituting the
previous buffer breaks the compositor's buffer ownership; substituting a
module-owned buffer avoids that but displays our content and needs a DRM
framebuffer created from kernel context. Neither addresses the deeper issue,
which is decision latency rather than actuation.

### Localized overlay over the flashing region

**The author's idea, 2026-09-29.** Cover only the area that is flashing, not
the whole screen.

**Locating it needs no change to the proved code.** A pixel was counted as a
transition this frame exactly when its direction state changed: before the
shift, (isInc, isDec) in `f[1]` differs from `f[0]`. Diffing the two frames'
state gives the pixels that flashed. Accumulated over the one-second window,
that gives the flashing region, as bounding boxes or connected regions; the
region may be several separate areas. Nothing inside `calcLumColor` or
`checkLumColThresh` is touched.

**The overlay and the throttle can coexist.** The earlier limitation was
only that an overlay cannot appear *while* the gate holds a frame. It is an
X window, so it reaches the screen through a page flip, and Xorg is paused
inside the held one. It therefore appears a few frames late, with the
throttle keeping those frames safe. The fullscreen overlay was dropped
because it added no safety over the throttle and was less usable
(`realtime-progress.md`).

A **localized** overlay changes that trade:

- Once the flashing area is covered, the composited frames have no
  transitions there, so the throttle stops pausing the screen.
- The rest of the screen then runs at full rate. Under the throttle alone,
  every transition pauses the *whole* screen.
- Safety is not given up. Frames showing the overlay still pass through the
  gate, so a misplaced or late overlay is still caught by the throttle.

Problems to work out:

- **The region moves.** Scrolling, or a moved or resized window, means the
  overlay must track it, and each move is a few frames late.
- **Blindness under the overlay.** Once it is covered, the detector cannot
  see whether the flashing has stopped. That is the same problem as the
  mitigation's re-evaluation loop. The difference is that uncovering to
  re-check is bounded by the throttle, not exposed at full rate.
- **Area threshold.** The criterion counts total flashing area against
  `minSafe`. A region that is partly covered may drop below it while still
  flashing, which is acceptable because the uncovered remainder is then
  under the threshold by definition. The accumulation window also needs
  care.
- **X11 only,** like `overlay_guard`. Wayland would need a compositor-side
  mask.

### Wayland

Mutter is the KMS client there, using atomic commits with no Present layer
and therefore no copy fallback, so refusal might actually work. Untested.
Note `overlay_guard` is X11-only (`XOpenDisplay`, `XGrabKey`), so a Wayland
experiment is prevention-only.

## Performance

### Software savings in the gate detector: measured, deferred

Logged 2026-09-29 for when the milliseconds matter. The gate currently holds
each frame ~15 ms at full CPU speed. In `powersave`, about a quarter of
frames take ~37 ms, because the CPU clock drops between frames.

Benchmark: 1080p, frames paced at 60 Hz, `powersave`, worst-case content
(every pixel changes). Every variant's per-frame counts were checked against
the unmodified loop.

| Change | Saves (p50) | Results | Touches the loop copied from `combined_prism.cpp`? |
| --- | --- | --- | --- |
| fuse `convertBGR0toBGR` + `convertTo` into one parallel pass | ~2-2.5 ms (4.4 to ~2 ms) | identical by construction | no (`gateLoop`) |
| reuse the frame buffers instead of `f[1] = Frame(rows, cols)` (~40 MB allocated and zeroed per frame); reset only the two counters | ~1.5-2 ms | identical, 299 frames | yes |
| persistent worker threads instead of 2 x `NTHREADS` `pthread_create` per frame | ~0 | identical | yes |
| `NTHREADS` = core count (6) instead of 24 | ~0.5 ms | identical: row partitions, integer sums | `combined_prism.cpp`; listed as proof-carrying in `prism-port-notes.md` |
| `-march=native` (AVX2), `-ffp-contract=off` | ~0 | identical | build flags only |

Together, roughly 17 to 13 ms per frame (p50). The slow tail in `powersave`
(p95 ~26-28 ms) stays in every variant: what remains, ~11 ms, is the
per-pixel work in `calcLumColor` and `checkLumColThresh`, which scales with
clock speed.

If the buffer reuse is taken, `check_core_copy.sh` would verify only the
proof-carrying event block verbatim, and `make -C flip_gate/test equiv`
would carry the identical-behaviour guarantee for the rest.

### Algorithmic optimization: skip unchanged pixels

**The author's direction, 2026-09-29.** The implementation may differ from
PRISM's code as long as it still corresponds to the proved property. The
author will supply the proof to work from. This is the only lever on the
~11 ms per-pixel core, and it does not depend on CPU speed.

The argument to formalise: for a pixel whose input bytes are identical in
frames N-1 and N, the core's result for that pixel is fixed without
computing it.

- `calcLumColor` is deterministic, so I, Rr and S equal the previous frame's.
- In `checkLumColThresh`, |I1 - I2| = 0 < 0.1, so it is not a harmful
  luminance change. The HDR branch gives 0 / (I1 + I2) = 0, or NaN when both
  are 0, and both compare false.
- dx = dy = 0 gives 0 > 0.04, false, so it is not a harmful red change.
- So both branches take their "else": the direction state is copied from
  N-1 and the count contribution is 0.

An unchanged pixel therefore contributes nothing to the counts, and its
state carries over, which is exactly what skipping it would do.

Open questions:

- **Granularity.** Pixels, rows, or tiles; X tiles are 128 x 8 pixels and
  one page.
- **Cost of finding changes.** Compare against the previous frame's bytes
  (~1 ms for 8 MB), or use damage information. The legacy page flip carries
  none; atomic commits can carry `FB_DAMAGE_CLIPS`.
- **Carrying the state.** Skipped pixels' state must match what full
  processing would have left. With double-buffered `Frame`s that means
  copying from `f[0]`, or keeping state in place.
- **It does not help the worst case.** A fullscreen flashing video changes
  every pixel every frame. The gain is on partial updates (windowed video,
  desktop use), so the budget for the worst case is unchanged.
- **Other ideas in the same vein:** early exit once the area threshold is
  crossed; checking directly on the X-tiled layout, skipping the copy.

## User-adjustable settings

**Requested by the author, 2026-09-29.** Users should be able to choose some
of the parameters themselves. That may eventually need a proper interface
(settings tool or UI), rather than module parameters and command-line flags.

Motivation: at the default 200 ms spacing, the throttled flashing still feels
noticeable to the author. It is acceptable, but a more sensitive user would
want it slower.

Candidates, and where they live today:

| Setting | Today | Notes |
| --- | --- | --- |
| throttle mode (`spacing` / `window`) | `flip_gate` module parameter, root only | |
| transition spacing | `spacing_ms`, clamped to 170-250 ms | The 170 ms floor is what the six-per-second guarantee needs. The 250 ms ceiling is only a hold cap, so a slower setting means raising the cap (a hold of up to ~1 s is already allowed in `window` mode). |
| verdict deadline | `deadline_ms`, default 40, max 100 | trade-off: pauses vs. unverified frames |
| screen size, viewing distance, HDR | detector flags `-size`, `-d`, `-HDR` | set the minimum flash area |
| keeping the CPU fast | not implemented (open decision in `realtime-progress.md`) | energy vs. smoothness |
| mitigation dials (`--min-engaged-ms`, `--cooldown-ms`, `--gray`, ...) | `overlay_guard` flags | see below |

Things to settle before building an interface:

- **Permissions.** Module parameters need root. `flip_gate` already lets one
  user open its device (`owner_uid`), and the same pattern could carry
  settings.
- **Limits.** Anything that weakens the guarantee (spacing under 170 ms, say)
  must stay impossible whatever the interface allows.
- **Persistence** across reboots.

## Mitigation tuning

### --min-engaged-ms is a safe default, not a tuned one

At 3000 ms the viewer sees roughly **500 ms of full-rate content every
~3.5 s**, about a 14% duty cycle, because there is no way to tell whether
content is still harmful without letting some through. Raising it lowers
exposure at the cost of responding more slowly when the flashing genuinely
stops. Nobody has decided what the right trade is.

### The re-evaluation loop has only been tested on strong flashing

Measured healthy at 22 engagements across one sustained episode. But strong
flashing produces a transition on most frame pairs, so the 500 ms window is
ample. **Borderline content - flashing just over the threshold - has less
margin and is untested**, and that is exactly where a silent failure would
hide: the supervisor would conclude the episode ended and stop throttling
while the content was still harmful.

*Symptom to watch for:* the throttle releasing permanently while content
still visibly flashes. See `flip-interception-scope.md`.
