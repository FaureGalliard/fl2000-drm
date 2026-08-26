// SPDX-License-Identifier: GPL-2.0
/*
 * (C) Copyright 2012, Red Hat
 * (C) Copyright 2018-2020, Artem Mygaiev
 */

#include "fl2000.h"

#define DRM_DRIVER_NAME "fl2000_drm"
#define DRM_DRIVER_DESC "USB-HDMI"

#define DRM_DRIVER_MAJOR      0
#define DRM_DRIVER_MINOR      0
#define DRM_DRIVER_PATCHLEVEL 1

/* Maximum supported resolution, out-of-the-blue numbers */
#define FL20000_MAX_WIDTH  4000
#define FL20000_MAX_HEIGHT 4000

/* Force using 32-bit XRGB8888 on input for simplicity */
#define FL2000_FB_BPP 32
static const u32 fl2000_pixel_formats[] = {
	DRM_FORMAT_XRGB8888,
};

/* The cursor sprite is blended into the outgoing frame by the CPU, so alpha is
 * the only thing that matters here
 */
static const u32 fl2000_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

/* Maximum pixel clock set to 500MHz. It is hard to get more or less precise PLL configuration for
 * higher clock
 */
#define FL2000_MAX_PIXCLOCK 500000000

/* PLL computing precision is 6 digits after comma */
#define FL2000_PLL_PRECISION 1000000

/* Input xtal clock, Hz */
#define FL2000_XTAL 10000000 /* 10 MHz */

/* Internal vco clock min/max, Hz */
#define FL2000_VCOCLOCK_MIN 62500000 /* 62.5 MHz */
#define FL2000_VCOCLOCK_MAX 1000000000 /* 1GHz */

/* Maximum acceptable ppm error */
#define FL2000_PPM_ERR_MAX 500

/* Share of the raw line rate a bulk stream can actually sustain. This is not
 * the theoretical 8b/10b figure: after USB3 protocol overhead and this
 * device's own limits, ~60% is what the link really delivers. The number
 * decides bytes-per-pixel, and overestimating it is not benign - picking
 * RGB888 for a mode the link cannot carry does not degrade gracefully, the
 * stream simply falls behind and the monitor looks slow
 */
#define FL2000_BULK_BW_PERCENT 60

/* NOTE: multiply by the percentage, do not divide by it - the original
 * '* 100 / PERCENT' inflated every budget by 1/0.8 instead of shrinking it
 */
#define FL2000_BULK_BW_HIGH_SPEED	(480000000ull * FL2000_BULK_BW_PERCENT / 100 / 8)
#define FL2000_BULK_BW_SUPER_SPEED	(5000000000ull * FL2000_BULK_BW_PERCENT / 100 / 8)
#define FL2000_BULK_BW_SUPER_SPEED_PLUS (10000000000ull * FL2000_BULK_BW_PERCENT / 100 / 8)

/* @pixclock: pixel clock in kHz, as carried by drm_display_mode.clock */
static unsigned int fl2000_get_bytes_pix(enum usb_device_speed speed, unsigned int pixclock)
{
	unsigned int bytes_pix;
	unsigned int max_bw;

	/* Calculate maximum bandwidth, bytes per second */
	switch (speed) {
	case USB_SPEED_HIGH:
		max_bw = FL2000_BULK_BW_HIGH_SPEED;
		break;
	case USB_SPEED_SUPER:
		max_bw = FL2000_BULK_BW_SUPER_SPEED;
		break;
	case USB_SPEED_SUPER_PLUS:
		max_bw = FL2000_BULK_BW_SUPER_SPEED_PLUS;
		break;
	default:
		return 0;
	}

	/* Maximum bytes per pixel with maximum bandwidth. max_bw is bytes/s and
	 * pixclock is kHz, so scale - comparing the two directly (as before)
	 * overstated the budget by 1000x and made this check meaningless
	 */
	bytes_pix = max_bw / (pixclock * 1000);
	switch (bytes_pix) {
	case 0: /* Not enough */
	case 1: /* RGB 332 not supported*/
		return 0;
	case 2: /* RGB 565 */
	case 3: /* RGB 888 */
		break;
	default:
		bytes_pix = 3;
		break;
	}

	return bytes_pix;
}

struct fl2000_drm_if {
	struct usb_device *usb_dev;
	struct drm_device drm;
	/* Plain KMS objects rather than drm_simple_display_pipe: that helper
	 * only ever creates a primary plane, and without a cursor plane the
	 * compositor keeps the pointer on the primary GPU's hardware cursor,
	 * where it never reaches this output at all
	 */
	struct drm_plane primary;
	struct drm_plane cursor;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct fl2000_stream *stream;
	struct fl2000_intr *intr;
	/* Software vblank source, see fl2000_vblank_timer() */
	struct hrtimer vblank_timer;
	ktime_t vblank_period;
	bool src_reported;
};

/* drm_device is embedded in our own structure, so it can always be recovered
 * from a drm_device pointer. drm_device.dev_private is deprecated for exactly
 * this reason: it is a second, unchecked way of saying the same thing
 */
static inline struct fl2000_drm_if *to_fl2000_drm_if(struct drm_device *drm)
{
	return container_of(drm, struct fl2000_drm_if, drm);
}

/* Default until the first mode set: 60 Hz */
#define FL2000_VBLANK_PERIOD_DEFAULT (NSEC_PER_SEC / 60)

/* The FL2000 gives us no vblank interrupt: the device is fed by bulk URBs and
 * has no back channel that says "a frame was scanned out". vblank used to be
 * signalled from the URB completion handler instead, which is wrong twice
 * over:
 *
 *  - it ties the CRTC's refresh to the USB transfer rate, so the compositor
 *    paces its frames to whatever the link happens to deliver rather than to
 *    the mode's 60 Hz. Damage arrives late and unevenly - the cursor visibly
 *    lags or fails to appear on the external screen;
 *  - it stops the moment the device stops completing URBs. On unplug that
 *    left drm_atomic_helper_shutdown() waiting for a vblank that could never
 *    come: 'vblank wait timed out', then two 10 s 'flip_done timed out'. All
 *    of it while holding the GLOBAL component mutex (component_master_del ->
 *    master unbind), which blocked the USB hub's own component_del and
 *    produced a 122 s hung task on usb_hub_wq.
 *
 * A free-running hrtimer at the mode's real refresh rate fixes both: the
 * compositor gets an honest 60 Hz clock, and teardown never waits on the
 * hardware because the timer keeps ticking until we cancel it.
 */
static enum hrtimer_restart fl2000_vblank_timer(struct hrtimer *timer)
{
	struct fl2000_drm_if *drm_if = container_of(timer, struct fl2000_drm_if, vblank_timer);

	drm_crtc_handle_vblank(&drm_if->crtc);
	hrtimer_forward_now(timer, drm_if->vblank_period);

	return HRTIMER_RESTART;
}

DEFINE_DRM_GEM_FOPS(fl2000_drm_driver_fops);

/* Mode config cleanup is managed by drmm_mode_config_init(), and the display
 * pipeline is shut down on unbind, so no .release callback is needed
 */
static struct drm_driver fl2000_drm_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.fops = &fl2000_drm_driver_fops,

	/* Paged shmem buffers: the framebuffer is only ever read by the CPU
	 * (fl2000_stream_compress), never DMA'd to the device, so it does not
	 * need to be physically contiguous. The DMA (CMA) helpers required
	 * multi-MB contiguous allocations that reliably fail on x86 without
	 * CMA ('Cannot allocate memory' on dumb buffer creation)
	 */
	DRM_GEM_SHMEM_DRIVER_OPS,

	.name = DRM_DRIVER_NAME,
	.desc = DRM_DRIVER_DESC,
	.major = DRM_DRIVER_MAJOR,
	.minor = DRM_DRIVER_MINOR,
	.patchlevel = DRM_DRIVER_PATCHLEVEL,
};

/* What to do with a framebuffer the compositor imported from another GPU */
enum fl2000_import_policy {
	FL2000_IMPORT_NEVER = 0,	/* refuse every imported buffer */
	FL2000_IMPORT_ALWAYS = 1,	/* accept them all, however slow to read */
	FL2000_IMPORT_SYSTEM = 2,	/* accept only those backed by system RAM */
};

static int allow_import = FL2000_IMPORT_ALWAYS;
module_param(allow_import, int, 0644);
MODULE_PARM_DESC(allow_import,
		 "Imported framebuffers: 0 refuse, 1 accept, 2 accept only system memory");

/* A compositor driving a secondary GPU hands it the primary GPU's scanout
 * buffer whenever the secondary accepts it. Whether that is a good deal
 * depends entirely on where the buffer lives.
 *
 * If it is in the primary GPU's VRAM, every pixel read crosses PCIe uncached:
 * a full 1080p frame costs ~80 ms to convert (~104 MB/s, the ceiling of an
 * uncached PCIe read), which caps the display at ~12 fps no matter how fast
 * the USB link is. Refusing those is worth it.
 *
 * But refusing ALL of them forces the compositor into its CPU copy path, and
 * that path allocates per frame and does not give the memory back - measured
 * at ~1.7 GB/min of amdgpu GTT while frames are being produced, until the GTT
 * saturates and TTM starts evicting buffers with the CPU (89% of gnome-shell's
 * time in copy_page). That starves the whole desktop, not just this output.
 *
 * Reading I/O memory with streaming loads then removed the reason to refuse
 * even the VRAM case: a full 1080p frame costs ~8 ms, not ~88 ms, so accepting
 * everything is now both the fastest and the only policy that keeps the
 * compositor off its leaking path. Hence the default. The stricter policies
 * remain selectable, because a machine whose CPU lacks the streaming-load path
 * would still be reading VRAM the slow way, and because being able to compare
 * them at runtime is worth keeping - the module cannot be reloaded while a
 * compositor holds the DRM device.
 */
static bool fl2000_import_is_system_memory(struct drm_gem_object *obj)
{
	struct iosys_map map;
	bool system;

	if (dma_buf_vmap_unlocked(obj->import_attach->dmabuf, &map))
		return false;

	system = !map.is_iomem;
	dma_buf_vunmap_unlocked(obj->import_attach->dmabuf, &map);

	return system;
}

static struct drm_framebuffer *fl2000_fb_create(struct drm_device *drm, struct drm_file *file,
						const struct drm_format_info *info,
						const struct drm_mode_fb_cmd2 *mode_cmd)
{
	struct drm_gem_object *obj;
	bool reject = false;

	obj = drm_gem_object_lookup(file, mode_cmd->handles[0]);
	if (!obj)
		return ERR_PTR(-ENOENT);

	if (obj->import_attach) {
		switch (allow_import) {
		case FL2000_IMPORT_ALWAYS:
			break;
		case FL2000_IMPORT_SYSTEM:
			reject = !fl2000_import_is_system_memory(obj);
			break;
		default:
			reject = true;
			break;
		}
	}

	drm_gem_object_put(obj);

	if (reject) {
		dev_dbg(drm->dev, "Rejecting imported framebuffer (policy %d)", allow_import);
		return ERR_PTR(-EINVAL);
	}

	return drm_gem_fb_create_with_dirty(drm, file, info, mode_cmd);
}

static const struct drm_mode_config_funcs fl2000_mode_config_funcs = {
	.fb_create = fl2000_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

/* Integer division compute of ppm error */
static u64 fl2000_pll_ppm_err(u64 clock_mil, u32 vco_clk, u32 divisor)
{
	u64 pll_clk_mil = (u64)vco_clk * FL2000_PLL_PRECISION / divisor;
	u64 pll_clk_err;

	/* Not using abs() here to avoid possible overflow */
	if (pll_clk_mil > clock_mil)
		pll_clk_err = pll_clk_mil - clock_mil;
	else
		pll_clk_err = clock_mil - pll_clk_mil;

	return pll_clk_err / (clock_mil / FL2000_PLL_PRECISION);
}

static inline u32 fl2000_pll_get_divisor(u64 clock_mil, u32 vco_clk, u64 *min_ppm_err)
{
	static const u32 divisor_arr[] = {
		2,   4,	  6,   7,   8,	 9,   10,  11,	12,  13,  14,  15,  16,	 17,  18,  19,
		20,  21,  22,  23,  24,	 25,  26,  27,	28,  29,  30,  31,  32,	 33,  34,  35,
		36,  37,  38,  39,  40,	 41,  42,  43,	44,  45,  46,  47,  48,	 49,  50,  51,
		52,  53,  54,  55,  56,	 57,  58,  59,	60,  61,  62,  63,  64,	 65,  66,  67,
		68,  69,  70,  71,  72,	 73,  74,  75,	76,  77,  78,  79,  80,	 81,  82,  83,
		84,  85,  86,  87,  88,	 89,  90,  91,	92,  93,  94,  95,  96,	 97,  98,  99,
		100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115,
		116, 117, 118, 119, 120, 121, 122, 123, 124, 125, 126, 127, 128
	};
	u32 best_divisor = 0;

	/* Iterate over array */
	for (int i = 0; i < ARRAY_SIZE(divisor_arr); i++) {
		u32 divisor = divisor_arr[i];
		u64 ppm_err = fl2000_pll_ppm_err(clock_mil, vco_clk, divisor);

		if (ppm_err < *min_ppm_err) {
			*min_ppm_err = ppm_err;
			best_divisor = divisor;
		}
	}

	return best_divisor;
}

/* Try to match pixel clock - find parameters with minimal PLL error */
static u64 fl2000_pll_calc(u64 clock_mil, struct fl2000_pll *pll, u32 *clock_calculated)
{
	static const u32 prescaler_max = 2;
	static const u32 multiplier_max = 128;
	u64 min_ppm_err = (u64)(-1);

	for (u32 prescaler = 1; prescaler <= prescaler_max; prescaler++)
		for (u32 multiplier = 1; multiplier <= multiplier_max; multiplier++) {
			/* Do not need precision here yet, no 10^6 multiply */
			u32 vco_clk = FL2000_XTAL / prescaler * multiplier;
			u32 divisor;

			if (vco_clk < FL2000_VCOCLOCK_MIN || vco_clk > FL2000_VCOCLOCK_MAX)
				continue;

			divisor = fl2000_pll_get_divisor(clock_mil, vco_clk, &min_ppm_err);
			if (divisor == 0)
				continue;

			pll->prescaler = prescaler;
			pll->multiplier = multiplier;
			pll->divisor = divisor;
			if (vco_clk < 125000000)
				pll->function = 0;
			else if (vco_clk < 250000000)
				pll->function = 1;
			else if (vco_clk < 500000000)
				pll->function = 2;
			else
				pll->function = 3;
			*clock_calculated = vco_clk / divisor;
		}

	return min_ppm_err;
}

static int fl2000_mode_calc(const struct drm_display_mode *mode,
			    struct drm_display_mode *adjusted_mode, struct fl2000_pll *pll)
{
	u64 ppm_err;
	u32 clock_calculated;
	u64 clock_mil_adjusted;
	const u64 clock_mil = (u64)mode->clock * 1000 * FL2000_PLL_PRECISION;
	const int max_h_adjustment = 10;

	if (mode->clock * 1000 > FL2000_MAX_PIXCLOCK)
		return -1;

	/* Try to match pixel clock slightly adjusting htotal value, sequence is:
	 * 0, -1, 1, -2, 2, -3, 3, -3, 4, -4, 5, -5, ...
	 * Here, 's' is used for sign, 'm' is used for modulo, and 'd' is the adjustment value
	 */
	for (int m = 0, s = 0, d = 0; m <= max_h_adjustment * 2; m++, s = -s, d += m * s) {
		/* Maximum pixel clock 1GHz, or 10^9Hz. Multiply by 10^6 we get 10^15Hz. Assume
		 * maximum htotal is 10000 pix (no way) we get 10^19 max value and using u64 which
		 * is 1.8*10^19 no overflow can occur. Assume all this was checked before
		 */
		clock_mil_adjusted = clock_mil * (mode->htotal + d) / mode->htotal;

		/* To keep precision use clock multiplied by 10^6 */
		ppm_err = fl2000_pll_calc(clock_mil_adjusted, pll, &clock_calculated);

		/* Stop searching as soon as the first valid option found */
		if (ppm_err < FL2000_PPM_ERR_MAX) {
			if (adjusted_mode) {
				drm_mode_copy(adjusted_mode, mode);
				adjusted_mode->htotal += d;
				adjusted_mode->clock = clock_calculated / 1000;
			}

			return 0;
		}
	}

	/* Cannot find PLL configuration that satisfy requirements */
	return -1;
}

static enum drm_mode_status fl2000_crtc_mode_valid(struct drm_crtc *crtc,
						   const struct drm_display_mode *mode)
{
	struct drm_device *drm = crtc->dev;
	struct drm_display_mode adjusted_mode;
	struct fl2000_pll pll;
	struct fl2000_drm_if *drm_if = to_fl2000_drm_if(drm);
	struct usb_device *usb_dev = drm_if->usb_dev;

	/* Get PLL configuration and check if mode adjustments needed */
	if (fl2000_mode_calc(mode, &adjusted_mode, &pll))
		return MODE_BAD;

	if (fl2000_get_bytes_pix(usb_dev->speed, adjusted_mode.clock) == 0)
		return MODE_BAD;

	return MODE_OK;
}

static void fl2000_crtc_atomic_enable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct drm_device *drm = crtc->dev;
	struct fl2000_drm_if *drm_if = to_fl2000_drm_if(drm);

	UNUSED(state);

	fl2000_stream_enable(drm_if->stream);

	drm_crtc_vblank_on(crtc);

	hrtimer_start(&drm_if->vblank_timer, drm_if->vblank_period, HRTIMER_MODE_REL);
}

static void fl2000_crtc_atomic_disable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct drm_device *drm = crtc->dev;
	struct fl2000_drm_if *drm_if = to_fl2000_drm_if(drm);

	UNUSED(state);

	/* Order matters on the unplug path: release any vblank waiter first, then
	 * stop the timer, and only then tear the stream down. Stopping the clock
	 * before the waiters are released is what used to stall the teardown
	 */
	drm_crtc_vblank_off(crtc);

	hrtimer_cancel(&drm_if->vblank_timer);

	fl2000_stream_disable(drm_if->stream);
}

static void fb2000_dirty(struct drm_framebuffer *fb, struct drm_rect *rect)
{
	int ret;
	int idx;
	struct drm_device *drm = fb->dev;
	struct fl2000_drm_if *drm_if = to_fl2000_drm_if(drm);
	struct iosys_map map[DRM_FORMAT_MAX_PLANES];
	struct iosys_map data[DRM_FORMAT_MAX_PLANES];
	ktime_t start;
	unsigned int map_us;

	if (!drm_dev_enter(fb->dev, &idx)) {
		dev_err(drm->dev, "DRM enter failed!");
		return;
	}

	start = ktime_get();

	ret = drm_gem_fb_vmap(fb, map, data);
	if (ret)
		goto out_exit;

	map_us = (unsigned int)ktime_us_delta(ktime_get(), start);

	if (!drm_if->src_reported) {
		drm_if->src_reported = true;
		dev_info(drm->dev, "Source framebuffer: %s memory, %s, pitch %u",
			 data[0].is_iomem ? "I/O" : "system",
			 fb->obj[0] && fb->obj[0]->import_attach ? "imported dma-buf" :
								   "own GEM object",
			 fb->pitches[0]);
	}

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret)
		goto out_vunmap;

	fl2000_stream_compress(drm_if->stream, &data[0], fb->height, fb->width,
			       fb->pitches[0], rect);

	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);

	fl2000_stream_note_render(drm_if->stream, map_us,
				  (unsigned int)ktime_us_delta(ktime_get(), start) - map_us,
				  drm_rect_width(rect) * drm_rect_height(rect));

out_vunmap:
	drm_gem_fb_vunmap(fb, map);
out_exit:
	drm_dev_exit(idx);
}

static void fl2000_primary_atomic_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *old_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_rect rect;

	if (!new_state->fb)
		return;

	/* Diagnostic escape hatch: converting everything is what the driver
	 * would do if it trusted no damage information at all, so it says
	 * whether a visual artefact comes from damage tracking or from
	 * further down the pipeline. Toggle it at runtime via
	 * /sys/module/fl2000/parameters/full_frame
	 */
	if (fl2000_stream_full_frame()) {
		rect = (struct drm_rect){ 0, 0, new_state->fb->width, new_state->fb->height };
		fb2000_dirty(new_state->fb, &rect);
		return;
	}

	if (drm_atomic_helper_damage_merged(old_state, new_state, &rect))
		fb2000_dirty(new_state->fb, &rect);
}

static int fl2000_plane_atomic_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	bool is_cursor = plane->type == DRM_PLANE_TYPE_CURSOR;

	if (!new_state->crtc)
		return 0;

	/* The blend path works on a sprite of at most the advertised size, and
	 * clipping one silently would put a truncated pointer on screen
	 */
	if (is_cursor && new_state->fb &&
	    (new_state->fb->width > FL2000_CURSOR_MAX ||
	     new_state->fb->height > FL2000_CURSOR_MAX))
		return -EINVAL;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	if (!crtc_state)
		return -EINVAL;

	/* The cursor may be placed anywhere, including partly off-screen; the
	 * primary plane must cover the mode exactly, as it is the frame
	 */
	return drm_atomic_helper_check_plane_state(new_state, crtc_state, DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING, is_cursor, false);
}

/* Hand the cursor sprite to the streaming side, which blends it into every
 * outgoing frame. Moving the pointer is by far the most common update and
 * carries the same framebuffer, so it skips the copy entirely
 */
static void fl2000_cursor_atomic_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *old_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_framebuffer *fb = new_state->fb;
	struct fl2000_drm_if *drm_if = to_fl2000_drm_if(plane->dev);
	struct iosys_map map[DRM_FORMAT_MAX_PLANES];
	struct iosys_map data[DRM_FORMAT_MAX_PLANES];
	u32 *sprite;
	unsigned int w, h;
	int idx;

	if (!fb) {
		fl2000_stream_set_cursor(drm_if->stream, NULL, 0, 0, 0, 0);
		return;
	}

	if (fb == old_state->fb) {
		fl2000_stream_move_cursor(drm_if->stream, new_state->crtc_x, new_state->crtc_y);
		return;
	}

	if (!drm_dev_enter(plane->dev, &idx))
		return;

	if (drm_gem_fb_vmap(fb, map, data))
		goto out_exit;

	/* Size is bounded by the atomic check above */
	w = fb->width;
	h = fb->height;

	/* Repack into a tightly packed sprite: the stream side wants w*h ARGB
	 * pixels, while the framebuffer carries an arbitrary pitch
	 */
	sprite = kmalloc_array((size_t)w * h, sizeof(u32), GFP_KERNEL);
	if (!sprite)
		goto out_vunmap;

	if (drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE))
		goto out_free;

	for (unsigned int y = 0; y < h; y++)
		iosys_map_memcpy_from(sprite + (size_t)y * w, &data[0],
				      (size_t)y * fb->pitches[0], (size_t)w * sizeof(u32));

	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);

	fl2000_stream_set_cursor(drm_if->stream, sprite, w, h, new_state->crtc_x,
				 new_state->crtc_y);

out_free:
	kfree(sprite);
out_vunmap:
	drm_gem_fb_vunmap(fb, map);
out_exit:
	drm_dev_exit(idx);
}

static const struct drm_plane_helper_funcs fl2000_primary_helper_funcs = {
	.prepare_fb = drm_gem_plane_helper_prepare_fb,
	.atomic_check = fl2000_plane_atomic_check,
	.atomic_update = fl2000_primary_atomic_update,
};

static const struct drm_plane_helper_funcs fl2000_cursor_helper_funcs = {
	.prepare_fb = drm_gem_plane_helper_prepare_fb,
	.atomic_check = fl2000_plane_atomic_check,
	.atomic_update = fl2000_cursor_atomic_update,
};

static const struct drm_plane_funcs fl2000_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

/* The event is armed here rather than in the plane update: by the time the
 * CRTC is flushed every plane of this commit has been applied
 */
static void fl2000_crtc_atomic_flush(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct drm_device *drm = crtc->dev;
	struct drm_pending_vblank_event *event = crtc->state->event;

	UNUSED(state);

	if (!event)
		return;

	crtc->state->event = NULL;

	spin_lock_irq(&drm->event_lock);
	if (crtc->state->active && drm_crtc_vblank_get(crtc) == 0)
		drm_crtc_arm_vblank_event(crtc, event);
	else
		drm_crtc_send_vblank_event(crtc, event);
	spin_unlock_irq(&drm->event_lock);
}

/* vblank is a free-running hrtimer started with the CRTC, so there is no
 * hardware source to gate. The callbacks still have to exist: without them
 * drm_crtc_vblank_get() fails and every page flip completes immediately,
 * which is what used to make the compositor's pacing meaningless
 */
static int fl2000_crtc_enable_vblank(struct drm_crtc *crtc)
{
	UNUSED(crtc);

	return 0;
}

static void fl2000_crtc_disable_vblank(struct drm_crtc *crtc)
{
	UNUSED(crtc);
}

static const struct drm_crtc_helper_funcs fl2000_crtc_helper_funcs = {
	.mode_valid = fl2000_crtc_mode_valid,
	.atomic_check = drm_crtc_helper_atomic_check,
	.atomic_flush = fl2000_crtc_atomic_flush,
	.atomic_enable = fl2000_crtc_atomic_enable,
	.atomic_disable = fl2000_crtc_atomic_disable,
};

static const struct drm_crtc_funcs fl2000_crtc_funcs = {
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.destroy = drm_crtc_cleanup,
	.reset = drm_atomic_helper_crtc_reset,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank = fl2000_crtc_enable_vblank,
	.disable_vblank = fl2000_crtc_disable_vblank,
};

static void fl2000_output_mode_set(struct drm_encoder *encoder, struct drm_display_mode *mode,
				   struct drm_display_mode *adjusted_mode)
{
	struct drm_device *drm = encoder->dev;
	struct fl2000_drm_if *drm_if = to_fl2000_drm_if(drm);
	struct usb_device *usb_dev = drm_if->usb_dev;
	struct fl2000_timings timings;
	struct fl2000_pll pll;
	unsigned int bytes_pix;

	/* Get PLL configuration and cehc if mode adjustments needed */
	if (fl2000_mode_calc(mode, adjusted_mode, &pll))
		return;

	/* Check how many bytes per pixel shall be used with adjusted clock */
	bytes_pix = fl2000_get_bytes_pix(usb_dev->speed, adjusted_mode->clock);
	if (!bytes_pix)
		return;

	dev_info(drm->dev, "Mode requested:  " DRM_MODE_FMT, DRM_MODE_ARG(mode));
	dev_info(drm->dev, "Mode configured: " DRM_MODE_FMT, DRM_MODE_ARG(adjusted_mode));
	dev_info(drm->dev, "Pixel format: %s (%u bytes/pixel), %u MB/s on the wire",
		 bytes_pix == 2 ? "RGB565" : "RGB888", bytes_pix,
		 adjusted_mode->clock / 1000 * bytes_pix);

	/* Prepare timing configuration */
	timings.hactive = adjusted_mode->hdisplay;
	timings.htotal = adjusted_mode->htotal;
	timings.hsync_width = adjusted_mode->hsync_end - adjusted_mode->hsync_start;
	timings.hstart = adjusted_mode->htotal - adjusted_mode->hsync_start + 1;
	timings.vactive = adjusted_mode->vdisplay;
	timings.vtotal = adjusted_mode->vtotal;
	timings.vsync_width = adjusted_mode->vsync_end - adjusted_mode->vsync_start;
	timings.vstart = adjusted_mode->vtotal - adjusted_mode->vsync_start + 1;

	/* Set PLL settings */
	fl2000_set_pll(usb_dev, &pll);

	/* Reset FL2000 & confirm PLL settings */
	fl2000_reset(usb_dev);

	/* Set timings settings */
	fl2000_set_timings(usb_dev, &timings);

	/* Pixel format according to number of bytes per pixel */
	fl2000_set_pixfmt(usb_dev, bytes_pix);

	/* Configure frame transfers */
	fl2000_set_transfers(usb_dev);

	/* Enable interrupts */
	fl2000_enable_interrupts(usb_dev);

	fl2000_afe_magic(usb_dev);

	/* Vblank period from the timings we just programmed. Using htotal/vtotal
	 * rather than drm_mode_vrefresh() keeps the blanking intervals in, so the
	 * software clock matches what the monitor is really being driven at
	 */
	drm_if->vblank_period = div_u64((u64)adjusted_mode->htotal * adjusted_mode->vtotal *
					NSEC_PER_MSEC, adjusted_mode->clock);
	dev_info(drm->dev, "Vblank period: %lld us (%d Hz)", div_u64(drm_if->vblank_period, 1000),
		 drm_mode_vrefresh(adjusted_mode));

	fl2000_stream_mode_set(drm_if->stream, mode->hdisplay, mode->vdisplay, bytes_pix);
}

/* FL2000 HW control functions: mode configuration, turn on/off */
static const struct drm_encoder_helper_funcs fl2000_encoder_funcs = {
	.mode_set = fl2000_output_mode_set,
};

static void fl2000_drm_if_release(struct device *dev, void *res)
{
	struct fl2000_drm_if *drm_if = *(struct fl2000_drm_if **)res;
	struct drm_device *drm = &drm_if->drm;
	struct usb_device *usb_dev = drm_if->usb_dev;

	dev_info(dev, "Unbinding FL2000 master");

	/* Block userspace access and shut down the display pipeline while all
	 * the components are still bound
	 */
	drm_dev_unplug(drm);

	drm_atomic_helper_shutdown(drm);

	/* Detach bridge component. NOTE: this release function runs with the
	 * global component mutex held (component_master_del() -> master unbind
	 * -> devres_release()), so it must never call component_del() - that
	 * would self-deadlock. IT66121 is destroyed later in fl2000_disconnect()
	 */
	component_unbind_all(dev, drm);

	/* Stop streaming interface */
	fl2000_stream_destroy(usb_dev);

	/* Stop interrupts interface */
	fl2000_intr_destroy(usb_dev);

	/* Belt and braces: fl2000_display_disable() already cancelled it, but the
	 * shutdown above is skipped entirely if the pipe was never enabled
	 */
	hrtimer_cancel(&drm_if->vblank_timer);

	/* Final drm_dev_put() is handled by devm from devm_drm_dev_alloc() when
	 * the master device goes away
	 */
}

/* TODO: release on errors! */
int fl2000_drm_bind(struct device *master)
{
	int ret = 0;
	struct usb_device *usb_dev = to_usb_device(master->parent);
	struct fl2000_drm_if *drm_if;
	struct fl2000_drm_if **holder;
	struct drm_device *drm;
	struct drm_mode_config *mode_config;

	dev_info(master, "Binding FL2000 master");

	drm_if = devm_drm_dev_alloc(master, &fl2000_drm_driver, struct fl2000_drm_if, drm);
	if (IS_ERR(drm_if)) {
		dev_err(master, "Cannot allocate DRM structure (%ld)", PTR_ERR(drm_if));
		return (int)PTR_ERR(drm_if);
	}
	drm = &drm_if->drm;
	drm_if->usb_dev = usb_dev;

	drm_if->vblank_period = FL2000_VBLANK_PERIOD_DEFAULT;
	hrtimer_setup(&drm_if->vblank_timer, fl2000_vblank_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);

	ret = drmm_mode_config_init(drm);
	if (ret) {
		dev_err(master, "Cannot initialize DRM mode (%d)", ret);
		return ret;
	}

	mode_config = &drm->mode_config;
	mode_config->funcs = &fl2000_mode_config_funcs;
	mode_config->min_width = 1;
	mode_config->max_width = FL20000_MAX_WIDTH;
	mode_config->min_height = 1;
	mode_config->max_height = FL20000_MAX_HEIGHT;
	/* Advertised so userspace sizes its sprite to what the blend path
	 * accepts; a larger cursor is rejected in the plane's atomic check
	 */
	mode_config->cursor_width = FL2000_CURSOR_MAX;
	mode_config->cursor_height = FL2000_CURSOR_MAX;

	/* Planes first: drm_crtc_init_with_planes() needs them, so their
	 * possible_crtcs mask can only be filled in once the CRTC exists
	 */
	ret = drm_universal_plane_init(drm, &drm_if->primary, 0, &fl2000_plane_funcs,
				       fl2000_pixel_formats, ARRAY_SIZE(fl2000_pixel_formats),
				       NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret) {
		dev_err(drm->dev, "Cannot initialize primary plane (%d)", ret);
		return ret;
	}
	drm_plane_helper_add(&drm_if->primary, &fl2000_primary_helper_funcs);

	/* Enable the damage-clips property the update path relies on
	 * (drm_atomic_helper_damage_merged); also silences a DRM warning
	 */
	drm_plane_enable_fb_damage_clips(&drm_if->primary);

	ret = drm_universal_plane_init(drm, &drm_if->cursor, 0, &fl2000_plane_funcs,
				       fl2000_cursor_formats, ARRAY_SIZE(fl2000_cursor_formats),
				       NULL, DRM_PLANE_TYPE_CURSOR, NULL);
	if (ret) {
		dev_err(drm->dev, "Cannot initialize cursor plane (%d)", ret);
		return ret;
	}
	drm_plane_helper_add(&drm_if->cursor, &fl2000_cursor_helper_funcs);

	ret = drm_crtc_init_with_planes(drm, &drm_if->crtc, &drm_if->primary, &drm_if->cursor,
					&fl2000_crtc_funcs, NULL);
	if (ret) {
		dev_err(drm->dev, "Cannot initialize CRTC (%d)", ret);
		return ret;
	}
	drm_crtc_helper_add(&drm_if->crtc, &fl2000_crtc_helper_funcs);

	drm_if->primary.possible_crtcs = drm_crtc_mask(&drm_if->crtc);
	drm_if->cursor.possible_crtcs = drm_crtc_mask(&drm_if->crtc);

	/* Managed: the encoder needs no funcs of its own, and drmm_ cleans it
	 * up with the device rather than through a .destroy hook
	 */
	ret = drmm_encoder_init(drm, &drm_if->encoder, NULL, DRM_MODE_ENCODER_TMDS, NULL);
	if (ret) {
		dev_err(drm->dev, "Cannot initialize encoder (%d)", ret);
		return ret;
	}
	drm_if->encoder.possible_crtcs = drm_crtc_mask(&drm_if->crtc);

	/* Register 'mode_set' function to operate prior to bridge */
	drm_encoder_helper_add(&drm_if->encoder, &fl2000_encoder_funcs);

	/* Start streaming interface */
	drm_if->stream = fl2000_stream_create(usb_dev, &drm_if->crtc);

	/* Start interrupts interface */
	drm_if->intr = fl2000_intr_create(usb_dev, drm);

	/* Attach bridge */
	ret = component_bind_all(master, &drm_if->encoder);
	if (ret) {
		dev_err(drm->dev, "Cannot attach bridge (%d)", ret);
		return ret;
	}

	drm_mode_config_reset(drm);

	ret = drm_vblank_init(drm, drm->mode_config.num_crtc);
	if (ret) {
		dev_err(drm->dev, "Failed to initialize %d VBLANK(s) (%d)",
			drm->mode_config.num_crtc, ret);
		return ret;
	}

	ret = drm_dev_register(drm, 0);
	if (ret) {
		dev_err(drm->dev, "Cannot register DRM device (%d)", ret);
		return ret;
	}

	/* Register devres that fl2000_drm_unbind() releases to tear everything
	 * down. Note that 'drm_if' itself is managed by devm_drm_dev_alloc()
	 */
	holder = devres_alloc(fl2000_drm_if_release, sizeof(*holder), GFP_KERNEL);
	if (!holder)
		return -ENOMEM;
	*holder = drm_if;
	devres_add(master, holder);

	fl2000_reset(usb_dev);
	fl2000_usb_magic(usb_dev);

	return 0;
}

void fl2000_drm_unbind(struct device *master)
{
	devres_release(master, fl2000_drm_if_release, NULL, NULL);
}
