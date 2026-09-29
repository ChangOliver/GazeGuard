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

### Wayland

Mutter is the KMS client there, using atomic commits with no Present layer
and therefore no copy fallback, so refusal might actually work. Untested.
Note `overlay_guard` is X11-only (`XOpenDisplay`, `XGrabKey`), so a Wayland
experiment is prevention-only.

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
