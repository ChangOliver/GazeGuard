// GazeGuard prevention detector (gate_detector): takes each frame the
// flip_gate kernel module is holding at the page flip, runs PRISM's detection
// core on it, and writes back a verdict so the flip can be released or paced.
//
// Self-contained: it does not depend on the mitigation side of the
// repository. The proof-carrying core below (Frame, ThreadData,
// TemporalTransitionEvent, inverseGammaFast, calcLumColor, checkLumColThresh,
// the NTHREADS/pixelDensity/minSafeArea macros, and the event/window/
// threshold block in evaluate()) is PRISM's CPU detector (PRISM/CPU_version/
// main.cpp in the PRISM artifact), with only the deviations documented in
// docs/prism-port-notes.md. check_prism_core.sh verifies that against PRISM's
// own source, and inverseGammaLUT.bin against PRISM's table.
//
// Plumbing that differs from PRISM:
//   - frames come from /dev/flip_gate (mmap'd ring) instead of a video file
//   - the event timestamp is the kernel's flip-request time, the closest
//     stamp to display time, instead of frameIndex / fps
//   - a verdict is written for every frame, including those the loop body
//     skips (first frame, geometry change), so the held flip is released
//   - on a frame marked resync, per-pixel transition state restarts
//     (prevention/flip_gate/flip_gate.c, "Which frames the detector could not
//     have judged")

#include <iostream>
#include <fstream>
#include <vector>
#include <deque>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <unistd.h>
#include <pthread.h>

#include <opencv2/opencv.hpp>

using namespace std;
using namespace std::chrono;
using namespace cv;

#include <algorithm>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>

#include "../flip_gate/flip_gate_uapi.h"

#define NTHREADS    24
#define pixelDensity(w, h, s) sqrt(w*w + h*h) / s
#define minSafeArea(vd, pd)  vd*vd*pd*pd*0.1745*0.1309*0.25   // Technique G176: Keeping the flashing area small enough

// Frame structure for epilepsy detection
struct Frame {
    Mat I;              // Luminance
    Mat Rr;             // Red ratio
    Mat_<Point2f> S;    // Chromaticity coordinates
    int harmfulLumCount, harmfulColCount;
    Mat_<bool> isIncLum, isDecLum;
    Mat_<bool> isIncCol, isDecCol;

    Frame(int resolution_h, int resolution_w){
        I = Mat(resolution_h, resolution_w, CV_32F);
        Rr = Mat(resolution_h, resolution_w, CV_32F);
        S = Mat_<Point2f>(resolution_h, resolution_w, Point2f(0.0f, 0.0f));
        harmfulLumCount = harmfulColCount = 0;
        isIncLum = Mat_<bool>(resolution_h, resolution_w, false);
        isDecLum = Mat_<bool>(resolution_h, resolution_w, false);
        isIncCol = Mat_<bool>(resolution_h, resolution_w, false);
        isDecCol = Mat_<bool>(resolution_h, resolution_w, false);
    };

    Frame(){}; // default constructor
};
struct ThreadData {
    int index;
    int countLum, countCol;
    const Mat* framePtr;
    int resolution_h;
    int resolution_w;
};

struct TemporalTransitionEvent {
    double timestamp;
    bool luminance;
    bool color;
};

// Global variables
Frame f[2];
bool HDR = false;
constexpr int LUT_SIZE = 256;
vector<float> gammaLUT;

static atomic<bool> running(true);
static atomic<bool> epilepsy_detected(false);
static uint64_t missedFrames = 0;
static uint64_t eventsEmitted = 0;
static steady_clock::time_point t0;

/* Fast inverse gamma correction using the lookup table */
inline float inverseGammaFast(float value) {

    if (value < 0)              return gammaLUT[0];
    else if (value >= LUT_SIZE) return gammaLUT[LUT_SIZE - 1];
    return gammaLUT[(int)value];
}

static vector<float> readBinaryFile(const string& fileName) {
    vector<float> ret;
    float v;
    ifstream in(fileName, std::ios::binary);
    while (in.read(reinterpret_cast<char*>(&v), sizeof(float))) {
        ret.push_back(v);
    }
    return ret;
}

/* Calculate luminance and color of pixels */
void* calcLumColor(void* arg) {

    ThreadData* threadData = static_cast<ThreadData*>(arg);
    int index = threadData->index; // thread number
    const Mat& frame = *threadData->framePtr;
    const int resolution_h = threadData->resolution_h;
    const int resolution_w = threadData->resolution_w;
    int rowsPerThread = ceil(static_cast<double>(resolution_h) / NTHREADS);
    int startRow = index * rowsPerThread;
    int endRow = min(startRow + rowsPerThread, resolution_h);

    /* Process row group */
    for (int i = startRow; i < endRow; i++) {

        /* Set pointer position */
        const Vec3f *pixelRow = frame.ptr<Vec3f>(i);
        auto *I_Row = f[1].I.ptr<float>(i);
        auto *Rr_Row = f[1].Rr.ptr<float>(i);
        auto *S_Row = f[1].S.ptr<Point2f>(i);

        /* Process pixels */
        for (int j = 0; j < resolution_w; j++) {

            const Vec3f &pixel = pixelRow[j];

            /* Inverse Gamma Correction */
            float r = inverseGammaFast(pixel[2]); // Red channel
            float g = inverseGammaFast(pixel[1]); // Green channel
            float b = inverseGammaFast(pixel[0]); // Blue channel

            /* CIE XYZ color space conversion */
            float X = b * 0.1804375 + g * 0.3575761 + r * 0.4124564;
            float Y = b * 0.0721750 + g * 0.7151522 + r * 0.2126729;
            float Z = b * 0.9503041 + g * 0.1191920 + r * 0.0193339;

            /* Get chromaticity coordinates */
            S_Row[j].x = (X+Y+Z==0)? 0 : (4 * X) / (X + 15 * Y + 3 * Z);
            S_Row[j].y = (X+Y+Z==0)? 0 : (9 * Y) / (X + 15 * Y + 3 * Z);

            I_Row[j] = Y; // luminance calculation
            Rr_Row[j] = (r+g+b==0)? 0 : r / (r + g + b); // red ratio calculation
        }
    }

    return nullptr;
}

void* checkLumColThresh(void* arg) {

    ThreadData* threadData = static_cast<ThreadData*>(arg);
    int index = threadData->index; // thread number
    const int resolution_h = threadData->resolution_h;
    const int resolution_w = threadData->resolution_w;
    int rowsPerThread = ceil(static_cast<double>(resolution_h) / NTHREADS);
    int startRow = index * rowsPerThread;
    int endRow = min(startRow + rowsPerThread, resolution_h);

    int countLum = 0, countCol = 0;

    for (int i = startRow; i < endRow; i++){

        auto *I1_Row = f[0].I.ptr<float>(i);
        auto *Rr1_Row = f[0].Rr.ptr<float>(i);
        auto *S1_Row = f[0].S.ptr<Point2f>(i);
        auto *I2_Row = f[1].I.ptr<float>(i);
        auto *Rr2_Row = f[1].Rr.ptr<float>(i);
        auto *S2_Row = f[1].S.ptr<Point2f>(i);

        auto *isIncLum1_Row = f[0].isIncLum.ptr<bool>(i);
        auto *isIncCol1_Row = f[0].isIncCol.ptr<bool>(i);
        auto *isDecLum1_Row = f[0].isDecLum.ptr<bool>(i);
        auto *isDecCol1_Row = f[0].isDecCol.ptr<bool>(i);
        auto *isIncLum2_Row = f[1].isIncLum.ptr<bool>(i);
        auto *isIncCol2_Row = f[1].isIncCol.ptr<bool>(i);
        auto *isDecLum2_Row = f[1].isDecLum.ptr<bool>(i);
        auto *isDecCol2_Row = f[1].isDecCol.ptr<bool>(i);

        for (int j = 0; j < resolution_w; j++) {
            float dx = S1_Row[j].x - S2_Row[j].x;
            float dy = S1_Row[j].y - S2_Row[j].y; 

            bool isHarmfulLum = (abs(I1_Row[j]-I2_Row[j]) >= 0.1) && (I1_Row[j] < 0.8 || I2_Row[j] < 0.8);
            bool isHarmfulCol = (Rr1_Row[j] >= 0.8 || Rr2_Row[j] >= 0.8) && ((dx*dx + dy*dy) > 0.04); // avoid sqrt for speed

            /* Michaelson contrast for HDR*/
            if (HDR){
                isHarmfulLum = isHarmfulLum || ((abs(I1_Row[j]-I2_Row[j])/(I1_Row[j]+I2_Row[j]) > 0.05882352941) && (I1_Row[j] >= 0.8 && I2_Row[j] >= 0.8)); // 0.0588235294118
            }    

            if (isHarmfulLum){
                isIncLum2_Row[j] = (I1_Row[j] < I2_Row[j]);
                isDecLum2_Row[j] = (I1_Row[j] > I2_Row[j]);
                const bool hasCurrentDirection =
                    isIncLum2_Row[j] || isDecLum2_Row[j];
                const bool firstDirection = !isIncLum1_Row[j] && !isDecLum1_Row[j];
                const bool reversedDirection =
                    (isIncLum1_Row[j] && isDecLum2_Row[j]) ||
                    (isDecLum1_Row[j] && isIncLum2_Row[j]);
                if (hasCurrentDirection && (firstDirection || reversedDirection)){
                    countLum += 1;
                }
                if (!hasCurrentDirection) {
                    isIncLum2_Row[j] = isIncLum1_Row[j];
                    isDecLum2_Row[j] = isDecLum1_Row[j];
                }
            }
            else{
                isIncLum2_Row[j] = isIncLum1_Row[j];
                isDecLum2_Row[j] = isDecLum1_Row[j];
            }
            if (isHarmfulCol){
                isIncCol2_Row[j] = (Rr1_Row[j] < Rr2_Row[j]);
                isDecCol2_Row[j] = (Rr1_Row[j] > Rr2_Row[j]);
                const bool hasCurrentDirection =
                    isIncCol2_Row[j] || isDecCol2_Row[j];
                const bool firstDirection = !isIncCol1_Row[j] && !isDecCol1_Row[j];
                const bool reversedDirection =
                    (isIncCol1_Row[j] && isDecCol2_Row[j]) ||
                    (isDecCol1_Row[j] && isIncCol2_Row[j]);
                if (hasCurrentDirection && (firstDirection || reversedDirection)){
                    countCol += 1;
                }
                if (!hasCurrentDirection) {
                    isIncCol2_Row[j] = isIncCol1_Row[j];
                    isDecCol2_Row[j] = isDecCol1_Row[j];
                }
            } 
            else{
                isIncCol2_Row[j] = isIncCol1_Row[j];
                isDecCol2_Row[j] = isDecCol1_Row[j];
            }
        }
    }

    threadData->countLum = countLum;
    threadData->countCol = countCol;

    return nullptr;
}

// Convert BGR0 to BGR for OpenCV
static Mat convertBGR0toBGR(const uint8_t* bgr0_data, int width, int height) {
    Mat bgr_frame(height, width, CV_8UC3);

    for (int y = 0; y < height; y++) {
        uint8_t* dst = bgr_frame.ptr<uint8_t>(y);
        const uint8_t* src = bgr0_data + (size_t)y * width * 4;  // BGR0 = 4 bytes per pixel

        for (int x = 0; x < width; x++) {
            // BGR0 format: [B][G][R][0] - copy first 3 bytes, skip padding
            dst[x * 3 + 0] = src[x * 4 + 0]; // B
            dst[x * 3 + 1] = src[x * 4 + 1]; // G
            dst[x * 3 + 2] = src[x * 4 + 2]; // R
            // Skip src[x * 4 + 3] - padding byte
        }
    }

    return bgr_frame;
}

static string_view getOpt(const vector<string_view>& a, string_view name) {
    for (auto it = a.begin(); it != a.end(); ++it)
        if (*it == name && it + 1 != a.end()) return *(it + 1);
    return "";
}
static bool hasOpt(const vector<string_view>& a, string_view name) {
    for (const auto& s : a) if (s == name) return true;
    return false;
}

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

        // Same conversion as detector.cpp's capture thread.
        const uint8_t* px = ringBase + (size_t)fr.slot * FG_SLOT_BYTES;
        Mat bgr = convertBGR0toBGR(px, fr.width, fr.height);
        Mat work;
        bgr.convertTo(work, CV_32FC3);

        // The kernel sets resync when this frame cannot be judged against the
        // frame shown before it. Treat it like the first frame: no comparison,
        // and every pixel's transition state starts afresh, so later verdicts
        // can only over-count PRISM's transitions (flip_gate.c, Resync).
        if (fr.resync) hasPreviousFrame = false;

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

    int screenSize      = hasOpt(args, "-size") ? atoi(getOpt(args, "-size").data()) : 24;
    int viewingDistance = hasOpt(args, "-d")    ? atoi(getOpt(args, "-d").data())    : 60;
    if (hasOpt(args, "-HDR")) { HDR = true; cout << "HDR mode enabled" << endl; }

    /* Prepare inverse gamma lookup table */
    const string lutCandidates[] = {
        hasOpt(args, "-lut") ? string(getOpt(args, "-lut")) : string(),
        "inverseGammaLUT.bin",
        "prevention/detector/inverseGammaLUT.bin",
        "detector/inverseGammaLUT.bin",
        "../detector/inverseGammaLUT.bin"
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
