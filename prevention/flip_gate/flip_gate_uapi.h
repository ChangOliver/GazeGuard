/* Interface shared by flip_gate.ko and gate_detector. */
#ifndef FLIP_GATE_UAPI_H
#define FLIP_GATE_UAPI_H

#include <linux/types.h>

#define FG_DEVICE      "/dev/flip_gate"

/* Frames are detiled into one of FG_SLOTS slots of a ring the detector maps
 * read-only. Slot i starts at mmap offset i * FG_SLOT_BYTES. Pixels are
 * linear BGRX, 4 bytes per pixel, stride = width * 4. */
#define FG_SLOTS       3
#define FG_MAX_WIDTH   3840
#define FG_MAX_HEIGHT  1080
#define FG_SLOT_BYTES  ((size_t)FG_MAX_WIDTH * FG_MAX_HEIGHT * 4)

/* read() on the device returns the newest frame awaiting a verdict. Frames
 * the detector was too slow to take are replaced, which shows up as a gap
 * in seq. Timestamps are CLOCK_MONOTONIC nanoseconds. */
struct fg_frame {
    __u64 seq;
    __u32 slot;
    __u32 width, height, stride;
    __u32 format;
    __u32 crtc_id;
    __u32 resync;           /* 1: do not compare with the previous frame; start
                             * the per-pixel transition state afresh (see
                             * flip_gate.c, "Which frames the detector could
                             * not have judged") */
    __u32 reserved;
    __u64 t_enter_ns;       /* flip ioctl entered */
    __u64 t_render_ns;      /* render fences signalled */
    __u64 t_copied_ns;      /* pixels in the slot */
};

/* write() a verdict for frame seq. The flip is released when it arrives or
 * when the deadline passes, whichever is first, subject to the module's
 * throttle: a frame flagged FG_V_LUM or FG_V_COL may be held so that
 * transitions reach the screen no faster than the mode allows. */
#define FG_V_LUM   1u       /* area-qualified luminance transition */
#define FG_V_COL   2u       /* area-qualified red transition */
#define FG_V_RISK  4u       /* freqLum > 6 || freqCol > 6 */

struct fg_verdict {
    __u64 seq;
    __u32 flags;
    __u32 reserved;
};

#endif
