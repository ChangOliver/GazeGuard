// Real-time framebuffer epilepsy monitor using the PRISM detection core.
//
// The detection algorithm is formally specified and proved in PRISM's rocq/
// directory (luminance_new.v, redflash.v, flash_area_new.v,
// flash_frequency.v, VideoProcessor.v). Everything between the
// "PRISM CORE - VERBATIM" markers below is copied unchanged from
// PRISM/CPU_version/main.cpp. Do not alter it: any change invalidates the
// proofs and they would have to be redone.
//
// What differs from PRISM is the frame source only. PRISM reads a video file
// with cv::VideoCapture at a constant container frame rate; this reads live
// frames from the DRM framebuffer extractor module via /proc. Three
// consequences, all confined to plumbing:
//
//   1. Timestamps come from a monotonic clock at capture time rather than
//      frameIndex/fps. flash_frequency.v treats event times abstractly as
//      ordered timestamps, so truthful monotonic stamps instantiate it.
//   2. Geometry can change at runtime, so the analysis buffers are
//      reallocated and detector state is reset when it does. PRISM takes
//      fixed -h/-w and never needs this.
//   3. A live source can drop frames, which violates the dense
//      FramePairTransitionFlags contract the rate checker assumes (one tuple
//      per adjacent frame pair, including (false,false)). Drops are counted
//      and reported so the sampling gap is explicit rather than implied away.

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

#ifndef PROC_FB_PATH
#define PROC_FB_PATH "/proc/drm_fb_raw"
#endif
#ifndef PROC_FB_INFO
#define PROC_FB_INFO "/proc/drm_fb_pixels"
#endif

// Capture cadence only; detection timing comes from real timestamps.
#define TARGET_FPS 60
#define FRAME_INTERVAL_MS (1000 / TARGET_FPS)

// The module kprobes drm_framebuffer_init and so captures every framebuffer
// any client creates, including 256x256 Intel cursor planes.
#define MIN_FB_WIDTH  640
#define MIN_FB_HEIGHT 480

// ===================== PRISM CORE - VERBATIM - BEGIN =====================
// Copied from PRISM/CPU_version/main.cpp. Proven in PRISM/rocq/.
// The only edits are marked PLUMBING: worker threads read geometry and the
// frame from ThreadData instead of file-scope globals, because a live capture
// thread can resize buffers concurrently. No arithmetic is altered.

#define NTHREADS    24
#define pixelDensity(w, h, s) sqrt(w*w + h*h) / s
#define minSafeArea(vd, pd)  vd*vd*pd*pd*0.1745*0.1309*0.25   // Technique G176: Keeping the flashing area small enough

struct Frame {
    Mat I;
    Mat Rr;
    Mat_<Point2f> S;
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
    const Mat* framePtr;        // PLUMBING: frame under analysis
    int resolution_h;           // PLUMBING: geometry snapshotted with it
    int resolution_w;           // PLUMBING
};

struct TemporalTransitionEvent {
    double timestamp;
    bool luminance;
    bool color;
};

Frame f[2];
bool HDR = false;
constexpr int LUT_SIZE = 256;
vector<float> gammaLUT;

/* Fast inverse gamma correction using the lookup table */
inline float inverseGammaFast(float value) {

    if (value < 0)              return gammaLUT[0];
    else if (value >= LUT_SIZE) return gammaLUT[LUT_SIZE - 1];
    return gammaLUT[(int)value];
}

/* Calculate luminance and color of pixels */
void* calcLumColor(void* arg) {

    ThreadData* threadData = static_cast<ThreadData*>(arg);
    int index = threadData->index; // thread number
    const Mat& frame = *threadData->framePtr;                 // PLUMBING
    const int resolution_h = threadData->resolution_h;        // PLUMBING
    const int resolution_w = threadData->resolution_w;        // PLUMBING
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
            float r = inverseGammaFast(pixel[2]);
            float g = inverseGammaFast(pixel[1]);
            float b = inverseGammaFast(pixel[0]);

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
    const int resolution_h = threadData->resolution_h;        // PLUMBING
    const int resolution_w = threadData->resolution_w;        // PLUMBING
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

/* Copied from PRISM/CPU_version/utils.cpp */
static vector<float> readBinaryFile(const string& fileName) {
    vector<float> ret;
    float v;
    ifstream in(fileName, std::ios::binary);
    while (in.read(reinterpret_cast<char*>(&v), sizeof(float))) {
        ret.push_back(v);
    }
    return ret;
}

// ====================== PRISM CORE - VERBATIM - END ======================

// ---------------------------- live frame source ----------------------------

struct FramebufferInfo {
    uint32_t width, height;
    uint32_t format;
    uint32_t pitch;
    bool valid;
};

// A published frame plus the monotonic time it was captured and a sequence
// number, so the detector can tell "no new frame" from "frames were missed".
struct CapturedFrame {
    Mat data;               // CV_32FC3, channel order BGR, range 0..255
    double timestamp = 0.0; // seconds, monotonic
    uint64_t seq = 0;
};

static CapturedFrame published;          // guarded by frame_mutex
static mutex frame_mutex;
static condition_variable frame_ready;
static atomic<bool> running(true);
static atomic<bool> epilepsy_detected(false);

// Sampling-gap accounting: the proof assumes one event per adjacent frame
// pair, so anything that breaks adjacency is recorded rather than hidden.
static atomic<uint64_t> shortReads(0);    // /proc served fewer bytes than sized
static atomic<uint64_t> staleInfo(0);     // no display-sized capture available
static uint64_t missedFrames = 0;         // detector fell behind the capture
static uint64_t eventsEmitted = 0;        // dense events actually pushed

static steady_clock::time_point t0;
static double nowSeconds() {
    return duration_cast<duration<double>>(steady_clock::now() - t0).count();
}

// Parse each "Capture N:" block and take the largest with pixel data. Taking
// the last block instead latches onto the cursor plane when the mouse moves.
static FramebufferInfo readFramebufferInfo() {
    FramebufferInfo best = {0};

    ifstream proc_file(PROC_FB_INFO);
    if (!proc_file.is_open()) {
        cerr << "Cannot open " << PROC_FB_INFO << endl;
        return best;
    }

    FramebufferInfo cur = {0};
    bool in_block = false, has_pixels = false;

    auto commit = [&]() {
        if (!in_block || !has_pixels) return;
        if (cur.width < MIN_FB_WIDTH || cur.height < MIN_FB_HEIGHT) return;
        if ((uint64_t)cur.width * cur.height <= (uint64_t)best.width * best.height) return;
        best = cur;
    };

    string line;
    while (getline(proc_file, line)) {
        if (line.compare(0, 8, "Capture ") == 0) {
            commit();
            cur = FramebufferInfo{0};
            in_block = true;
            has_pixels = false;
        } else if (line.find("Dimensions:") != string::npos) {
            sscanf(line.c_str(), " Dimensions: %ux%u", &cur.width, &cur.height);
        } else if (line.find("Format:") != string::npos) {
            sscanf(line.c_str(), " Format: 0x%08x", &cur.format);
        } else if (line.find("Pitch:") != string::npos) {
            sscanf(line.c_str(), " Pitch: %u", &cur.pitch);
        } else if (line.find("Pixel data:") != string::npos) {
            // "AVAILABLE (LINEAR)" vs "NOT AVAILABLE" - the latter contains
            // the former as a substring.
            has_pixels = line.find("NOT AVAILABLE") == string::npos &&
                         line.find("AVAILABLE") != string::npos;
        }
    }
    commit();

    best.valid = (best.width > 0 && best.height > 0);
    return best;
}

// BGR0 -> BGR. PRISM's core indexes pixel[2]/[1]/[0] as r/g/b over a BGR Mat
// scaled 0..255, which is what VideoCapture + convertTo(CV_32FC3) yields, so
// this must match that layout and range exactly.
static Mat convertBGR0toBGR(const uint8_t* bgr0, int width, int height) {
    Mat out(height, width, CV_8UC3);
    for (int y = 0; y < height; y++) {
        uint8_t* dst = out.ptr<uint8_t>(y);
        const uint8_t* src = bgr0 + (size_t)y * width * 4;
        for (int x = 0; x < width; x++) {
            dst[x * 3 + 0] = src[x * 4 + 0]; // B
            dst[x * 3 + 1] = src[x * 4 + 1]; // G
            dst[x * 3 + 2] = src[x * 4 + 2]; // R
        }
    }
    return out;
}

static void framebufferCaptureThread() {
    cout << "Capture thread started" << endl;

    uint32_t last_w = 0, last_h = 0;
    uint64_t seq = 0;

    while (running) {
        // Pace to a fixed period. Sleeping a full frame interval *after*
        // ~16 ms of capture work halves the effective sample rate, which
        // widens the gap between sampled and displayed frames that the
        // dense-event assumption depends on.
        const auto deadline = steady_clock::now() + milliseconds(FRAME_INTERVAL_MS);

        FramebufferInfo info = readFramebufferInfo();
        if (!info.valid) {
            staleInfo++;
            this_thread::sleep_for(milliseconds(100));
            continue;
        }

        if (info.width != last_w || info.height != last_h) {
            last_w = info.width;
            last_h = info.height;
            cout << "Capture geometry: " << info.width << "x" << info.height << endl;
        }

        ifstream fb_file(PROC_FB_PATH, ios::binary);
        if (!fb_file.is_open()) {
            cerr << "Cannot open " << PROC_FB_PATH << endl;
            this_thread::sleep_for(milliseconds(100));
            continue;
        }

        // The module detiles into a linear width*4 buffer, so the reported
        // pitch does not apply here.
        size_t expected = (size_t)info.width * info.height * 4;
        vector<uint8_t> raw(expected);
        fb_file.read(reinterpret_cast<char*>(raw.data()), expected);
        size_t got = fb_file.gcount();
        fb_file.close();

        // /proc/drm_fb_raw serves whichever capture the module picked, which
        // need not be the one we sized against.
        if (got < expected) {
            shortReads++;
            this_thread::sleep_until(deadline);
            continue;
        }

        Mat bgr = convertBGR0toBGR(raw.data(), info.width, info.height);
        Mat f32;
        bgr.convertTo(f32, CV_32FC3);

        {
            lock_guard<mutex> lk(frame_mutex);
            published.data = f32;          // rebind, never convert in place
            published.timestamp = nowSeconds();
            published.seq = ++seq;
        }
        frame_ready.notify_one();
        this_thread::sleep_until(deadline);
    }

    frame_ready.notify_all();
}

static void detectionThread(int screenSize, int viewingDistance) {
    cout << "Detection thread started" << endl;

    // PRISM's per-frame state.
    int freqLum = 0, freqCol = 0;
    deque<TemporalTransitionEvent> oneSecEvents;
    bool hasFlash = false, hasRed = false;
    bool hasPreviousFrame = false;

    pthread_t threads[NTHREADS];
    ThreadData threadData[NTHREADS];

    Mat work;
    int rows = 0, cols = 0;
    int minSafe = 0;
    uint64_t lastSeq = 0;

    while (running) {
        double ts;
        uint64_t seq;
        {
            unique_lock<mutex> lk(frame_mutex);
            frame_ready.wait(lk, [&] { return published.seq != lastSeq || !running; });
            if (!running) break;
            if (published.seq == lastSeq) continue;
            work = published.data;      // refcounted copy of an immutable buffer
            ts = published.timestamp;
            seq = published.seq;
        }

        // Frames produced while we were busy never became events, so the
        // event stream is not dense over them. Record, do not hide.
        if (lastSeq != 0 && seq > lastSeq + 1) missedFrames += seq - lastSeq - 1;
        lastSeq = seq;

        // Geometry change: reallocate here, on the thread that owns f[], with
        // no workers running. Comparisons across a resize are meaningless, so
        // detector state restarts. PRISM has fixed geometry and no analogue.
        if (work.rows != rows || work.cols != cols) {
            rows = work.rows;
            cols = work.cols;
            f[0] = Frame(rows, cols);
            f[1] = Frame(rows, cols);
            oneSecEvents.clear();
            freqLum = freqCol = 0;
            hasPreviousFrame = false;
            double pd = (screenSize == -1) ? 0 : pixelDensity(cols, rows, screenSize);
            minSafe = (viewingDistance == -1) ? 0.25 * rows * cols
                                              : minSafeArea(viewingDistance, pd);
            cout << "Detector geometry " << cols << "x" << rows
                 << ", minSafeArea=" << minSafe << " px" << endl;
            continue;
        }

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

        for (int i = 0; i < NTHREADS; i++) {
            threadData[i] = ThreadData{i, 0, 0, &work, rows, cols};
            if (pthread_create(&threads[i], nullptr, &checkLumColThresh, &threadData[i]) != 0)
                perror("Failed to create thread");
        }
        for (int i = 0; i < NTHREADS; i++)
            if (pthread_join(threads[i], nullptr) != 0) perror("Failed to join thread");

        for (int i = 0; i < NTHREADS; i++) {
            f[1].harmfulLumCount += threadData[i].countLum;
            f[1].harmfulColCount += threadData[i].countCol;
        }

        /* Each accepted, area-qualified transition is one half flash. */
        const bool lumTransition = f[1].harmfulLumCount > minSafe;
        const bool colTransition = f[1].harmfulColCount > minSafe;
        const double currentTime = ts;   // monotonic capture time, not frameIndex/fps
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

        // Report on the live window predicate rather than the latched flags.
        // The one-second window ages out on its own, so this reports
        // continuously while the risk persists and goes quiet when the
        // flashing stops - the behaviour the previous detector had. PRISM
        // breaks out of its loop here; a monitor must continue, so
        // hasFlash/hasRed stay latched for the final summary and no counter
        // is reset. Resetting would be a state transition the proofs do not
        // model; reporting cadence is presentation only and touches nothing
        // the proofs constrain.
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
    }

    const double elapsed = nowSeconds();
    cout << "\n=== sampling integrity ===" << endl;
    cout << "wall time                 : " << elapsed << " s" << endl;
    cout << "events emitted            : " << eventsEmitted
         << "  (" << (elapsed > 0 ? eventsEmitted / elapsed : 0)
         << " events/s)" << endl;
    cout << "frames missed by detector : " << missedFrames << endl;
    cout << "short reads from /proc    : " << shortReads.load() << endl;
    cout << "no usable capture info    : " << staleInfo.load() << endl;
    cout << "(the proof assumes one event per adjacent frame pair; the above "
            "are gaps in that assumption)" << endl;
    cout << "latched: hasFlash=" << hasFlash << " hasRed=" << hasRed << endl;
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

int main(int argc, char* argv[]) {
    const vector<string_view> args(argv, argv + argc);

    cout << "Real-time Framebuffer Epilepsy Monitor (PRISM core)" << endl;
    cout << "===================================================" << endl;

    if (hasOpt(args, "-help") || hasOpt(args, "--help")) {
        cout << "Usage: " << argv[0]
             << " [-size <screen_inches|-1>] [-d <viewing_distance_cm|-1>]"
                " [-lut <path>] [-HDR]" << endl;
        return 0;
    }

    int screenSize      = hasOpt(args, "-size") ? atoi(getOpt(args, "-size").data()) : 24;
    int viewingDistance = hasOpt(args, "-d")    ? atoi(getOpt(args, "-d").data())    : 60;
    if (hasOpt(args, "-HDR")) { HDR = true; cout << "HDR mode enabled" << endl; }

    // The proofs are stated over sRGB gamma expansion, so PRISM's table is
    // part of the proven model. pow(x, 2.2) is a different curve and is not
    // a substitute.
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

    ifstream probeProc(PROC_FB_INFO);
    if (!probeProc.is_open()) {
        cerr << "Cannot access " << PROC_FB_INFO
             << " - is the DRM framebuffer extractor module loaded?" << endl;
        return 1;
    }
    probeProc.close();

    t0 = steady_clock::now();

    cout << "screenSize=" << screenSize << "in viewingDistance="
         << viewingDistance << "cm" << endl;
    cout << "Monitoring. Press Enter to stop..." << endl;

    thread capture(framebufferCaptureThread);
    thread detect(detectionThread, screenSize, viewingDistance);

    cin.get();
    running = false;
    frame_ready.notify_all();
    capture.join();
    detect.join();

    cout << "Stopped. epilepsy_detected=" << epilepsy_detected.load() << endl;
    return 0;
}
