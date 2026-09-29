// Detector side of flip_gate: takes each frame the kernel is holding at the
// page flip, runs the PRISM core on it, and writes back a verdict so the
// flip can be released.
//
// The proof-carrying core is not copied. It is included from
// Combined/combined_prism.cpp, so there is one copy of calcLumColor,
// checkLumColThresh, Frame and the macros; that file's main() is renamed out
// of the way. The per-frame loop body (combined_prism.cpp lines 431-516) is
// copied, because there it is fused to the /proc frame source. It must stay
// identical to the original apart from leading whitespace; check_core_copy.sh
// verifies that.
//
// Deviations from combined_prism.cpp, all in plumbing:
//   - frames come from /dev/flip_gate (mmap'd ring), not /proc/drm_fb_raw
//   - the event timestamp is the kernel's flip-request time, not the moment
//     userspace finished copying; it is the closest stamp to display time
//   - a verdict is written for every frame, including those the loop body
//     skips (first frame, geometry change), so the held flip is released

#define main prism_monitor_main
#include "../Combined/combined_prism.cpp"
#undef main

#include <algorithm>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>

#include "flip_gate_uapi.h"

// State used by the copied loop body, under the names it expects.
static int freqLum = 0, freqCol = 0;
static deque<TemporalTransitionEvent> oneSecEvents;
static bool hasFlash = false, hasRed = false;
static bool hasPreviousFrame = false;
static pthread_t threads[NTHREADS];
static ThreadData threadData[NTHREADS];
static int rows = 0, cols = 0;
static int minSafe = 0;
static int screenSize = 24, viewingDistance = 60;

// One frame through the detector. Returns the verdict flags.
static uint32_t evaluate(Mat work, double ts) {
    // The copied body uses `continue` to finish early with a frame. Inside
    // do { } while (0), `continue` jumps to the (false) condition, which ends
    // the block - the same effect as ending one iteration of the original loop.
    do {
        // BEGIN COPY combined_prism.cpp:431-516
        // Update resolution if changed
        if (work.rows != rows || work.cols != cols) {
            rows = work.rows;
            cols = work.cols;
            f[0] = Frame(rows, cols);
            f[1] = Frame(rows, cols);
            oneSecEvents.clear();
            freqLum = freqCol = 0;
            hasPreviousFrame = false;

            // Calculate minimum safe area
            double pd = (screenSize == -1) ? 0 : pixelDensity(cols, rows, screenSize);
            minSafe = (viewingDistance == -1) ? 0.25 * rows * cols
                                              : minSafeArea(viewingDistance, pd);
            cout << "Detector geometry " << cols << "x" << rows
                 << ", minSafeArea=" << minSafe << " px" << endl;
            continue;
        }

        // Multi-threaded luminance and color calculation
        for (int i = 0; i < NTHREADS; i++) {
            threadData[i] = ThreadData{i, 0, 0, &work, rows, cols};
            if (pthread_create(&threads[i], nullptr, &calcLumColor, &threadData[i]) != 0)
                perror("Failed to create thread");
        }
        for (int i = 0; i < NTHREADS; i++)
            if (pthread_join(threads[i], nullptr) != 0) perror("Failed to join thread");

        /* The first decoded frame initializes the previous-frame state. */
        if (!hasPreviousFrame) {
            swap(f[0], f[1]);
            f[1] = Frame(rows, cols);
            hasPreviousFrame = true;
            continue;
        }

        // Multi-threaded harmful luminance and color differences check
        for (int i = 0; i < NTHREADS; i++) {
            threadData[i] = ThreadData{i, 0, 0, &work, rows, cols};
            if (pthread_create(&threads[i], nullptr, &checkLumColThresh, &threadData[i]) != 0)
                perror("Failed to create thread");
        }
        for (int i = 0; i < NTHREADS; i++)
            if (pthread_join(threads[i], nullptr) != 0) perror("Failed to join thread");

        // Aggregate results
        for (int i = 0; i < NTHREADS; i++) {
            f[1].harmfulLumCount += threadData[i].countLum;
            f[1].harmfulColCount += threadData[i].countCol;
        }

        /* Each accepted, area-qualified transition is one half flash. */
        const bool lumTransition = f[1].harmfulLumCount > minSafe;
        const bool colTransition = f[1].harmfulColCount > minSafe;
        const double currentTime = ts;
        oneSecEvents.push_back({currentTime, lumTransition, colTransition});
        eventsEmitted++;
        if (lumTransition) freqLum++;
        if (colTransition) freqCol++;

        /* Retain an inclusive one-second transition window. */
        while (!oneSecEvents.empty() &&
               currentTime - oneSecEvents.front().timestamp > 1.0) {
            if (oneSecEvents.front().luminance) freqLum--;
            if (oneSecEvents.front().color) freqCol--;
            oneSecEvents.pop_front();
        }

        /* Conservatively apply the 3.5-flash bound at seven transition events. */
        if (freqLum > 6) hasFlash = true;
        if (freqCol > 6) hasRed = true;

        // Check frequency threshold
        if (freqLum > 6 || freqCol > 6) {
            epilepsy_detected = true;
            cout << "\n*** EPILEPSY RISK DETECTED! ***" << endl;
            cout << "Flash detected: " << (freqLum > 6) << endl;
            cout << "Red pattern detected: " << (freqCol > 6) << endl;
            cout << "Harmful luminance count: " << f[1].harmfulLumCount << endl;
            cout << "Harmful color count: " << f[1].harmfulColCount << endl;
            cout << "********************************\n" << endl;
        }

        /* Shift frames by 1 */
        swap(f[0], f[1]);
        f[1] = Frame(rows, cols);
        // END COPY
    } while (0);

    // Read the result back from state rather than touching the copied body.
    // After the shift, f[0] is the frame just evaluated; on the early exits
    // it is a fresh Frame whose counts are zero, which is the right answer.
    uint32_t flags = 0;
    if (hasPreviousFrame && f[0].harmfulLumCount > minSafe) flags |= FG_V_LUM;
    if (hasPreviousFrame && f[0].harmfulColCount > minSafe) flags |= FG_V_COL;
    if (freqLum > 6 || freqCol > 6) flags |= FG_V_RISK;
    return flags;
}

static void gateLoop(int fd, const uint8_t* ringBase) {
    cout << "Gate detector attached to " << FG_DEVICE << endl;

    vector<double> evalMs;
    uint64_t frames = 0, lastSeq = 0, base_ns = 0;
    uint64_t nLum = 0, nCol = 0, nRisk = 0;

    while (running) {
        pollfd p{fd, POLLIN, 0};
        int r = poll(&p, 1, 100);
        if (r <= 0) continue;

        fg_frame fr;
        ssize_t got = read(fd, &fr, sizeof(fr));
        if (got != (ssize_t)sizeof(fr)) continue;   // withdrawn, or interrupted

        const auto a = steady_clock::now();
        if (base_ns == 0) base_ns = fr.t_enter_ns;
        if (lastSeq != 0 && fr.seq > lastSeq + 1) missedFrames += fr.seq - lastSeq - 1;
        lastSeq = fr.seq;

        // Same conversion as combined_prism.cpp's capture thread.
        const uint8_t* px = ringBase + (size_t)fr.slot * FG_SLOT_BYTES;
        Mat bgr = convertBGR0toBGR(px, fr.width, fr.height);
        Mat work;
        bgr.convertTo(work, CV_32FC3);

        const double ts = (fr.t_enter_ns - base_ns) / 1e9;
        const uint32_t flags = evaluate(work, ts);

        fg_verdict v{fr.seq, flags, 0};
        if (write(fd, &v, sizeof(v)) != (ssize_t)sizeof(v))
            perror("verdict write");

        evalMs.push_back(duration<double, std::milli>(steady_clock::now() - a).count());
        frames++;
        if (flags & FG_V_LUM) nLum++;
        if (flags & FG_V_COL) nCol++;
        if (flags & FG_V_RISK) nRisk++;
    }

    sort(evalMs.begin(), evalMs.end());
    auto q = [&](double x) { return evalMs.empty() ? 0.0 : evalMs[min(evalMs.size() - 1, (size_t)(x * evalMs.size()))]; };
    cout << "\n=== gate detector ===" << endl;
    cout << "frames checked            : " << frames << endl;
    cout << "frames skipped (seq gaps) : " << missedFrames << endl;
    cout << "convert+detect per frame  : p50 " << q(0.5) << " ms, p95 " << q(0.95)
         << " ms, max " << (evalMs.empty() ? 0.0 : evalMs.back()) << " ms" << endl;
    cout << "lum / red transitions     : " << nLum << " / " << nCol << endl;
    cout << "frames with risk active   : " << nRisk << endl;
    cout << "latched: hasFlash=" << hasFlash << " hasRed=" << hasRed << endl;
    cout << "kernel-side timings       : cat /proc/flip_gate_samples (see summarize.sh)" << endl;
}

int main(int argc, char* argv[]) {
    const vector<string_view> args(argv, argv + argc);

    cout << "Flip-gate detector (PRISM core)" << endl;
    cout << "===============================" << endl;

    if (hasOpt(args, "-help") || hasOpt(args, "--help")) {
        cout << "Usage: " << argv[0]
             << " [-size <screen_inches|-1>] [-d <viewing_distance_cm|-1>]"
                " [-lut <path>] [-HDR]" << endl;
        return 0;
    }

    // BEGIN COPY combined_prism.cpp:555-582
    int screenSize      = hasOpt(args, "-size") ? atoi(getOpt(args, "-size").data()) : 24;
    int viewingDistance = hasOpt(args, "-d")    ? atoi(getOpt(args, "-d").data())    : 60;
    if (hasOpt(args, "-HDR")) { HDR = true; cout << "HDR mode enabled" << endl; }

    /* Prepare inverse gamma lookup table */
    const string lutCandidates[] = {
        hasOpt(args, "-lut") ? string(getOpt(args, "-lut")) : string(),
        "inverseGammaLUT.bin",
        "Combined/inverseGammaLUT.bin",
        "../Combined/inverseGammaLUT.bin",
        "../inverseGammaLUT.bin"
    };
    for (const auto& c : lutCandidates) {
        if (c.empty()) continue;
        ifstream probe(c, ios::binary);
        if (probe.good()) {
            probe.close();
            gammaLUT = readBinaryFile(c);
            cout << "Loaded inverse gamma LUT: " << c
                 << " (" << gammaLUT.size() << " entries)" << endl;
            break;
        }
    }
    if (gammaLUT.size() != LUT_SIZE) {
        cerr << "Could not load a " << LUT_SIZE << "-entry inverseGammaLUT.bin"
             << " (got " << gammaLUT.size() << "). Use -lut <path>." << endl;
        return 1;
    }
    // END COPY
    ::screenSize = screenSize;            // evaluate() reads the file-scope copies
    ::viewingDistance = viewingDistance;

    int fd = open(FG_DEVICE, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror("open " FG_DEVICE " (is flip_gate loaded with owner_uid=$(id -u)?)");
        return 1;
    }
    void* ringMap = mmap(nullptr, FG_SLOTS * FG_SLOT_BYTES, PROT_READ, MAP_SHARED, fd, 0);
    if (ringMap == MAP_FAILED) {
        perror("mmap " FG_DEVICE);
        close(fd);
        return 1;
    }

    t0 = steady_clock::now();
    cout << "screenSize=" << screenSize << "in viewingDistance="
         << viewingDistance << "cm" << endl;
    cout << "Gate is live while this runs. Press Enter to stop..." << endl;

    thread gate(gateLoop, fd, static_cast<const uint8_t*>(ringMap));
    cin.get();
    running = false;
    gate.join();

    munmap(ringMap, FG_SLOTS * FG_SLOT_BYTES);
    close(fd);          // detaches: the kernel turns the gate off
    cout << "Stopped. epilepsy_detected=" << epilepsy_detected.load() << endl;
    return 0;
}
