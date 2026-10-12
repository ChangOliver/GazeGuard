// Throttle simulation for flip_gate. Appended after the shims and the code
// extracted from flip_gate.c (see the Makefile), so it runs the module's
// own earliest_release() and ring update.
//
// Flip requests arrive at a given rate. The next one cannot come before the
// previous frame was let go, since Xorg is blocked meanwhile. Each frame
// carries a transition with a given probability, and a released frame
// appears at the next 60 Hz vblank. For every run it checks the displayed
// stream: at most 6 transitions in any one-second window (PRISM's inclusive
// window), and the longest hold. Observe mode is the control: it must
// exceed 6, or the check would be meaningless.
static const double VB = 1e9 / 60.0;
static u64 vblank_after(u64 t, u64 phase) { u64 k = (t - phase) / (u64)VB + 1; return phase + (u64)(k * VB); }

// One scenario: frames requested every `period_ns` (next request cannot come
// before the previous frame was let go, as Xorg is blocked), transition on
// every frame with probability p. Returns worst displayed count in any 1 s.
static int quiet = 0;
static int run(const char *name, int mode, u64 period_ns, double p, u64 dur_ns, unsigned seed) {
    srand(seed); tr_head = tr_count = 0;
    u64 t = 1000000000ULL, phase = rand() % (u64)VB, disp[200000]; int nd = 0;
    u64 maxhold = 0, capped = 0; int frames = 0;
    while (t < dur_ns) {
        u64 check = 12000000ULL + rand() % 4000000ULL;       /* 12-16 ms verdict */
        u64 now = t + check;
        bool tr = (rand() / (double)RAND_MAX) < p;
        u64 out = now;
        if (tr && mode != FG_MODE_OBSERVE) {
            u64 rel = earliest_release(mode, now), cap = now + (u64)MAX_PACE_MS * NSEC_PER_MSEC;
            if (rel > cap) { rel = cap; capped++; }
            out = rel + rand() % 300000;                      /* wake-up slack */
            tr_release[tr_head % WINDOW_N] = out; tr_head++; if (tr_count < WINDOW_N) tr_count++;
            if (out - now > maxhold) maxhold = out - now;
        }
        if (tr) disp[nd++] = vblank_after(out, phase);
        frames++;
        t = out + 1000000ULL > t + period_ns ? out + 1000000ULL : t + period_ns;
    }
    int worst = 0; double mingap = 1e18;
    for (int i = 0; i < nd; i++) {                            /* PRISM window: keep while now - ts <= 1.0 s */
        int c = 0; for (int j = i; j >= 0 && disp[i] - disp[j] <= 1000000000ULL; j--) c++;
        if (c > worst) worst = c;
        if (i && (disp[i] - disp[i-1]) / 1e6 < mingap) mingap = (disp[i] - disp[i-1]) / 1e6;
    }
    if (!quiet) printf("%-8s %-28s transitions shown %5d  worst in any 1 s: %2d  min gap %6.1f ms  longest hold %6.1f ms  capped %llu  %s\n",
           mode == FG_MODE_SPACING ? "spacing" : mode == FG_MODE_WINDOW ? "window" : "observe", name,
           nd, worst, nd > 1 ? mingap : 0, maxhold / 1e6, (unsigned long long)capped,
           mode == FG_MODE_OBSERVE ? "" : worst <= 6 ? "OK" : "VIOLATION");
    return worst * 100000 + (int)(maxhold / 1000000);
}

/* The most transitions any one-second window can show under a setting. In
 * spacing mode, releases are >= s apart and each appears up to one refresh
 * later, so a 1 s window holds at most floor((1000 + 16.7) / s) + 1; that is
 * 6 at the 170 ms floor. In window mode it is n. */
static int allowed(int mode) {
    if (mode == FG_MODE_WINDOW) return (int)window_n;
    return (int)((1000.0 + 1000.0 / 60) / spacing_ms) + 1;
}

int main(void) {
    const u64 S = 60000000000ULL;
    int failed = 0;
    /* fixed scenarios at the defaults; observe is the control and must exceed 6 */
    for (int mode = 0; mode < 3; mode++) {
        int lim = mode == FG_MODE_OBSERVE ? 1 << 30 : allowed(mode);
        if (run("60 fps, every frame flashes", mode, 16666667, 1.0, S, 1) / 100000 > lim) failed++;
        if (run("30 fps, every frame flashes", mode, 33333333, 1.0, S, 2) / 100000 > lim) failed++;
        if (run("60 fps, 30% frames flash", mode, 16666667, 0.3, S, 3) / 100000 > lim) failed++;
        if (run("30 fps, 5% (scene cuts)", mode, 33333333, 0.05, S, 4) / 100000 > lim) failed++;
        if (run("60 fps, 12% frames flash", mode, 16666667, 0.12, S, 5) / 100000 > lim) failed++;
    }
    /* every user-selectable setting, with random frame rates (25-125 fps) and
     * flash probabilities */
    quiet = 1;
    const unsigned spacings[] = { 170, 200, 250, 333, 500, 750, 1000 };
    for (unsigned k = 0; k < sizeof spacings / sizeof *spacings; k++) {
        spacing_ms = spacings[k];
        int bad = 0, worst = 0, hold = 0;
        for (unsigned seed = 1; seed <= 100; seed++) {
            srand(seed * 7919);
            u64 period = 8000000ULL + rand() % 32000000ULL; double p = (rand() % 1000) / 1000.0;
            int r = run("stress", FG_MODE_SPACING, period, p, 30000000000ULL, seed);
            if (r / 100000 > allowed(FG_MODE_SPACING) || r / 100000 > 6) bad++;
            if (r / 100000 > worst) worst = r / 100000;
            if (r % 100000 > hold) hold = r % 100000;
        }
        printf("spacing %4u ms: 100 random runs, violations %d, worst in any 1 s %d (limit %d), longest hold %d ms\n",
               spacings[k], bad, worst, allowed(FG_MODE_SPACING), hold);
        failed += bad;
    }
    spacing_ms = 200;
    for (unsigned n = 1; n <= 6; n++) {
        window_n = n;
        int bad = 0, worst = 0, hold = 0;
        for (unsigned seed = 1; seed <= 100; seed++) {
            srand(seed * 7919);
            u64 period = 8000000ULL + rand() % 32000000ULL; double p = (rand() % 1000) / 1000.0;
            int r = run("stress", FG_MODE_WINDOW, period, p, 30000000000ULL, seed);
            if (r / 100000 > (int)n) bad++;
            if (r / 100000 > worst) worst = r / 100000;
            if (r % 100000 > hold) hold = r % 100000;
        }
        printf("window  n=%u     : 100 random runs, violations %d, worst in any 1 s %d (limit %u), longest hold %d ms\n",
               n, bad, worst, n, hold);
        failed += bad;
    }
    /* settings changed while running: every second, switch to a random mode,
     * spacing and window count, as the settings window can at any time */
    {
        int bad = 0, worst = 0;
        for (unsigned seed = 1; seed <= 200; seed++) {
            srand(seed * 104729);
            tr_head = tr_count = 0;
            u64 t = 1000000000ULL, phase = rand() % (u64)VB, next_switch = t;
            static u64 disp[400000]; int nd = 0, mode = FG_MODE_SPACING;
            double p = 0.3 + (rand() % 700) / 1000.0;
            u64 period = 8000000ULL + rand() % 32000000ULL;
            while (t < 30000000000ULL) {
                if (t >= next_switch) {
                    mode = rand() % 2 ? FG_MODE_SPACING : FG_MODE_WINDOW;
                    spacing_ms = 170 + rand() % 831;
                    window_n = 1 + rand() % 6;
                    next_switch = t + 200000000ULL + rand() % 1000000000ULL;
                }
                u64 now = t + 12000000ULL + rand() % 4000000ULL, out = now;
                if ((rand() / (double)RAND_MAX) < p) {
                    u64 rel = earliest_release(mode, now), cap = now + (u64)MAX_PACE_MS * NSEC_PER_MSEC;
                    if (rel > cap) rel = cap;
                    out = rel + rand() % 300000;
                    tr_release[tr_head % WINDOW_N] = out; tr_head++; if (tr_count < WINDOW_N) tr_count++;
                    disp[nd++] = vblank_after(out, phase);
                }
                t = out + 1000000ULL > t + period ? out + 1000000ULL : t + period;
            }
            int w = 0;
            for (int i = 0; i < nd; i++) { int c = 0; for (int j = i; j >= 0 && disp[i] - disp[j] <= 1000000000ULL; j--) c++; if (c > w) w = c; }
            if (w > 6) bad++;
            if (w > worst) worst = w;
        }
        printf("settings changed while running: 200 random runs, violations %d, worst in any 1 s %d (limit 6)\n", bad, worst);
        failed += bad;
    }
    printf(failed ? "FAIL: %d violation(s)\n" : "PASS: every setting stayed within its limit, and never above 6\n", failed);
    return failed != 0;
}
