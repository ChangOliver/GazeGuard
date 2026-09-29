#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/kprobes.h>
#include <linux/version.h>
#include <linux/io.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/dma-buf.h>
#include <linux/dma-resv.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_device.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_cache.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("DRM FB Content Extractor");
MODULE_DESCRIPTION("Extract actual DRM framebuffer pixel content with detiling");
MODULE_VERSION("2.2");

#define PROC_NAME "drm_fb_pixels"
#define PROC_RAW_NAME "drm_fb_raw"
#define MAX_FB_CAPTURE 5
#define MAX_CAPTURE_SIZE (3840 * 1080 * 4)

/* The kprobe on drm_framebuffer_init fires for every framebuffer any client
 * creates - including hardware cursor planes (256x256 on Intel) and small
 * client surfaces. Those used to evict the real display framebuffer from the
 * ring the moment the mouse moved. Only track display-sized buffers. */
#define MIN_CAPTURE_WIDTH  640
#define MIN_CAPTURE_HEIGHT 480

// Intel tiling definitions
#define INTEL_TILE_X_WIDTH  512
#define INTEL_TILE_X_HEIGHT 8
#define INTEL_TILE_Y_WIDTH  128
#define INTEL_TILE_Y_HEIGHT 32

#ifndef I915_FORMAT_MOD_X_TILED
#define I915_FORMAT_MOD_X_TILED fourcc_mod_code(INTEL, 1)
#endif
#ifndef I915_FORMAT_MOD_Y_TILED
#define I915_FORMAT_MOD_Y_TILED fourcc_mod_code(INTEL, 2)
#endif
#ifndef I915_FORMAT_MOD_Yf_TILED
#define I915_FORMAT_MOD_Yf_TILED fourcc_mod_code(INTEL, 3)
#endif

enum intel_tiling {
    INTEL_TILING_NONE = 0,
    INTEL_TILING_X,
    INTEL_TILING_Y,
    INTEL_TILING_YF
};

struct fb_pixel_data {
    struct drm_framebuffer *fb;
    struct drm_device *dev;
    void *pixel_buffer;
    size_t buffer_size;
    size_t alloc_size;          /* allocated size of pixel_buffer, kept across captures */
    uint32_t width, height;
    uint32_t format;
    uint32_t pitch;
    uint64_t timestamp;
    bool valid;
    bool has_pixels;
    bool is_detiled;
    enum intel_tiling detected_tiling;
};

/* The kprobe handler runs with preemption disabled, so it must not sleep:
 * no mutex, no vmalloc, no page-cache walks. It only snapshots what it needs
 * from the framebuffer, takes a reference on the GEM object so the buffer
 * outlives the framebuffer if need be, and queues the copy. The copy runs in
 * process context on an ordered workqueue, where sleeping is legal, so it
 * can also wait for rendering to finish.
 *
 * Doing the copy in the handler used to stall the thread creating the
 * framebuffer (Xorg) for ~20-50 ms per frame, capping the display at ~30 Hz,
 * and is the suspected cause of the freeze on rmmod
 * (docs/fb-extractor-unload-freeze.md). */
#define MAX_PENDING    4        /* captures queued at once; more are dropped */
#define RENDER_WAIT_MS 50       /* bound on waiting for the GPU to finish */

struct capture_request {
    struct work_struct work;
    atomic_t busy;
    struct drm_gem_object *obj; /* referenced from queue to completion */
    struct drm_device *dev;
    struct drm_framebuffer *fb; /* identity only, for the proc listing; never dereferenced */
    uint32_t width, height;
    uint32_t format;
    uint32_t pitch;
    enum intel_tiling tiling;
    uint64_t timestamp;         /* when the framebuffer was created */
};

static struct capture_request requests[MAX_PENDING];
static struct workqueue_struct *capture_wq;
static atomic_t dropped_captures = ATOMIC_INIT(0);

static struct fb_pixel_data captured_fbs[MAX_FB_CAPTURE];
static int capture_count = 0;
static int current_index = 0;
static DEFINE_MUTEX(capture_mutex);
static struct proc_dir_entry *proc_entry;
static struct proc_dir_entry *proc_raw_entry;

static inline unsigned int tile_offset_x(unsigned int x, unsigned int tile_width)
{
    return (x & (tile_width - 1));
}

static inline unsigned int tile_offset_y(unsigned int y, unsigned int tile_height)
{
    return (y & (tile_height - 1));
}

// Detect Intel tiling based on framebuffer properties
static enum intel_tiling detect_intel_tiling(struct drm_framebuffer *fb)
{
    uint64_t modifier;
    
    if (!fb || !fb->modifier)
        return INTEL_TILING_NONE;
    
    modifier = fb->modifier;
    
    // Check for Intel-specific modifiers
    switch (modifier) {
        case I915_FORMAT_MOD_X_TILED:
            return INTEL_TILING_X;
        case I915_FORMAT_MOD_Y_TILED:
            return INTEL_TILING_Y;
        case I915_FORMAT_MOD_Yf_TILED:
            return INTEL_TILING_YF;
        default:
            if (fb->pitches[0] % INTEL_TILE_X_WIDTH == 0) {
                pr_info("Detected potential X-tiling based on pitch alignment\n");
                return INTEL_TILING_X;
            }
            return INTEL_TILING_NONE;
    }
}

static int convert_tiled_to_linear(const uint8_t *src_buffer, uint8_t *dst_buffer,
                                  uint32_t width, uint32_t height, uint32_t pitch,
                                  enum intel_tiling tiling)
{
    uint32_t tile_w, tile_h;
    uint32_t x, y;
    uint32_t tile_x, tile_y, tile_index;
    uint32_t in_tile_x, in_tile_y;
    uint32_t src_offset, dst_offset;
    uint32_t tile_size, tiles_per_row;
    uint32_t bytes_per_pixel = 4; // Assuming 32-bit pixels (ARGB/XRGB)
    
    if (!src_buffer || !dst_buffer) {
        return -EINVAL;
    }
    
    switch (tiling) {
        case INTEL_TILING_X:
            tile_w = INTEL_TILE_X_WIDTH;
            tile_h = INTEL_TILE_X_HEIGHT;
            break;
        case INTEL_TILING_Y:
        case INTEL_TILING_YF:
            tile_w = INTEL_TILE_Y_WIDTH;
            tile_h = INTEL_TILE_Y_HEIGHT;
            break;
        default:
            pr_warn("Unknown tiling type: %d\n", tiling);
            return -EINVAL;
    }
    
    tile_size = tile_w * tile_h;
    tiles_per_row = pitch / tile_w;
    
    pr_info("Converting %s-tiled buffer: %dx%d, pitch=%d, tile=%dx%d\n",
            (tiling == INTEL_TILING_X) ? "X" : "Y", width, height, pitch, tile_w, tile_h);
    
    // Convert pixel by pixel
    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            uint32_t byte_x = x * bytes_per_pixel;
            uint32_t byte_offset;
            
            // Calculate tile coordinates
            tile_x = byte_x / tile_w;
            tile_y = y / tile_h;
            tile_index = tile_y * tiles_per_row + tile_x;
            
            // Calculate position within tile
            in_tile_x = tile_offset_x(byte_x, tile_w);
            in_tile_y = tile_offset_y(y, tile_h);
            
            // Calculate source offset in tiled buffer
            src_offset = tile_index * tile_size + in_tile_y * tile_w + in_tile_x;
            
            // Calculate destination offset in linear buffer
            dst_offset = y * width * bytes_per_pixel + x * bytes_per_pixel;
            
            // Copy all bytes for this pixel
            for (byte_offset = 0; byte_offset < bytes_per_pixel; byte_offset++) {
                if (src_offset + byte_offset < height * pitch &&
                    dst_offset + byte_offset < height * width * bytes_per_pixel) {
                    dst_buffer[dst_offset + byte_offset] = src_buffer[src_offset + byte_offset];
                }
            }
        }
    }
    
    return 0;
}

/* X-tiled: a tile is 512 bytes x 8 rows, exactly one page, tiles row-major
 * with pitch / 512 per tile row. Each tile row is a linear 512-byte run, so
 * detiling is one memcpy per tile row. Output is byte-identical to
 * convert_tiled_to_linear() for X tiling, which does the same mapping a byte
 * at a time and took ~18 ms per 1080p frame. */
static int copy_x_tiled_pages(struct address_space *mapping, pgoff_t num_pages,
                              uint8_t *dst, uint32_t width, uint32_t height,
                              uint32_t pitch)
{
    const uint32_t row_bytes = width * 4, tiles_per_row = pitch / INTEL_TILE_X_WIDTH;
    uint32_t ty, tx, r;

    for (ty = 0; ty < DIV_ROUND_UP(height, INTEL_TILE_X_HEIGHT); ty++) {
        for (tx = 0; tx < tiles_per_row && tx * INTEL_TILE_X_WIDTH < row_bytes; tx++) {
            pgoff_t index = (pgoff_t)ty * tiles_per_row + tx;
            uint32_t n = min_t(uint32_t, INTEL_TILE_X_WIDTH, row_bytes - tx * INTEL_TILE_X_WIDTH);
            struct page *page;
            uint8_t *src;

            if (index >= num_pages)
                return -ERANGE;
            page = find_get_page(mapping, index);
            if (!page)
                return -ENODATA;
            src = kmap_atomic(page);
            /* The GPU writes scanout buffers without going through the CPU
             * caches; drop any line cached by an earlier read of this buffer. */
            drm_clflush_virt_range(src, PAGE_SIZE);
            for (r = 0; r < INTEL_TILE_X_HEIGHT && ty * INTEL_TILE_X_HEIGHT + r < height; r++)
                memcpy(dst + (size_t)(ty * INTEL_TILE_X_HEIGHT + r) * row_bytes + tx * INTEL_TILE_X_WIDTH,
                       src + r * INTEL_TILE_X_WIDTH, n);
            kunmap_atomic(src);
            put_page(page);
        }
    }
    return 0;
}

static int extract_gem_pixels(struct drm_gem_object *gem_obj, struct fb_pixel_data *capture)
{
    int ret = 0;
    void *raw_buffer = NULL;
    size_t raw_buffer_size;
    bool needs_detiling = false;
    
    if (!gem_obj || !capture) {
        return -EINVAL;
    }

    pr_info("Extracting pixels from GEM object: size=%zu\n", gem_obj->size);

    // X-tiled SHMEM buffers: detile straight from the pages, no raw copy
    if (capture->detected_tiling == INTEL_TILING_X &&
        capture->pitch % INTEL_TILE_X_WIDTH == 0 &&
        (size_t)capture->width * capture->height * 4 <= capture->buffer_size &&
        gem_obj->filp && gem_obj->filp->f_mapping) {
        pr_info("Trying SHMEM mapping method\n");
        pr_info("Converting X-tiled buffer: %dx%d, pitch=%d, tile=%dx%d\n",
                capture->width, capture->height, capture->pitch,
                INTEL_TILE_X_WIDTH, INTEL_TILE_X_HEIGHT);
        ret = copy_x_tiled_pages(gem_obj->filp->f_mapping,
                                 (gem_obj->size + PAGE_SIZE - 1) >> PAGE_SHIFT,
                                 (uint8_t *)capture->pixel_buffer,
                                 capture->width, capture->height, capture->pitch);
        if (ret == 0) {
            pr_info("Copied %zu bytes via SHMEM method\n", capture->buffer_size);
            capture->is_detiled = true;
            pr_info("Successfully detiled framebuffer\n");
            return 0;
        }
        pr_warn("Failed to detile framebuffer: %d\n", ret);
        return ret;
    }

    // Check if we need detiling
    if (capture->detected_tiling != INTEL_TILING_NONE) {
        needs_detiling = true;
        raw_buffer_size = capture->height * capture->pitch;
        raw_buffer = vmalloc(raw_buffer_size);
        if (!raw_buffer) {
            pr_err("Failed to allocate raw buffer for detiling (%zu bytes)\n", raw_buffer_size);
            return -ENOMEM;
        }
        pr_info("Allocated raw buffer for detiling: %zu bytes\n", raw_buffer_size);
    }

    // Try different methods to access the GEM object data
    
    // Method 1: Try SHMEM-based GEM objects
    if (gem_obj->filp && gem_obj->filp->f_mapping) {
        struct address_space *mapping = gem_obj->filp->f_mapping;
        size_t copied = 0;
        pgoff_t index = 0;
        pgoff_t num_pages;
        void *target_buffer = needs_detiling ? raw_buffer : capture->pixel_buffer;
        size_t target_size = needs_detiling ? raw_buffer_size : capture->buffer_size;
        
        pr_info("Trying SHMEM mapping method\n");
        
        num_pages = (gem_obj->size + PAGE_SIZE - 1) >> PAGE_SHIFT;
        
        while (copied < target_size && index < num_pages) {
            struct page *page = find_get_page(mapping, index);
            if (page) {
                void *kaddr = kmap_atomic(page);
                if (kaddr) {
                    size_t to_copy = min_t(size_t, PAGE_SIZE, target_size - copied);
                    drm_clflush_virt_range(kaddr, PAGE_SIZE);
                    memcpy((char*)target_buffer + copied, kaddr, to_copy);
                    copied += to_copy;
                    kunmap_atomic(kaddr);
                }
                put_page(page);
            }
            index++;
        }
        
        if (copied > 0) {
            pr_info("Copied %zu bytes via SHMEM method\n", copied);
            if (needs_detiling) {
                ret = convert_tiled_to_linear((uint8_t*)raw_buffer, (uint8_t*)capture->pixel_buffer,
                                            capture->width, capture->height, capture->pitch,
                                            capture->detected_tiling);
                if (ret == 0) {
                    capture->is_detiled = true;
                    pr_info("Successfully detiled framebuffer\n");
                } else {
                    pr_warn("Failed to detile framebuffer: %d\n", ret);
                }
            }
            if (raw_buffer) vfree(raw_buffer);
            return ret;
        }
    }
    
    
    // Method 2: Try DMA-buf approach if it's an imported buffer
    if (gem_obj->dma_buf && gem_obj->import_attach) {
        struct dma_buf_map map;
        void *target_buffer = needs_detiling ? raw_buffer : capture->pixel_buffer;
        size_t target_size = needs_detiling ? raw_buffer_size : capture->buffer_size;
        
        pr_info("Trying DMA-buf method\n");
        
        ret = dma_buf_vmap(gem_obj->dma_buf, &map);
        if (ret == 0 && !dma_buf_map_is_null(&map)) {
            size_t to_copy = min_t(size_t, gem_obj->dma_buf->size, target_size);
            
            if (map.is_iomem) {
                memcpy_fromio(target_buffer, map.vaddr_iomem, to_copy);
            } else {
                memcpy(target_buffer, map.vaddr, to_copy);
            }
            
            dma_buf_vunmap(gem_obj->dma_buf, &map);
            pr_info("Copied %zu bytes via DMA-buf method\n", to_copy);
            
            if (needs_detiling) {
                ret = convert_tiled_to_linear((uint8_t*)raw_buffer, (uint8_t*)capture->pixel_buffer,
                                            capture->width, capture->height, capture->pitch,
                                            capture->detected_tiling);
                if (ret == 0) {
                    capture->is_detiled = true;
                    pr_info("Successfully detiled framebuffer\n");
                } else {
                    pr_warn("Failed to detile framebuffer: %d\n", ret);
                }
            }
            if (raw_buffer) vfree(raw_buffer);
            return ret;
        }
    }
    
    if (raw_buffer) vfree(raw_buffer);
    pr_warn("Could not access pixel data from GEM object\n");
    return -ENODATA;
}

// Capture framebuffer pixel content. Runs on the capture workqueue.
static int capture_fb_pixels(struct capture_request *req)
{
    struct fb_pixel_data *capture;
    int ret;
    size_t expected_size;
    void *buffer;
    size_t alloc_size;

    mutex_lock(&capture_mutex);
    
    capture = &captured_fbs[current_index];
    
    // Keep the previous capture's buffer; reallocate only if it is too small
    buffer = capture->pixel_buffer;
    alloc_size = capture->alloc_size;
    
    memset(capture, 0, sizeof(*capture));
    capture->fb = req->fb;
    capture->dev = req->dev;
    capture->width = req->width;
    capture->height = req->height;
    capture->format = req->format;
    capture->pitch = req->pitch;
    capture->timestamp = req->timestamp;
    capture->is_detiled = false;
    
    // Intel tiling, detected when the framebuffer was created
    capture->detected_tiling = req->tiling;
    
    expected_size = capture->height * capture->width * 4; // 4 bytes per pixel for ARGB
    if (expected_size > MAX_CAPTURE_SIZE) {
        expected_size = MAX_CAPTURE_SIZE;
        pr_warn("Framebuffer too large, limiting to %d bytes\n", MAX_CAPTURE_SIZE);
    }
    
    capture->buffer_size = expected_size;
    
    // Allocate buffer for pixel data (linear format)
    if (!buffer || alloc_size < capture->buffer_size) {
        vfree(buffer);
        alloc_size = capture->buffer_size;
        buffer = vmalloc(alloc_size);
    }
    capture->pixel_buffer = buffer;
    capture->alloc_size = buffer ? alloc_size : 0;
    if (!capture->pixel_buffer) {
        pr_err("Failed to allocate pixel buffer (%zu bytes)\n", capture->buffer_size);
        mutex_unlock(&capture_mutex);
        return -ENOMEM;
    }
    
    pr_info("Framebuffer info: %dx%d, format=0x%08x, pitch=%d, tiling=%s\n",
            capture->width, capture->height, capture->format, capture->pitch,
            (capture->detected_tiling == INTEL_TILING_X) ? "X-tiled" :
            (capture->detected_tiling == INTEL_TILING_Y) ? "Y-tiled" :
            (capture->detected_tiling == INTEL_TILING_YF) ? "Yf-tiled" : "linear");
    
    // Extract pixel data from the primary GEM object
    ret = extract_gem_pixels(req->obj, capture);
    if (ret == 0) {
        capture->has_pixels = true;
        capture->valid = true;
        
        if (capture->is_detiled) {
            pr_info("Successfully captured and detiled framebuffer pixels: %dx%d, format=0x%08x, %zu bytes\n",
                    capture->width, capture->height, capture->format, capture->buffer_size);
        } else {
            pr_info("Successfully captured framebuffer pixels: %dx%d, format=0x%08x, %zu bytes\n",
                    capture->width, capture->height, capture->format, capture->buffer_size);
        }
    } else {
        capture->has_pixels = false;
        capture->valid = true; // Still valid for metadata
        
        pr_info("Captured framebuffer metadata only: %dx%d, format=0x%08x\n",
                capture->width, capture->height, capture->format);
    }
    
    current_index = (current_index + 1) % MAX_FB_CAPTURE;
    if (capture_count < MAX_FB_CAPTURE) {
        capture_count++;
    }
    
    mutex_unlock(&capture_mutex);
    return 0;
}

static void capture_work_fn(struct work_struct *work)
{
    struct capture_request *req = container_of(work, struct capture_request, work);
    long left;

    /* The framebuffer is created before the GPU is guaranteed to have
     * finished drawing into it. Wait for its write fence, as the display
     * does before scanning it out, so the capture holds the final frame. */
    left = dma_resv_wait_timeout(req->obj->resv, false, false,
                                 msecs_to_jiffies(RENDER_WAIT_MS));
    if (left <= 0)
        pr_warn_ratelimited("Rendering not finished after %d ms, capturing anyway\n",
                            RENDER_WAIT_MS);

    capture_fb_pixels(req);

    drm_gem_object_put(req->obj);
    req->obj = NULL;
    atomic_set_release(&req->busy, 0);
}

// Snapshot the framebuffer and queue its capture. Called from the kprobe
// handler, so nothing here may sleep.
static void queue_fb_capture(struct drm_framebuffer *fb, struct drm_device *dev)
{
    struct capture_request *req = NULL;
    int i;

    if (!fb || !fb->obj[0] || !fb->format) {
        pr_warn("Invalid framebuffer or missing GEM object\n");
        return;
    }

    /* Skip cursor planes and other small surfaces. */
    if (fb->width < MIN_CAPTURE_WIDTH || fb->height < MIN_CAPTURE_HEIGHT) {
        pr_debug("Skipping %ux%u framebuffer (below display threshold)\n",
                 fb->width, fb->height);
        return;
    }

    for (i = 0; i < MAX_PENDING; i++) {
        if (atomic_cmpxchg(&requests[i].busy, 0, 1) == 0) {
            req = &requests[i];
            break;
        }
    }
    if (!req) {
        atomic_inc(&dropped_captures);
        pr_warn_ratelimited("Capture queue full, dropping framebuffer (%d dropped so far)\n",
                            atomic_read(&dropped_captures));
        return;
    }

    req->timestamp = ktime_get_ns();
    req->fb = fb;
    req->dev = dev;
    req->width = fb->width;
    req->height = fb->height;
    req->format = fb->format->format;
    req->pitch = fb->pitches[0];
    req->tiling = detect_intel_tiling(fb);
    req->obj = fb->obj[0];
    drm_gem_object_get(req->obj);       /* kref_get: safe in atomic context */
    queue_work(capture_wq, &req->work);
}

static int handler_drm_framebuffer_init(struct kprobe *p, struct pt_regs *regs)
{
    struct drm_device *dev;
    struct drm_framebuffer *fb;
    
    // Extract parameters based on architecture
#ifdef CONFIG_X86_64
    dev = (struct drm_device *)regs->di;
    fb = (struct drm_framebuffer *)regs->si;
#elif defined(CONFIG_ARM64)
    dev = (struct drm_device *)regs->regs[0];
    fb = (struct drm_framebuffer *)regs->regs[1];
#else
    return 0;
#endif

    if (!dev || !fb) {
        return 0;
    }

    pr_info("Intercepted framebuffer init: %dx%d, format=0x%08x\n", 
            fb->width, fb->height, fb->format ? fb->format->format : 0);

    // Queue the capture; the copy itself happens on the workqueue
    queue_fb_capture(fb, dev);
    
    return 0;
}

// Kprobe structure
static struct kprobe kp_drm_fb_init = {
    .symbol_name = "drm_framebuffer_init",
    .pre_handler = handler_drm_framebuffer_init,
};

// Convert pixel format to string
static const char* format_to_string(uint32_t format)
{
    switch(format) {
        case DRM_FORMAT_XRGB8888: return "XRGB8888";
        case DRM_FORMAT_ARGB8888: return "ARGB8888";
        case DRM_FORMAT_RGB565: return "RGB565";
        case DRM_FORMAT_XBGR8888: return "XBGR8888";
        case DRM_FORMAT_ABGR8888: return "ABGR8888";
        default: return "UNKNOWN";
    }
}

// Proc file for displaying capture information
static int drm_fb_proc_show(struct seq_file *m, void *v)
{
    int i;
    
    mutex_lock(&capture_mutex);
    
    seq_printf(m, "DRM Framebuffer Pixel Extractor with Intel Detiling\n");
    seq_printf(m, "Captured framebuffers: %d\n\n", capture_count);
    
    for (i = 0; i < capture_count; i++) {
        struct fb_pixel_data *capture = &captured_fbs[i];
        const char *tiling_str;
        
        if (!capture->valid)
            continue;
        
        switch (capture->detected_tiling) {
            case INTEL_TILING_X:
                tiling_str = "X-tiled";
                break;
            case INTEL_TILING_Y:
                tiling_str = "Y-tiled";
                break;
            case INTEL_TILING_YF:
                tiling_str = "Yf-tiled";
                break;
            default:
                tiling_str = "Linear";
                break;
        }
            
        seq_printf(m, "Capture %d:\n", i);
        seq_printf(m, "  Timestamp: %llu ns\n", capture->timestamp);
        seq_printf(m, "  Device: %p\n", capture->dev);
        seq_printf(m, "  Framebuffer: %p\n", capture->fb);
        seq_printf(m, "  Dimensions: %dx%d\n", capture->width, capture->height);
        seq_printf(m, "  Format: 0x%08x (%s)\n", capture->format, format_to_string(capture->format));
        seq_printf(m, "  Pitch: %d bytes/row\n", capture->pitch);
        seq_printf(m, "  Buffer size: %zu bytes\n", capture->buffer_size);
        seq_printf(m, "  Tiling: %s\n", tiling_str);
        seq_printf(m, "  Detiled: %s\n", capture->is_detiled ? "YES" : "NO");
        seq_printf(m, "  Pixel data: %s\n", capture->has_pixels ? "AVAILABLE (LINEAR)" : "NOT AVAILABLE");
        
        if (capture->has_pixels && capture->pixel_buffer) {
            int j;
            seq_printf(m, "  First 64 bytes (hex): ");
            for (j = 0; j < min_t(size_t, 64, capture->buffer_size); j++) {
                seq_printf(m, "%02x", ((unsigned char*)capture->pixel_buffer)[j]);
                if ((j + 1) % 16 == 0) seq_printf(m, "\n                        ");
                else if ((j + 1) % 4 == 0) seq_printf(m, " ");
            }
            seq_printf(m, "\n");
            
            if (capture->buffer_size >= 4) {
                uint32_t *pixels = (uint32_t*)capture->pixel_buffer;
                uint32_t first_pixel = pixels[0];
                seq_printf(m, "  First pixel (ARGB): 0x%08x\n", first_pixel);
            }
        }
        seq_printf(m, "\n");
    }
    
    mutex_unlock(&capture_mutex);
    return 0;
}


static ssize_t drm_fb_raw_read(struct file *file, char __user *buffer, size_t count, loff_t *pos)
{
    struct fb_pixel_data *capture = NULL;
    loff_t offset = *pos;
    size_t to_copy;
    int ret;
    int i;
    
    mutex_lock(&capture_mutex);
    
    /* Find the most recent capture with pixel data. captured_fbs is a ring
     * buffer and current_index is the next slot to be written, so the newest
     * entry is at current_index - 1; walk backwards from there. Indexing
     * 0..capture_count-1 instead would pin a fixed slot, not the newest. */
    for (i = 1; i <= capture_count; i++) {
        int idx = (current_index - i + MAX_FB_CAPTURE) % MAX_FB_CAPTURE;
        if (captured_fbs[idx].valid && captured_fbs[idx].has_pixels) {
            capture = &captured_fbs[idx];
            break;
        }
    }
    
    if (!capture || !capture->pixel_buffer) {
        mutex_unlock(&capture_mutex);
        return -ENODATA;
    }
    
    // Check bounds
    if (offset >= capture->buffer_size) {
        mutex_unlock(&capture_mutex);
        return 0; // EOF
    }
    
    to_copy = min_t(size_t, count, capture->buffer_size - offset);
    
    ret = copy_to_user(buffer, (char*)capture->pixel_buffer + offset, to_copy);
    if (ret) {
        mutex_unlock(&capture_mutex);
        return -EFAULT;
    }
    
    *pos += to_copy;
    mutex_unlock(&capture_mutex);
    
    return to_copy;
}

static int drm_fb_proc_open(struct inode *inode, struct file *file)
{
    return single_open(file, drm_fb_proc_show, NULL);
}

static const struct proc_ops drm_fb_proc_ops = {
    .proc_open = drm_fb_proc_open,
    .proc_read = seq_read,
    .proc_lseek = seq_lseek,
    .proc_release = single_release,
};

static const struct proc_ops drm_fb_raw_ops = {
    .proc_read = drm_fb_raw_read,
    .proc_lseek = default_llseek,
};

static int __init drm_fb_extractor_init(void)
{
    int ret;
    int i;

    pr_info("DRM Framebuffer Pixel Extractor loading\n");

    memset(captured_fbs, 0, sizeof(captured_fbs));
    capture_count = 0;
    current_index = 0;

    // Ordered, so captures land in the ring in creation order
    capture_wq = alloc_ordered_workqueue("drm_fb_capture", 0);
    if (!capture_wq) {
        pr_err("Failed to create capture workqueue\n");
        return -ENOMEM;
    }
    for (i = 0; i < MAX_PENDING; i++) {
        INIT_WORK(&requests[i].work, capture_work_fn);
        atomic_set(&requests[i].busy, 0);
    }

    // Register kprobe
    ret = register_kprobe(&kp_drm_fb_init);
    if (ret < 0) {
        pr_err("Failed to register kprobe: %d\n", ret);
        destroy_workqueue(capture_wq);
        return ret;
    }

    // Create proc entries
    proc_entry = proc_create(PROC_NAME, 0644, NULL, &drm_fb_proc_ops);
    if (!proc_entry) {
        pr_err("Failed to create proc entry %s\n", PROC_NAME);
        unregister_kprobe(&kp_drm_fb_init);
        destroy_workqueue(capture_wq);
        return -ENOMEM;
    }
    
    proc_raw_entry = proc_create(PROC_RAW_NAME, 0644, NULL, &drm_fb_raw_ops);
    if (!proc_raw_entry) {
        pr_err("Failed to create proc entry %s\n", PROC_RAW_NAME);
        proc_remove(proc_entry);
        unregister_kprobe(&kp_drm_fb_init);
        destroy_workqueue(capture_wq);
        return -ENOMEM;
    }

    pr_info("DRM Framebuffer Pixel Extractor loaded\n");
    pr_info("Use 'cat /proc/%s' to view capture info\n", PROC_NAME);
    pr_info("Use 'cat /proc/%s' to access raw linear pixel data\n", PROC_RAW_NAME);
    
    return 0;
}

// Module cleanup
static void __exit drm_fb_extractor_exit(void)
{
    int i;

    pr_info("DRM Framebuffer Pixel Extractor unloading\n");

    // Remove proc entries
    if (proc_raw_entry) {
        proc_remove(proc_raw_entry);
    }
    if (proc_entry) {
        proc_remove(proc_entry);
    }

    // Unregister kprobe; once this returns no handler is running or can run
    unregister_kprobe(&kp_drm_fb_init);

    // Let queued captures finish; each drops its GEM reference
    destroy_workqueue(capture_wq);

    // Free allocated buffers
    mutex_lock(&capture_mutex);
    for (i = 0; i < MAX_FB_CAPTURE; i++) {
        if (captured_fbs[i].pixel_buffer) {
            vfree(captured_fbs[i].pixel_buffer);
            captured_fbs[i].pixel_buffer = NULL;
            captured_fbs[i].alloc_size = 0;
        }
    }
    capture_count = 0;
    mutex_unlock(&capture_mutex);

    pr_info("DRM Framebuffer Pixel Extractor unloaded\n");
}

module_init(drm_fb_extractor_init);
module_exit(drm_fb_extractor_exit);
