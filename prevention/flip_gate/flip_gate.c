// Holds each page flip until the detector has checked the frame it would
// show, so the verdict exists before scanout rather than ~90 ms after it.
//
// Prevention counterpart to mitigation/framerate_freeze/flip_intercept, which is the
// mitigation and is left untouched. Both redirect drm_mode_page_flip_ioctl
// with ftrace IPMODIFY, and only one IPMODIFY user per function is allowed,
// so load one or the other, never both.
//
// What happens to a checked frame depends on mode (see "throttling" below):
//   spacing  (default) frames with a flash transition go out at least
//            spacing_ms (200) apart; everything else goes out at once
//   window   up to 6 transitions per second go out at once; the 7th is held
//            until the oldest of the 6 is more than a second old
//   observe  every frame goes out as soon as it is checked (measurement only)
// Either throttle keeps the displayed stream at or under 6 transitions in any
// one second, the PRISM criterion, and the screen stays usable because a
// hold is bounded.
//
// Per flip, in the caller's (Xorg's) process context:
//   1. look up the framebuffer being flipped to
//   2. wait for its render fences, so the pixels are final
//   3. detile into a ring slot the detector has mapped, flushing CPU caches
//      first so no stale lines are read
//   4. wake the detector and wait for its verdict, bounded by deadline_ms
//   5. call the original flip
//
// The gate is only live while the detector holds /dev/flip_gate open.
// Closing it (including the detector dying) releases any held flip and turns
// the gate off at once. After bypass_after consecutive missed deadlines the
// gate also turns itself off until the detector reopens the device.
//
//   insmod flip_gate.ko owner_uid=$(id -u) [mode=spacing|window|observe]
//   echo window | sudo tee /sys/module/flip_gate/parameters/mode
//   cat /sys/kernel/flip_gate/status
//   cat /proc/flip_gate_samples

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/ftrace.h>
#include <linux/trace_recursion.h>
#include <linux/kprobes.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/wait.h>
#include <linux/spinlock.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sysfs.h>
#include <linux/kobject.h>
#include <linux/cred.h>
#include <linux/uidgid.h>
#include <linux/dma-resv.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_cache.h>
#include <drm/drm_mode.h>
#include <drm/drm_crtc.h>
#include <drm/drm_modes.h>
#include <drm/drm_vblank.h>

#include "flip_gate_uapi.h"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("GazeGuard");
MODULE_DESCRIPTION("Check each frame before its page flip completes");
MODULE_VERSION("0.5");

#define TARGET_SYMBOL   "drm_mode_page_flip_ioctl"
#define MAX_DEADLINE_MS 100
#define N_SAMPLES       4096
#define X_TILE_W        512     /* bytes */
#define X_TILE_H        8       /* rows; one X tile is exactly one page */

#ifndef I915_FORMAT_MOD_X_TILED
#define I915_FORMAT_MOD_X_TILED fourcc_mod_code(INTEL, 1)
#endif

static unsigned int owner_uid;
module_param(owner_uid, uint, 0444);
MODULE_PARM_DESC(owner_uid, "uid allowed to open /dev/flip_gate (0 = root only)");

static unsigned int deadline_ms = 40;
module_param(deadline_ms, uint, 0644);
MODULE_PARM_DESC(deadline_ms, "longest a flip is held waiting for render + verdict (max 100)");

static unsigned int bypass_after = 30;
module_param(bypass_after, uint, 0644);
MODULE_PARM_DESC(bypass_after, "consecutive missed deadlines before the gate turns itself off");

enum { FG_MODE_OBSERVE, FG_MODE_SPACING, FG_MODE_WINDOW, FG_N_MODES };
static const char *const mode_str[FG_N_MODES] = { "observe", "spacing", "window" };
static int pace_mode = FG_MODE_SPACING;

static int mode_set(const char *val, const struct kernel_param *kp)
{
    int i;

    for (i = 0; i < FG_N_MODES; i++)
        if (sysfs_streq(val, mode_str[i])) {
            WRITE_ONCE(pace_mode, i);
            return 0;
        }
    return -EINVAL;
}

static int mode_get(char *buf, const struct kernel_param *kp)
{
    return sprintf(buf, "%s\n", mode_str[READ_ONCE(pace_mode)]);
}

static const struct kernel_param_ops mode_ops = { .set = mode_set, .get = mode_get };
module_param_cb(mode, &mode_ops, NULL, 0644);
MODULE_PARM_DESC(mode, "spacing (default), window, or observe");

/* Lowest spacing a user can choose. The spacing the guarantee needs depends
 * on the refresh rate (see spacing_floor_ns), and the larger of the two is
 * used. 170 ms is above that floor from 50 Hz up. */
#define MIN_SPACING_MS  170
#define MAX_SPACING_MS  1000    /* larger is only stricter; capped below MAX_PACE_MS */
static unsigned int spacing_ms = 200;
module_param(spacing_ms, uint, 0644);
MODULE_PARM_DESC(spacing_ms, "spacing mode: least gap between transition frames (170-1000)");

/* Floor for the verdict deadline when set through the user settings files.
 * Lower only means more frames count as late, and so more pauses; it cannot
 * weaken the throttle. */
#define MIN_USER_DEADLINE_MS 15

/* ---- passthrough: calling the original from inside the replacement ------
 * Same scheme as flip_intercept: the nested call re-enters our hook, and a
 * marker keyed on the calling task suppresses the redirect for exactly that
 * call. No slot means the call cannot be made safely, so fail closed with
 * -EBUSY, which callers of this ioctl already handle. */
#define MAX_PASSTHRU 8
typedef int (*flip_fn_t)(struct drm_device *, void *, struct drm_file *);
static struct task_struct *passthru[MAX_PASSTHRU];

static int notrace pt_claim(void)
{
    int i;

    for (i = 0; i < MAX_PASSTHRU; i++)
        if (cmpxchg(&passthru[i], NULL, current) == NULL)
            return i;
    return -1;
}

static void notrace pt_release(int slot)
{
    if (slot >= 0)
        smp_store_release(&passthru[slot], NULL);
}

static bool notrace pt_active(void)
{
    int i;

    for (i = 0; i < MAX_PASSTHRU; i++)
        if (smp_load_acquire(&passthru[i]) == current)
            return true;
    return false;
}

/* ---- state ------------------------------------------------------------- */

static unsigned long target_addr;
static void *ring;                              /* FG_SLOTS * FG_SLOT_BYTES */

static atomic_t attached  = ATOMIC_INIT(0);     /* detector has the device open */
static atomic_t bypassed  = ATOMIC_INIT(0);     /* too many misses, gate off */
static atomic_t in_flight = ATOMIC_INIT(0);     /* threads inside the override */
static atomic_t misses_in_row = ATOMIC_INIT(0);

static DEFINE_SPINLOCK(fg_lock);                /* guards the fields below */
static DECLARE_WAIT_QUEUE_HEAD(frame_wq);       /* detector waits for frames */
static DECLARE_WAIT_QUEUE_HEAD(verdict_wq);     /* flips wait for verdicts */
static u64 next_seq;
static struct fg_frame pending;                 /* newest frame, valid if pending.seq */
static u64 delivered_seq;                       /* newest seq handed to the detector */
static int reading_slot = -1;                   /* slot the detector is working on */
static u64 verdict_seq;
static u32 verdict_flags;

/* Counters. */
static atomic_t n_seen, n_gated, n_ok, n_late, n_detached;
static atomic_t n_nofb, n_unsupported, n_render_to, n_partial, n_busy, n_noslot;

/* ---- per-flip samples, for measurement ---------------------------------- */

enum fg_outcome {
    FG_OUT_OK,              /* verdict arrived before the deadline */
    FG_OUT_LATE,            /* deadline passed; flip released unverified */
    FG_OUT_DETACHED,        /* detector went away while the flip waited */
    FG_OUT_NOFB,            /* fb_id did not resolve */
    FG_OUT_UNSUPPORTED,     /* format, modifier or size not handled */
    FG_OUT_RENDER_TIMEOUT,  /* render fences did not signal in time */
    FG_OUT_PARTIAL,         /* a backing page was missing */
    FG_OUT_BUSY,            /* target slot still being read by the detector */
};

static const char *const outcome_str[] = {
    "ok", "late", "detached", "nofb", "unsupported", "render_timeout",
    "partial", "busy",
};

struct fg_sample {
    u64 seq;
    u64 t_enter, t_render, t_copied, t_verdict, t_paced, t_exit;
    u64 t_release;          /* when a counted transition was let go, else 0 */
    u32 width, height;      /* of the framebuffer flipped to; 0 if unknown */
    bool first;             /* among the frames counted after attach or a size change */
    bool ref_broken;        /* the previous frame was unverified, or its flip failed */
    u32 outcome;
    u32 flags;
    u32 counted;            /* counted as a transition by the throttle */
    u64 frame_ns;           /* refresh period of the display flipped to */
    int ret;
};

static struct fg_sample samples[N_SAMPLES];

static unsigned int n_samples_total;
static DEFINE_SPINLOCK(sample_lock);

static void notrace record(const struct fg_sample *s)
{
    spin_lock(&sample_lock);
    samples[n_samples_total % N_SAMPLES] = *s;
    n_samples_total++;
    spin_unlock(&sample_lock);
}

/* ---- counting: which frames the throttle must treat as transitions --- */

static atomic_t count_next = ATOMIC_INIT(0);   /* frames still to count unconditionally */

/* Which frames the detector could not have judged against the frame shown
 * before them. A verdict for frame N compares N with the last frame the
 * detector evaluated. That is the frame shown before N only if the detector
 * evaluated it and it was really flipped to. So, besides frames it flags and
 * frames without a verdict, count:
 *   - the first two frames after the detector attaches: it skips both, the
 *     first to set up its geometry and the second to seed its previous frame
 *   - the first two frames after a size change, for the same reason
 *   - the frame after one that was not verified (the detector may never have
 *     seen it), or whose flip failed (it may never have been shown)
 * Each of these could hide a real transition; counting them can only add
 * pauses.
 *
 * Counting the frame itself is not enough. PRISM's transitions are
 * stateful: a pixel's change counts only if it reverses that pixel's last
 * direction. After a broken reference the detector's per-pixel state can
 * disagree with PRISM's on the displayed stream, and stay that way. So the
 * same frames are also sent with resync set. The detector then does not
 * compare them, and restarts every pixel's state at "no direction yet". From
 * there it counts every pixel's first change, a superset of what PRISM
 * counts, and after any change both states hold that change's direction
 * again. Proved in proofs/theories/GateSafety.v (Resync).
 *
 * Guarded by count_lock. */
static DEFINE_SPINLOCK(count_lock);
static u32 prev_w, prev_h;
static bool prev_unjudged = true;

/* ---- pixel copy --------------------------------------------------------- */

/* Copy one page's worth of source into dst, flushing the CPU's view of the
 * page first. Scanout buffers are written by the GPU without going through
 * the CPU caches, so a line the CPU cached on an earlier read of the same
 * buffer would otherwise be stale. */
static void *notrace map_page_flushed(struct address_space *m, pgoff_t idx,
                                      struct page **pagep)
{
    struct page *page = find_get_page(m, idx);
    void *kaddr;

    if (!page)
        return NULL;
    kaddr = kmap_local_page(page);
    drm_clflush_virt_range(kaddr, PAGE_SIZE);
    *pagep = page;
    return kaddr;
}

static void notrace unmap_page(void *kaddr, struct page *page)
{
    kunmap_local(kaddr);
    put_page(page);
}

/* X-tiled: a tile is 512 bytes x 8 rows = one page, tiles row-major with
 * pitch / 512 tiles per tile row. Each tile row is a linear 512-byte run, so
 * detiling is one memcpy per tile row, not per byte. */
static int notrace copy_x_tiled(struct address_space *m, pgoff_t npages,
                                u8 *dst, u32 w, u32 h, u32 pitch)
{
    const u32 row_bytes = w * 4, tpr = pitch / X_TILE_W;
    u32 ty, tx, r;

    for (ty = 0; ty < DIV_ROUND_UP(h, X_TILE_H); ty++) {
        for (tx = 0; tx < tpr && tx * X_TILE_W < row_bytes; tx++) {
            pgoff_t idx = (pgoff_t)ty * tpr + tx;
            u32 n = min_t(u32, X_TILE_W, row_bytes - tx * X_TILE_W);
            struct page *page;
            u8 *src;

            if (idx >= npages)
                return -ERANGE;
            src = map_page_flushed(m, idx, &page);
            if (!src)
                return -ENODATA;
            for (r = 0; r < X_TILE_H && ty * X_TILE_H + r < h; r++)
                memcpy(dst + (size_t)(ty * X_TILE_H + r) * row_bytes + tx * X_TILE_W,
                       src + r * X_TILE_W, n);
            unmap_page(src, page);
        }
    }
    return 0;
}

static int notrace copy_linear(struct address_space *m, pgoff_t npages,
                               u8 *dst, u32 w, u32 h, u32 pitch)
{
    const u32 row_bytes = w * 4;
    u32 y;

    for (y = 0; y < h; y++) {
        size_t off = (size_t)y * pitch, done = 0;

        while (done < row_bytes) {
            pgoff_t idx = (off + done) >> PAGE_SHIFT;
            size_t in_page = (off + done) & (PAGE_SIZE - 1);
            size_t n = min_t(size_t, row_bytes - done, PAGE_SIZE - in_page);
            struct page *page;
            u8 *src;

            if (idx >= npages)
                return -ERANGE;
            src = map_page_flushed(m, idx, &page);
            if (!src)
                return -ENODATA;
            memcpy(dst + (size_t)y * row_bytes + done, src + in_page, n);
            unmap_page(src, page);
            done += n;
        }
    }
    return 0;
}

/* ---- the gate ----------------------------------------------------------- */

static bool notrace gate_live(void)
{
    return atomic_read(&attached) && !atomic_read(&bypassed);
}

static void notrace note_miss(void)
{
    if (atomic_inc_return(&misses_in_row) >= READ_ONCE(bypass_after) &&
        !atomic_xchg(&bypassed, 1))
        pr_warn("flip_gate: %u deadlines missed in a row, gate off until the detector reopens\n",
                READ_ONCE(bypass_after));
}

static void notrace do_gate(struct drm_device *dev, void *data,
                            struct drm_file *file_priv, struct fg_sample *s)
{
    const struct drm_mode_crtc_page_flip *req = data;
    unsigned long budget = msecs_to_jiffies(min_t(unsigned int, READ_ONCE(deadline_ms),
                                                  MAX_DEADLINE_MS));
    unsigned long deadline = jiffies + budget;
    struct drm_framebuffer *fb;
    struct drm_gem_object *obj;
    struct fg_frame fr = {0};
    u32 w, h, pitch;
    long left;
    int slot, err;
    u64 seq;

    fb = drm_framebuffer_lookup(dev, file_priv, req->fb_id);
    if (!fb) {
        atomic_inc(&n_nofb);
        s->outcome = FG_OUT_NOFB;
        return;
    }
    obj = fb->obj[0];
    w = fb->width;
    h = fb->height;
    s->width = w;
    s->height = h;

    spin_lock(&count_lock);
    if (w != prev_w || h != prev_h) {
        if (atomic_read(&count_next) < 2)
            atomic_set(&count_next, 2);
        prev_w = w;
        prev_h = h;
    }
    s->ref_broken = prev_unjudged;
    s->first = atomic_dec_if_positive(&count_next) >= 0;
    spin_unlock(&count_lock);
    pitch = fb->pitches[0];
    if (!obj || !obj->filp || !obj->resv || fb->offsets[0] ||
        (fb->format->format != DRM_FORMAT_XRGB8888 &&
         fb->format->format != DRM_FORMAT_ARGB8888) ||
        (fb->modifier != DRM_FORMAT_MOD_LINEAR &&
         fb->modifier != I915_FORMAT_MOD_X_TILED) ||
        w > FG_MAX_WIDTH || h > FG_MAX_HEIGHT || pitch < w * 4 ||
        (fb->modifier == I915_FORMAT_MOD_X_TILED && pitch % X_TILE_W)) {
        atomic_inc(&n_unsupported);
        s->outcome = FG_OUT_UNSUPPORTED;
        goto out_put;
    }

    /* Wait for the write (exclusive) fence only: that is what the display
     * waits for before scanning out, so it costs nothing extra, and once it
     * signals the pixels are final. Readers of the buffer do not matter. */
    left = dma_resv_wait_timeout(obj->resv, false, false, budget);
    s->t_render = ktime_get_ns();
    if (left <= 0) {
        atomic_inc(&n_render_to);
        s->outcome = FG_OUT_RENDER_TIMEOUT;
        note_miss();
        goto out_put;
    }

    spin_lock(&fg_lock);
    seq = ++next_seq;
    slot = seq % FG_SLOTS;
    if (slot == reading_slot) {
        spin_unlock(&fg_lock);
        atomic_inc(&n_busy);
        s->outcome = FG_OUT_BUSY;
        goto out_put;
    }
    /* A pending frame the detector never took is about to be replaced. If
     * it sits in this slot, withdraw it before overwriting the pixels. */
    if (pending.seq && pending.slot == slot)
        pending.seq = 0;
    spin_unlock(&fg_lock);

    if (fb->modifier == I915_FORMAT_MOD_X_TILED)
        err = copy_x_tiled(obj->filp->f_mapping, obj->size >> PAGE_SHIFT,
                           (u8 *)ring + (size_t)slot * FG_SLOT_BYTES, w, h, pitch);
    else
        err = copy_linear(obj->filp->f_mapping, obj->size >> PAGE_SHIFT,
                          (u8 *)ring + (size_t)slot * FG_SLOT_BYTES, w, h, pitch);
    s->t_copied = ktime_get_ns();
    s->seq = seq;
    if (err) {
        atomic_inc(&n_partial);
        s->outcome = FG_OUT_PARTIAL;
        goto out_put;
    }

    fr.seq = seq;
    fr.slot = slot;
    fr.width = w;
    fr.height = h;
    fr.stride = w * 4;
    fr.format = fb->format->format;
    fr.crtc_id = req->crtc_id;
    fr.resync = s->first || s->ref_broken;
    fr.t_enter_ns = s->t_enter;
    fr.t_render_ns = s->t_render;
    fr.t_copied_ns = s->t_copied;
    spin_lock(&fg_lock);
    pending = fr;
    spin_unlock(&fg_lock);
    wake_up_interruptible(&frame_wq);

    /* Uninterruptible but bounded: a signal to Xorg must not turn into an
     * unverified flip, and the deadline caps how long it can wait. */
    left = (long)deadline - (long)jiffies;
    if (left > 0)
        wait_event_timeout(verdict_wq,
                           READ_ONCE(verdict_seq) >= seq || !atomic_read(&attached),
                           left);
    s->t_verdict = ktime_get_ns();

    spin_lock(&fg_lock);
    if (verdict_seq >= seq) {
        s->outcome = FG_OUT_OK;
        s->flags = verdict_flags;
    } else if (!atomic_read(&attached)) {
        s->outcome = FG_OUT_DETACHED;
    } else {
        s->outcome = FG_OUT_LATE;
        if (pending.seq == seq)         /* never taken: withdraw it */
            pending.seq = 0;
    }
    spin_unlock(&fg_lock);

    if (s->outcome == FG_OUT_OK) {
        atomic_inc(&n_ok);
        atomic_set(&misses_in_row, 0);
    } else if (s->outcome == FG_OUT_LATE) {
        atomic_inc(&n_late);
        note_miss();
    } else {
        atomic_inc(&n_detached);
    }

out_put:
    drm_framebuffer_put(fb);
}

/* ---- throttling --------------------------------------------------------
 *
 * Runs after the verdict, before the flip is issued. Only frames that carry
 * a transition are ever delayed, and a frame that could not be verified
 * (late verdict, copy failed, ...) is counted as one, so a slow or failed
 * check can never let a flash past the throttle - at worst it adds a pause.
 * The first frame after the detector attaches has no previous frame to be
 * judged against, so it is counted too.
 *
 * Times kept here are when each counted frame was let go. The frame reaches
 * the screen at the next vblank, up to one refresh period later, so each
 * release is kept with the refresh period of its display, read per flip, and
 * the window is widened by the longest of the kept periods (ring_margin_ns).
 * No refresh rate is assumed. */
#define WINDOW_N          6                         /* transitions per window */
#define WINDOW_NS         (1000ULL * NSEC_PER_MSEC)
#define FRAME_NS_MAX      (99ULL * NSEC_PER_MSEC)   /* slowest display handled (~10 Hz) */
/* MAX_PACE_MS is at least WINDOW_NS + FRAME_NS_MAX, so the cap never binds */
#define MAX_PACE_MS       1100                      /* hard cap on any hold */

static DEFINE_MUTEX(pace_mutex);
static u64 tr_release[WINDOW_N];    /* ring: last WINDOW_N counted releases */
static u64 tr_frame_ns[WINDOW_N];   /* and the refresh period each was shown at */
static u64 last_frame_ns;           /* refresh period of the latest gated flip */

/* Window mode: transitions allowed per window. Six is the PRISM criterion;
 * fewer is stricter. */
static unsigned int window_n = WINDOW_N;
module_param(window_n, uint, 0644);
MODULE_PARM_DESC(window_n, "window mode: transitions allowed per second (1-6)");
static unsigned int tr_head, tr_count;
static atomic_t n_counted, n_paced, n_unverified, n_capped;
static u64 max_pace_ns;

static u64 notrace last_stage(const struct fg_sample *s)
{
    return s->t_verdict ? s->t_verdict : s->t_copied ? s->t_copied :
           s->t_render ? s->t_render : s->t_enter;
}

static bool notrace is_unverified(u32 outcome)
{
    return outcome != FG_OUT_OK && outcome != FG_OUT_DETACHED;
}

/* Least spacing at which six gaps outlast a window widened by one refresh
 * period, so the backstop below never binds in steady state: 169.4 ms at
 * 60 Hz, just over 170 ms at 50 Hz, 167.8 ms at 144 Hz. */
static u64 notrace spacing_floor_ns(u64 frame_ns)
{
    return DIV_ROUND_UP_ULL(WINDOW_NS + frame_ns + 1, 6);
}

static u64 notrace spacing_gap_ns(u64 frame_ns)
{
    u64 gap = (u64)clamp_t(unsigned int, READ_ONCE(spacing_ms),
                           MIN_SPACING_MS, MAX_SPACING_MS) * NSEC_PER_MSEC;

    return max(gap, spacing_floor_ns(frame_ns));
}

/* The window's widening: the longest refresh period among the last WINDOW_N
 * counted releases. A run of seven starts at one of them, and whichever it
 * is, its display delay is covered, even across a refresh-rate change.
 * Unused entries are 0. */
static u64 notrace ring_margin_ns(void)
{
    u64 m = 0;
    unsigned int i;

    for (i = 0; i < WINDOW_N; i++)
        m = max(m, tr_frame_ns[i]);
    return m;
}

/* Earliest moment this transition may be let go, on a display with refresh
 * period frame_ns. Caller holds pace_mutex. */
static u64 notrace earliest_release(int mode, u64 now, u64 frame_ns)
{
    u64 t = now;

    if (mode == FG_MODE_SPACING && tr_count) {
        unsigned int old = tr_head % WINDOW_N;

        t = tr_release[(tr_head + WINDOW_N - 1) % WINDOW_N] + spacing_gap_ns(frame_ns);
        /* Backstop: never more than WINDOW_N per (margined) window either.
         * In steady state the spacing already implies it, so this changes
         * nothing - except right after a switch from window mode, when the
         * last second may already hold a burst of six. */
        if (tr_count == WINDOW_N)
            t = max(t, tr_release[old] + WINDOW_NS + ring_margin_ns() + 1);
    } else if (mode == FG_MODE_WINDOW) {
        /* With n allowed per window, the new one may go only once the n-th
         * most recent is outside the (margined) window. The ring keeps the
         * last WINDOW_N, and (tr_head - n) is the n-th most recent. */
        unsigned int n = clamp_t(unsigned int, READ_ONCE(window_n), 1, WINDOW_N);
        unsigned int old = (tr_head + WINDOW_N - n) % WINDOW_N;

        if (tr_count >= n)
            t = tr_release[old] + WINDOW_NS + ring_margin_ns() + 1;
    }
    return max(t, now);
}

static void notrace pace(struct fg_sample *s)
{
    int mode = READ_ONCE(pace_mode);
    bool transition = s->outcome == FG_OUT_OK && (s->flags & (FG_V_LUM | FG_V_COL));
    u64 start, release, cap, now;

    if (s->outcome == FG_OUT_DETACHED)
        return;

    /* first/ref_broken were decided in do_gate, before the frame was
     * published; here the outcome is known, which decides the next frame. */
    spin_lock(&count_lock);
    prev_unjudged = s->outcome != FG_OUT_OK;
    spin_unlock(&count_lock);

    if (mode == FG_MODE_OBSERVE)
        return;
    if (!transition && !s->first && !s->ref_broken && !is_unverified(s->outcome))
        return;
    if (is_unverified(s->outcome))
        atomic_inc(&n_unverified);

    mutex_lock(&pace_mutex);
    start = ktime_get_ns();
    release = earliest_release(mode, start, s->frame_ns);
    cap = start + (u64)MAX_PACE_MS * NSEC_PER_MSEC;
    if (release > cap) {
        atomic_inc(&n_capped);
        release = cap;
    }
    /* Bounded, and cut short if the detector goes away. verdict_wq is also
     * woken by every verdict, so loop until the time has really passed. */
    while ((now = ktime_get_ns()) < release && atomic_read(&attached))
        wait_event_timeout(verdict_wq, !atomic_read(&attached),
                           nsecs_to_jiffies(release - now) + 1);

    now = ktime_get_ns();
    tr_release[tr_head % WINDOW_N] = now;
    tr_frame_ns[tr_head % WINDOW_N] = s->frame_ns;
    tr_head++;
    if (tr_count < WINDOW_N)
        tr_count++;
    if (now - start > max_pace_ns)
        max_pace_ns = now - start;
    mutex_unlock(&pace_mutex);

    atomic_inc(&n_counted);
    if (release > start)
        atomic_inc(&n_paced);
    s->counted = 1;
    s->t_release = now;
    s->t_paced = now;
}

/* One refresh period of the display this flip is for, which bounds how long
 * a released frame takes to reach the screen. DRM keeps it per CRTC from the
 * active mode's timings; drivers without vblank support only have the mode.
 * If neither gives a period up to FRAME_NS_MAX, assume FRAME_NS_MAX, the most
 * cautious value handled. */
static u64 notrace refresh_ns(struct drm_device *dev, void *data,
                              struct drm_file *file_priv)
{
    const struct drm_mode_crtc_page_flip *req = data;
    struct drm_crtc *crtc = drm_crtc_find(dev, file_priv, req->crtc_id);
    unsigned int i;
    u64 ns = 0;
    int clock;

    if (!crtc)
        return FRAME_NS_MAX;
    i = drm_crtc_index(crtc);
    if (dev->vblank && i < dev->num_crtcs)
        ns = max_t(int, READ_ONCE(dev->vblank[i].framedur_ns), 0);
    clock = READ_ONCE(crtc->mode.clock);         /* kHz */
    if (!ns && clock > 0)
        ns = div_u64((u64)READ_ONCE(crtc->mode.htotal) *
                     READ_ONCE(crtc->mode.vtotal) * 1000000, clock);
    return ns && ns <= FRAME_NS_MAX ? ns : FRAME_NS_MAX;
}

/* Replacement for drm_mode_page_flip_ioctl, reached by redirecting regs->ip.
 * Runs in the caller's own process context, so sleeping is legal. */
static int notrace gate_override(struct drm_device *dev, void *data,
                                 struct drm_file *file_priv)
{
    struct fg_sample s = {0};
    int slot, ret;

    atomic_inc(&in_flight);
    s.t_enter = ktime_get_ns();

    if (gate_live()) {
        atomic_inc(&n_gated);
        s.frame_ns = refresh_ns(dev, data, file_priv);
        WRITE_ONCE(last_frame_ns, s.frame_ns);
        do_gate(dev, data, file_priv, &s);
        pace(&s);
    } else {
        s.outcome = FG_OUT_DETACHED;
    }

    slot = pt_claim();
    if (slot < 0) {
        atomic_inc(&n_noslot);
        ret = -EBUSY;
    } else {
        ret = ((flip_fn_t)target_addr)(dev, data, file_priv);
        pt_release(slot);
    }
    if (ret && s.outcome != FG_OUT_DETACHED) {
        /* The flip did not happen, so this frame may never be shown: the
         * detector's reference for the next one may be wrong. */
        spin_lock(&count_lock);
        prev_unjudged = true;
        spin_unlock(&count_lock);
    }
    s.t_exit = ktime_get_ns();
    s.ret = ret;
    record(&s);

    atomic_dec(&in_flight);
    return ret;
}

static void notrace flip_hook(unsigned long ip, unsigned long parent_ip,
                              struct ftrace_ops *fops, struct ftrace_regs *fregs)
{
    struct pt_regs *regs;
    int bit;

    /* Our own nested call to the original: never redirect it. */
    if (pt_active())
        return;

    atomic_inc(&n_seen);

    /* No detector: leave the flip alone entirely. */
    if (!gate_live())
        return;

    bit = ftrace_test_recursion_trylock(ip, parent_ip);
    if (bit < 0)
        return;
    regs = ftrace_get_regs(fregs);
    if (regs)
        regs->ip = (unsigned long)gate_override;
    ftrace_test_recursion_unlock(bit);
}

static struct ftrace_ops ops __read_mostly = {
    .func  = flip_hook,
    .flags = FTRACE_OPS_FL_SAVE_REGS | FTRACE_OPS_FL_IPMODIFY,
};

static unsigned long resolve_symbol(const char *name)
{
    struct kprobe kp = { .symbol_name = name };
    unsigned long addr = 0;

    if (register_kprobe(&kp) < 0)
        return 0;
    addr = (unsigned long)kp.addr;
    unregister_kprobe(&kp);
    return addr;
}

/* ---- /dev/flip_gate ----------------------------------------------------- */

static int fg_open(struct inode *inode, struct file *file)
{
    if (!capable(CAP_SYS_ADMIN) &&
        !(owner_uid && uid_eq(current_uid(), make_kuid(&init_user_ns, owner_uid))))
        return -EPERM;
    if (atomic_cmpxchg(&attached, 0, 1) != 0)
        return -EBUSY;                  /* one detector at a time */

    spin_lock(&fg_lock);
    pending.seq = 0;
    delivered_seq = next_seq;
    verdict_seq = next_seq;
    reading_slot = -1;
    spin_unlock(&fg_lock);
    atomic_set(&misses_in_row, 0);
    atomic_set(&bypassed, 0);
    atomic_set(&count_next, 2);         /* the detector judges neither of its first two frames */
    pr_info("flip_gate: detector attached, gate live, mode %s\n",
            mode_str[READ_ONCE(pace_mode)]);
    return 0;
}

static int fg_release(struct inode *inode, struct file *file)
{
    atomic_set(&attached, 0);
    spin_lock(&fg_lock);
    pending.seq = 0;
    reading_slot = -1;
    spin_unlock(&fg_lock);
    wake_up_all(&verdict_wq);           /* release any held flip now */
    wake_up_all(&frame_wq);
    pr_info("flip_gate: detector detached, gate off\n");
    return 0;
}

static bool frame_ready(void)
{
    bool r;

    spin_lock(&fg_lock);
    r = pending.seq && pending.seq > delivered_seq;
    spin_unlock(&fg_lock);
    return r;
}

static ssize_t fg_read(struct file *file, char __user *buf, size_t len, loff_t *pos)
{
    struct fg_frame fr;
    int err;

    if (len < sizeof(fr))
        return -EINVAL;
    if (file->f_flags & O_NONBLOCK) {
        if (!frame_ready())
            return -EAGAIN;
    } else {
        err = wait_event_interruptible(frame_wq, frame_ready());
        if (err)
            return err;
    }

    spin_lock(&fg_lock);
    if (!pending.seq || pending.seq <= delivered_seq) {
        spin_unlock(&fg_lock);
        return -EAGAIN;                 /* withdrawn in between */
    }
    fr = pending;
    delivered_seq = fr.seq;
    reading_slot = fr.slot;
    pending.seq = 0;
    spin_unlock(&fg_lock);

    if (copy_to_user(buf, &fr, sizeof(fr)))
        return -EFAULT;
    return sizeof(fr);
}

static ssize_t fg_write(struct file *file, const char __user *buf, size_t len, loff_t *pos)
{
    struct fg_verdict v;

    if (len < sizeof(v))
        return -EINVAL;
    if (copy_from_user(&v, buf, sizeof(v)))
        return -EFAULT;

    spin_lock(&fg_lock);
    if (v.seq > verdict_seq && v.seq <= next_seq) {
        verdict_seq = v.seq;
        verdict_flags = v.flags;
    }
    if (v.seq == delivered_seq)
        reading_slot = -1;
    spin_unlock(&fg_lock);
    wake_up_all(&verdict_wq);
    return sizeof(v);
}

static __poll_t fg_poll(struct file *file, poll_table *wait)
{
    poll_wait(file, &frame_wq, wait);
    return frame_ready() ? (EPOLLIN | EPOLLRDNORM) : 0;
}

static int fg_mmap(struct file *file, struct vm_area_struct *vma)
{
    if (vma->vm_flags & VM_WRITE)
        return -EPERM;                  /* the detector only reads */
    vma->vm_flags &= ~VM_MAYWRITE;
    return remap_vmalloc_range(vma, ring, vma->vm_pgoff);
}

static const struct file_operations fg_fops = {
    .owner   = THIS_MODULE,             /* rmmod refused while a detector is attached */
    .open    = fg_open,
    .release = fg_release,
    .read    = fg_read,
    .write   = fg_write,
    .poll    = fg_poll,
    .mmap    = fg_mmap,
    .llseek  = noop_llseek,
};

static struct miscdevice fg_dev = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = "flip_gate",
    .fops  = &fg_fops,
    .mode  = 0666,                      /* access is checked in fg_open */
};

/* ---- /proc/flip_gate_samples and /sys/kernel/flip_gate/status ----------- */

static int samples_show(struct seq_file *m, void *v)
{
    unsigned int total, n, i;
    struct fg_sample s;

    spin_lock(&sample_lock);
    total = n_samples_total;
    spin_unlock(&sample_lock);
    n = min_t(unsigned int, total, N_SAMPLES);

    seq_puts(m, "# seq t_enter_ns render_us copy_us verdict_us pace_us flip_us total_us outcome flags counted t_release_ns ret\n");
    for (i = total - n; i != total; i++) {
        u64 before_pace;

        spin_lock(&sample_lock);
        s = samples[i % N_SAMPLES];
        spin_unlock(&sample_lock);
        before_pace = last_stage(&s);
        seq_printf(m, "%llu %llu %lld %lld %lld %lld %lld %lld %s %u %u %llu %d\n",
                   s.seq, s.t_enter,
                   s.t_render  ? (s64)(s.t_render  - s.t_enter)  / 1000 : -1,
                   s.t_copied  ? (s64)(s.t_copied  - s.t_render) / 1000 : -1,
                   s.t_verdict ? (s64)(s.t_verdict - s.t_copied) / 1000 : -1,
                   s.t_paced   ? (s64)(s.t_paced   - before_pace) / 1000 : 0,
                   (s64)(s.t_exit - (s.t_paced ? s.t_paced : before_pace)) / 1000,
                   (s64)(s.t_exit - s.t_enter) / 1000,
                   s.outcome < ARRAY_SIZE(outcome_str) ? outcome_str[s.outcome] : "?",
                   s.flags, s.counted, s.t_release, s.ret);
    }
    return 0;
}

static int samples_open(struct inode *inode, struct file *file)
{
    /* Up to N_SAMPLES lines of ~120 bytes: size the buffer up front. */
    return single_open_size(file, samples_show, NULL, N_SAMPLES * 160);
}

static const struct proc_ops samples_ops = {
    .proc_open    = samples_open,
    .proc_read    = seq_read,
    .proc_lseek   = seq_lseek,
    .proc_release = single_release,
};

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
    return sysfs_emit(buf,
                      "detector      %s\n"
                      "bypassed      %s\n"
                      "mode          %s\n"
                      "refresh_us    %llu\n"
                      "spacing_ms    %llu\n"
                      "window_n      %u\n"
                      "deadline_ms   %u\n"
                      "seen          %d\n"
                      "gated         %d\n"
                      "ok            %d\n"
                      "late          %d\n"
                      "detached      %d\n"
                      "nofb          %d\n"
                      "unsupported   %d\n"
                      "render_to     %d\n"
                      "partial       %d\n"
                      "busy          %d\n"
                      "noslot        %d\n"
                      "in_flight     %d\n"
                      "counted       %d\n"
                      "paced         %d\n"
                      "unverified    %d\n"
                      "capped        %d\n"
                      "max_pace_ms   %llu\n",
                      atomic_read(&attached) ? "attached" : "none",
                      atomic_read(&bypassed) ? "yes" : "no",
                      mode_str[READ_ONCE(pace_mode)],
                      READ_ONCE(last_frame_ns) / NSEC_PER_USEC,
                      DIV_ROUND_UP_ULL(spacing_gap_ns(READ_ONCE(last_frame_ns) ?: FRAME_NS_MAX),
                                       NSEC_PER_MSEC),
                      clamp_t(unsigned int, READ_ONCE(window_n), 1, WINDOW_N),
                      READ_ONCE(deadline_ms),
                      atomic_read(&n_seen), atomic_read(&n_gated),
                      atomic_read(&n_ok), atomic_read(&n_late),
                      atomic_read(&n_detached), atomic_read(&n_nofb),
                      atomic_read(&n_unsupported), atomic_read(&n_render_to),
                      atomic_read(&n_partial), atomic_read(&n_busy),
                      atomic_read(&n_noslot), atomic_read(&in_flight),
                      atomic_read(&n_counted), atomic_read(&n_paced),
                      atomic_read(&n_unverified), atomic_read(&n_capped),
                      READ_ONCE(max_pace_ns) / NSEC_PER_MSEC);
}

static struct kobj_attribute status_attr = __ATTR(status, 0444, status_show, NULL);

/* ---- user settings: /sys/kernel/flip_gate/{mode,spacing_ms,window_n,deadline_ms}
 *
 * Writable by owner_uid (see init) so the settings GUI runs without root.
 * Every write is range-checked here, whatever tool made it: out-of-range
 * values are refused with -EINVAL, never clamped silently. None of these
 * settings can take the gate below PRISM's criterion. Observe mode, which
 * turns the throttle off, can only be set by root. */
static int parse_uint(const char *buf, unsigned int lo, unsigned int hi, unsigned int *out)
{
    unsigned int v;

    if (kstrtouint(buf, 10, &v) || v < lo || v > hi)
        return -EINVAL;
    *out = v;
    return 0;
}

static ssize_t mode_attr_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
    return sysfs_emit(buf, "%s\n", mode_str[READ_ONCE(pace_mode)]);
}

static ssize_t mode_attr_store(struct kobject *k, struct kobj_attribute *a,
                               const char *buf, size_t count)
{
    if (sysfs_streq(buf, "spacing"))
        WRITE_ONCE(pace_mode, FG_MODE_SPACING);
    else if (sysfs_streq(buf, "window"))
        WRITE_ONCE(pace_mode, FG_MODE_WINDOW);
    else if (sysfs_streq(buf, "observe") && capable(CAP_SYS_ADMIN))
        WRITE_ONCE(pace_mode, FG_MODE_OBSERVE);
    else
        return -EINVAL;
    return count;
}

#define UINT_SETTING(name, lo, hi)                                                  \
static ssize_t name##_attr_show(struct kobject *k, struct kobj_attribute *a, char *buf) \
{                                                                                   \
    return sysfs_emit(buf, "%u\n", READ_ONCE(name));                                \
}                                                                                   \
static ssize_t name##_attr_store(struct kobject *k, struct kobj_attribute *a,       \
                                 const char *buf, size_t count)                     \
{                                                                                   \
    unsigned int v;                                                                 \
    int err = parse_uint(buf, lo, hi, &v);                                          \
    if (err)                                                                        \
        return err;                                                                 \
    WRITE_ONCE(name, v);                                                            \
    return count;                                                                   \
}                                                                                   \
static struct kobj_attribute name##_attr = __ATTR(name, 0644, name##_attr_show, name##_attr_store);

UINT_SETTING(spacing_ms, MIN_SPACING_MS, MAX_SPACING_MS)
UINT_SETTING(window_n, 1, WINDOW_N)
UINT_SETTING(deadline_ms, MIN_USER_DEADLINE_MS, MAX_DEADLINE_MS)
static struct kobj_attribute mode_attr = __ATTR(mode, 0644, mode_attr_show, mode_attr_store);

static struct attribute *setting_attrs[] = {
    &mode_attr.attr, &spacing_ms_attr.attr, &window_n_attr.attr, &deadline_ms_attr.attr, NULL,
};
static struct kobject *fg_kobj;
static struct proc_dir_entry *samples_entry;

/* ---- load / unload ------------------------------------------------------ */

static int __init flip_gate_init(void)
{
    int ret;

    target_addr = resolve_symbol(TARGET_SYMBOL);
    if (!target_addr) {
        pr_err("flip_gate: cannot resolve %s\n", TARGET_SYMBOL);
        return -ENOENT;
    }

    ring = vmalloc_user(FG_SLOTS * FG_SLOT_BYTES);
    if (!ring)
        return -ENOMEM;

    ret = ftrace_set_filter_ip(&ops, target_addr, 0, 0);
    if (ret) {
        pr_err("flip_gate: ftrace_set_filter_ip failed: %d\n", ret);
        goto err_ring;
    }
    ret = register_ftrace_function(&ops);
    if (ret) {
        pr_err("flip_gate: register_ftrace_function failed: %d%s\n", ret,
               ret == -EBUSY ? " (is flip_intercept loaded? unload it first)" : "");
        goto err_filter;
    }

    ret = misc_register(&fg_dev);
    if (ret) {
        pr_err("flip_gate: misc_register failed: %d\n", ret);
        goto err_ftrace;
    }

    samples_entry = proc_create("flip_gate_samples", 0444, NULL, &samples_ops);
    fg_kobj = kobject_create_and_add("flip_gate", kernel_kobj);
    if (!samples_entry || !fg_kobj || sysfs_create_file(fg_kobj, &status_attr.attr))
        pr_warn("flip_gate: some stats files could not be created\n");
    if (fg_kobj) {
        struct attribute **a;
        kuid_t uid = make_kuid(&init_user_ns, owner_uid);
        kgid_t gid = make_kgid(&init_user_ns, owner_uid);

        for (a = setting_attrs; *a; a++) {
            if (sysfs_create_file(fg_kobj, *a)) {
                pr_warn("flip_gate: settings file %s not created\n", (*a)->name);
                continue;
            }
            if (owner_uid && uid_valid(uid) && gid_valid(gid) &&
                sysfs_file_change_owner(fg_kobj, (*a)->name, uid, gid))
                pr_warn("flip_gate: could not give %s to uid %u\n", (*a)->name, owner_uid);
        }
    }

    pr_info("flip_gate: %s at %px, mode %s, deadline %u ms, gate off until a detector opens %s\n",
            TARGET_SYMBOL, (void *)target_addr, mode_str[READ_ONCE(pace_mode)],
            deadline_ms, FG_DEVICE);
    return 0;

err_ftrace:
    unregister_ftrace_function(&ops);
err_filter:
    ftrace_set_filter_ip(&ops, target_addr, 1, 0);
err_ring:
    vfree(ring);
    return ret;
}

static void __exit flip_gate_exit(void)
{
    int i;

    /* .owner keeps the module pinned while a detector has the device open,
     * so no detector exists here and the hook is not redirecting. */
    misc_deregister(&fg_dev);
    unregister_ftrace_function(&ops);
    ftrace_set_filter_ip(&ops, target_addr, 1, 0);

    for (i = 0; i < 300 && atomic_read(&in_flight) > 0; i++)
        msleep(10);
    if (atomic_read(&in_flight) > 0)
        pr_err("flip_gate: %d thread(s) still in override at unload\n",
               atomic_read(&in_flight));
    msleep(50);

    if (fg_kobj) {
        struct attribute **a;

        for (a = setting_attrs; *a; a++)
            sysfs_remove_file(fg_kobj, *a);
        sysfs_remove_file(fg_kobj, &status_attr.attr);
        kobject_put(fg_kobj);
    }
    if (samples_entry)
        proc_remove(samples_entry);
    vfree(ring);
    pr_info("flip_gate: unloaded (gated %d, ok %d, late %d)\n",
            atomic_read(&n_gated), atomic_read(&n_ok), atomic_read(&n_late));
}

module_init(flip_gate_init);
module_exit(flip_gate_exit);
