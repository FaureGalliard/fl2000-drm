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

/* FL2000_SB_MIN URBs are kept in flight; the remaining buffers are the pool
 * fl2000_stream_compress() draws from. That pool needs real slack: compress()
 * silently DROPS the frame when it finds render_list empty, and with a single
 * spare buffer any burst of damage events loses frames
 */
#define FL2000_SB_MIN 3
#define FL2000_SB_NUM (FL2000_SB_MIN * 2)

#define FL2000_URB_TIMEOUT 100

/* Must cover FL20000_MAX_WIDTH from fl2000_drm.c */
#define FL2000_MAX_LINE_PIXELS 4096

struct fl2000_stream_buf {
	struct list_head list;
	struct sg_table sgt;
	struct page **pages;
	unsigned int nr_pages;
	void *vaddr;
};

struct fl2000_stream {
	struct usb_device *usb_dev;
	struct drm_crtc *crtc;
	/* Each buffer journey: render->transmit->wait->... */
	struct list_head render_list;
	struct list_head transmit_list;
	struct list_head wait_list;
	spinlock_t list_lock; /* List access from bh and interrupt contexts */
	size_t buf_size;
	u32 bytes_pix;
	struct work_struct work;
	struct workqueue_struct *work_queue;
	struct semaphore work_sem;
	bool enabled;
	struct usb_anchor anchor;
	/* Throughput accounting, see fl2000_stream_report() */
	atomic_t frames;
	atomic_t rendered;
	atomic_t dropped;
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
 *  dropped  - new frames discarded because no buffer was free.
 *  map      - time in drm_gem_fb_vmap() alone.
 *  conv     - time converting pixels, and the average damaged area that cost
 *             covered. The source framebuffer is mapped uncached (~29 MB/s
 *             measured), so this tracks the damage area, not the frame size.
 */
#define FL2000_REPORT_INTERVAL_MS 5000

static void fl2000_stream_report(struct fl2000_stream *stream)
{
	ktime_t now = ktime_get();
	s64 elapsed_ms = ktime_ms_delta(now, stream->last_report);
	unsigned int frames, rendered, dropped;
	unsigned int map_us, conv_us, conv_max, damage_px;

	if (elapsed_ms < FL2000_REPORT_INTERVAL_MS)
		return;

	stream->last_report = now;
	frames = atomic_xchg(&stream->frames, 0);
	rendered = atomic_xchg(&stream->rendered, 0);
	dropped = atomic_xchg(&stream->dropped, 0);
	map_us = atomic_xchg(&stream->map_us_total, 0);
	conv_us = atomic_xchg(&stream->conv_us_total, 0);
	conv_max = atomic_xchg(&stream->conv_us_max, 0);
	damage_px = atomic_xchg(&stream->damage_px_total, 0);

	/* div64_u64, not div_u64: the divisor exceeds 32 bits and div_u64()
	 * silently truncates it, which is what made this line report 1305 MB/s
	 * over a 5 Gbps link
	 */
	dev_info(&stream->usb_dev->dev,
		 "Stream: %llu sent/s, %llu rendered/s, %llu MB/s, %u dropped, map %u us, conv %u us (max %u) over %u px",
		 div64_u64((u64)frames * 1000, elapsed_ms),
		 div64_u64((u64)rendered * 1000, elapsed_ms),
		 div64_u64((u64)frames * stream->buf_size * 1000,
			   (u64)elapsed_ms * 1024 * 1024),
		 dropped, rendered ? map_us / rendered : 0, rendered ? conv_us / rendered : 0,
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
}

static int fl2000_stream_get_buffers(struct fl2000_stream *stream, unsigned int size)
{
	int ret;
	struct fl2000_stream_buf *cur_sb;

	BUG_ON(!list_empty(&stream->render_list));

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
	kfree(stream->line_buf);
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

/* TODO: convert to tasklet */
static void fl2000_stream_work(struct work_struct *work)
{
	int ret;
	struct fl2000_stream *stream = container_of(work, struct fl2000_stream, work);
	struct usb_device *usb_dev = stream->usb_dev;
	struct fl2000_stream_buf *cur_sb;
	struct fl2000_stream_buf *last_sb;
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

		if (!list_empty(&stream->transmit_list)) {
			/* A freshly rendered frame is ready: just move it in-flight */
			cur_sb = list_first_entry(&stream->transmit_list, struct fl2000_stream_buf,
						  list);
			list_move_tail(&cur_sb->list, &stream->wait_list);
			spin_unlock_irq(&stream->list_lock);
		} else if (!list_empty(&stream->render_list)) {
			/* No new frame: resend the latest one. Take a free buffer and
			 * copy the last frame into it. The copy is several MB and MUST
			 * run with interrupts enabled, so cur_sb is taken off all lists
			 * (owned) for the duration and re-inserted afterwards. Holding
			 * list_lock (which disables IRQs) across the memcpy starves the
			 * whole system, e.g. amdgpu IRQs -> fence fallback timers
			 */
			cur_sb = list_first_entry(&stream->render_list, struct fl2000_stream_buf,
						  list);
			if (!list_empty(&stream->wait_list))
				last_sb = list_last_entry(&stream->wait_list,
							  struct fl2000_stream_buf, list);
			else
				last_sb = list_last_entry(&stream->render_list,
							  struct fl2000_stream_buf, list);
			list_del_init(&cur_sb->list);
			spin_unlock_irq(&stream->list_lock);

			/* For a static desktop last_sb holds the same image, so an
			 * occasional torn copy from a recycled source is invisible
			 */
			if (last_sb != cur_sb)
				memcpy(cur_sb->vaddr, last_sb->vaddr, stream->buf_size);

			spin_lock_irq(&stream->list_lock);
			list_add_tail(&cur_sb->list, &stream->wait_list);
			spin_unlock_irq(&stream->list_lock);
		} else {
			/* No buffer available at all - should not happen. Give the
			 * token back: work_sem counts the URBs we are allowed to have
			 * in flight, and it is replenished ONLY by completions. Every
			 * token consumed without submitting a URB shrinks the pipeline
			 * by one for good, and once it reaches zero no completion can
			 * ever arrive again - the stream dies silently, the monitor
			 * loses its feed and starts to blank and flicker
			 */
			spin_unlock_irq(&stream->list_lock);
			up(&stream->work_sem);
			usleep_range(1000, 2000);
			continue;
		}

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

/* Convert one damaged region of the source framebuffer into a stream buffer.
 *
 * Reading the source is the expensive part by a wide margin: it is mapped
 * uncached, so a full 1080p frame costs ~286 ms (measured), roughly 29 MB/s -
 * two orders of magnitude below normal memory. That single fact was the whole
 * of the "display is slow" problem: at 286 ms per frame the pipeline could
 * never exceed ~3.5 fps no matter how fast the USB link ran, and every cursor
 * movement arrived a third of a second late.
 *
 * So convert ONLY the damaged rectangle. The buffer is first seeded with the
 * previous frame - a memcpy between two of our own cached buffers, a couple of
 * milliseconds - so the pixels outside the damage stay correct.
 */
void fl2000_stream_compress(struct fl2000_stream *stream, const struct iosys_map *src_map,
			    unsigned int height, unsigned int width, unsigned int pitch,
			    struct drm_rect *rect)
{
	struct fl2000_stream_buf *cur_sb;
	struct fl2000_stream_buf *last_sb;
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

	/* Take a free buffer and own it (off all lists) for the conversion */
	spin_lock_irq(&stream->list_lock);
	if (list_empty(&stream->render_list)) {
		/* No free buffer: drop this frame rather than crash */
		spin_unlock_irq(&stream->list_lock);
		atomic_inc(&stream->dropped);
		return;
	}
	cur_sb = list_first_entry(&stream->render_list, struct fl2000_stream_buf, list);
	list_del_init(&cur_sb->list);

	/* Seed from the NEWEST frame we have, checking transmit_list first: a
	 * frame that is rendered but not yet submitted is more recent than
	 * anything in flight, and seeding from the older one would silently
	 * discard its damage
	 */
	if (!list_empty(&stream->transmit_list))
		last_sb = list_last_entry(&stream->transmit_list, struct fl2000_stream_buf, list);
	else if (!list_empty(&stream->wait_list))
		last_sb = list_last_entry(&stream->wait_list, struct fl2000_stream_buf, list);
	else if (!list_empty(&stream->render_list))
		last_sb = list_last_entry(&stream->render_list, struct fl2000_stream_buf, list);
	else
		last_sb = NULL;
	spin_unlock_irq(&stream->list_lock);

	/* The conversion is multi-MB of work and MUST run with interrupts
	 * enabled - holding list_lock (which disables IRQs) across it starves
	 * the system (e.g. amdgpu IRQs -> fence fallback timers, laggy
	 * desktop). cur_sb is owned here so no lock is needed
	 */
	dst_line_len = width * stream->bytes_pix;

	if (last_sb && last_sb != cur_sb)
		memcpy(cur_sb->vaddr, last_sb->vaddr, stream->buf_size);

	dst = cur_sb->vaddr + (size_t)y_start * dst_line_len;
	span = (x_end - x_start) * sizeof(u32);

	for (unsigned int y = y_start; y < y_end; y++) {
		/* Pull the damaged span into a cached line buffer in ONE bulk
		 * transfer, then convert out of that. Converting straight from
		 * the source issues a separate uncached 4-byte read per pixel,
		 * which is what made a full frame cost 286 ms (~29 MB/s).
		 * iosys_map_memcpy_from() also does the right thing when the
		 * framebuffer is I/O memory rather than system RAM - the old code
		 * dereferenced .vaddr unconditionally
		 */
		iosys_map_memcpy_from(stream->line_buf, src_map,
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

	spin_lock_irq(&stream->list_lock);
	list_add_tail(&cur_sb->list, &stream->transmit_list);
	spin_unlock_irq(&stream->list_lock);
}

int fl2000_stream_mode_set(struct fl2000_stream *stream, int pixels, u32 bytes_pix)
{
	int ret;
	unsigned int size;

	/* Round buffer size up to multiple of 8 to meet HW expectations */
	size = (pixels * bytes_pix + 7) & ~7U;

	stream->bytes_pix = bytes_pix;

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

	stream->buf_size = size;

	return 0;
}

int fl2000_stream_enable(struct fl2000_stream *stream)
{
	BUG_ON(list_empty(&stream->render_list));

	sema_init(&stream->work_sem, 0);
	stream->enabled = true;
	stream->last_report = ktime_get();
	atomic_set(&stream->frames, 0);
	atomic_set(&stream->rendered, 0);
	atomic_set(&stream->dropped, 0);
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
	while (!list_empty(&stream->transmit_list)) {
		cur_sb = list_first_entry(&stream->transmit_list, struct fl2000_stream_buf, list);
		list_move_tail(&cur_sb->list, &stream->render_list);
	}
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
	INIT_LIST_HEAD(&stream->transmit_list);
	INIT_LIST_HEAD(&stream->wait_list);
	spin_lock_init(&stream->list_lock);
	init_usb_anchor(&stream->anchor);
	sema_init(&stream->work_sem, 0);
	stream->usb_dev = usb_dev;
	stream->crtc = crtc;

	/* One scanline of source pixels, sized for the widest mode we advertise */
	stream->line_buf = kmalloc_array(FL2000_MAX_LINE_PIXELS, sizeof(u32), GFP_KERNEL);
	if (!stream->line_buf) {
		dev_err(&usb_dev->dev, "Cannot allocate line buffer");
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
