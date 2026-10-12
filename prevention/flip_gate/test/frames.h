// Deterministic test sequence shared by both harnesses. Each frame is BGR0
// bytes plus a timestamp; both sides convert it with the same
// convertBGR0toBGR + convertTo(CV_32FC3) as the detector's frame conversion.
#include <cstdint>
#include <cmath>
#include <vector>
#include <string>
struct TestFrame { int w, h; double ts; std::vector<uint8_t> px; std::string tag; };

static void fill(std::vector<uint8_t>& p, uint8_t b, uint8_t g, uint8_t r) {
    for (size_t i = 0; i < p.size(); i += 4) { p[i] = b; p[i+1] = g; p[i+2] = r; p[i+3] = 0; }
}
static void firstN(std::vector<uint8_t>& p, long n, uint8_t b, uint8_t g, uint8_t r) {
    for (long i = 0; i < n && (size_t)(i * 4) < p.size(); i++) { p[i*4] = b; p[i*4+1] = g; p[i*4+2] = r; }
}
static uint32_t rng = 12345;
static uint8_t rnd() { rng = rng * 1103515245u + 12345u; return rng >> 24; }

static std::vector<TestFrame> makeSequence(long minSafe1080) {
    std::vector<TestFrame> s;
    double t = 0;
    auto add = [&](int w, int h, double dt, const std::string& tag, auto paint) {
        TestFrame f{w, h, t, std::vector<uint8_t>((size_t)w * h * 4), tag};
        paint(f.px, (int)s.size());
        s.push_back(std::move(f));
        t += dt;
    };
    // 720p noise first, then a geometry change to 1080p
    for (int k = 0; k < 12; k++) add(1280, 720, 1/60.0, "720p-noise", [](auto& p, int){ for (auto& b : p) b = rnd(); });
    // full-screen black/white at 30 fps: luminance risk
    for (int k = 0; k < 60; k++) add(1920, 1080, 1/30.0, "bw-30fps", [k](auto& p, int){ fill(p, k&1?255:0, k&1?255:0, k&1?255:0); });
    // static grey: window drains
    for (int k = 0; k < 40; k++) add(1920, 1080, 1/30.0, "static", [](auto& p, int){ fill(p, 128, 128, 128); });
    // saturated red / dark at 20 fps: red-flash risk
    for (int k = 0; k < 60; k++) add(1920, 1080, 1/20.0, "red-20fps", [k](auto& p, int){ fill(p, 0, 0, k&1?255:20); });
    // saturated red / saturated blue at 20 fps: red-flash risk (chromaticity changes)
    for (int k = 0; k < 60; k++) add(1920, 1080, 1/20.0, "red-blue-20fps", [k](auto& p, int){ if (k&1) fill(p, 0, 0, 255); else fill(p, 255, 0, 0); });
    // 3 Hz flashing sampled at 60 fps: below the rate threshold
    for (int k = 0; k < 90; k++) add(1920, 1080, 1/60.0, "bw-3hz", [k](auto& p, int){ uint8_t v = (k/10)&1?230:10; fill(p, v, v, v); });
    // area exactly minSafe (not counted: strict >) and minSafe+1 (counted)
    for (int k = 0; k < 30; k++) add(1920, 1080, 1/30.0, "area=minSafe", [k,minSafe1080](auto& p, int){ fill(p,0,0,0); if (k&1) firstN(p, minSafe1080, 255,255,255); });
    for (int k = 0; k < 30; k++) add(1920, 1080, 1/30.0, "area=minSafe+1", [k,minSafe1080](auto& p, int){ fill(p,0,0,0); if (k&1) firstN(p, minSafe1080 + 1, 255,255,255); });
    // noise with jittered timestamps
    for (int k = 0; k < 30; k++) add(1920, 1080, (20 + (rnd() % 40)) / 1000.0, "noise-jitter", [](auto& p, int){ for (auto& b : p) b = rnd(); });
    return s;
}
