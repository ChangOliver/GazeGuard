# Bug: unloading drm_fb_pixel_extractor froze the machine

**Status: fixed, verified 2026-09-29** (option 1 below). It is needed
because the mitigation stays in the paper and the artifact, as the comparison
for `flip_gate`. The mitigation's detector reads `/proc/drm_fb_raw`, so every
mitigation mode depends on this module.

Verified by the author on the desktop (kernel 5.15.0-191), with the fixed
module v2.2 and `flip_intercept` loaded:

- capture works: `/proc/drm_fb_pixels` reports pixel data, and a frame
  written out with `ffmpeg` from `/proc/drm_fb_raw` shows the screen
  correctly
- the display is no longer slowed: the 60 fps test clip, fullscreen in
  `ffplay`, flipped at **58/s**, against ~32/s with the old module and
  ~55/s with no capture module loaded
- `overlay_guard --mitigation both` still works on flashing content
- **`rmmod drm_fb_pixel_extractor` unloaded cleanly** on the live desktop,
  the operation that froze the machine before

This supports hypothesis 1 below (the handler sleeping in atomic context),
but does not prove it: the freeze was only seen once, and was never
reproduced with the old module under a captured console.

## The fix

`fb_extractor/kernel.c`, module version 2.2. The hook point and the `/proc`
interface are unchanged, so the mitigation still captures at framebuffer
*creation* (unlike `flip_gate`, which captures at the flip), and
`epilepsy_monitor` and `overlay_guard` need no change.

- **The kprobe handler no longer sleeps.** It snapshots the framebuffer's
  geometry, takes a reference on the GEM object (`kref_get`, which is safe
  there) and queues the copy. The only other things it does are
  `pr_info`/`pr_debug` and `queue_work`, both safe with preemption disabled.
- **The copy runs on an ordered workqueue, in process context.** Taking
  `capture_mutex`, `vmalloc` and walking the page cache are all legal
  there. Up to 4 captures can be queued; beyond that, framebuffers are
  dropped and a rate-limited warning is printed.
- **Unload order:** proc files, `unregister_kprobe` (after which no handler
  can run), then `destroy_workqueue`, which lets queued captures finish and
  drop their GEM references, then free the buffers.
- **It waits for rendering.** The worker waits up to 50 ms for the buffer's
  write fence before copying, as the display does before scanning it out.
  The old handler could copy a frame the GPU was still drawing.
- **It flushes CPU caches** on each page before reading it, so no stale
  lines are read.
- **X-tiled buffers are detiled one 512-byte row per `memcpy`**, straight from
  the pages, instead of byte by byte through a raw copy. In a userspace test
  of both functions taken from `kernel.c`, the output is byte-identical for
  1920x1080, 1280x720, 1366x768, 3840x1080 and 640x480, and about 4x faster
  (`make -C fb_extractor/test detile`).
- **The pixel buffer is reused** across captures, and reallocated only if a
  larger one is needed.
- **Log messages are unchanged in wording.** "Allocated raw buffer for
  detiling" no longer appears for X-tiled buffers, because no raw buffer is
  allocated.

Fixed in passing: at heights that are not a multiple of 8 (e.g. 1600x900),
the old byte-by-byte detile bounds-checked against the linear size and left
the last partial tile row partly **black**. The new copy returns the real
pixels there. 1080-line displays were not affected.

Not changed: the Y/Yf-tiled path, the DMA-buf path, the torn-read issue
(`open-items.md`), and the `pitch % 512` tiling guess.

### Consequences for earlier measurements

The throughput and latency figures for the capture path in
`prism-port-notes.md` and `realtime-progress.md` describe the **old** module:
~30 Hz self-throttling, a ~20 ms stall per framebuffer, and a verdict ~90 ms
behind display. With the copy off Xorg's path, the display should run at its
normal rate, and the "Intercepted" to "Successfully captured" time in
`kern.log` now measures capture delay (queueing, render wait and copy)
rather than a stall on Xorg. Re-measured 2026-09-29: the verdict is now ~24-26 ms
after framebuffer creation, against ~65 ms before. See "Mitigation latency
with the fixed capture module" in `realtime-progress.md`.

## What happened

2026-09-28, kernel 5.15.0-139, Xorg with `modesetting`, GNOME Shell on X11.

- Loaded at the time: `drm_fb_pixel_extractor` and `flip_intercept` (new
  build, loaded ~8.5 minutes earlier, **not armed**). `epilepsy_monitor` and
  `overlay_guard` were not running.
- Just before, two `ffplay` runs of a 60 fps test clip, fullscreen and
  windowed, were measured.
- `sudo rmmod drm_fb_pixel_extractor` froze the display. The machine needed a
  hard reboot, which came up on 5.15.0-191.

## Evidence

From `journalctl -b -2` (the boot that froze):

- The kernel log shows ordinary captures, every 20-50 ms, right up to the end
  (last line at monotonic 1489362.28 s). There is no warning, oops or
  "scheduling while atomic".
- The module's first exit message, `DRM Framebuffer Pixel Extractor
  unloading`, is **not** in the log.
- **Even the `sudo` audit line for the `rmmod` is missing.** The loggers run
  as separate processes, so this points to the whole kernel stalling, not
  just Xorg or the display.

Nothing recorded explains the freeze. Printk output was probably still in the
kernel buffer when the machine stopped, and never reached disk.

## Why this module is suspect

`handler_drm_framebuffer_init` (`fb_extractor/kernel.c`) is a kprobe
pre-handler, so it runs with preemption disabled, where nothing may sleep.
Per capture it:

- takes `capture_mutex` (`mutex_lock` may sleep)
- `vfree`s the old buffer and `vmalloc`s two new 8 MB buffers (both may sleep)
- walks the GEM object's pages with `find_get_page` / `kmap_atomic`
- detiles byte by byte, 18-38 ms
- prints ~9 `pr_info` lines

In total it holds Xorg for p50 ~20 ms and max ~66 ms per framebuffer
(`realtime-progress.md`). None of the may-sleep calls usually need to sleep,
so the module appears to work. Occasional 45 ms captures would fit it
sometimes blocking where it is not allowed to, but that is not proven.

## Hypotheses

1. **Unregistering the kprobe while a capture is in progress (leading).**
   Removal patches `drm_framebuffer_init` back and waits for every CPU to leave
   the handler. Xorg is inside the handler more than half the time at 30
   captures/s. If that capture is blocked in one of the forbidden sleeps, the
   wait-for-handlers step can stall, and the stall can take the whole kernel
   with it.
2. **An interaction with `flip_intercept`.** Both modules patch kernel code
   through ftrace. They patch different functions, so this is unlikely, but
   `flip_intercept` was loaded during the freeze and never at any earlier
   unload. It cannot be ruled out.
3. **Something in the exit path itself.** The order is `proc_remove` ×2,
   `unregister_kprobe`, then `vfree` of the ring under `capture_mutex`. No
   problem is visible on reading, but the missing first exit message means
   the hang could be at or before `proc_remove`.

## How to find the real cause

Do this in the VM, not the working desktop (see `VM-version/`).

- Send the kernel console somewhere that survives a hang: a serial console
  (`console=ttyS0`, captured by the host) or `netconsole` to another machine.
- Boot a debug kernel with `CONFIG_DEBUG_ATOMIC_SLEEP`, `CONFIG_PROVE_LOCKING`
  and the soft/hard lockup detectors. The first alone should flag the
  may-sleep calls in the handler, if they are the cause, at the first capture
  rather than at unload.
- Reproduce with and without `flip_intercept` loaded, which splits hypothesis
  2 from 1, and with and without playback during the `rmmod`.

## Fix options (option 1 implemented)

1. **Repair the extractor in place.** Keep the `/proc` interface so
   `epilepsy_monitor` and `overlay_guard` need no change.
   - The handler only takes a reference on the framebuffer
     (`drm_framebuffer_get`) and queues work.
   - The copy runs in a workqueue, in process context. There it can sleep
     legally and wait for render fences.
   - Buffers are allocated once at load, not per frame.
   - Detiling copies 512-byte rows (~1 ms instead of 18 ms).
   - Unload flushes the workqueue before freeing anything.

   This also removes the self-throttling to ~30 Hz.
2. **Take frames from the flip, as `flip_gate` does.** This captures every
   flipped frame; the current hook misses 17-45%.

   The catch: `flip_gate` and `flip_intercept` both redirect
   `drm_mode_page_flip_ioctl` with IPMODIFY, and only one module may do that,
   so the throttle mitigation cannot run beside `flip_gate` as it stands.
   Mitigation would need an **observe-only** hook on the flip (an ftrace
   callback without IPMODIFY, which may coexist with `flip_intercept`). The
   copy would have to be deferred to a workqueue, as in option 1, since that
   callback cannot sleep either.

Option 1 fixes the bug with no change to the mitigation interface. Option 2
also closes the missed-frames gap. Both need the same deferred-copy
structure, so doing 1 first does not waste work.

## Related, in the same module

These are not the freeze, but a fix should address them:

- the capture reads the buffer at framebuffer creation, before rendering is
  guaranteed finished, and without flushing CPU caches
- torn reads across `read()` calls (`open-items.md`)
- `capture->fb` is stored without a reference; it is only printed, never
  dereferenced
