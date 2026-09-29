# RTAS submission plan

Target: RTAS (real-time systems). **Deadline: 2026-11-05.** Written
2026-09-29, about five weeks out.

This file is about the paper: what to claim, what to prove, what to measure,
and in what order. The engineering record is in `realtime-progress.md` and
`open-items.md`.

## Scope

The prototype and its measurements are enough to carry the paper without the
algorithmic optimization (skipping unchanged pixels). That stays future work,
as does the localized overlay, unless time remains.

**PRISM's proofs are not this paper's contribution.** PRISM proves the
*detection*: whether a frame pair contains a harmful transition, and what
`respects_flash_rate` means. This paper cites those definitions and proves new
results about *enforcement*: how the gate schedules frames so the stream that
actually reaches the screen satisfies the property.

## Contributions, as an RTAS reviewer would read them

1. **Verification before display, under a hard deadline.** Every frame is
   checked before scanout, within one refresh period, using an in-kernel
   hold-then-release of the page flip (ftrace IPMODIFY on
   `drm_mode_page_flip_ioctl`).
2. **A guarantee enforced by construction.** The displayed stream never
   exceeds six transitions in any one-second window, even with display-timing
   jitter. It holds from the first transition, not after a reaction delay.
3. **Safe degradation on deadline misses.** A late or failed check counts as a
   transition. A miss costs a pause, never a flash.
4. **A live system that meets the verified detector's assumptions.** See
   theorem 4.
5. **Measured against the reactive design.** The gate's verdict is ~15 ms
   *before* display and it acts from the first transition. The mitigation's
   verdict is ~25 ms *after* framebuffer creation, and it reacts after seven
   transitions.

## Theoretical guarantees (this paper's own)

Assumptions, to be stated explicitly:

- **Complete mediation.** Every display update passes through the gated page
  flip. On X11, Present's copy fallback would bypass it. It was not observed
  with the players tested; see "Not yet measured" in `realtime-progress.md`.
- **Bounded display delay.** A released frame appears within one refresh
  period.
- **Detection.** The transition predicate is PRISM's (cited).

Results:

1. **Safety.** For any content, the displayed stream has at most six
   transitions in any one-second window. This holds in both modes, spacing
   (>= 170 ms) and window (six per 1 s + one refresh). Frames with late,
   failed or missing verdicts are included, because they count as
   transitions.
2. **Safety is independent of timing.** A deadline miss can only add a
   conservative pause. Safety therefore holds with no bound on the detector's
   execution time; timing affects only smoothness. This is the key framing:
   the `powersave` slow case becomes a performance matter, and worst-case
   timing needs analysing only for performance.
3. **Bounded delay, no freezing.** A frame without a transition is delayed at
   most the verdict deadline (40 ms). A transition frame is delayed at most
   deadline + spacing, and never beyond the 1.1 s cap. The screen cannot
   freeze indefinitely.
4. **The dense-stream precondition holds on the displayed stream.** PRISM's
   frequency proof (`flash_frequency.v`) assumes one observation per adjacent
   frame pair. The gate never drops or reorders a displayed frame, and checks
   each against the one before it on screen, so the precondition holds by
   construction. The old mitigation measurably violated it: it never captured
   17-45% of flipped frames.
5. **Reactive detection cannot enforce the property.** Any post-display
   detector with delay L needs seven observed transitions before it can react.
   At flash frequency f, the viewer has seen at least 7 + ceil(L * f)
   transitions by then. So enforcement must happen before display. This
   justifies the architecture and frames the comparison with the mitigation.
6. **Optional: window mode is optimal.** Among delay-only policies, it admits
   the most transitions. Spacing gives some of that up to bound the displayed
   flash rate at <= 2.5 Hz, far from the 15-20 Hz band of peak sensitivity.
   This gives a principled basis for choosing between the modes.

**Mechanization.** Results 1-4 are small enough to mechanise in Rocq, on top
of PRISM's definitions (imported and cited, not re-claimed), within the
deadline. That draws a clear line between PRISM's proofs and this paper's.
Until then, `make -C flip_gate/test pace` is the empirical check of 1.

## Evaluation plan

1. **Worst-case timing, not just percentiles.** Report:
   - the maximum hold, the deadline-miss rate, and what a miss costs
   - the dependence on CPU frequency (`powersave` vs `performance`)
   - the bounds from theorem 3, next to the observed maxima
2. **What actually reaches the screen.** All current timestamps are
   software-side: when the flip is released.
   - Cheap: record the kernel's flip-completion (vblank) timestamps, to
     validate the bounded-display-delay assumption.
   - Stronger, if available: a photodiode or high-speed camera on the screen,
     showing that displayed flashes stay <= 3 per second.
3. **A structured flash suite.** Use `Dataset_Generation/` videos at known
   frequencies (e.g. 3-30 Hz), areas (below, at and above `minSafe`) and
   colours (luminance and red). For each, measure detection correctness and
   displayed transitions per second, for both throttle modes.
4. **The mitigation baseline on the same content,** with the fixed capture
   module (v2.2): exposure before it reacts, and the delay to react.
5. **Overhead on normal use.** Frame rate, pause lengths, input delay, CPU
   utilisation and energy (RAPL), for browsing, video and a game, with and
   without the gate.
6. **The CPU-speed decision.** The energy of each option, one choice, and the
   justification.

## User-adjustable settings: minimal version only

A day or two of work, tied to theorem 1:

- raise the spacing cap, so users can choose 500 ms or 1 s
- make the settings writable by the owner user without root, as `owner_uid`
  already does for `/dev/flip_gate`
- a small command-line tool or config file

The kernel keeps the safety floor (spacing >= 170 ms), so **users can only make
the gate stricter**, and theorem 1 holds for every setting a user can reach.
No GUI for this paper. The full list is under "User-adjustable settings" in
`open-items.md`.

## User study: not for RTAS

- **Fit.** RTAS weighs timing, guarantees and overhead. A small study would
  count for little and could draw methodological criticism.
- **Ethics.** Photosensitive participants cannot be exposed to flashing
  content. A usability study with other participants still needs IRB
  approval, which is unlikely within five weeks.
- **Instead,** use objective usability proxies: frame rate, pause lengths,
  input delay and CPU cost.
- **Later,** a proper study fits an accessibility or HCI venue (ASSETS, CHI)
  as a follow-up.

## Limitations to state up front

- X11 only. Wayland, where the compositor is the KMS client and there is no
  copy fallback, is the cleaner path and future work.
- Smoothness depends on CPU clock speed (not safety; see theorem 2).
- Complete mediation assumes no Present copy fallback. This was not observed
  with the players tested, and needs a broader check.
- Budget and resolution. About 15 ms per 1080p frame fits 60 Hz. At 120 Hz
  the budget is 8.3 ms, and 4K has four times the pixels. Either scope the
  paper to 1080p at 60 Hz explicitly, or this is where the pixel-skipping
  work becomes necessary.
- The first frame after the detector attaches, and after a resolution change,
  has no previous frame. The gate counts the first one as a transition; the
  resolution-change case is not handled.

## Deferred (future work)

- skipping unchanged pixels, and other algorithmic optimizations, pending
  the author's proof (`open-items.md`, "Performance")
- the measured software savings (~4 ms per frame), to take up if the
  milliseconds matter
- the localized overlay over the flashing region (`open-items.md`,
  "Prevention"), a usability extension
- a dma-fence version of the gate, so Xorg is not blocked during a hold
- the user study

## Schedule

| Week | Dates | Focus |
| --- | --- | --- |
| 1 | Sep 29 - Oct 5 | write results 1-5; start mechanising 1-4; record vblank timestamps to validate the display-delay assumption |
| 2 | Oct 6 - Oct 12 | evaluation: flash suite, mitigation baseline on the same content, overhead and energy on normal workloads, CPU-policy decision; photodiode or camera if available |
| 3 | Oct 13 - Oct 19 | worst-case timing analysis, deadline-miss rates, minimal settings interface, fill gaps in the results |
| 4-5 | Oct 20 - Nov 5 | writing, figures, artifact packaging (mitigation and gate, with tests); finish the mechanisation |

If time runs short, cut in this order:

1. result 6
2. the photodiode or camera
3. the mechanisation of 3-4 (keep 1-2)

Keep the flash suite, the baseline comparison and the overhead measurements
whatever happens: they are what the evaluation rests on.
