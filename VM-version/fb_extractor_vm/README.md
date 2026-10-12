# fb_extractor_vm — per-frame framebuffer capture for VMs (virtio-gpu)

A drop-in replacement for `../mitigation/fb_extractor` that works inside a VM using the
**virtio-gpu** display, where the original module captures nothing useful.

## Why this exists

The original `fb_extractor` hooks **`drm_framebuffer_init`**, which fires when a
framebuffer object is *created*.

- **Bare-metal Intel:** the graphics stack created a new framebuffer object
  almost every frame (direct scanout / page-flipping app buffers), so
  "creation" happened ~per-frame and it behaved like a live capture.
- **virtio-gpu (in a VM):** the compositor renders into a **single long-lived
  scanout buffer** created once at startup and reused forever. So
  `drm_framebuffer_init` never fires for the screen after boot — only the 64×64
  hardware **cursor** keeps generating new framebuffers. The result: the
  original module only ever captures the cursor.

## What changed

This module hooks **`virtio_gpu_primary_plane_update`** instead — the primary
plane's `atomic_update` callback. In modern DRM, legacy page-flips, atomic
commits and dirty-fb updates all funnel through the plane update, so it fires on
**every frame** the screen changes and exposes the current scanout buffer as
`plane->state->fb`.

Key properties:
- **Per-frame, live** capture (not snapshot-on-creation).
- **No cursor pollution** — the cursor lives on a *separate* cursor plane, so it
  never reaches the primary-plane hook.
- **Same `/proc` interface** (`/proc/drm_fb_pixels`, `/proc/drm_fb_raw`) as the
  original, so the C++ detector and `ffmpeg` work unchanged.

### Feature parity with the original (kept)
- Intel **X / Y / Yf tiling detection** and full **detile** pass.
- Two GEM access methods: **shmem** page-cache (virtio-gpu) and imported
  **dma-buf**.
- Rich `/proc/drm_fb_pixels` metadata (tiling, detiled flag, hex dump, first
  pixel).

> Detiling is **dormant on virtio-gpu** because virtual framebuffers are linear
> (`Tiling: Linear`). It is carried for parity and for the GPU-passthrough case
> (a real Intel GPU handed to the VM), where X/Y-tiled buffers reappear.

### Improvements over the original
1. **Per-frame live capture** instead of snapshot-on-creation.
2. Heavy work (page reads, `dma_buf_vmap`, detiling) runs in a **workqueue
   (process context)**. The original does `vmalloc`/`dma_buf_vmap` inside the
   kprobe handler, which is unsafe in atomic context — here the handler only
   takes an fb reference and schedules work.
3. Capture and detile **scratch buffers are allocated once at load**, not per
   frame — no allocation on the hot path.
4. `detect_intel_tiling()` **no longer guesses "X-tiled" from pitch alignment**.
   The original flagged any linear framebuffer whose pitch was a multiple of 512
   (i.e. every 128-aligned XRGB width, including virtio-gpu's) as X-tiled and
   corrupted it. Tiling is now decided solely by the framebuffer modifier.

This is a **VM/virtio-gpu-oriented** variant. On bare metal, keep using
`../mitigation/fb_extractor` (which hooks `drm_framebuffer_init`, as described in the paper).

## Build & load

```bash
make
sudo insmod drm_fb_vm_extractor.ko
dmesg | tail -n 5            # expect: "drm_fb_vm: loaded, hooking virtio_gpu_primary_plane_update"
```

If `register_kprobe` fails, confirm the symbol exists (the virtio_gpu driver
must be loaded):

```bash
sudo grep virtio_gpu_primary_plane_update /proc/kallsyms
```

## Verify

```bash
cat /proc/drm_fb_pixels      # "Frames captured:" should climb as the screen updates
```

`Frames captured` should increase whenever anything on screen changes (move a
window, play a video). Note the `Dimensions:` line, then grab a frame:

```bash
ffmpeg -f rawvideo -pixel_format bgr0 -video_size <WxH> -i /proc/drm_fb_raw \
       -frames:v 1 capture.png
```

Use the **current** resolution from `/proc/drm_fb_pixels` for `<WxH>`.

## Unload

```bash
sudo rmmod drm_fb_vm_extractor
```

## Notes / limitations

- Only one module that creates `/proc/drm_fb_pixels` and `/proc/drm_fb_raw` can
  be loaded at a time — unload `drm_fb_pixel_extractor` before loading this.
- Reads of `/proc/drm_fb_raw` are lock-free against the per-frame writer, so a
  frame updating mid-read can cause minor tearing — harmless for flash
  detection.
- Targets the VM's 5.15 kernel and uses the 5.11–5.17 dma-buf API
  (`struct dma_buf_map`), exactly like the original.
