// Shows a grey overlay when the detector reports photosensitive risk. The
// overlay stays up until the user dismisses it with Escape; the flashing
// stopping does not remove it.
//
// The X11 overlay code below is carried over from blue_overlay.c, with the
// fill colour changed from blue to grey. Showing and hiding is done by
// mapping and unmapping the window rather than by starting and killing a
// process, so the window is created once up front and appears immediately.
//
// The detector is not modified. This reads its stdout, passes every line
// through to the terminal, and watches for its risk marker. Escape dismisses
// the overlay; Ctrl-C quits.
//
//   <detector> | ./overlay_guard
//   ./overlay_guard -- <detector> [args]        (detector gets a clean exit)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#define DEFAULT_MARKER      "*** EPILEPSY RISK DETECTED! ***"
#define DEFAULT_HOLD_MS     1000
#define DEFAULT_COOLDOWN_MS 10000   /* snooze after a dismissal */
#define DEFAULT_GRAY        128     /* 0-255, mid grey */

/* Throttle mitigation, via the flip_intercept module. */
#define SYS_ARM             "/sys/kernel/flip_intercept/arm"
#define SYS_DISARM          "/sys/kernel/flip_intercept/disarm"
#define DEFAULT_THROTTLE_MS 200     /* >=167ms caps presentation at 6 fps */
#define THROTTLE_WATCHDOG   3000    /* kept short on purpose; see below */
#define THROTTLE_BEAT_MS    1000    /* refresh interval, well inside it */
#define DEFAULT_MIN_ENGAGED 3000
#define REEVAL_MS           500
#define POLL_MS             50
#define RAISE_EVERY_MS      500
#define LINE_MAX_LEN        8192

// Global variables for cleanup
Display *display = NULL;
Window overlay_window = 0;

static int  dry_run = 0;
static int  overlay_mapped = 0;
static long last_raise_ms = 0;
static int  gray_level = DEFAULT_GRAY;

enum mitigation { MIT_OVERLAY = 0, MIT_THROTTLE = 1, MIT_BOTH = 2 };
static int  mitigation     = MIT_OVERLAY;
static long throttle_ms    = DEFAULT_THROTTLE_MS;
static long min_engaged_ms = DEFAULT_MIN_ENGAGED;
static int  throttle_on    = 0;
static long throttle_since = 0;
static long throttle_beat  = 0;
static long reeval_until   = 0;
static int  throttle_warned = 0;
static long cooldown_ms = DEFAULT_COOLDOWN_MS;
static long snooze_noted_ms = 0;
static int  dismiss_requested = 0;

static volatile sig_atomic_t got_sigint = 0;
static void on_sigint(int sig) { (void)sig; got_sigint = 1; }

static int sysfs_write(const char *path, const char *val) {
    int fd;
    ssize_t n;

    if (dry_run) {              /* exercise the state machine, touch nothing */
        fprintf(stderr, "[guard] would write %s <- %.*s\n", path,
                (int)strcspn(val, "\n"), val);
        return 0;
    }
    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    n = write(fd, val, strlen(val));
    close(fd);
    return n < 0 ? -1 : 0;
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

void cleanup(int sig) {
    (void)sig;
    printf("Cleaning up overlay...\n");
    if (overlay_window && display) {
        XDestroyWindow(display, overlay_window);
    }
    if (display) {
        XCloseDisplay(display);
    }
    printf(" Overlay removed!\n");
}

/* Creates the overlay window, unmapped. Everything here is blue_overlay.c's
 * setup, in the same order, with XMapWindow deferred to overlay_show(). */
static int overlay_create(void) {
    Window root;
    XSetWindowAttributes attrs;
    XColor overlay_color;
    Colormap colormap;
    int screen;
    unsigned int width, height;

    // Open display
    display = XOpenDisplay(NULL);
    if (!display) {
        fprintf(stderr, "Error: Cannot open X display\n");
        fprintf(stderr, "Make sure you're running this in a graphical environment (not SSH)\n");
        return 1;
    }

    screen = DefaultScreen(display);
    root = RootWindow(display, screen);

    // Get screen dimensions
    width = DisplayWidth(display, screen);
    height = DisplayHeight(display, screen);

    printf("Screen size: %dx%d\n", width, height);
    printf("Creating grey overlay (level %d/255)...\n", gray_level);

    // Create colormap and blue color
    colormap = DefaultColormap(display, screen);

    // Create the neutral grey fill
    unsigned short g = (unsigned short)(gray_level * 257);  // 0-255 -> 0-65535
    overlay_color.red = g;
    overlay_color.green = g;
    overlay_color.blue = g;
    overlay_color.flags = DoRed | DoGreen | DoBlue;

    if (XAllocColor(display, colormap, &overlay_color) == 0) {
        fprintf(stderr, "❌ Error: Cannot allocate overlay color\n");
        XCloseDisplay(display);
        display = NULL;
        return 1;
    }

    // Set window attributes for full screen overlay
    attrs.background_pixel = overlay_color.pixel;
    attrs.override_redirect = True;  // Bypass window manager decorations
    attrs.save_under = False;
    attrs.backing_store = NotUseful;
    attrs.event_mask = ExposureMask | KeyPressMask;

    // Create full screen window that covers everything
    overlay_window = XCreateWindow(display, root,
                                  0, 0,                    // Top-left corner
                                  width, height,           // Full screen size
                                  0,                       // No border
                                  CopyFromParent,          // Same depth as parent
                                  InputOutput,             // Normal window
                                  CopyFromParent,          // Same visual as parent
                                  CWBackPixel | CWOverrideRedirect |
                                  CWSaveUnder | CWBackingStore | CWEventMask,
                                  &attrs);

    if (!overlay_window) {
        fprintf(stderr, "❌ Error: Cannot create overlay window\n");
        XCloseDisplay(display);
        display = NULL;
        return 1;
    }

    XSync(display, False);
    return 0;
}

/* A terminal Ctrl-C only reaches this process when the terminal has keyboard
 * focus, which it will not when a video player is in front. Grab Escape from
 * the X server while the overlay is up so the dismissal works regardless of
 * focus. Only Escape is grabbed, and only while the overlay is displayed, so
 * every other key behaves normally. */
static const unsigned int grab_mods[] = {
    0,
    LockMask,                               /* CapsLock on */
    Mod2Mask,                               /* NumLock on */
    LockMask | Mod2Mask
};

static void grab_dismiss_key(void) {
    if (dry_run || !display) return;
    KeyCode kc = XKeysymToKeycode(display, XK_Escape);
    if (!kc) return;
    for (size_t i = 0; i < sizeof grab_mods / sizeof grab_mods[0]; i++)
        XGrabKey(display, kc, grab_mods[i], DefaultRootWindow(display),
                 False, GrabModeAsync, GrabModeAsync);
    XSync(display, False);
}

static void ungrab_dismiss_key(void) {
    if (dry_run || !display) return;
    KeyCode kc = XKeysymToKeycode(display, XK_Escape);
    if (!kc) return;
    for (size_t i = 0; i < sizeof grab_mods / sizeof grab_mods[0]; i++)
        XUngrabKey(display, kc, grab_mods[i], DefaultRootWindow(display));
    XSync(display, False);
}

static void overlay_show(void) {
    if (overlay_mapped) return;
    overlay_mapped = 1;
    last_raise_ms = now_ms();
    if (dry_run) { fprintf(stderr, "[guard] would show overlay\n"); return; }

    // Make the window visible
    XMapWindow(display, overlay_window);

    // Raise to top and grab focus
    XRaiseWindow(display, overlay_window);

    // Force immediate display update
    XSync(display, False);
    XFlush(display);
    grab_dismiss_key();
    fprintf(stderr, "[guard] overlay shown (Esc to dismiss)\n");
}

static void overlay_hide(const char *why) {
    if (!overlay_mapped) return;
    overlay_mapped = 0;
    if (dry_run) { fprintf(stderr, "[guard] would remove overlay (%s)\n", why); return; }

    ungrab_dismiss_key();
    XUnmapWindow(display, overlay_window);
    XSync(display, False);
    XFlush(display);
    fprintf(stderr, "[guard] overlay removed (%s)\n", why);
}

/* blue_overlay.c's loop body: drain events, redraw on expose, and keep the
 * window on top. Called once per poll pass instead of every 50 ms sleep. */
static void overlay_service(void) {
    if (dry_run || !display) return;

    XEvent event;

    // Process X11 events
    while (XPending(display)) {
        XNextEvent(display, &event);

        // Redraw on expose
        if (event.type == Expose) {
            XClearWindow(display, overlay_window);
            XSync(display, False);
        }
        /* Grabbed Escape: dismiss regardless of which window has focus. */
        else if (event.type == KeyPress) {
            if (XLookupKeysym(&event.xkey, 0) == XK_Escape)
                dismiss_requested = 1;
        }
    }

    // Periodically ensure window stays on top
    if (overlay_mapped && now_ms() - last_raise_ms >= RAISE_EVERY_MS) {
        XRaiseWindow(display, overlay_window);
        XSync(display, False);
        last_raise_ms = now_ms();
    }
}

/* The kernel watchdog is deliberately short and refreshed from here, which
 * makes it a dead-man's switch: if this process dies, is killed, or hangs,
 * the throttle clears itself within THROTTLE_WATCHDOG ms. A long watchdog
 * would instead leave the display throttled for its whole duration. */
static void throttle_engage(void) {
    char cmd[80];
    long count = 3 * (THROTTLE_WATCHDOG / (throttle_ms > 0 ? throttle_ms : 1));

    if (count < 10)
        count = 10;
    snprintf(cmd, sizeof cmd, "throttle %ld %ld %d\n",
             count, throttle_ms, THROTTLE_WATCHDOG);

    if (sysfs_write(SYS_ARM, cmd) < 0) {
        if (!throttle_warned) {
            throttle_warned = 1;
            fprintf(stderr, "[guard] cannot write %s: %s\n",
                    SYS_ARM, strerror(errno));
            fprintf(stderr, "[guard] throttle needs root and the"
                            " flip_intercept module loaded\n");
        }
        return;
    }
    if (!throttle_on) {
        throttle_on = 1;
        throttle_since = now_ms();
        fprintf(stderr, "[guard] throttle engaged (%ldms/flip)\n", throttle_ms);
    }
    throttle_beat = now_ms();
}

static void throttle_release(const char *why) {
    if (!throttle_on)
        return;
    throttle_on = 0;
    sysfs_write(SYS_DISARM, "1\n");
    fprintf(stderr, "[guard] throttle released (%s)\n", why);
}

/* --- detector child (spawn mode only) ----------------------------------- */

static pid_t detector_pid = -1;
static int   detector_stdin_fd = -1;

static int detector_spawn(char **argv, int *out_fd) {
    int outp[2], inp[2];
    if (pipe(outp) < 0 || pipe(inp) < 0) { perror("[guard] pipe"); return -1; }
    pid_t p = fork();
    if (p < 0) { perror("[guard] fork detector"); return -1; }
    if (p == 0) {
        setpgid(0, 0);                   /* shield from the terminal's Ctrl-C */
        dup2(inp[0], STDIN_FILENO);      /* held open, so cin.get() blocks */
        dup2(outp[1], STDOUT_FILENO);
        close(inp[0]); close(inp[1]); close(outp[0]); close(outp[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "[guard] cannot exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(outp[1]); close(inp[0]);
    *out_fd = outp[0];
    detector_stdin_fd = inp[1];
    detector_pid = p;
    fprintf(stderr, "[guard] detector up (pid %d)\n", (int)p);
    return 0;
}

/* Stop the detector and keep relaying its output until it closes the pipe.
 * The detector prints its sampling-integrity summary during shutdown; if the
 * relay stops first, that output goes into a pipe nobody reads and is lost
 * when this process exits. */
static void detector_stop(int out_fd) {
    if (detector_pid < 0) return;

    if (detector_stdin_fd >= 0) {        /* the detector stops on Enter */
        ssize_t n = write(detector_stdin_fd, "\n", 1);
        (void)n;
        close(detector_stdin_fd);        /* and on EOF, if the newline is missed */
        detector_stdin_fd = -1;
    }

    char buf[4096];
    const long deadline = now_ms() + 3000;
    int eof = 0;
    while (!eof && now_ms() < deadline) {
        struct pollfd pfd = { .fd = out_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(out_fd, buf, sizeof buf);
            if (n > 0) {
                fwrite(buf, 1, (size_t)n, stdout);
                fflush(stdout);
            } else if (n == 0) {
                eof = 1;
            } else if (errno != EINTR && errno != EAGAIN) {
                break;
            }
        }
    }

    int status;
    for (int i = 0; i < 100; i++) {
        if (waitpid(detector_pid, &status, WNOHANG) == detector_pid) {
            detector_pid = -1;
            return;
        }
        usleep(10000);
    }
    kill(detector_pid, SIGTERM);
    waitpid(detector_pid, &status, 0);
    detector_pid = -1;
}

/* --- main --------------------------------------------------------------- */

static void usage(const char *me) {
    fprintf(stderr,
        "Usage:\n"
        "  %s [options] -- <detector> [detector args]   (recommended)\n"
        "  <detector> | %s [options]\n"
        "\nOptions:\n"
        "  --hold-ms N       quiet period that counts as an episode ending,"
        " measured\n"
        "                    only while the overlay is down (default %d)\n"
        "  --cooldown-ms N   after a dismissal, ignore risk for N ms"
        " (default %d)\n"
        "  --gray N          fill level 0-255, 0 black and 255 white"
        " (default %d)\n"
        "  --mitigation M    overlay | throttle | both (default overlay)\n"
        "  --throttle-ms N   hold per flip; >=167 caps presentation at 6 fps"
        " (default %d)\n"
        "  --min-engaged-ms N  minimum throttle duration, bounds toggling"
        " (default %d)\n"
        "  --marker STRING   detector line that means risk\n"
        "  --dry-run         log decisions without opening X or covering"
        " the screen\n"
        "  -h, --help        this text\n"
        "\nPress Escape to dismiss the overlay; it works whichever window has"
        " focus.\nThe flashing stopping does not remove it. A dismissal"
        " snoozes it, so\npersistent flashing is covered again after the"
        " cooldown. Ctrl-C quits.\n",
        me, me, DEFAULT_HOLD_MS, DEFAULT_COOLDOWN_MS, DEFAULT_GRAY,
        DEFAULT_THROTTLE_MS, DEFAULT_MIN_ENGAGED);
}

int main(int argc, char **argv) {
    long hold_ms = DEFAULT_HOLD_MS;
    const char *marker = DEFAULT_MARKER;
    char **det_argv = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--")) { if (i + 1 < argc) det_argv = &argv[i+1]; break; }
        else if (!strcmp(argv[i], "--hold-ms") && i+1 < argc)     hold_ms = atol(argv[++i]);
        else if (!strcmp(argv[i], "--cooldown-ms") && i+1 < argc) cooldown_ms = atol(argv[++i]);
        else if (!strcmp(argv[i], "--gray") && i+1 < argc)        gray_level = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--throttle-ms") && i+1 < argc)  throttle_ms = atol(argv[++i]);
        else if (!strcmp(argv[i], "--min-engaged-ms") && i+1 < argc) min_engaged_ms = atol(argv[++i]);
        else if (!strcmp(argv[i], "--mitigation") && i+1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "overlay"))       mitigation = MIT_OVERLAY;
            else if (!strcmp(m, "throttle")) mitigation = MIT_THROTTLE;
            else if (!strcmp(m, "both"))     mitigation = MIT_BOTH;
            else { fprintf(stderr, "[guard] --mitigation must be overlay|throttle|both\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--marker") && i+1 < argc)      marker = argv[++i];
        else if (!strcmp(argv[i], "--dry-run"))                   dry_run = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "[guard] unknown option: %s\n", argv[i]); usage(argv[0]); return 2; }
    }

    if (!dry_run && mitigation != MIT_THROTTLE && overlay_create() != 0)
        return 1;

    /* Ctrl-C quits, as it does in blue_overlay.c. The handler only raises a
     * flag so teardown happens in the main loop, where the key grab can be
     * released and the detector stopped, rather than inside a signal
     * handler. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;           /* no SA_RESTART: poll must see EINTR */
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int in_fd = STDIN_FILENO;
    if (det_argv && detector_spawn(det_argv, &in_fd) < 0) {
        if (!dry_run) cleanup(0);
        return 1;
    }

    fprintf(stderr, "[guard] watching for: %s\n", marker);
    fprintf(stderr, "[guard] Esc dismisses; dismissal snoozes %lds%s\n",
            cooldown_ms / 1000, dry_run ? " (dry run)" : "");

    char buf[LINE_MAX_LEN];
    size_t used = 0;
    long last_risk_ms = 0;
    long ov_snooze_until = 0, th_snooze_until = 0;
    int in_episode = 0, eof = 0;
    int xfd = (!dry_run && display) ? ConnectionNumber(display) : -1;

    while (1) {
        /* Escape dismisses the overlay; Ctrl-C quits. */
        if (got_sigint) {
            fprintf(stderr, "\n[guard] quitting\n");
            break;
        }

        /* Escape is progressive. With both layers active the first press
         * clears the overlay so the screen is usable, leaving the throttle
         * holding the content below the harmful rate; a second press gives up
         * the throttle too. */
        if (dismiss_requested) {
            long t = now_ms();

            dismiss_requested = 0;
            if (overlay_mapped) {
                overlay_hide("dismissed by Escape");
                ov_snooze_until = t + cooldown_ms;
                snooze_noted_ms = 0;
                if (throttle_on)
                    fprintf(stderr, "[guard] overlay cleared; throttle still"
                                    " holding the rate down (Esc again to"
                                    " release it)\n");
                else
                    fprintf(stderr, "[guard] monitoring continues; snoozed for"
                                    " %lds\n", cooldown_ms / 1000);
            } else if (throttle_on) {
                throttle_release("dismissed by Escape");
                th_snooze_until = t + cooldown_ms;
                fprintf(stderr, "[guard] throttle released; snoozed for"
                                " %lds\n", cooldown_ms / 1000);
            }
        }

        struct pollfd pfd[2];
        int nfd = 0;
        pfd[nfd].fd = in_fd; pfd[nfd].events = POLLIN; nfd++;
        if (xfd >= 0) { pfd[nfd].fd = xfd; pfd[nfd].events = POLLIN; nfd++; }
        int pr = eof ? 0 : poll(pfd, nfd, POLL_MS);
        if (pr < 0 && errno != EINTR) { perror("[guard] poll"); break; }

        if (pr > 0 && (pfd[0].revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(in_fd, buf + used, sizeof(buf) - used - 1);
            if (n > 0) {
                used += (size_t)n;
                buf[used] = '\0';
                char *start = buf, *nl;
                while ((nl = memchr(start, '\n', used - (size_t)(start - buf)))) {
                    *nl = '\0';
                    printf("%s\n", start);      /* detector output, untouched */
                    fflush(stdout);
                    if (strstr(start, marker)) {
                        last_risk_ms = now_ms();
                        in_episode = 1;
                    }
                    start = nl + 1;
                }
                size_t rest = used - (size_t)(start - buf);
                memmove(buf, start, rest);
                used = rest;
                if (used >= sizeof(buf) - 1) {
                    fwrite(buf, 1, used, stdout);
                    fflush(stdout);
                    used = 0;
                }
            } else if (n == 0) {
                eof = 1;
            } else if (errno != EINTR && errno != EAGAIN) {
                perror("[guard] read");
                break;
            }
        }

        long t = now_ms();
        int risk_now;

        /* While throttled, presentation is capped below the detector's
         * threshold, so risk reports stop whether or not the content is still
         * harmful. Letting the episode timer expire on that silence would
         * release the throttle, restore full rate, re-detect, and re-throttle
         * - an oscillation that is itself a luminance pattern. So the timer
         * only runs while the throttle is off. */
        if (throttle_on) {
            risk_now = 1;
        } else {
            risk_now = in_episode && (t - last_risk_ms) < hold_ms;
            if (!risk_now && in_episode) in_episode = 0;
        }

        const int may_overlay  = risk_now && t >= ov_snooze_until;
        const int may_throttle = risk_now && t >= th_snooze_until;

        if (mitigation == MIT_THROTTLE || mitigation == MIT_BOTH) {
            if (throttle_on) {
                if (t - throttle_beat >= THROTTLE_BEAT_MS)
                    throttle_engage();          /* refresh the watchdog */

                /* Hold for a minimum before looking again. This bounds how
                 * fast the throttle can toggle to roughly 0.3 Hz, far below
                 * the 3-60 Hz band that matters. */
                if (t - throttle_since >= min_engaged_ms) {
                    throttle_release("minimum duration elapsed, re-evaluating");
                    in_episode = 0;
                    reeval_until = t + REEVAL_MS;
                }
            } else if (may_throttle && t >= reeval_until) {
                throttle_engage();
            }
        }

        /* Show on risk and leave it up; only Escape takes it down. A dismissal
         * snoozes rather than disarms, so genuinely flashing content will be
         * covered again once the cooldown expires. */
        if ((mitigation == MIT_OVERLAY || mitigation == MIT_BOTH) && may_overlay) {
            overlay_show();
        } else if (risk_now && t < ov_snooze_until && mitigation != MIT_THROTTLE) {
            if (t - snooze_noted_ms > 2000) {
                snooze_noted_ms = t;
                fprintf(stderr, "[guard] risk reported, overlay snoozed"
                                " for another %lds\n",
                        (ov_snooze_until - t + 999) / 1000);
            }
        }

        // Keep the overlay active and on top
        overlay_service();

        /* The detector is gone, so there is nothing left to monitor. Tear the
         * overlay down on the way out: leaving the screen covered with no
         * detector behind it would be worse than clearing it. */
        if (eof) {
            fprintf(stderr, "[guard] detector output ended\n");
            break;
        }
        if (detector_pid > 0) {
            int status;
            if (waitpid(detector_pid, &status, WNOHANG) == detector_pid) {
                detector_pid = -1;
                eof = 1;
            }
        }
    }

    overlay_hide("shutting down");
    throttle_release("shutting down");
    detector_stop(in_fd);
    if (!dry_run) cleanup(0);
    return 0;
}
