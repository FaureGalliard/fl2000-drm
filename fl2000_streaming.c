// SPDX-License-Identifier: GPL-2.0
/*
 * Original driver uses default altsetting (#0) of streaming interface, which allows bursts of bulk
 * transfers of 15x1024 bytes on output. But the HW actually works incorrectly here: it uses same
 * endpoint #1 across interfaces 1 and 2, which is not allowed by USB specification: endpoint
 * addresses can be shared only between alternate settings, not interfaces. In order to workaround
 * this we use isochronous transfers instead of bulk. There is a possibility that we still can use
 * bulk transfers with interface 0, but this is yet to be checked.
 *
 * (C) Copyright 2017, Fresco Logic, Incorporated.
 * (C) Copyright 2018-2020, Artem Mygaiev
 */

#include "fl2000.h"

/* FL2000_SB_MIN URBs are kept in flight; the rest are spares the send path
 * draws from. Damage no longer depends on this pool - it lands in the shadow
 * frame - so an empty pool only delays a send, it can never lose an update
 */
#define FL2000_SB_MIN 3
#define FL2000_SB_NUM (FL2000_SB_MIN * 2)

#define FL2000_URB_TIMEOUT 100

/* How many shadow generations of damage history we keep. A buffer further
 * behind than this is refreshed with a full copy
 */
#define FL2000_DAMAGE_LOG 16

/* Diagnostic: convert the whole frame on every update instead of the damage
 * the compositor reports. Writable at runtime, so a suspected damage-tracking
 * problem can be confirmed without the reboot a module reload costs here
 */
static bool full_frame;
module_param(full_frame, bool, 0644);
MODULE_PARM_DESC(full_frame, "Ignore damage clips and convert the whole frame");

/* Read an I/O-memory source with streaming loads. Writable at runtime so the
 * two read paths can be compared without a reboot
 */
static bool fast_wc = true;
module_param(fast_wc, bool, 0644);
MODULE_PARM_DESC(fast_wc, "Use streaming loads (MOVNTDQA) to read I/O memory sources");

bool fl2000_stream_full_frame(void)
{
	return READ_ONCE(full_frame);
}

/* Must cover FL20000_MAX_WIDTH from fl2000_drm.c */
#define FL2000_MAX_LINE_PIXELS 4096

struct fl2000_stream_buf {
	struct list_head list;
	/* Generation of the desktop content and of the cursor this buffer was
	 * built from. Both matching means the buffer can be resent as it is
	 */
	u32 seq;
	u32 cursor_seq;
	/* Where the cursor was blended in, so it can be lifted again */
	struct drm_rect cursor_rect;
	struct sg_table sgt;
	struct page **pages;
	unsigned int nr_pages;
	void *vaddr;
};

struct fl2000_stream {
	struct usb_device *usb_dev;
	struct drm_crtc *crtc;
	/* Each buffer journey: render (free) -> wait (in flight) -> render */
	struct list_head render_list;
	struct list_head wait_list;
	spinlock_t list_lock; /* List access from bh and interrupt contexts */
	size_t buf_size;
	u32 bytes_pix;
	unsigned int width;
	unsigned int height;
	/* The authoritative copy of the current frame, already in the
	 * destination pixel format. Damage lands here and nowhere else, and
	 * every outgoing URB buffer is a copy of it
	 */
	void *shadow;
	struct mutex shadow_lock; /* Serialises shadow/cursor against the send path */
	u32 shadow_seq;
	/* What changed at each shadow generation. A buffer that is only a few
	 * generations behind is caught up by replaying these rectangles
	 * instead of copying the whole frame - the difference between a few
	 * kilobytes and 4 MB on every pointer twitch
	 */
	struct drm_rect damage_log[FL2000_DAMAGE_LOG];
	/* Bumped by cursor changes only, so moving the pointer never
	 * invalidates the desktop content a buffer already holds
	 */
	u32 cursor_seq;
	/* The buffer that carries the most recent content. Only the send path
	 * ever writes a buffer, and never one that is in flight, so this can be
	 * read and copied from without a lock
	 */
	struct fl2000_stream_buf *newest_sb;
	/* Cursor sprite in ARGB8888, blended on the way out. Deliberately kept
	 * OUT of the shadow: the pointer then moves without touching the
	 * source framebuffer at all
	 */
	u32 *cursor_argb;
	unsigned int cursor_w;
	unsigned int cursor_h;
	int cursor_x;
	int cursor_y;
	struct work_struct work;
	struct workqueue_struct *work_queue;
	/* A COUNTING semaphore, not a wakeup: its value is how many URBs we are
	 * still allowed to have in flight, and only completions replenish it.
	 * checkpatch suggests a completion here; a completion cannot count
	 */
	struct semaphore work_sem;
	bool enabled;
	struct usb_anchor anchor;
	/* Throughput accounting, see fl2000_stream_report() */
	atomic_t frames;
	atomic_t rendered;
	atomic_t stalled;
	atomic_t map_us_total;
	atomic_t conv_us_total;
	atomic_t conv_us_max;
	atomic_t damage_px_total;
	ktime_t last_report;
	/* Cached staging buffer for one scanline of XRGB8888 source pixels */
	u32 *line_buf;
};

/* Every test of this driver costs a reboot, so make the log say what actually
 * happened instead of leaving it to be inferred from "it feels slow".
 *
 *  sent     - URBs completed: real frames PLUS resends of the last frame. This
 *             is what the USB link carried.
 *  rendered - times the compositor actually handed us a new frame. THIS is the
 *             number that matches what the eye sees; 'sent' stays at the link
 *             rate even when the same image is being resent forever.
 *  stalled  - sends that could not use the shadow: either no buffer was free,
 *             or a conversion held it. No update is lost when this happens -
 *             damage lives in the shadow, not in the buffer pool - the frame
 *             that goes out is just one generation older.
 *  map      - time in drm_gem_fb_vmap() alone.
 *  conv     - time converting pixels, and the average damaged area that cost
 *             covered. This tracks the damage area, not the frame size.
 */
#define FL2000_REPORT_INTERVAL_MS 5000

static void fl2000_stream_report(struct fl2000_stream *stream)
{
	ktime_t now = ktime_get();
	s64 elapsed_ms = ktime_ms_delta(now, stream->last_report);
	unsigned int frames, rendered, stalled;
	unsigned int map_us, conv_us, conv_max, damage_px;

	if (elapsed_ms < FL2000_REPORT_INTERVAL_MS)
		return;

	stream->last_report = now;
	frames = atomic_xchg(&stream->frames, 0);
	rendered = atomic_xchg(&stream->rendered, 0);
	stalled = atomic_xchg(&stream->stalled, 0);
	map_us = atomic_xchg(&stream->map_us_total, 0);
	conv_us = atomic_xchg(&stream->conv_us_total, 0);
	conv_max = atomic_xchg(&stream->conv_us_max, 0);
	damage_px = atomic_xchg(&stream->damage_px_total, 0);

	/* div64_u64, not div_u64: the divisor exceeds 32 bits and div_u64()
	 * silently truncates it, which is what made this line report 1305 MB/s
	 * over a 5 Gbps link
	 */
	dev_info(&stream->usb_dev->dev,
		 "Stream: %llu sent/s, %llu rendered/s, %llu MB/s, %u stalled, map %u us, conv %u us (max %u) over %u px",
		 div64_u64((u64)frames * 1000, elapsed_ms),
		 div64_u64((u64)rendered * 1000, elapsed_ms),
		 div64_u64((u64)frames * stream->buf_size * 1000,
			   (u64)elapsed_ms * 1024 * 1024),
		 stalled, rendered ? map_us / rendered : 0, rendered ? conv_us / rendered : 0,
		 conv_max, rendered ? damage_px / rendered : 0);
}

/* Called by fb2000_dirty() with the cost of one damage update */
void fl2000_stream_note_render(struct fl2000_stream *stream, unsigned int map_us,
			       unsigned int conv_us, unsigned int damage_px)
{
	atomic_inc(&stream->rendered);
	atomic_add(map_us, &stream->map_us_total);
	atomic_add(conv_us, &stream->conv_us_total);
	atomic_add(damage_px, &stream->damage_px_total);
	if (conv_us > (unsigned int)atomic_read(&stream->conv_us_max))
		atomic_set(&stream->conv_us_max, conv_us);
}

static void fl2000_free_sb(struct fl2000_stream_buf *sb)
{
	vunmap(sb->vaddr);

	sg_free_table(&sb->sgt);

	for (int i = 0; i < sb->nr_pages && sb->pages[i]; i++)
		__free_page(sb->pages[i]);

	kfree(sb->pages);

	kfree(sb);
}

static struct fl2000_stream_buf *fl2000_alloc_sb(unsigned int size)
{
	int ret;
	struct fl2000_stream_buf *sb;
	unsigned int nr_pages = PAGE_ALIGN(size) >> PAGE_SHIFT;

	sb = kzalloc(sizeof(*sb), GFP_KERNEL);
	if (!sb)
		return NULL;

	sb->nr_pages = nr_pages;

	sb->pages = kcalloc(nr_pages, sizeof(*sb->pages), GFP_KERNEL);
	if (!sb->pages)
		goto error;

	for (int i = 0; i < nr_pages; i++) {
		sb->pages[i] = alloc_page(GFP_KERNEL);
		if (!sb->pages[i])
			goto error;
	}

	ret = sg_alloc_table_from_pages(&sb->sgt, sb->pages, nr_pages, 0, size, GFP_KERNEL);
	if (ret != 0)
		goto error;

	sb->vaddr = vmap(sb->pages, nr_pages, VM_MAP, PAGE_KERNEL);
	if (!sb->vaddr)
		goto error;

	INIT_LIST_HEAD(&sb->list);
	memset(sb->vaddr, 0, nr_pages << PAGE_SHIFT);

	return sb;

error:
	fl2000_free_sb(sb);

	return NULL;
}

static void fl2000_stream_put_buffers(struct fl2000_stream *stream)
{
	struct fl2000_stream_buf *cur_sb;
	struct fl2000_stream_buf *temp_sb;

	list_for_each_entry_safe(cur_sb, temp_sb, &stream->render_list, list) {
		list_del(&cur_sb->list);
		fl2000_free_sb(cur_sb);
	}

	/* These are gone; the send path must not copy from one of them */
	stream->newest_sb = NULL;
}

static int fl2000_stream_get_buffers(struct fl2000_stream *stream, unsigned int size)
{
	int ret;
	struct fl2000_stream_buf *cur_sb;

	/* The caller is expected to have released the previous set. Recover
	 * rather than die: leaking the old buffers would be worse than the
	 * mode change failing
	 */
	if (WARN_ON(!list_empty(&stream->render_list)))
		fl2000_stream_put_buffers(stream);

	for (int i = 0; i < FL2000_SB_NUM; i++) {
		cur_sb = fl2000_alloc_sb(size);
		if (!cur_sb) {
			ret = -ENOMEM;
			goto error;
		}

		list_add(&cur_sb->list, &stream->render_list);
	}

	return 0;

error:
	fl2000_stream_put_buffers(stream);
	return ret;
}

static void fl2000_stream_release(struct device *dev, void *res)
{
	struct fl2000_stream *stream = res;

	UNUSED(dev);

	fl2000_stream_disable(stream);
	destroy_workqueue(stream->work_queue);
	fl2000_stream_put_buffers(stream);
	vfree(stream->shadow);
	kfree(stream->cursor_argb);
	kfree(stream->line_buf);
	mutex_destroy(&stream->shadow_lock);
}

static void fl2000_stream_data_completion(struct urb *urb)
{
	struct fl2000_stream_buf *cur_sb = urb->transfer_buffer;
	struct usb_device *usb_dev = urb->dev;
	struct fl2000_stream *stream = urb->context;

	if (stream) {
		unsigned long flags;

		/* This runs from the HCD's URB giveback, which calls us inside its
		 * own local_irq_save() section. spin_unlock_irq() would
		 * unconditionally RE-ENABLE interrupts there, letting the host
		 * controller ISR re-enter while its state is half-updated ->
		 * hard lockup with no console output. Always use the saving
		 * variants in a completion handler
		 */
		spin_lock_irqsave(&stream->list_lock, flags);
		list_move_tail(&cur_sb->list, &stream->render_list);
		spin_unlock_irqrestore(&stream->list_lock, flags);

		/* NOTE: vblank is NOT signalled here. Driving it from URB
		 * completions ties the CRTC's refresh to the USB transfer rate and
		 * stops it dead when the device goes away - see fl2000_drm.c
		 */

		atomic_inc(&stream->frames);

		/* Kick transmit workqueue */
		up(&stream->work_sem);

		fl2000_urb_status(usb_dev, urb->status, urb->pipe);
	}

	usb_free_urb(urb);
}

/* Cursor compositing.
 *
 * The sprite is blended into each outgoing frame rather than into the shadow,
 * so moving the pointer never touches the source framebuffer: the position
 * changes, the sequence number moves on, and the next frame carries the cursor
 * to its new place. A cursor move therefore costs one 64x64 blend, not a
 * re-read of the desktop.
 *
 * Both writers index the destination with the same swizzles the converters use
 * ('^ 4' for 24bpp bytes, '^ 2' for 16bpp words), which are relative to the
 * start of the scanline - so the x coordinates here must stay absolute.
 */
static inline u8 fl2000_blend_channel(u8 dst, u8 src, u8 alpha)
{
	/* src is premultiplied by nothing, so do the full 'over' operator */
	return (u8)((src * alpha + dst * (255 - alpha) + 127) / 255);
}

static void fl2000_blend_cursor_rgb565_line(u16 *dbuf, const u32 *cbuf, u32 x_start, u32 x_end)
{
	for (unsigned int x = x_start; x < x_end; x++) {
		u32 pix = *cbuf++;
		u8 alpha = (u8)(pix >> 24);
		u16 dst;
		u8 r, g, b;

		if (!alpha)
			continue;

		dst = dbuf[x ^ 2];
		/* Expand the destination back to 8 bits per channel, blend,
		 * and pack again. Only up to 64x64 pixels take this path
		 */
		r = (u8)(((dst & 0xF800) >> 8) | ((dst & 0xF800) >> 13));
		g = (u8)(((dst & 0x07E0) >> 3) | ((dst & 0x07E0) >> 9));
		b = (u8)(((dst & 0x001F) << 3) | ((dst & 0x001F) >> 2));

		r = fl2000_blend_channel(r, (u8)(pix >> 16), alpha);
		g = fl2000_blend_channel(g, (u8)(pix >> 8), alpha);
		b = fl2000_blend_channel(b, (u8)pix, alpha);

		dbuf[x ^ 2] = (u16)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
	}
}

static void fl2000_blend_cursor_rgb888_line(u8 *dbuf, const u32 *cbuf, u32 x_start, u32 x_end)
{
	unsigned int xx = x_start * 3;

	for (unsigned int x = x_start; x < x_end; x++) {
		u32 pix = *cbuf++;
		u8 alpha = (u8)(pix >> 24);

		if (!alpha) {
			xx += 3;
			continue;
		}

		/* Read AND write through the swizzle, or the blend would fetch
		 * one byte and store it three positions away
		 */
		dbuf[xx ^ 4] = fl2000_blend_channel(dbuf[xx ^ 4], (u8)pix, alpha);
		xx++;
		dbuf[xx ^ 4] = fl2000_blend_channel(dbuf[xx ^ 4], (u8)(pix >> 8), alpha);
		xx++;
		dbuf[xx ^ 4] = fl2000_blend_channel(dbuf[xx ^ 4], (u8)(pix >> 16), alpha);
		xx++;
	}
}

/* Blend the cursor into 'dst' and report the area it covered in 'rect', so the
 * next rebuild knows exactly what to restore
 */
static void fl2000_blend_cursor(struct fl2000_stream *stream, void *dst, struct drm_rect *rect)
{
	u32 dst_line_len = stream->width * stream->bytes_pix;
	int cy_start, cy_end, cx_start, cx_end;

	*rect = (struct drm_rect){ 0, 0, 0, 0 };

	if (!stream->cursor_w || !stream->cursor_h || !stream->width)
		return;

	/* Clip the sprite to the frame; the cursor is allowed to hang off any
	 * edge, and mutter routinely places it with a negative hotspot offset
	 */
	cx_start = max(stream->cursor_x, 0);
	cy_start = max(stream->cursor_y, 0);
	cx_end = min(stream->cursor_x + (int)stream->cursor_w, (int)stream->width);
	cy_end = min(stream->cursor_y + (int)stream->cursor_h, (int)stream->height);
	if (cx_start >= cx_end || cy_start >= cy_end)
		return;

	*rect = (struct drm_rect){ cx_start, cy_start, cx_end, cy_end };

	for (int y = cy_start; y < cy_end; y++) {
		const u32 *cline = stream->cursor_argb +
				   (size_t)(y - stream->cursor_y) * stream->cursor_w +
				   (cx_start - stream->cursor_x);
		void *dline = dst + (size_t)y * dst_line_len;

		if (stream->bytes_pix == 2)
			fl2000_blend_cursor_rgb565_line(dline, cline, cx_start, cx_end);
		else if (stream->bytes_pix == 3)
			fl2000_blend_cursor_rgb888_line(dline, cline, cx_start, cx_end);
	}
}

/* Copy one rectangle of the shadow into an outgoing buffer */
static void fl2000_copy_rect(struct fl2000_stream *stream, void *dst, const struct drm_rect *r)
{
	u32 line_len = stream->width * stream->bytes_pix;
	size_t off, span;
	int x1, x2, y1, y2;

	/* Clamp here rather than at every call site: a rectangle can outlive
	 * the geometry it was recorded under, and a mode change that keeps the
	 * buffer size (1920x1080 to 1080x1920) keeps the buffers too
	 */
	x1 = clamp(r->x1, 0, (int)stream->width);
	x2 = clamp(r->x2, 0, (int)stream->width);
	y1 = clamp(r->y1, 0, (int)stream->height);
	y2 = clamp(r->y2, 0, (int)stream->height);
	if (x1 >= x2 || y1 >= y2)
		return;

	off = (size_t)x1 * stream->bytes_pix;
	span = (size_t)(x2 - x1) * stream->bytes_pix;

	for (int y = y1; y < y2; y++) {
		size_t line = (size_t)y * line_len + off;

		memcpy(dst + line, stream->shadow + line, span);
	}
}

/* Fill one URB buffer with what should be on screen right now: the shadow
 * frame plus the cursor.
 *
 * Both parts are brought up to date incrementally. A buffer that is only a few
 * generations behind replays the damage rectangles that happened since, rather
 * than copying the whole frame, and a buffer whose desktop content is already
 * current only has to lift the cursor from where it was and blend it where it
 * is now. Without that split every pointer movement rewrote 4 MB per buffer,
 * six times over, at the link rate
 */
static void fl2000_stream_build(struct fl2000_stream *stream, struct fl2000_stream_buf *sb)
{
	/* NEVER block here. fl2000_stream_compress() holds this mutex for as
	 * long as one conversion takes, and that is ~88 ms when the source is
	 * the primary GPU's VRAM. Waiting for it stops URB submission dead for
	 * that whole time: 'sent/s' drops from 60 to 49, the device runs out
	 * of data and the monitor visibly blinks.
	 *
	 * A frame being converted is not ready to send anyway, so give up the
	 * turn and resend what this buffer already holds - a complete, slightly
	 * older frame. That also rules out copying a shadow mid-write, which
	 * would tear
	 */
	if (!mutex_trylock(&stream->shadow_lock)) {
		struct fl2000_stream_buf *newest = stream->newest_sb;

		atomic_inc(&stream->stalled);

		/* Resending this buffer as it stands is only safe if it is not
		 * OLDER than what already went out. With one conversion per
		 * ~88 ms and a send every 17 ms, buffers sit at different
		 * generations, and round-robin then walks the monitor
		 * backwards in time: the pointer appears in two places at
		 * once and a dragged window judders. Catch up from whichever
		 * buffer holds the newest content instead - a few
		 * milliseconds of cached memcpy, and the sequence stays
		 * monotonic
		 */
		if (newest && newest != sb &&
		    (sb->seq != newest->seq || sb->cursor_seq != newest->cursor_seq)) {
			memcpy(sb->vaddr, newest->vaddr, stream->buf_size);
			sb->seq = newest->seq;
			sb->cursor_seq = newest->cursor_seq;
			sb->cursor_rect = newest->cursor_rect;
		}

		return;
	}

	if (!stream->shadow) {
		mutex_unlock(&stream->shadow_lock);
		return;
	}

	if (sb->seq != stream->shadow_seq) {
		u32 behind = stream->shadow_seq - sb->seq;

		if (!sb->seq || behind >= FL2000_DAMAGE_LOG) {
			memcpy(sb->vaddr, stream->shadow, stream->buf_size);
		} else {
			/* Replay the rectangles one by one rather than their
			 * bounding box: damage in two opposite corners would
			 * otherwise cost a full-frame copy
			 */
			for (u32 seq = sb->seq + 1; seq != stream->shadow_seq + 1; seq++)
				fl2000_copy_rect(stream, sb->vaddr,
						 &stream->damage_log[seq % FL2000_DAMAGE_LOG]);
		}

		sb->seq = stream->shadow_seq;
		/* The copy may have overwritten part of the blended cursor, and
		 * left the rest of it behind. Redo it from a known state
		 */
		sb->cursor_seq = 0;
	}

	if (sb->cursor_seq == stream->cursor_seq)
		goto out;

	/* Lift the old cursor by restoring the desktop underneath it */
	fl2000_copy_rect(stream, sb->vaddr, &sb->cursor_rect);
	fl2000_blend_cursor(stream, sb->vaddr, &sb->cursor_rect);
	sb->cursor_seq = stream->cursor_seq;

out:
	stream->newest_sb = sb;
	mutex_unlock(&stream->shadow_lock);
}

/* TODO: convert to tasklet */
static void fl2000_stream_work(struct work_struct *work)
{
	int ret;
	struct fl2000_stream *stream = container_of(work, struct fl2000_stream, work);
	struct usb_device *usb_dev = stream->usb_dev;
	struct fl2000_stream_buf *cur_sb;
	struct urb *data_urb;

	while (stream->enabled) {
		ret = down_interruptible(&stream->work_sem);
		if (ret) {
			dev_err(&usb_dev->dev, "Work interrupt error %d", ret);
			stream->enabled = false;
			return;
		}

		/* fl2000_stream_disable() clears 'enabled' and then posts the
		 * semaphore purely to wake us: leave without submitting anything,
		 * otherwise a fresh URB is queued into a device that is going away
		 */
		if (!stream->enabled)
			return;

		spin_lock_irq(&stream->list_lock);

		fl2000_stream_report(stream);

		if (list_empty(&stream->render_list)) {
			/* No buffer available - should not happen. Give the token
			 * back: work_sem counts the URBs we are allowed to have in
			 * flight, and it is replenished ONLY by completions. Every
			 * token consumed without submitting a URB shrinks the
			 * pipeline by one for good, and once it reaches zero no
			 * completion can ever arrive again - the stream dies
			 * silently, the monitor loses its feed and starts to blank
			 * and flicker
			 */
			spin_unlock_irq(&stream->list_lock);
			atomic_inc(&stream->stalled);
			up(&stream->work_sem);
			usleep_range(1000, 2000);
			continue;
		}

		cur_sb = list_first_entry(&stream->render_list, struct fl2000_stream_buf, list);
		list_del_init(&cur_sb->list);
		spin_unlock_irq(&stream->list_lock);

		/* Build the outgoing frame from the shadow. This is several MB of
		 * copying and MUST run with interrupts enabled, so cur_sb is owned
		 * (off every list) for the duration. Holding list_lock across it
		 * starves the whole system - amdgpu logs fence fallback timers and
		 * the desktop turns laggy
		 */
		fl2000_stream_build(stream, cur_sb);

		spin_lock_irq(&stream->list_lock);
		list_add_tail(&cur_sb->list, &stream->wait_list);
		spin_unlock_irq(&stream->list_lock);

		data_urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!data_urb) {
			dev_err(&usb_dev->dev, "Data URB allocation error");
			stream->enabled = false;
			return;
		}

		/* Endpoint 1 bulk out. We store pointer to current stream buffer structure in
		 * transfer_buffer field of URB which is unused due to SGT
		 */
		usb_fill_bulk_urb(data_urb, usb_dev, usb_sndbulkpipe(usb_dev, 1), cur_sb,
				  (int)stream->buf_size, fl2000_stream_data_completion, stream);
		data_urb->interval = 0;
		data_urb->sg = cur_sb->sgt.sgl;
		data_urb->num_sgs = cur_sb->sgt.nents;
		data_urb->transfer_flags |= URB_ZERO_PACKET;

		usb_anchor_urb(data_urb, &stream->anchor);
		ret = fl2000_submit_urb(data_urb);
		if (ret) {
			dev_err(&usb_dev->dev, "Data URB error %d", ret);
			usb_free_urb(data_urb);
			stream->enabled = false;
		}
	}
}

/* Both converters index from the START of the line and take an absolute pixel
 * range: the byte swizzles below ('^ 4' and '^ 2') are relative to the start of
 * the scanline, so a partial update must keep using absolute coordinates
 */
/* 'dbuf' is the start of the destination scanline and the x range is absolute,
 * because the byte swizzles ('^ 4' and '^ 2') are relative to the start of the
 * line. 'sbuf' points at the FIRST DAMAGED pixel of a cached staging copy
 */
static void fl2000_xrgb888_to_rgb888_line(u8 *dbuf, u32 *sbuf, u32 x_start, u32 x_end)
{
	unsigned int xx = x_start * 3;

	for (unsigned int x = x_start; x < x_end; x++) {
		u32 pix = *sbuf++;

		dbuf[xx++ ^ 4] = (pix & 0x000000FF) >> 0;
		dbuf[xx++ ^ 4] = (pix & 0x0000FF00) >> 8;
		dbuf[xx++ ^ 4] = (pix & 0x00FF0000) >> 16;
	}
}

static void fl2000_xrgb888_to_rgb565_line(u16 *dbuf, u32 *sbuf, u32 x_start, u32 x_end)
{
	for (unsigned int x = x_start; x < x_end; x++) {
		u32 pix = *sbuf++;

		dbuf[x ^ 2] = ((pix & 0x00F80000) >> 8) | ((pix & 0x0000FC00) >> 5) |
			      ((pix & 0x000000F8) >> 3);
	}
}

/* Pull one span of source pixels into the cached line buffer.
 *
 * When the compositor hands us its own scanout buffer the source is the
 * primary GPU's VRAM, mapped write-combining. An ordinary memcpy_fromio()
 * reads that at ~100 MB/s - not a bandwidth limit but a latency one, since
 * every access is a partial cache-line transaction over PCIe, and it puts a
 * hard ~12 fps ceiling on the whole display.
 *
 * MOVNTDQA (streaming load) exists for exactly this case: it fills a whole
 * 64-byte line into a streaming buffer in one go. drm_memcpy_from_wc() uses it
 * where the CPU supports it and falls back on its own otherwise. It only pays
 * off on I/O memory - on ordinary cached RAM a non-temporal load is worse than
 * a plain memcpy - so the choice is made per source.
 */
static void fl2000_read_span(struct fl2000_stream *stream, const struct iosys_map *src_map,
			     size_t offset, size_t len)
{
	struct iosys_map dst = IOSYS_MAP_INIT_VADDR(stream->line_buf);
	struct iosys_map src = *src_map;

	if (!src_map->is_iomem || !READ_ONCE(fast_wc)) {
		iosys_map_memcpy_from(stream->line_buf, src_map, offset, len);
		return;
	}

	iosys_map_incr(&src, offset);
	drm_memcpy_from_wc(&dst, &src, len);
}

/* Convert one damaged region of the source framebuffer into the shadow frame.
 *
 * Reading the source used to be the expensive part by a wide margin, because
 * the compositor handed us the primary GPU's own scanout buffer and every
 * pixel came from foreign VRAM over PCIe uncached. fb_create() now refuses
 * imported buffers, so the source is a shmem dumb buffer in system RAM and the
 * read runs at memory speed. Only the damaged rectangle is converted even so.
 *
 * The result goes into the shadow and nowhere else. That single-writer,
 * single-copy arrangement is what makes damage safe: the shadow is always the
 * complete current frame, so an update can never be lost because no buffer
 * happened to be free, and no outgoing buffer has to be seeded from another
 * one whose age is only known by which list it was sitting on. Getting that
 * wrong left trails behind a window dragged quickly across the screen
 */
void fl2000_stream_compress(struct fl2000_stream *stream, const struct iosys_map *src_map,
			    unsigned int height, unsigned int width, unsigned int pitch,
			    struct drm_rect *rect)
{
	void *dst;
	u32 dst_line_len;
	u32 x_start, x_end, y_start, y_end;
	size_t span;

	/* Clamp the damage to the frame; a full-frame rect is the fallback the
	 * damage helper returns when userspace supplies no damage clips
	 */
	x_start = min_t(u32, max_t(int, rect->x1, 0), width);
	x_end = min_t(u32, max_t(int, rect->x2, 0), width);
	y_start = min_t(u32, max_t(int, rect->y1, 0), height);
	y_end = min_t(u32, max_t(int, rect->y2, 0), height);
	if (x_start >= x_end || y_start >= y_end)
		return;

	guard(mutex)(&stream->shadow_lock);

	if (!stream->shadow || width != stream->width || height != stream->height)
		return;

	/* Streaming loads need 16-byte alignment, which is 4 source pixels; the
	 * pitch is already a multiple of that. Widening the span converts a few
	 * pixels twice, which is free next to losing the fast path
	 */
	x_start &= ~3U;
	x_end = min(ALIGN(x_end, 4), width);

	dst_line_len = width * stream->bytes_pix;
	dst = stream->shadow + (size_t)y_start * dst_line_len;
	span = (x_end - x_start) * sizeof(u32);

	for (unsigned int y = y_start; y < y_end; y++) {
		/* Pull the damaged span into a cached line buffer in ONE bulk
		 * transfer, then convert out of that. Converting straight from
		 * the source issues a separate read per pixel, which on an
		 * uncached mapping made a full frame cost 286 ms (~29 MB/s).
		 * iosys_map_memcpy_from() also does the right thing when the
		 * framebuffer is I/O memory rather than system RAM
		 */
		fl2000_read_span(stream, src_map,
				 (size_t)y * pitch + (size_t)x_start * sizeof(u32), span);

		switch (stream->bytes_pix) {
		case 2:
			fl2000_xrgb888_to_rgb565_line(dst, stream->line_buf, x_start, x_end);
			break;
		case 3:
			fl2000_xrgb888_to_rgb888_line(dst, stream->line_buf, x_start, x_end);
			break;
		default: /* Shouldn't happen */
			break;
		}
		dst += dst_line_len;
	}

	stream->shadow_seq++;
	stream->damage_log[stream->shadow_seq % FL2000_DAMAGE_LOG] =
		(struct drm_rect){ x_start, y_start, x_end, y_end };
}

/* Hand the cursor sprite and its position to the send path. 'argb' may be NULL
 * to hide the cursor. Called from the cursor plane's atomic update, which can
 * sleep, so the shadow mutex is safe here
 */
void fl2000_stream_set_cursor(struct fl2000_stream *stream, const u32 *argb, unsigned int w,
			      unsigned int h, int x, int y)
{
	if (!stream)
		return;

	if (w > FL2000_CURSOR_MAX || h > FL2000_CURSOR_MAX)
		return;

	guard(mutex)(&stream->shadow_lock);

	/* Nothing visible and nothing was visible: do not burn a sequence
	 * number, or an idle desktop would rebuild every outgoing frame
	 */
	if (!argb && !stream->cursor_w)
		return;

	if (argb) {
		memcpy(stream->cursor_argb, argb, (size_t)w * h * sizeof(u32));
		stream->cursor_w = w;
		stream->cursor_h = h;
		stream->cursor_x = x;
		stream->cursor_y = y;
	} else {
		stream->cursor_w = 0;
		stream->cursor_h = 0;
	}

	stream->cursor_seq++;
}

/* Move the cursor without touching its image, the common case by far */
void fl2000_stream_move_cursor(struct fl2000_stream *stream, int x, int y)
{
	if (!stream)
		return;

	guard(mutex)(&stream->shadow_lock);

	if (!stream->cursor_w || (stream->cursor_x == x && stream->cursor_y == y))
		return;

	stream->cursor_x = x;
	stream->cursor_y = y;
	stream->cursor_seq++;
}

int fl2000_stream_mode_set(struct fl2000_stream *stream, unsigned int width,
			   unsigned int height, u32 bytes_pix)
{
	int ret;
	unsigned int size;
	void *shadow;

	/* Round buffer size up to multiple of 8 to meet HW expectations */
	size = (width * height * bytes_pix + 7) & ~7U;

	guard(mutex)(&stream->shadow_lock);

	stream->bytes_pix = bytes_pix;
	stream->width = width;
	stream->height = height;

	/* If there are buffers with same size - keep them */
	if (stream->buf_size == size)
		return 0;

	/* Destroy wrong size buffers if they exist */
	if (!list_empty(&stream->render_list))
		fl2000_stream_put_buffers(stream);

	/* Allocate new buffers */
	ret = fl2000_stream_get_buffers(stream, size);
	if (ret) {
		fl2000_stream_put_buffers(stream);
		stream->buf_size = 0;
		return ret;
	}

	/* The shadow holds one full frame in the destination format. vzalloc()
	 * because it is multi-MB and never reaches the device: only the CPU
	 * reads it, on the way into the URB buffers
	 */
	shadow = vzalloc(size);
	if (!shadow) {
		fl2000_stream_put_buffers(stream);
		stream->buf_size = 0;
		return -ENOMEM;
	}
	vfree(stream->shadow);
	stream->shadow = shadow;
	/* Both generations start non-zero: a buffer carrying zero has never
	 * been built and always takes the full-copy path
	 */
	stream->shadow_seq++;
	stream->cursor_seq++;

	stream->buf_size = size;

	return 0;
}

int fl2000_stream_enable(struct fl2000_stream *stream)
{
	/* Without buffers there is nothing to submit and the worker would spin
	 * on an empty pool forever
	 */
	if (WARN_ON(list_empty(&stream->render_list)))
		return -ENODEV;

	sema_init(&stream->work_sem, 0);
	stream->enabled = true;
	stream->last_report = ktime_get();
	atomic_set(&stream->frames, 0);
	atomic_set(&stream->rendered, 0);
	atomic_set(&stream->stalled, 0);
	atomic_set(&stream->map_us_total, 0);
	atomic_set(&stream->conv_us_total, 0);
	atomic_set(&stream->conv_us_max, 0);
	atomic_set(&stream->damage_px_total, 0);
	queue_work(stream->work_queue, &stream->work);

	/* Kick transmit workqueue with minimum buffers submitted */
	for (int i = 0; i < FL2000_SB_MIN; i++)
		up(&stream->work_sem);

	return 0;
}

void fl2000_stream_disable(struct fl2000_stream *stream)
{
	struct fl2000_stream_buf *cur_sb;

	stream->enabled = false;

	/* The work item is an endless loop that sleeps in down_interruptible().
	 * Only a URB completion posts that semaphore, so once the last URB has
	 * been reaped nothing wakes it again and drain_workqueue() below waits
	 * forever - a hard hang on disconnect. Post it once by hand: the worker
	 * re-checks 'enabled' right after the down() and returns
	 */
	up(&stream->work_sem);

	drain_workqueue(stream->work_queue);

	if (!usb_wait_anchor_empty_timeout(&stream->anchor, 1000))
		usb_kill_anchored_urbs(&stream->anchor);

	spin_lock_irq(&stream->list_lock);
	while (!list_empty(&stream->wait_list)) {
		cur_sb = list_first_entry(&stream->wait_list, struct fl2000_stream_buf, list);
		list_move_tail(&cur_sb->list, &stream->render_list);
	}
	spin_unlock_irq(&stream->list_lock);
}

/**
 * fl2000_stream_create() - streaming processing context creation
 * @interface:	streaming transfers interface
 *
 * This function is called only on Streaming interface probe
 *
 * It shall not initiate any USB transfers. URB is not allocated here because we do not know the
 * stream requirements yet.
 *
 * Return: Operation result
 */
struct fl2000_stream *fl2000_stream_create(struct usb_device *usb_dev, struct drm_crtc *crtc)
{
	int ret;
	struct fl2000_stream *stream;

	/* Altsettung 1 on interface 0 */
	ret = usb_set_interface(usb_dev, FL2000_USBIF_AVCONTROL, 1);
	if (ret) {
		dev_err(&usb_dev->dev, "Cannot set streaming interface for bulk transfers");
		return ERR_PTR(ret);
	}

	stream = devres_alloc(&fl2000_stream_release, sizeof(*stream), GFP_KERNEL);
	if (!stream) {
		dev_err(&usb_dev->dev, "Cannot allocate stream");
		return ERR_PTR(-ENOMEM);
	}
	devres_add(&usb_dev->dev, stream);

	INIT_WORK(&stream->work, &fl2000_stream_work);
	INIT_LIST_HEAD(&stream->render_list);
	INIT_LIST_HEAD(&stream->wait_list);
	spin_lock_init(&stream->list_lock);
	mutex_init(&stream->shadow_lock);
	init_usb_anchor(&stream->anchor);
	sema_init(&stream->work_sem, 0);
	stream->usb_dev = usb_dev;
	stream->crtc = crtc;

	/* One scanline of source pixels, sized for the widest mode we advertise */
	stream->line_buf = kmalloc_array(FL2000_MAX_LINE_PIXELS, sizeof(u32), GFP_KERNEL);
	if (!stream->line_buf) {
		devres_release(&usb_dev->dev, fl2000_stream_release, NULL, NULL);
		return ERR_PTR(-ENOMEM);
	}

	/* Room for the largest cursor we advertise, allocated once: the sprite
	 * arrives from the atomic update path, which must not fail
	 */
	stream->cursor_argb = kmalloc_array(FL2000_CURSOR_MAX * FL2000_CURSOR_MAX, sizeof(u32),
					    GFP_KERNEL);
	if (!stream->cursor_argb) {
		devres_release(&usb_dev->dev, fl2000_stream_release, NULL, NULL);
		return ERR_PTR(-ENOMEM);
	}

	stream->work_queue = create_workqueue("fl2000_stream");
	if (!stream->work_queue) {
		dev_err(&usb_dev->dev, "Allocate streaming workqueue failed");
		devres_release(&usb_dev->dev, fl2000_stream_release, NULL, NULL);
		return ERR_PTR(-ENOMEM);
	}

	return stream;
}

void fl2000_stream_destroy(struct usb_device *usb_dev)
{
	devres_release(&usb_dev->dev, fl2000_stream_release, NULL, NULL);
}
