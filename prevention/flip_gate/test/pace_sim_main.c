// Throttle simulation for flip_gate. Appended after the shims and the code
// extracted from flip_gate.c (see the Makefile), so it runs the module's
// own earliest_release() and ring update.
//
// Flip requests arrive at a given rate. The next one cannot come before the
// previous frame was let go, since Xorg is blocked meanwhile. Each frame
// carries a transition with a given probability, and a released frame
// appears at the next vblank of the display. The display's refresh rate is
// set per scenario, and changed mid-run in some. For every run it checks the
// displayed stream: at most 6 transitions in any one-second window (PRISM's
// inclusive window), and the longest hold. Observe mode is the control: it
// must exceed 6, or the check would be meaningless.

/* The display: refresh period, as the module reads it, and the period it
 * actually scans out at. They differ only in the "unknown refresh" runs,
 * where the module falls back to FRAME_NS_MAX. */
static u64 frame_ns = 16666667, true_ns = 16666667, phase;
static u64 vblank_after(u64 t) { return phase + ((t - phase) / true_ns + 1) * true_ns; }

static u64 release_at(int mode, u64 now, u64 *capped)
{
    u64 rel = earliest_release(mode, now, frame_ns), cap = now + (u64)MAX_PACE_MS * NSEC_PER_MSEC;
    if (rel > cap) { rel = cap; (*capped)++; }
    u64 out = rel + rand() % 300000;                         /* wake-up slack */
    tr_release[tr_head % WINDOW_N] = out; tr_frame_ns[tr_head % WINDOW_N] = frame_ns;
    tr_head++; if (tr_count < WINDOW_N) tr_count++;
    return out;
}

static int worst_in_window(const u64 *disp, int nd, double *mingap)
{
    int worst = 0; *mingap = 1e18;
    for (int i = 0; i < nd; i++) {                            /* PRISM window: keep while now - ts <= 1.0 s */
        int c = 0; for (int j = i; j >= 0 && disp[i] - disp[j] <= 1000000000ULL; j--) c++;
        if (c > worst) worst = c;
        if (i && (disp[i] - disp[i-1]) / 1e6 < *mingap) *mingap = (disp[i] - disp[i-1]) / 1e6;
    }
    return worst;
}

static void set_display(u64 reported, u64 actual) { frame_ns = reported; true_ns = actual; phase = rand() % actual; }
static u64 hz(double f) { return (u64)(1e9 / f); }

// One scenario: frames requested every `period_ns` (next request cannot come
// before the previous frame was let go, as Xorg is blocked), transition on
// every frame with probability p. Returns worst displayed count in any 1 s.
static int quiet = 0;
static int run(const char *name, int mode, u64 period_ns, double p, u64 dur_ns, unsigned seed) {
    static u64 disp[200000];
    srand(seed); tr_head = tr_count = 0; phase = rand() % true_ns;
    u64 t = 1000000000ULL; int nd = 0;
    u64 maxhold = 0, capped = 0;
    while (t < dur_ns) {
        u64 check = 12000000ULL + rand() % 4000000ULL;       /* 12-16 ms verdict */
        u64 now = t + check;
        bool tr = (rand() / (double)RAND_MAX) < p;
        u64 out = now;
        if (tr && mode != FG_MODE_OBSERVE) {
            out = release_at(mode, now, &capped);
            if (out - now > maxhold) maxhold = out - now;
        }
        if (tr) disp[nd++] = vblank_after(out);
        t = out + 1000000ULL > t + period_ns ? out + 1000000ULL : t + period_ns;
    }
    double mingap; int worst = worst_in_window(disp, nd, &mingap);
    if (!quiet) printf("%-8s %-28s transitions shown %5d  worst in any 1 s: %2d  min gap %6.1f ms  longest hold %6.1f ms  capped %llu  %s\n",
           mode == FG_MODE_SPACING ? "spacing" : mode == FG_MODE_WINDOW ? "window" : "observe", name,
           nd, worst, nd > 1 ? mingap : 0, maxhold / 1e6, (unsigned long long)capped,
           mode == FG_MODE_OBSERVE ? "" : worst <= 6 ? "OK" : "VIOLATION");
    return worst * 100000 + (int)(maxhold / 1000000);
}

/* The most transitions any one-second window can show under a setting. In
 * spacing mode, releases are >= the effective gap apart and each appears up
 * to one refresh later, so a 1 s window holds at most
 * floor((1 s + refresh) / gap) + 1, which the refresh-dependent floor keeps
 * at 6 or below. In window mode it is n. */
static int allowed(int mode) {
    if (mode == FG_MODE_WINDOW) return (int)window_n;
    return (int)((WINDOW_NS + true_ns) / spacing_gap_ns(frame_ns)) + 1;
}

/* Random frame rates (25-125 fps) and flash probabilities, 100 runs. */
static int stress(int mode, int limit, int *worst, int *hold) {
    int bad = 0; *worst = 0; *hold = 0;
    for (unsigned seed = 1; seed <= 100; seed++) {
        srand(seed * 7919);
        u64 period = 8000000ULL + rand() % 32000000ULL; double p = (rand() % 1000) / 1000.0;
        int r = run("stress", mode, period, p, 30000000000ULL, seed);
        if (r / 100000 > limit || r / 100000 > 6) bad++;
        if (r / 100000 > *worst) *worst = r / 100000;
        if (r % 100000 > *hold) *hold = r % 100000;
    }
    return bad;
}

int main(void) {
    const u64 S = 60000000000ULL;
    const double rates[] = { 24, 30, 50, 59.94, 60, 75, 120, 144, 240 };
    const int nrates = sizeof rates / sizeof *rates;
    int failed = 0, worst, hold;

    /* fixed scenarios at the defaults on a 60 Hz display; observe is the
     * control and must exceed 6 */
    set_display(hz(60), hz(60));
    for (int mode = 0; mode < 3; mode++) {
        int lim = mode == FG_MODE_OBSERVE ? 1 << 30 : allowed(mode);
        if (run("60 fps, every frame flashes", mode, 16666667, 1.0, S, 1) / 100000 > lim) failed++;
        if (run("30 fps, every frame flashes", mode, 33333333, 1.0, S, 2) / 100000 > lim) failed++;
        if (run("60 fps, 30% frames flash", mode, 16666667, 0.3, S, 3) / 100000 > lim) failed++;
        if (run("30 fps, 5% (scene cuts)", mode, 33333333, 0.05, S, 4) / 100000 > lim) failed++;
        if (run("60 fps, 12% frames flash", mode, 16666667, 0.12, S, 5) / 100000 > lim) failed++;
    }

    /* every user-selectable setting, on every refresh rate */
    quiet = 1;
    const unsigned spacings[] = { 170, 200, 250, 333, 500, 750, 1000 };
    for (int r = 0; r < nrates; r++) {
        set_display(hz(rates[r]), hz(rates[r]));
        int bad = 0, w = 0, h = 0, lim = 0;
        for (unsigned k = 0; k < sizeof spacings / sizeof *spacings; k++) {
            spacing_ms = spacings[k];
            bad += stress(FG_MODE_SPACING, allowed(FG_MODE_SPACING), &worst, &hold);
            if (worst > w) w = worst;
            if (hold > h) h = hold;
            if (allowed(FG_MODE_SPACING) > lim) lim = allowed(FG_MODE_SPACING);
        }
        printf("%6.2f Hz  spacing 170-1000 ms (floor %5.1f ms): 700 runs, violations %d, worst in any 1 s %d (limit %d), longest hold %d ms\n",
               rates[r], spacing_floor_ns(frame_ns) / 1e6, bad, w, lim, h);
        failed += bad;
        spacing_ms = 200;
        bad = 0; w = 0; h = 0;
        for (unsigned n = 1; n <= 6; n++) {
            window_n = n;
            bad += stress(FG_MODE_WINDOW, (int)n, &worst, &hold);
            if (worst > (int)n) bad++;
            if (worst > w) w = worst;
            if (hold > h) h = hold;
        }
        printf("%6.2f Hz  window n=1-6:                     600 runs, violations %d, worst in any 1 s %d (limit n),   longest hold %d ms\n",
               rates[r], bad, w, h);
        failed += bad;
        window_n = WINDOW_N;
    }

    /* refresh period unreadable: the module assumes FRAME_NS_MAX, while the
     * display really runs at any supported rate */
    {
        int bad = 0, w = 0;
        for (int r = 0; r < nrates; r++) {
            set_display(FRAME_NS_MAX, hz(rates[r]));
            bad += stress(FG_MODE_SPACING, 6, &worst, &hold); if (worst > w) w = worst;
            bad += stress(FG_MODE_WINDOW, 6, &worst, &hold);  if (worst > w) w = worst;
        }
        printf("refresh unknown (assumed %llu ms), every rate: %d runs, violations %d, worst in any 1 s %d (limit 6)\n",
               (unsigned long long)(FRAME_NS_MAX / NSEC_PER_MSEC), nrates * 200, bad, w);
        failed += bad;
    }

    /* settings and refresh rate changed while running: at random moments,
     * switch to a random mode, spacing, window count and refresh rate, as the
     * settings window and a display mode change can at any time */
    {
        int bad = 0, w = 0;
        static u64 disp[400000];
        for (unsigned seed = 1; seed <= 200; seed++) {
            srand(seed * 104729);
            tr_head = tr_count = 0;
            set_display(hz(60), hz(60));
            u64 t = 1000000000ULL, next_switch = t, next_mode = t + 2000000000ULL, last_disp = 0, capped = 0;
            int nd = 0, mode = FG_MODE_SPACING;
            double p = 0.3 + (rand() % 700) / 1000.0;
            u64 period = 8000000ULL + rand() % 32000000ULL;
            while (t < 30000000000ULL) {
                if (t >= next_switch) {
                    mode = rand() % 2 ? FG_MODE_SPACING : FG_MODE_WINDOW;
                    spacing_ms = 170 + rand() % 831;
                    window_n = 1 + rand() % 6;
                    next_switch = t + 200000000ULL + rand() % 1000000000ULL;
                }
                if (t >= next_mode) {
                    /* a mode set completes pending flips first */
                    if (t < last_disp) t = last_disp;
                    u64 f = hz(rates[rand() % nrates]);
                    set_display(f, f);
                    next_mode = t + 500000000ULL + rand() % 3000000000ULL;
                }
                u64 now = t + 12000000ULL + rand() % 4000000ULL, out = now;
                if ((rand() / (double)RAND_MAX) < p) {
                    out = release_at(mode, now, &capped);
                    disp[nd++] = last_disp = vblank_after(out);
                }
                t = out + 1000000ULL > t + period ? out + 1000000ULL : t + period;
            }
            double mingap; int c = worst_in_window(disp, nd, &mingap);
            if (c > 6) bad++;
            if (c > w) w = c;
        }
        printf("settings and refresh rate changed while running: 200 random runs, violations %d, worst in any 1 s %d (limit 6)\n", bad, w);
        failed += bad;
    }
    printf(failed ? "FAIL: %d violation(s)\n" : "PASS: every setting and refresh rate stayed within its limit, and never above 6\n", failed);
    return failed != 0;
}
