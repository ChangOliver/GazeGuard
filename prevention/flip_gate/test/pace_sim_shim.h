// Shims so the throttle code extracted from flip_gate.c compiles in userspace.
// Used by pace_sim; see the Makefile.
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
typedef uint64_t u64;
#define notrace
#define NSEC_PER_MSEC 1000000ULL
#define READ_ONCE(x) (x)
#define clamp_t(T, v, lo, hi) ((T)(v) < (T)(lo) ? (T)(lo) : (T)(v) > (T)(hi) ? (T)(hi) : (T)(v))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define DIV_ROUND_UP_ULL(n, d) (((n) + (d) - 1) / (d))
enum { FG_MODE_OBSERVE, FG_MODE_SPACING, FG_MODE_WINDOW, FG_N_MODES };
