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

// Configuration constants
#ifndef PROC_FB_PATH
#define PROC_FB_PATH "/proc/drm_fb_raw"
#endif
#ifndef PROC_FB_INFO
#define PROC_FB_INFO "/proc/drm_fb_pixels"
#endif
#define TARGET_FPS 60
#define FRAME_INTERVAL_MS (1000 / TARGET_FPS)
#define MIN_FB_WIDTH  640
#define MIN_FB_HEIGHT 480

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

struct FramebufferInfo {
    uint32_t width, height;
    uint32_t format;
    uint32_t pitch;
    bool valid;
};

struct CapturedFrame {
    Mat data;
    double timestamp = 0.0;
    uint64_t seq = 0;
};

// Global variables
Frame f[2];
bool HDR = false;
constexpr int LUT_SIZE = 256;
vector<float> gammaLUT;

static CapturedFrame published;
static mutex frame_mutex;
static condition_variable frame_ready;
static atomic<bool> running(true);
static atomic<bool> epilepsy_detected(false);

static atomic<uint64_t> shortReads(0);
static atomic<uint64_t> staleInfo(0);
static uint64_t missedFrames = 0;
static uint64_t eventsEmitted = 0;

static steady_clock::time_point t0;

static double nowSeconds() {
    return duration_cast<duration<double>>(steady_clock::now() - t0).count();
}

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

// Read framebuffer information from proc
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
            has_pixels = line.find("NOT AVAILABLE") == string::npos &&
                         line.find("AVAILABLE") != string::npos;
        }
    }
    commit();

    best.valid = (best.width > 0 && best.height > 0);
    return best;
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

// Framebuffer capture thread
static void framebufferCaptureThread() {
    cout << "Capture thread started" << endl;

    uint32_t last_w = 0, last_h = 0;
    uint64_t seq = 0;

    while (running) {
        const auto deadline = steady_clock::now() + milliseconds(FRAME_INTERVAL_MS);

        // Get framebuffer info
        FramebufferInfo info = readFramebufferInfo();
        if (!info.valid) {
            staleInfo++;
            this_thread::sleep_for(milliseconds(100));
            continue;
        }

        // Update resolution if changed
        if (info.width != last_w || info.height != last_h) {
            last_w = info.width;
            last_h = info.height;
            cout << "Capture geometry: " << info.width << "x" << info.height << endl;
        }

        // Read raw framebuffer data
        ifstream fb_file(PROC_FB_PATH, ios::binary);
        if (!fb_file.is_open()) {
            cerr << "Cannot open " << PROC_FB_PATH << endl;
            this_thread::sleep_for(milliseconds(100));
            continue;
        }

        // Calculate expected size (4 bytes per pixel for ARGB)
        size_t expected = (size_t)info.width * info.height * 4;
        vector<uint8_t> raw(expected);
        fb_file.read(reinterpret_cast<char*>(raw.data()), expected);
        size_t got = fb_file.gcount();
        fb_file.close();

        if (got < expected) {
            shortReads++;
            this_thread::sleep_until(deadline);
            continue;
        }

        // Convert to OpenCV format
        Mat bgr = convertBGR0toBGR(raw.data(), info.width, info.height);
        Mat f32;
        bgr.convertTo(f32, CV_32FC3);

        {
            lock_guard<mutex> lk(frame_mutex);
            published.data = f32;
            published.timestamp = nowSeconds();
            published.seq = ++seq;
        }
        frame_ready.notify_one();
        this_thread::sleep_until(deadline);
    }

    frame_ready.notify_all();
}

// Main epilepsy detection thread
static void detectionThread(int screenSize, int viewingDistance) {
    cout << "Detection thread started" << endl;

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
            work = published.data;
            ts = published.timestamp;
            seq = published.seq;
        }

        if (lastSeq != 0 && seq > lastSeq + 1) missedFrames += seq - lastSeq - 1;
        lastSeq = seq;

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
    // Parse command line arguments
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

    /* Prepare inverse gamma lookup table */
    const string lutCandidates[] = {
        hasOpt(args, "-lut") ? string(getOpt(args, "-lut")) : string(),
        "inverseGammaLUT.bin",
        "mitigation/detector/inverseGammaLUT.bin",
        "../detector/inverseGammaLUT.bin",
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

    // Check if kernel module is loaded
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

    // Start capture and detection threads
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
