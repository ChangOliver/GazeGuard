// Reference: the unmodified detectionThread from combined_prism.cpp, fed
// through its own published/frame_ready handoff.
#define main prism_monitor_main
#include "../../Combined/combined_prism.cpp"
#undef main
#include "frames.h"
int main() {
    gammaLUT = readBinaryFile(LUT_PATH);
    long ms = minSafeArea(60, pixelDensity(1920, 1080, 24));
    auto seq = makeSequence((int)ms);
    t0 = steady_clock::now();
    thread detect(detectionThread, 24, 60);
    uint64_t expectEvents = 0; int lastW = 0, frameInGeom = 0; bool quiet = true;
    for (size_t k = 0; k < seq.size(); k++) {
        auto& fr = seq[k];
        Mat bgr = convertBGR0toBGR(fr.px.data(), fr.w, fr.h); Mat f32; bgr.convertTo(f32, CV_32FC3);
        { lock_guard<mutex> lk(frame_mutex); published.data = f32; published.timestamp = fr.ts; published.seq = k + 1; }
        frame_ready.notify_one();
        this_thread::sleep_for(milliseconds(150));
        if (fr.w != lastW) { lastW = fr.w; frameInGeom = 0; } else frameInGeom++;
        if (frameInGeom >= 2) expectEvents++;
        lock_guard<mutex> lk(frame_mutex);   // detection is parked in wait(): its writes happen-before this
        if (eventsEmitted != expectEvents) quiet = false;
        printf("FRAME %zu %s lum=%d col=%d events=%llu\n", k, fr.tag.c_str(), f[0].harmfulLumCount, f[0].harmfulColCount, (unsigned long long)eventsEmitted);
    }
    running = false; frame_ready.notify_all(); detect.join();
    printf("QUIESCENT %s\n", quiet ? "yes" : "NO - increase the sleep");
}
