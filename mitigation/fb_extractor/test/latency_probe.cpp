// How far behind the screen the mitigation's detector runs.
//
// This is epilepsy_monitor's pipeline with timestamps added. The capture loop
// below mirrors framebufferCaptureThread: the same 16 ms deadline pacing, the
// same readFramebufferInfo, the same /proc/drm_fb_raw read, and the same
// convertBGR0toBGR + convertTo, all called from ../../detector/detector.cpp.
// Frames are handed to a detection thread that runs evaluate(), a copy of one
// iteration of that file's detectionThread loop. The published-latest handoff
// is the same, so frames can be skipped exactly as in the real detector.
//
// Added: one extra read of /proc/drm_fb_pixels per iteration, to get the
// newest capture's kernel timestamp. The module stamps a capture when its
// framebuffer is created, with ktime_get_ns(), which is CLOCK_MONOTONIC, so
// age = now - stamp. Framebuffer creation precedes display, so every age
// here is an upper bound on the delay after the frame reached the screen.
//
// Needs drm_fb_pixel_extractor loaded, and must not run alongside
// epilepsy_monitor. Usage: ./latency_probe [out.csv], play content, press Enter.
#include "detector_nomain.cpp"   // ../../detector/detector.cpp, main() renamed (Makefile)
#include <algorithm>
#include <cstdio>

#define FG_V_LUM  1u
#define FG_V_COL  2u
#define FG_V_RISK 4u

// One iteration of the detection loop of ../../detector/detector.cpp
// (detectionThread), as a function, so each frame can be timed.
// Detection state carried from frame to frame.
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
    // The body below is one iteration of PRISM's detection loop. It uses
    // `continue` to finish early with a frame. Inside do { } while (0),
    // `continue` jumps to the (false) condition, which ends the block.
    do {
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
    } while (0);

    // Read the result back from state rather than touching the loop body.
    // After the shift, f[0] is the frame just evaluated; on the early exits
    // it is a fresh Frame whose counts are zero, which is the right answer.
    uint32_t flags = 0;
    if (hasPreviousFrame && f[0].harmfulLumCount > minSafe) flags |= FG_V_LUM;
    if (hasPreviousFrame && f[0].harmfulColCount > minSafe) flags |= FG_V_COL;
    if (freqLum > 6 || freqCol > 6) flags |= FG_V_RISK;
    return flags;
}


static uint64_t monoNs() {
    timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}

// Newest capture with pixel data, display-sized - the one drm_fb_raw serves.
static uint64_t newestCaptureNs() {
    ifstream f(PROC_FB_INFO);
    string line; uint64_t ts = 0, best = 0; unsigned w = 0, h = 0;
    auto commit = [&](bool pixels) { if (pixels && w >= MIN_FB_WIDTH && h >= MIN_FB_HEIGHT) best = max(best, ts); };
    while (getline(f, line)) {
        if (line.compare(0, 8, "Capture ") == 0) { ts = 0; w = h = 0; }
        else if (line.find("Timestamp:") != string::npos) sscanf(line.c_str(), " Timestamp: %lu", &ts);
        else if (line.find("Dimensions:") != string::npos) sscanf(line.c_str(), " Dimensions: %ux%u", &w, &h);
        else if (line.find("Pixel data:") != string::npos)
            commit(line.find("NOT AVAILABLE") == string::npos && line.find("AVAILABLE") != string::npos);
    }
    return best;
}

struct Rec { uint64_t created, info, raw, conv, verdict; uint32_t flags; bool fresh; };
static Rec pubRec;
static vector<Rec> recs;
static uint64_t probeSeq = 0;

static void captureLoop() {
    uint64_t lastCreated = 0;
    while (running) {
        const auto deadline = steady_clock::now() + milliseconds(FRAME_INTERVAL_MS);
        FramebufferInfo info = readFramebufferInfo();
        if (!info.valid) { staleInfo++; this_thread::sleep_for(milliseconds(100)); continue; }
        Rec r{};
        r.created = newestCaptureNs();
        r.info = monoNs();
        ifstream fb_file(PROC_FB_PATH, ios::binary);
        if (!fb_file.is_open()) { this_thread::sleep_for(milliseconds(100)); continue; }
        size_t expected = (size_t)info.width * info.height * 4;
        vector<uint8_t> raw(expected);
        fb_file.read(reinterpret_cast<char*>(raw.data()), expected);
        size_t got = fb_file.gcount();
        fb_file.close();
        r.raw = monoNs();
        if (got < expected) { shortReads++; this_thread::sleep_until(deadline); continue; }
        Mat bgr = convertBGR0toBGR(raw.data(), info.width, info.height);
        Mat f32;
        bgr.convertTo(f32, CV_32FC3);
        r.conv = monoNs();
        r.fresh = r.created != lastCreated;
        lastCreated = r.created;
        {
            lock_guard<mutex> lk(frame_mutex);
            published.data = f32;
            published.timestamp = nowSeconds();
            published.seq = ++probeSeq;
            pubRec = r;
        }
        frame_ready.notify_one();
        this_thread::sleep_until(deadline);
    }
    frame_ready.notify_all();
}

static void detectLoop() {
    uint64_t lastSeq = 0;
    while (running) {
        Mat work; double ts; uint64_t seq; Rec r;
        {
            unique_lock<mutex> lk(frame_mutex);
            frame_ready.wait(lk, [&] { return published.seq != lastSeq || !running; });
            if (!running) break;
            work = published.data; ts = published.timestamp; seq = published.seq; r = pubRec;
        }
        if (lastSeq != 0 && seq > lastSeq + 1) missedFrames += seq - lastSeq - 1;
        lastSeq = seq;
        r.flags = evaluate(work, ts);
        r.verdict = monoNs();
        recs.push_back(r);
    }
}

static void pct(const char* name, vector<double> v) {
    if (v.empty()) { printf("  %-40s (no data)\n", name); return; }
    sort(v.begin(), v.end());
    auto q = [&](double p) { return v[min(v.size() - 1, (size_t)(p * v.size()))]; };
    printf("  %-40s min %7.2f  p50 %7.2f  p95 %7.2f  max %7.2f  (n=%zu)\n", name, v[0], q(.5), q(.95), v.back(), v.size());
}

int main(int argc, char* argv[]) {
    const char* csv = argc > 1 ? argv[1] : "latency.csv";
    gammaLUT = readBinaryFile(LUT_PATH);
    if (gammaLUT.size() != LUT_SIZE) { fprintf(stderr, "no LUT\n"); return 1; }
    ::screenSize = 24; ::viewingDistance = 60;
    if (!ifstream(PROC_FB_INFO).is_open()) { fprintf(stderr, "capture module not loaded\n"); return 1; }
    t0 = steady_clock::now();
    printf("Probing. Play the content, then press Enter to stop.\n");
    thread cap(captureLoop), det(detectLoop);
    cin.get();
    running = false; frame_ready.notify_all();
    cap.join(); det.join();

    FILE* o = fopen(csv, "w");
    fprintf(o, "created_ns,info_ns,raw_ns,conv_ns,verdict_ns,fresh,flags\n");
    for (auto& r : recs) fprintf(o, "%lu,%lu,%lu,%lu,%lu,%d,%u\n", r.created, r.info, r.raw, r.conv, r.verdict, r.fresh, r.flags);
    fclose(o);

    vector<double> aInfo, aRaw, aConv, aVer, fInfo, fRaw, fConv, fVer, stRead, stConv, stDet, gaps;
    size_t fresh = 0; uint64_t prevCreated = 0;
    for (auto& r : recs) {
        if (!r.created) continue;
        auto age = [&](uint64_t t) { return (double)(t - r.created) / 1e6; };
        aInfo.push_back(age(r.info)); aRaw.push_back(age(r.raw)); aConv.push_back(age(r.conv)); aVer.push_back(age(r.verdict));
        stRead.push_back((r.raw - r.info) / 1e6); stConv.push_back((r.conv - r.raw) / 1e6); stDet.push_back((r.verdict - r.conv) / 1e6);
        if (r.fresh) {
            fresh++;
            fInfo.push_back(age(r.info)); fRaw.push_back(age(r.raw)); fConv.push_back(age(r.conv)); fVer.push_back(age(r.verdict));
            if (prevCreated && r.created - prevCreated < 1000000000ull) gaps.push_back((r.created - prevCreated) / 1e6);
            prevCreated = r.created;
        }
    }
    printf("\nframes evaluated: %zu, of which new captures: %zu (%.1f%% duplicates); skipped by detector: %lu\n",
           recs.size(), fresh, recs.empty() ? 0 : 100.0 * (recs.size() - fresh) / recs.size(), (unsigned long)missedFrames);
    printf("\nAge of a NEW frame (ms since its framebuffer was created) - the detector's delay:\n");
    pct("when capture info read", fInfo); pct("after /proc/drm_fb_raw read", fRaw);
    pct("after pixel conversion", fConv); pct("verdict ready", fVer);
    printf("\nAge at every read, new or duplicate (same definition as the 2026-09-14 table):\n");
    pct("when capture info read", aInfo); pct("after /proc/drm_fb_raw read", aRaw); pct("after pixel conversion", aConv);
    printf("\nStage costs (ms):\n");
    pct("/proc/drm_fb_raw read (8.3 MB)", stRead); pct("pixel conversion", stConv); pct("detection, incl. queue wait", stDet);
    printf("\n"); pct("interval between new captures", gaps);
    printf("\nraw per-frame data: %s\n", csv);
}
