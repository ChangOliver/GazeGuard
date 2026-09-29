// Per-frame DRM framebuffer extractor for virtio-gpu (VM variant).
// The original module hooks drm_framebuffer_init, which only fires when a
// framebuffer is created. On virtio-gpu the scanout buffer is created once and
// reused, so we hook the primary plane update instead - it fires every frame
// and gives us the current framebuffer via plane->state->fb.

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/kprobes.h>
#include <linux/version.h>
#include <linux/io.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/dma-buf.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/fs.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_plane.h>
#include <drm/drm_device.h>
#include <drm/drm_fourcc.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("DRM FB Content Extractor (VM/virtio per-frame)");
MODULE_DESCRIPTION("Per-frame DRM framebuffer capture (virtio-gpu) with Intel detiling");
MODULE_VERSION("3.0");

#define PROC_NAME      "drm_fb_pixels"
#define PROC_RAW_NAME  "drm_fb_raw"
#define MAX_CAPTURE_SIZE (4096 * 2160 * 4)
#define MIN_FB_DIMENSION 128   // skip cursor-sized framebuffers

// Intel tiling definitions
#define INTEL_TILE_X_WIDTH  512
#define INTEL_TILE_X_HEIGHT 8
#define INTEL_TILE_Y_WIDTH  128
#define INTEL_TILE_Y_HEIGHT 32

#ifndef I915_FORMAT_MOD_X_TILED
#define I915_FORMAT_MOD_X_TILED  fourcc_mod_code(INTEL, 1)
#endif
#ifndef I915_FORMAT_MOD_Y_TILED
#define I915_FORMAT_MOD_Y_TILED  fourcc_mod_code(INTEL, 2)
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

// Latest captured frame
static void   *live_buffer;      // final linear pixels served via /proc
static void   *tile_scratch;     // raw tiled bytes, used only when detiling
static size_t  buffer_cap;
static size_t  live_size;
static u32     live_w, live_h, live_pitch, live_format;
static enum intel_tiling live_tiling;
static bool    live_detiled;
static u64     live_timestamp;
static u64     frame_count;
static bool    live_valid;
static DEFINE_SPINLOCK(live_lock);

// Deferred capture: handler stashes the fb here (ref held) and schedules work
static struct drm_framebuffer *pending_fb;
static DEFINE_SPINLOCK(pending_lock);
static struct work_struct capture_work;

static struct proc_dir_entry *proc_entry;
static struct proc_dir_entry *proc_raw_entry;

// Convert pixel format to string
static const char *format_to_string(u32 format)
{
	switch (format) {
	case DRM_FORMAT_XRGB8888: return "XRGB8888";
	case DRM_FORMAT_ARGB8888: return "ARGB8888";
	case DRM_FORMAT_XBGR8888: return "XBGR8888";
	case DRM_FORMAT_ABGR8888: return "ABGR8888";
	case DRM_FORMAT_RGB565:   return "RGB565";
	default:                  return "UNKNOWN";
	}
}

static const char *tiling_to_string(enum intel_tiling t)
{
	switch (t) {
	case INTEL_TILING_X:  return "X-tiled";
	case INTEL_TILING_Y:  return "Y-tiled";
	case INTEL_TILING_YF: return "Yf-tiled";
	default:              return "Linear";
	}
}

// Detect tiling from the framebuffer modifier only (no pitch-based guessing)
static enum intel_tiling detect_intel_tiling(struct drm_framebuffer *fb)
{
	if (!fb)
		return INTEL_TILING_NONE;

	switch (fb->modifier) {
	case I915_FORMAT_MOD_X_TILED:
		return INTEL_TILING_X;
	case I915_FORMAT_MOD_Y_TILED:
		return INTEL_TILING_Y;
	case I915_FORMAT_MOD_Yf_TILED:
		return INTEL_TILING_YF;
	default:
		return INTEL_TILING_NONE;
	}
}

static inline unsigned int tile_offset_x(unsigned int x, unsigned int tile_width)
{
	return x & (tile_width - 1);
}

static inline unsigned int tile_offset_y(unsigned int y, unsigned int tile_height)
{
	return y & (tile_height - 1);
}

static int convert_tiled_to_linear(const u8 *src_buffer, u8 *dst_buffer,
				    u32 width, u32 height, u32 pitch,
				    enum intel_tiling tiling)
{
	u32 tile_w, tile_h, tile_size, tiles_per_row;
	u32 x, y, byte_offset;
	const u32 bpp = 4; // 32-bit pixels (ARGB/XRGB)

	if (!src_buffer || !dst_buffer)
		return -EINVAL;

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
		return -EINVAL;
	}

	tile_size = tile_w * tile_h;
	tiles_per_row = pitch / tile_w;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			u32 byte_x = x * bpp;
			u32 tile_x = byte_x / tile_w;
			u32 tile_y = y / tile_h;
			u32 tile_index = tile_y * tiles_per_row + tile_x;
			u32 in_tile_x = tile_offset_x(byte_x, tile_w);
			u32 in_tile_y = tile_offset_y(y, tile_h);
			u32 src_offset = tile_index * tile_size +
					 in_tile_y * tile_w + in_tile_x;
			u32 dst_offset = y * width * bpp + x * bpp;

			for (byte_offset = 0; byte_offset < bpp; byte_offset++) {
				if (src_offset + byte_offset < height * pitch &&
				    dst_offset + byte_offset < height * width * bpp)
					dst_buffer[dst_offset + byte_offset] =
						src_buffer[src_offset + byte_offset];
			}
		}
	}

	return 0;
}

// Read raw bytes from a GEM object (shmem first, then imported dma-buf)
static int read_gem(struct drm_gem_object *gem, void *dst, size_t dst_size)
{
	size_t copied = 0;

	if (!gem || !dst || dst_size == 0)
		return -EINVAL;

	// Method 1: SHMEM-based GEM objects (virtio-gpu)
	if (gem->filp && gem->filp->f_mapping) {
		struct address_space *mapping = gem->filp->f_mapping;
		pgoff_t index = 0;
		pgoff_t num_pages = (gem->size + PAGE_SIZE - 1) >> PAGE_SHIFT;

		while (copied < dst_size && index < num_pages) {
			struct page *page = find_get_page(mapping, index);

			if (page) {
				void *kaddr = kmap_atomic(page);

				if (kaddr) {
					size_t to_copy = min_t(size_t, PAGE_SIZE,
							       dst_size - copied);

					memcpy((char *)dst + copied, kaddr, to_copy);
					copied += to_copy;
					kunmap_atomic(kaddr);
				}
				put_page(page);
			}
			index++;
		}

		if (copied > 0)
			return (int)copied;
	}

	// Method 2: imported dma-buf
	if (gem->dma_buf && gem->import_attach) {
		struct dma_buf_map map;
		int ret = dma_buf_vmap(gem->dma_buf, &map);

		if (ret == 0 && !dma_buf_map_is_null(&map)) {
			size_t to_copy = min_t(size_t, gem->dma_buf->size, dst_size);

			if (map.is_iomem)
				memcpy_fromio(dst, map.vaddr_iomem, to_copy);
			else
				memcpy(dst, map.vaddr, to_copy);

			dma_buf_vunmap(gem->dma_buf, &map);
			return (int)to_copy;
		}
	}

	return copied > 0 ? (int)copied : -ENODATA;
}

// Extract one frame into live_buffer, detiling via tile_scratch if needed
static void capture_frame(struct drm_framebuffer *fb)
{
	struct drm_gem_object *gem;
	enum intel_tiling tiling;
	bool needs_detiling, detiled = false;
	u32 w, h, pitch, fmt;
	size_t final_size, raw_size;
	void *raw_target;
	int copied;

	if (!fb || !fb->obj[0])
		return;

	gem   = fb->obj[0];
	w     = fb->width;
	h     = fb->height;
	pitch = fb->pitches[0];
	fmt   = fb->format ? fb->format->format : 0;

	if (w < MIN_FB_DIMENSION || h < MIN_FB_DIMENSION)
		return;

	tiling = detect_intel_tiling(fb);
	needs_detiling = (tiling != INTEL_TILING_NONE);

	if (needs_detiling) {
		raw_target = tile_scratch;
		raw_size   = (size_t)h * pitch;
	} else {
		raw_target = live_buffer;
		raw_size   = (size_t)w * h * 4;
	}
	if (raw_size > buffer_cap)
		raw_size = buffer_cap;

	copied = read_gem(gem, raw_target, raw_size);
	if (copied <= 0)
		return;

	if (needs_detiling) {
		if (convert_tiled_to_linear(tile_scratch, live_buffer,
					    w, h, pitch, tiling) != 0)
			return;
		detiled = true;
		final_size = (size_t)w * h * 4;
		if (final_size > buffer_cap)
			final_size = buffer_cap;
	} else {
		final_size = copied;
	}

	spin_lock(&live_lock);
	live_w         = w;
	live_h         = h;
	live_pitch     = pitch;
	live_format    = fmt;
	live_tiling    = tiling;
	live_detiled   = detiled;
	live_size      = final_size;
	live_timestamp = ktime_get_ns();
	frame_count++;
	live_valid = true;
	spin_unlock(&live_lock);
}

// Workqueue: consume the pending framebuffer and capture it
static void capture_work_fn(struct work_struct *work)
{
	struct drm_framebuffer *fb;

	spin_lock(&pending_lock);
	fb = pending_fb;
	pending_fb = NULL;
	spin_unlock(&pending_lock);

	if (!fb)
		return;

	capture_frame(fb);
	drm_framebuffer_put(fb);
}

// Fires on every primary-plane update; plane->state->fb is the current scanout.
// Only take a reference and schedule work - the worker does the heavy lifting.
static int handler_plane_update(struct kprobe *p, struct pt_regs *regs)
{
	struct drm_plane *plane;
	struct drm_framebuffer *fb;
	bool scheduled = false;

	// Extract parameters based on architecture
#ifdef CONFIG_X86_64
	plane = (struct drm_plane *)regs->di;
#elif defined(CONFIG_ARM64)
	plane = (struct drm_plane *)regs->regs[0];
#else
	return 0;
#endif

	if (!plane || !plane->state)
		return 0;

	fb = plane->state->fb;
	if (!fb)
		return 0;

	if (fb->width < MIN_FB_DIMENSION || fb->height < MIN_FB_DIMENSION)
		return 0;

	// Coalesce to one capture in flight; the worker owns every put
	spin_lock(&pending_lock);
	if (!pending_fb) {
		drm_framebuffer_get(fb);
		pending_fb = fb;
		scheduled = true;
	}
	spin_unlock(&pending_lock);

	if (scheduled)
		schedule_work(&capture_work);

	return 0;
}

static struct kprobe kp_plane_update = {
	.symbol_name = "virtio_gpu_primary_plane_update",
	.pre_handler = handler_plane_update,
};

// Proc file for displaying capture information
static int drm_fb_proc_show(struct seq_file *m, void *v)
{
	u32 w, h, pitch, fmt;
	size_t size;
	enum intel_tiling tiling;
	bool detiled, valid;
	u64 ts, fc;
	int j;

	spin_lock(&live_lock);
	w = live_w; h = live_h; pitch = live_pitch; fmt = live_format;
	size = live_size; tiling = live_tiling; detiled = live_detiled;
	ts = live_timestamp; fc = frame_count; valid = live_valid;
	spin_unlock(&live_lock);

	seq_printf(m, "DRM Framebuffer Per-Frame Extractor (virtio-gpu primary plane hook)\n");
	seq_printf(m, "Frames captured: %llu\n\n", fc);

	if (!valid) {
		seq_printf(m, "No frame captured yet - is the screen updating?\n");
		return 0;
	}

	seq_printf(m, "Capture (latest):\n");
	seq_printf(m, "  Timestamp: %llu ns\n", ts);
	seq_printf(m, "  Dimensions: %ux%u\n", w, h);
	seq_printf(m, "  Format: 0x%08x (%s)\n", fmt, format_to_string(fmt));
	seq_printf(m, "  Pitch: %u bytes/row\n", pitch);
	seq_printf(m, "  Buffer size: %zu bytes\n", size);
	seq_printf(m, "  Tiling: %s\n", tiling_to_string(tiling));
	seq_printf(m, "  Detiled: %s\n", detiled ? "YES" : "NO");
	seq_printf(m, "  Pixel data: AVAILABLE (LINEAR)\n");

	seq_printf(m, "  First 64 bytes (hex): ");
	for (j = 0; j < min_t(size_t, 64, size); j++) {
		seq_printf(m, "%02x", ((unsigned char *)live_buffer)[j]);
		if ((j + 1) % 16 == 0)
			seq_printf(m, "\n                        ");
		else if ((j + 1) % 4 == 0)
			seq_printf(m, " ");
	}
	seq_printf(m, "\n");

	if (size >= 4) {
		u32 first_pixel = ((u32 *)live_buffer)[0];

		seq_printf(m, "  First pixel (ARGB): 0x%08x\n", first_pixel);
	}

	return 0;
}

static int drm_fb_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, drm_fb_proc_show, NULL);
}

static const struct proc_ops drm_fb_proc_ops = {
	.proc_open    = drm_fb_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

// Raw linear pixels of the latest frame
static ssize_t drm_fb_raw_read(struct file *file, char __user *buffer,
			       size_t count, loff_t *pos)
{
	loff_t offset = *pos;
	size_t size, to_copy;

	spin_lock(&live_lock);
	size = live_valid ? live_size : 0;
	spin_unlock(&live_lock);

	if (size == 0)
		return -ENODATA;
	if (offset >= size)
		return 0; // EOF

	to_copy = min_t(size_t, count, size - offset);

	if (copy_to_user(buffer, (char *)live_buffer + offset, to_copy))
		return -EFAULT;

	*pos += to_copy;
	return to_copy;
}

static const struct proc_ops drm_fb_raw_ops = {
	.proc_read  = drm_fb_raw_read,
	.proc_lseek = default_llseek,
};

static int __init drm_fb_vm_extractor_init(void)
{
	int ret;

	pr_info("drm_fb_vm: loading per-frame (virtio-gpu) framebuffer extractor\n");

	buffer_cap  = MAX_CAPTURE_SIZE;
	live_buffer = vmalloc(buffer_cap);
	if (!live_buffer)
		return -ENOMEM;

	tile_scratch = vmalloc(buffer_cap);
	if (!tile_scratch) {
		vfree(live_buffer);
		live_buffer = NULL;
		return -ENOMEM;
	}

	INIT_WORK(&capture_work, capture_work_fn);

	ret = register_kprobe(&kp_plane_update);
	if (ret < 0) {
		pr_err("drm_fb_vm: failed to register kprobe on %s: %d\n",
		       kp_plane_update.symbol_name, ret);
		goto err_free;
	}

	proc_entry = proc_create(PROC_NAME, 0444, NULL, &drm_fb_proc_ops);
	if (!proc_entry) {
		ret = -ENOMEM;
		goto err_kprobe;
	}

	proc_raw_entry = proc_create(PROC_RAW_NAME, 0444, NULL, &drm_fb_raw_ops);
	if (!proc_raw_entry) {
		ret = -ENOMEM;
		goto err_proc;
	}

	pr_info("drm_fb_vm: loaded, hooking %s\n", kp_plane_update.symbol_name);
	return 0;

err_proc:
	proc_remove(proc_entry);
err_kprobe:
	unregister_kprobe(&kp_plane_update);
err_free:
	vfree(tile_scratch);
	tile_scratch = NULL;
	vfree(live_buffer);
	live_buffer = NULL;
	return ret;
}

// Module cleanup
static void __exit drm_fb_vm_extractor_exit(void)
{
	pr_info("drm_fb_vm: unloading\n");

	// Stop new work, then drain any in-flight capture
	unregister_kprobe(&kp_plane_update);
	cancel_work_sync(&capture_work);

	spin_lock(&pending_lock);
	if (pending_fb) {
		struct drm_framebuffer *fb = pending_fb;

		pending_fb = NULL;
		spin_unlock(&pending_lock);
		drm_framebuffer_put(fb);
	} else {
		spin_unlock(&pending_lock);
	}

	if (proc_raw_entry)
		proc_remove(proc_raw_entry);
	if (proc_entry)
		proc_remove(proc_entry);

	vfree(tile_scratch);
	tile_scratch = NULL;
	vfree(live_buffer);
	live_buffer = NULL;

	pr_info("drm_fb_vm: unloaded\n");
}

module_init(drm_fb_vm_extractor_init);
module_exit(drm_fb_vm_extractor_exit);
