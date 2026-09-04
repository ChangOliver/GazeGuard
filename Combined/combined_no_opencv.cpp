#include <iostream>
#include <fstream>
#include <vector>
#include <queue>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <cmath>
#include <algorithm>
#include <cstdint>
#include <unistd.h>
#include <pthread.h>

using namespace std;
using namespace std::chrono;

#define NTHREADS          24
#define PROC_FB_PATH      "/proc/drm_fb_raw"
#define PROC_FB_INFO      "/proc/drm_fb_pixels"
#define TARGET_FPS        60
#define FRAME_INTERVAL_MS (1000 / TARGET_FPS)

struct Frame {
    vector<float>   I;
    vector<float>   Rr;
    vector<float>   Sx, Sy;
    vector<uint8_t> isIncLum, isDecLum;
    vector<uint8_t> isIncCol, isDecCol;
    int harmfulLumCount, harmfulColCount;

    Frame() : harmfulLumCount(0), harmfulColCount(0) {}

    Frame(int rows, int cols) : harmfulLumCount(0), harmfulColCount(0) {
        int n = rows * cols;
        I.assign(n, 0.0f);
        Rr.assign(n, 0.0f);
        Sx.assign(n, 0.0f);
        Sy.assign(n, 0.0f);
        isIncLum.assign(n, 0);
        isDecLum.assign(n, 0);
        isIncCol.assign(n, 0);
        isDecCol.assign(n, 0);
    }
};

struct ThreadData {
    int index;
    int countLum, countCol;
};

struct FramebufferInfo {
    uint32_t width, height, format, pitch;
    bool valid;
};

static vector<float>    current_frame;
static Frame            f[2];
static int              resolution_h = 0, resolution_w = 0;
static bool             HDR = false;
static vector<float>    gammaLUT;
static atomic<bool>     running(true);
static atomic<bool>     epilepsy_detected(false);
static mutex            frame_mutex;
static condition_variable frame_ready;

static inline float inverseGammaFast(float v) {
    if (v <= 0.0f)   return gammaLUT[0];
    if (v >= 255.0f) return gammaLUT[255];
    return gammaLUT[(int)v];
}

static void initGammaLUT() {
    gammaLUT.resize(256);
    for (int i = 0; i < 256; i++)
        gammaLUT[i] = powf(i / 255.0f, 2.2f);
}

static FramebufferInfo readFBInfo() {
    FramebufferInfo info = {};
    ifstream file(PROC_FB_INFO);
    if (!file.is_open()) {
        cerr << "Cannot open " << PROC_FB_INFO << "\n";
        return info;
    }
    string line;
    while (getline(file, line)) {
        if (line.find("Dimensions:") != string::npos)
            sscanf(line.c_str(), "  Dimensions: %ux%u", &info.width, &info.height);
        else if (line.find("Format:") != string::npos)
            sscanf(line.c_str(), "  Format: 0x%08x", &info.format);
        else if (line.find("Pitch:") != string::npos)
            sscanf(line.c_str(), "  Pitch: %u", &info.pitch);
    }
    info.valid = (info.width > 0 && info.height > 0);
    return info;
}

static void captureThread() {
    cout << "Capture thread started\n";
    while (running) {
        FramebufferInfo info = readFBInfo();
        if (!info.valid) {
            this_thread::sleep_for(milliseconds(100));
            continue;
        }

        if (resolution_w != (int)info.width || resolution_h != (int)info.height) {
            resolution_w = (int)info.width;
            resolution_h = (int)info.height;
            f[0] = Frame(resolution_h, resolution_w);
            f[1] = Frame(resolution_h, resolution_w);
            cout << "Resolution: " << resolution_w << "x" << resolution_h << "\n";
        }

        size_t expected = (size_t)resolution_w * resolution_h * 4;
        vector<uint8_t> raw(expected);

        {
            ifstream fb(PROC_FB_PATH, ios::binary);
            if (!fb.is_open()) {
                cerr << "Cannot open " << PROC_FB_PATH << "\n";
                this_thread::sleep_for(milliseconds(100));
                continue;
            }
            fb.read(reinterpret_cast<char*>(raw.data()), expected);
            if ((size_t)fb.gcount() < expected) {
                cerr << "Short framebuffer read\n";
                this_thread::sleep_for(milliseconds(FRAME_INTERVAL_MS));
                continue;
            }
        }

        int n = resolution_w * resolution_h;
        vector<float> buf(n * 3);
        for (int i = 0; i < n; i++) {
            buf[i * 3 + 0] = (float)raw[i * 4 + 0]; // B
            buf[i * 3 + 1] = (float)raw[i * 4 + 1]; // G
            buf[i * 3 + 2] = (float)raw[i * 4 + 2]; // R
        }

        {
            lock_guard<mutex> lk(frame_mutex);
            current_frame = move(buf);
        }
        frame_ready.notify_one();
        this_thread::sleep_for(milliseconds(FRAME_INTERVAL_MS));
    }
}

static void* calcLumColor(void* arg) {
    ThreadData* td = static_cast<ThreadData*>(arg);
    int rowsPerThread = (int)ceil((double)resolution_h / NTHREADS);
    int startRow = td->index * rowsPerThread;
    int endRow   = min(startRow + rowsPerThread, resolution_h);

    for (int row = startRow; row < endRow; row++) {
        const float* src = current_frame.data() + row * resolution_w * 3;
        int base = row * resolution_w;

        for (int col = 0; col < resolution_w; col++) {
            float b = inverseGammaFast(src[col * 3 + 0]);
            float g = inverseGammaFast(src[col * 3 + 1]);
            float r = inverseGammaFast(src[col * 3 + 2]);

            float X = r * 0.4124564f + g * 0.3575761f + b * 0.1804375f;
            float Y = r * 0.2126729f + g * 0.7151522f + b * 0.0721750f;
            float Z = r * 0.0193339f + g * 0.1191920f + b * 0.9503041f;

            float denom = X + 15.0f * Y + 3.0f * Z;
            int   idx   = base + col;

            f[1].Sx[idx] = (denom != 0.0f) ? (4.0f * X) / denom : 0.0f;
            f[1].Sy[idx] = (denom != 0.0f) ? (9.0f * Y) / denom : 0.0f;
            f[1].I[idx]  = Y;

            float rgb = r + g + b;
            f[1].Rr[idx] = (rgb != 0.0f) ? r / rgb : 0.0f;
        }
    }
    return nullptr;
}

static void* checkLumColThresh(void* arg) {
    ThreadData* td = static_cast<ThreadData*>(arg);
    int rowsPerThread = (int)ceil((double)resolution_h / NTHREADS);
    int startRow = td->index * rowsPerThread;
    int endRow   = min(startRow + rowsPerThread, resolution_h);

    int countLum = 0, countCol = 0;

    for (int row = startRow; row < endRow; row++) {
        int base = row * resolution_w;
        for (int col = 0; col < resolution_w; col++) {
            int idx = base + col;

            float i1 = f[0].I[idx],  i2 = f[1].I[idx];
            float r1 = f[0].Rr[idx], r2 = f[1].Rr[idx];
            float dx = f[0].Sx[idx] - f[1].Sx[idx];
            float dy = f[0].Sy[idx] - f[1].Sy[idx];

            bool harmLum = (fabsf(i1 - i2) > 0.1f) && (i1 < 0.8f || i2 < 0.8f);
            bool harmCol = (r1 >= 0.8f || r2 >= 0.8f) && ((dx * dx + dy * dy) > 0.04f);

            if (HDR) {
                float s = i1 + i2;
                if (s > 0.0f && (fabsf(i1 - i2) / s > 0.05882352941f) && (i1 > 0.8f && i2 > 0.8f))
                    harmLum = true;
            }

            if (harmLum) {
                f[1].isIncLum[idx] = (i1 < i2) ? 1 : 0;
                f[1].isDecLum[idx] = (i1 > i2) ? 1 : 0;
                if ((f[0].isIncLum[idx] && f[1].isDecLum[idx]) ||
                    (f[0].isDecLum[idx] && f[1].isIncLum[idx])) {
                    countLum++;
                    f[1].isIncLum[idx] = 0;
                    f[1].isDecLum[idx] = 0;
                }
            } else {
                f[1].isIncLum[idx] = f[0].isIncLum[idx];
                f[1].isDecLum[idx] = f[0].isDecLum[idx];
            }

            if (harmCol) {
                f[1].isIncCol[idx] = (r1 < r2) ? 1 : 0;
                f[1].isDecCol[idx] = (r1 > r2) ? 1 : 0;
                if ((f[0].isIncCol[idx] && f[1].isDecCol[idx]) ||
                    (f[0].isDecCol[idx] && f[1].isIncCol[idx])) {
                    countCol++;
                    f[1].isIncCol[idx] = 0;
                    f[1].isDecCol[idx] = 0;
                }
            } else {
                f[1].isIncCol[idx] = f[0].isIncCol[idx];
                f[1].isDecCol[idx] = f[0].isDecCol[idx];
            }
        }
    }

    td->countLum = countLum;
    td->countCol = countCol;
    return nullptr;
}

static void detectionThread() {
    cout << "Detection thread started\n";

    const int screenSize      = 24;
    const int viewingDistance = 60;

    initGammaLUT();

    int  freqLum = 0, freqCol = 0;
    bool hasFlash = false, hasRed = false;

    queue<pair<int,int>> oneSecFrames;

    pthread_t  threads[NTHREADS];
    ThreadData td[NTHREADS];

    while (running) {
        {
            unique_lock<mutex> lk(frame_mutex);
            frame_ready.wait(lk, [] { return !current_frame.empty() || !running; });
            if (!running) break;
            if (current_frame.empty()) continue;
        }

        if (resolution_w == 0 || resolution_h == 0) {
            this_thread::sleep_for(milliseconds(10));
            continue;
        }

        double diagPx = sqrt((double)resolution_w * resolution_w +
                             (double)resolution_h * resolution_h);
        double pd      = diagPx / screenSize;
        int    minSafe = (int)((double)viewingDistance * viewingDistance * pd * pd
                               * 0.1745 * 0.1309 * 0.25);

        for (int i = 0; i < NTHREADS; i++) {
            td[i].index = i;
            pthread_create(&threads[i], nullptr, calcLumColor, &td[i]);
        }
        for (int i = 0; i < NTHREADS; i++)
            pthread_join(threads[i], nullptr);

        for (int i = 0; i < NTHREADS; i++) {
            td[i].index    = i;
            td[i].countLum = td[i].countCol = 0;
            pthread_create(&threads[i], nullptr, checkLumColThresh, &td[i]);
        }
        for (int i = 0; i < NTHREADS; i++)
            pthread_join(threads[i], nullptr);

        for (int i = 0; i < NTHREADS; i++) {
            f[1].harmfulLumCount += td[i].countLum;
            f[1].harmfulColCount += td[i].countCol;
        }

        if (f[1].harmfulLumCount > minSafe) freqLum++;
        if (f[1].harmfulColCount > minSafe) freqCol++;

        oneSecFrames.push({f[1].harmfulLumCount, f[1].harmfulColCount});
        if ((int)oneSecFrames.size() > TARGET_FPS) {
            auto front = oneSecFrames.front();
            if (front.first  > minSafe) freqLum--;
            if (front.second > minSafe) freqCol--;
            oneSecFrames.pop();
        }

        if (freqLum > 3) hasFlash = true;
        if (freqCol > 3) hasRed   = true;

        if (hasFlash || hasRed) {
            epilepsy_detected = true;
            cout << "\n*** EPILEPSY RISK DETECTED! ***\n";
            cout << "Flash detected: "          << hasFlash             << "\n";
            cout << "Red pattern detected: "    << hasRed               << "\n";
            cout << "Harmful luminance count: " << f[1].harmfulLumCount << "\n";
            cout << "Harmful color count: "     << f[1].harmfulColCount << "\n";
            cout << "********************************\n\n";

            hasFlash = hasRed = false;
            freqLum  = freqCol = 0;
            while (!oneSecFrames.empty()) oneSecFrames.pop();
        }

        swap(f[0], f[1]);
        f[1] = Frame(resolution_h, resolution_w);
    }
}

int main(int argc, char* argv[]) {
    cout << "Real-time Framebuffer Epilepsy Monitor\n";
    cout << "======================================\n";

    {
        ifstream test(PROC_FB_INFO);
        if (!test.is_open()) {
            cerr << "Error: cannot access " << PROC_FB_INFO << "\n";
            cerr << "Make sure the kernel module is loaded.\n";
            return 1;
        }
    }

    for (int i = 1; i < argc; i++) {
        if (string(argv[i]) == "-HDR") {
            HDR = true;
            cout << "HDR mode enabled\n";
        }
    }

    thread t_capture(captureThread);
    thread t_detect(detectionThread);

    cout << "Monitoring active. Press Enter to stop...\n";
    cin.get();

    running = false;
    frame_ready.notify_all();

    t_capture.join();
    t_detect.join();

    cout << "Monitor stopped.\n";
    return 0;
}
