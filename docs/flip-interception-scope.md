# Scope: intercepting the page flip

Scoping for replacing `framerate_freeze`'s observation-only kprobe with a
real interception point, so the module can hold or refuse a page flip.

Target kernel 5.15.0-139-generic, Xorg with the `modesetting` driver,
GNOME Shell (Mutter) compositing on X11.

## Why not patch the ioctl table

The original plan was to overwrite the `DRM_IOCTL_MODE_PAGEFLIP` entry in
DRM's `drm_ioctls[]`. Checked on this machine:

- `drm_ioctls` is symbol type `r`, so it lives in `.rodata`
- `CONFIG_STRICT_KERNEL_RWX=y`

Writing to it means disabling write protection, which is fragile and gets
more so with each kernel release. Rejected.

## Mechanism: ftrace with IPMODIFY

The supported way to redirect a kernel function is an ftrace ops with
`FTRACE_OPS_FL_IPMODIFY`, which is the same machinery livepatch uses.
Verified present here:

| Requirement | Status |
| --- | --- |
| `CONFIG_DYNAMIC_FTRACE` | y |
| `CONFIG_DYNAMIC_FTRACE_WITH_REGS` | y |
| `CONFIG_HAVE_DYNAMIC_FTRACE_WITH_REGS` | y |
| `CONFIG_LIVEPATCH` | y |
| `register_ftrace_function` | EXPORT_SYMBOL_GPL |
| `unregister_ftrace_function` | EXPORT_SYMBOL_GPL |
| `ftrace_set_filter_ip` | EXPORT_SYMBOL_GPL |
| Secure Boot | disabled |
| kernel lockdown | `[none]` |

The module is already `MODULE_LICENSE("GPL")`, so the GPL-only exports are
usable.

### Resolving the address

`drm_mode_page_flip_ioctl` is symbol type `t` - static, not linkable from a
module - and `kallsyms_lookup_name` is not exported on 5.15.

No hack needed: `register_kprobe()` resolves `.symbol_name` through kallsyms
internally and fills in `kp.addr`. Register, read the address, unregister.
The module already registers exactly this kprobe, so the address is
available today.

### Flow

    compositor: drmModePageFlip()
      -> ioctl
        -> drm_ioctl()  copies the argument into kernel memory
          -> [ftrace hook fires on drm_mode_page_flip_ioctl]
               callback, must not sleep:
                 allow -> return without touching regs->ip
                 veto  -> regs->ip = flip_override
          -> flip_override(dev, data, file_priv)
               runs in the caller's normal process context:
                 - may sleep, so a genuine hold is possible
                 - returns -EBUSY to refuse the flip

The important property: **"allow" requires doing nothing.** Leave `regs->ip`
alone and the original function runs as usual. That removes the hardest part
of function hooking, which is trampolining back into a function you have
overwritten. There is no trampoline here.

### Why -EBUSY

`drm_mode_page_flip_ioctl` already returns `-EBUSY` when a flip is pending,
so every compositor must already handle it. Refusing with an error the
caller has never seen would be far riskier.

## Work breakdown

| # | Item | Size |
| --- | --- | --- |
| 1 | Resolve address, register/unregister ftrace ops, load-time capability check | ~80 lines, half a day |
| 2 | `flip_override` stub plus arm/disarm policy behind the existing sysfs | ~40 lines, half a day |
| 3 | Safety caps: max consecutive vetoes, wall-clock limit, auto-disarm watchdog | ~40 lines, half a day |
| 4 | Wire to `overlay_guard`: write sysfs on risk, reuse the snooze lifecycle | ~10 lines userspace, a couple of hours |
| 5 | Testing on a recoverable setup before touching the main desktop | 1-2 days |

Roughly a week including testing, assuming no surprises in how Mutter reacts.

## Risks

1. **Desktop lockup.** Vetoing every flip freezes the UI, and the user cannot
   interact to stop it. This is the serious one. Mitigations: a hard cap on
   consecutive vetoes, a wall-clock limit, a watchdog that disarms
   unconditionally, and never arming by default at module load. Test over
   SSH or in a VM before running it on the working desktop.
2. **Mutter's reaction to sustained -EBUSY is unknown.** It must handle an
   occasional one; a long run of them is untested. This is the largest
   unknown and it is cheap to answer - see below.
3. **Recursion.** Our callback and stub must be `notrace`, with the standard
   ftrace recursion guard, or tracing our own code will deadlock.
4. **Unload while a veto is in flight.** Unregister the ops and let ftrace
   synchronise before the module text can be freed.
5. **Traceability of the exact symbol** could not be confirmed here, since
   `available_filter_functions` needs root. `ftrace_set_filter_ip` returns an
   error if the target is not traceable, so detect this at load time and
   refuse to load rather than half-arming.
6. **Kernel coupling.** The `ftrace_regs` API has shifted across versions.
   Pinned to 5.15, which is this project's requirement anyway.

## Results

All three mechanisms were built and measured on this machine. Xorg with the
`modesetting` driver, glamor, Present and DRI3; GNOME Shell compositing as an
X client. Xorg is DRM master, so Xorg issues the flips, not Mutter.

### Veto: does not work

Return `-EBUSY` from the flip without delay.

**102 consecutive page flips refused over 3 seconds. The screen kept
updating normally.** Xorg logged one warning per refusal:

    (WW) modeset(0): Present-flip:   queue flip during flip on CRTC 0 failed: Device or resource busy
    (WW) modeset(0): Present-unflip: queue flip during flip on CRTC 0 failed: Device or resource busy

The Present extension falls back to **copying** the buffer into the scanout
framebuffer when a flip is unavailable. That copy is a GPU blit, not an
ioctl, so there is nothing to intercept. The content is displayed regardless.

**Kernel-level prevention by refusing page flips is therefore structurally
impossible on Xorg + Present + modesetting.** This is a property of X11's
presentation layer, not a defect in the interception: Present exists
precisely so clients do not depend on flips being available.

Secondary finding: Xorg absorbed 102 consecutive refusals with nothing worse
than log warnings. No crash, no stall, no lost session. The ftrace
interception mechanism itself is sound and safe.

### Hold then refuse: works, but visibly and noisily

Sleep in the override, then return `-EBUSY`.

This does suppress display, for a different reason than veto: while the
override sleeps, Xorg is blocked inside the ioctl and cannot reach the copy
fallback either. Measured at 200 ms per flip: **~50 flips over 12 s, about
4.2 fps.**

Two problems. Because the flip ultimately fails, Present tears down flip mode
and reverts to copying - a single mode change that is visible as a flick at
the start of each episode (7 `Present-unflip` events across the test runs).
And every held flip logs a warning; 177 accumulated during testing.

### Hold then allow: the mechanism that works

Sleep in the override, then call the original so the flip completes.

Measured: **13 flips held over 3 s, 13 completed, 0 refused, ~4.3 fps, zero
new Xorg warnings, zero unflips, no flick.** The video slowed smoothly and
input stayed responsive throughout - the user paused playback mid-throttle.

Present never leaves flip mode because the flips succeed, just later. This is
not prevention; it is a **frame-rate throttle**, and the parameter is derived
rather than tuned:

- the detection criterion is harmful above 6 transitions per second
- presentation at F fps yields at most F frame pairs per second
- therefore F <= 6, so the hold must be **>= 167 ms per flip**

200 ms was measured at 4.3 fps, comfortably under. Any content is forced
below the threshold by construction, whatever it is doing.

### Calling the original safely

Completing the flip means calling the hooked function from inside the
replacement, which re-enters the hook. A passthrough marker keyed on the
calling task suppresses the redirect for exactly that nested call; the claim
fails closed, so no free slot means refusing rather than calling. Getting
this wrong is an infinite recursion in the page-flip path.

Measured over the throttle runs: **13 completions, 0 `noslot`** - the nested
call worked every time without once recursing.

## The oscillation hazard

Throttling suppresses the signal that justifies it. At ~4.3 fps the detector
can observe at most ~4.3 transitions per second, which is **below its own
threshold**, so risk reports stop whether or not the content is still
harmful.

A supervisor that reads that silence as "the flashing ended" will release the
throttle, see full rate, re-detect, and re-throttle. The resulting
oscillation between ~4 fps and ~34 fps presentation **is itself a luminance
pattern**, so the mitigation would become a hazard.

The fix in `overlay_guard`:

- the episode timer does not run while the throttle is engaged
- the throttle holds for a minimum duration before releasing, which bounds
  toggling to roughly 0.3 Hz - two orders of magnitude below the 3-60 Hz band
  that matters
- after releasing, a short window at full rate lets the detector re-evaluate

The cost is explicit: roughly 500 ms of full-rate content every ~3.5 s while
an episode persists. You cannot tell whether content is still harmful without
letting some of it through.

## What this gives, and what it does not

- A working **kernel-level mitigation** that keeps content visible, keeps
  input responsive, produces no visual artefact, and has a parameter derived
  from the standard.
- It is **throttling, not prevention.** Harmful frames still reach the eye,
  at a rate below the harmful threshold. Combined with the ~90 ms detection
  latency, the first flashes are seen regardless.
- It is **X11-specific**, resting on Xorg's flip call being synchronous and
  blockable.
- Prevention would need a different interception point. Wayland is untested:
  there Mutter is the KMS client doing atomic commits, with no Present layer
  and so no copy fallback, which may make refusal effective. The compositor
  is the other candidate, at the cost of not being a kernel contribution.

## Using it: the mitigation supervisor

`overlay_userspace/overlay_guard` drives both mitigations. It reads the
detector's stdout, passes every line through unchanged, and watches for the
risk marker.

    ./overlay_guard --mitigation overlay|throttle|both -- <detector> [args]

### Modes

| Mode | Effect |
| --- | --- |
| `overlay` (default) | full-screen grey cover; instant, blocks everything |
| `throttle` | drives `flip_intercept`; content stays visible at ~4 fps |
| `both` | overlay covers immediately, throttle holds the rate underneath |

`overlay` is the default so behaviour is unchanged unless asked for.
`throttle` never opens a display, so it needs no X connection at all - which
also means it does not need `DISPLAY` or `XAUTHORITY` passed to it.

### Dismissal is layered

Escape is grabbed from the X server while the overlay is displayed, so it
works whichever window has focus. A terminal Ctrl-C only arrives when the
terminal itself has focus, which it will not when a video player is in
front; that was a real failure, not a hypothetical one.

With both layers active, Escape is progressive:

1. first press clears the **overlay**. The throttle keeps holding the
   presentation rate below the harmful threshold, so the screen is usable
   and still safe - enough to close the offending content.
2. second press releases the **throttle**.

Each layer carries its own snooze, so dismissing one does not silence the
other. Ctrl-C quits outright.

### Dials

| Option | Default | Meaning |
| --- | --- | --- |
| `--throttle-ms` | 200 | hold per flip; >=167 caps presentation at 6 fps |
| `--min-engaged-ms` | 3000 | minimum throttle duration; bounds toggling |
| `--cooldown-ms` | 10000 | snooze after a dismissal |
| `--gray` | 128 | overlay fill, 0-255 |
| `--hold-ms` | 1000 | quiet period counting as an episode ending |

### Why the module can be armed without root

`flip_intercept` takes `owner_uid` at load, which chowns `arm` and `disarm`
to that user. Loaded with `owner_uid=$(id -u)`, the supervisor runs
unprivileged.

The alternative is `sudo` plus passing `DISPLAY` and `XAUTHORITY` through,
because sudo resets the environment. That would mean running an X client
that grabs the keyboard as root, and would silently change `$HOME` to
`/root`. Letting one user throttle their own display is the smaller risk,
and the watchdog bounds it either way. The default remains root-only, so
nothing becomes more permissive by accident; `insmod` already requires root,
so only root can grant it.

## The re-evaluation loop: measured, and healthy

The re-evaluation window has a floor set by the detector's own criterion,
and it has not been measured.

When the throttle releases, the detector's one-second window is nearly
empty: throttled frames produced almost no transitions. It then has
`REEVAL_MS` (500 ms) at full rate to accumulate the **>6 transitions** its
criterion requires. At ~34 fps that is about 17 frame pairs available, so it
needs a transition on roughly 40% of them.

If it cannot, the supervisor concludes the episode ended and **stops
throttling while the content is still harmful** - a false negative created
by the mitigation itself, and more serious than any comfort concern.

**Measured: 22 engagements over one sustained episode.** The throttle kept
re-engaging for as long as the content flashed; it never concluded the
episode had ended prematurely. Re-detection inside the 500 ms window is
reliable for this content.

A consistency check on the cycle timing: 22 engagements at a minimum cycle
of `min-engaged` plus `REEVAL_MS`, about 3.5 s, implies at least ~77 s of
flashing, which matches the observed run. The loop is running at the
designed period rather than thrashing.

The caveat is that this is one measurement on one piece of content. Strong
flashing produces a transition on most frame pairs, so 500 ms at full rate
is ample. Borderline content - flashing just over the threshold - has less
margin, and has not been tested. If the throttle is ever seen releasing
permanently while content still flashes, this is the first thing to check.

Related, and also unmeasured: the duty cycle. With the current defaults the
viewer sees roughly 500 ms of full-rate content every ~3.5 s, about 14% of
the time, because there is no way to tell whether content is still harmful
without letting some of it through. Raising `--min-engaged-ms` lowers that
at the cost of responding more slowly when the flashing genuinely stops.

## Removed after measurement

The veto and hold-then-refuse paths, and the earlier `simple_freeze`
prototype, were deleted once the above was recorded. They are in the history
if the experiments need repeating.

`simple_freeze` additionally called `msleep()` from a kprobe pre-handler,
which is scheduling while atomic. Under Wayland its kprobe never fired, which
masked the bug; on X11 the legacy path is live, so triggering it would likely
have hung the machine.
