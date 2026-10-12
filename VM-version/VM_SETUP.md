# Running the Artifact in a VM (Apple Silicon / M-series Mac + UTM)

This guide reproduces the full pipeline — kernel framebuffer capture → epilepsy
detection → mitigations — inside a Linux VM on an Apple Silicon Mac (M1/M2/M3/**M4**)
using **UTM**.

The host is ARM64, so the guest is ARM64 (`aarch64`). The capture kernel module
already has an ARM64 code path, so this works — but **the distro and kernel
version matter a lot**. Read the next section before creating the VM.

---

## ⚠️ Read first: the kernel version is the #1 reproducibility trap

The capture module (`mitigation/fb_extractor/kernel.c`) uses the kernel API
`struct dma_buf_map` / `dma_buf_map_is_null()`. These were **renamed to
`struct iosys_map` / `iosys_map_is_null()` in Linux 5.18**, and the older
`void *dma_buf_vmap()` form was used before 5.11. As a result, the module
**only compiles on kernels in the ~5.11–5.17 range**.

| Distro / release      | Default kernel | Builds this module? |
| --------------------- | -------------- | ------------------- |
| **Ubuntu 22.04 LTS (GA)** | **5.15**   | ✅ **Yes — use this** |
| Ubuntu 24.04 LTS      | 6.8            | ❌ No (`iosys_map`)  |
| Debian 11 (Bullseye)  | 5.10           | ❌ No (old API)      |
| Debian 12 (Bookworm)  | 6.1            | ❌ No (`iosys_map`)  |

**Use Ubuntu 22.04 LTS (arm64) and stay on the GA 5.15 kernel.** Do **not**
install the HWE kernel (`linux-generic-hwe-22.04`), which would pull in a 6.x
kernel and break the build.

> Tip: run `uname -r` on the native machine where the artifact already worked and
> match that kernel series in the VM.

---

## Recommended VM configuration (TL;DR)

| Setting            | Value                                                            |
| ------------------ | --------------------------------------------------------------- |
| Hypervisor         | UTM (QEMU backend with Apple hardware acceleration)             |
| Guest OS           | Ubuntu **22.04 LTS**, **arm64**                                  |
| Kernel             | **5.15 GA** (do not install HWE)                                 |
| Desktop            | **XFCE** (`xubuntu-desktop`) — pure X11, light, no Wayland       |
| Display card (GPU) | **`virtio-gpu-pci`** (the non-`-gl` variant)                     |
| GPU acceleration   | **Off** (software rendering keeps pixels in guest RAM)           |
| vCPUs              | 6–8                                                              |
| RAM                | 6–8 GB                                                           |
| Disk               | 40 GB+                                                           |
| Session at login   | X11 (XFCE is X11-only, so nothing to choose)                    |

### Why these choices
- **arm64 guest** — runs at near-native speed on Apple Silicon; an x86 guest would
  be CPU-emulated (very slow). The module's ARM64 kprobe path is already correct.
- **virtio-gpu, no GL** — virtio-gpu stores the framebuffer in *guest* memory,
  which is the only thing the capture module can read. The `-gl`/virgl variant
  offloads rendering to the host and can leave the guest buffer empty, breaking
  capture. Parallels and VMware Fusion use their own GPU drivers (VRAM/TTM-based)
  that the module **cannot** read — that's why we use UTM/QEMU + virtio-gpu.
- **XFCE / X11** — the `blue_overlay` mitigation is X11-only, and the freeze
  module hooks the legacy `drm_mode_page_flip_ioctl` path that X11's modesetting
  driver uses. Wayland (GNOME default) breaks both. XFCE is X11-only, so there's
  no session to misconfigure.

---

## Part 1 — Create the VM in UTM

1. Install UTM (`brew install --cask utm` or from the Mac App Store).
2. Download **Ubuntu Server 22.04.x LTS for ARM64**
   (`ubuntu-22.04.x-live-server-arm64.iso`) from
   <https://cdimage.ubuntu.com/releases/22.04/release/>.
   (We use the server ISO + add a desktop, because 22.04 has no official arm64
   desktop installer.)
3. In UTM: **Create a New VM → Virtualize → Linux.**
   - **Leave “Use Apple Virtualization” UNCHECKED.** Unchecked = QEMU backend with
     hardware acceleration, which gives both speed *and* the `virtio-gpu-pci`
     option. Apple Virtualization’s display device is too limited for this.
   - Boot ISO image: select the Ubuntu 22.04 arm64 ISO.
   - Memory: **8192 MB**; CPU cores: **8**; Storage: **40 GB**.
4. Finish, then **edit the VM before first boot**:
   - **Display → Emulated Display Card → `virtio-gpu-pci`** (NOT `virtio-gpu-gl-pci`).
   - Ensure any “GPU acceleration / hardware OpenGL” toggle is **off**.

---

## Part 2 — Install Ubuntu + a minimal X11 desktop

1. Boot the VM and run the Ubuntu Server installer (accept defaults; create your
   user). When asked, you do **not** need any HWE/edge kernel.
2. After first reboot, log in and install a lightweight X11 desktop:
   ```bash
   sudo apt update
   sudo apt install -y xubuntu-desktop xorg
   sudo reboot
   ```
3. Confirm you are on the **5.15 GA kernel** (must start with `5.15`):
   ```bash
   uname -r        # expect e.g. 5.15.0-xx-generic
   ```
   If it shows 6.x, you installed an HWE kernel — remove it and boot 5.15 before
   continuing.

---

## Part 3 — Build prerequisites

```bash
sudo apt install -y build-essential linux-headers-$(uname -r) kmod \
                    ffmpeg git \
                    libopencv-dev python3-opencv python3-numpy \
                    libx11-dev
```

---

## Part 4 — Capture kernel module (the core component)

```bash
cd fb_extractor
make
sudo insmod drm_fb_pixel_extractor.ko
dmesg | tail -n 20          # expect "DRM Framebuffer Pixel Extractor loaded"
```

### Smoke test
The kprobe fires when the desktop creates/updates framebuffers, so generate some
screen activity first (open/move a window, or change the resolution), then:

```bash
cat /proc/drm_fb_pixels
```

Look at two lines:
- **`Pixel data: AVAILABLE`** → capture works. 🎉
- **`Tiling: Linear`** → expected on a VM (no Intel tiling; no detiling needed).
- If it says `NOT AVAILABLE`, the display card is not `virtio-gpu-pci` — fix Part 1
  step 4. If `capture_count` is 0, trigger more screen activity.

Grab one frame as a sanity image (use the W×H from the `Dimensions:` line):
```bash
ffmpeg -f rawvideo -pixel_format bgr0 -video_size 1280x800 \
       -i /proc/drm_fb_raw -frames:v 1 capture.png
```

Unload when done: `sudo rmmod drm_fb_pixel_extractor`.

---

## Part 5 — Real-time epilepsy detector (C++)

Requires the capture module loaded (it reads `/proc/drm_fb_raw`).

```bash
g++ -O3 -std=c++17 mitigation/detector/detector.cpp -o epilepsy_monitor \
    $(pkg-config --cflags --libs opencv4) -lpthread
./epilepsy_monitor          # add -HDR for HDR/Michelson mode
```

It prints `*** EPILEPSY RISK DETECTED! ***` when a flashing/red pattern crosses
the frequency + area thresholds. Press Enter to stop.

> Note: the detector spawns 24 worker threads per frame (`NTHREADS`). On a VM with
> fewer vCPUs this is oversubscribed and slower than native — detection is still
> correct, just don't quote VM latency as your headline number. You can lower
> `NTHREADS` in the source if needed.

---

## Part 6 — Generate test videos (Python, no GPU needed)

These scripts run anywhere (pure OpenCV/NumPy) and create videos that
deliberately violate the photosensitivity guidelines.

⚠️ **Edit the hardcoded output path first.** The scripts write to
`/home/carbon/Documents/WashU/flash_violation_videos` — change `output_dir` near
the top of each script to a path that exists in your VM (e.g. `~/flash_videos`).

```bash
python3 Dataset_Generation/color_flash_violations.py        # red-flash violations
python3 Dataset_Generation/michelson_absolute_violations.py # luminance-flash violations
```

You can play a generated video full-screen and run `./epilepsy_monitor` in parallel
to see live detection.

---

## Part 7 — Mitigations

**Blue overlay (X11)** — masks harmful frames with a full-screen blue window:
```bash
cd overlay_userspace
gcc blue_overlay.c -o blue_overlay -lX11
./blue_overlay              # Ctrl-C to remove. Must run inside the XFCE session.
```

**Frame-rate throttle (kernel module)** — delays each page flip so the
presentation rate falls below the harmful threshold:
```bash
cd framerate_freeze
make
sudo insmod flip_intercept.ko owner_uid=$(id -u)   # lets your user arm it
echo "throttle 45 200 3000" > /sys/kernel/flip_intercept/arm
cat /sys/kernel/flip_intercept/status
echo 1 > /sys/kernel/flip_intercept/disarm
sudo rmmod flip_intercept
```
> `throttle <count> <ms per flip> <watchdog ms>`. A hold of >=167 ms caps
> presentation at 6 fps, which caps any content at 3 flashes/sec. The watchdog
> disarms unconditionally, so it is refreshed by whoever armed it - if that
> process dies, the throttle clears itself.
>
> It only fires if the compositor uses the legacy `drm_mode_page_flip_ioctl`
> path. X11's modesetting driver does; Wayland/atomic compositors may not.
> See `docs/flip-interception-scope.md` for why refusing flips does not work.

---

## Troubleshooting

| Symptom | Cause / Fix |
| --- | --- |
| Module won’t compile (`unknown type 'struct dma_buf_map'`) | You’re on a 6.x kernel. Switch to Ubuntu 22.04 GA 5.15 (see top of this file). |
| `Pixel data: NOT AVAILABLE` | Display card isn’t `virtio-gpu-pci`, or GPU acceleration is on. Fix Part 1.4. |
| Captured image is striped/garbled but says AVAILABLE | Check `Tiling:` — if it wrongly says `X-tiled`, the linear framebuffer hit the `pitch % 512` fallback. Two-line fix in `detect_intel_tiling()`. |
| `capture_count: 0` | No framebuffers created yet — open/move a window or change resolution. |
| `blue_overlay`: “Cannot open X display” | Not in a graphical session, or on Wayland. Use the XFCE (X11) session. |
| Freeze does nothing | Compositor uses atomic page flips, not the legacy ioctl. Expected limitation. |
| Detector: “Cannot access /proc/drm_fb_pixels” | The capture module isn’t loaded. Do Part 4 first. |

---

## Sources
- dma-buf-map → iosys-map rename (kernel 5.18):
  <https://patchwork.kernel.org/project/linux-media/patch/20220128083626.3012259-2-lucas.demarchi@intel.com/>
</content>
</invoke>
