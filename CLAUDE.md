# FL2000 USB→HDMI driver — working context

Out-of-tree Linux kernel driver for USB-to-HDMI adapters based on Fresco Logic
FL2000DX + ITE IT66121 bridge. Forked from klogg/fl2000_drm (kernel 4.x era),
modernized for 6.x by Samuv5, ported to kernel 7.x here.

**Read `docs/DEVELOPMENT.md` before debugging anything** — it holds the hardware
map, the meaning of the driver's error messages, and the history of which
theories were tested and rejected. It will save you from re-deriving it.

## Current status (August 2026)

The display **works end-to-end**: EDID, modeset, PLL, USB streaming and HDMI
output all function, and GNOME renders the desktop on the external monitor at
1920x1080.

The IRQ-starvation fix (`fix: don't hold the IRQ-disabled lock during
framebuffer copies`) is **verified on hardware**: the 10:45 boot ran the display
for six minutes with zero amdgpu `Fence fallback timer expired` messages, and
the desktop-wide lag is gone.

The unplug no longer kills the machine either — the 11:11 boot survived it. What
that boot did show is a 122 s hung task on `usb_hub_wq` after the unplug, and a
display that was still slow with a cursor that lagged or never appeared. Both
turned out to be the **same** root cause: vblank was being driven from URB
completions. That is now an hrtimer; the change **compiles but is not yet
verified on hardware**. See "Open issues".

## Environment

- Target: Arch Linux, kernel 7.1.x. Minimum supported: **6.16** (that is where
  `devm_drm_bridge_alloc()` and the 3-arg `bridge->attach` landed; no version
  guards are needed above that).
- Test hardware: UGREEN USB 3.0→HDMI dongle (`1d5c:2000`), LG 22MP55 monitor,
  HP Pavilion 15-cw1xxx with amdgpu, GNOME on Wayland.
- The dongle also contains an internal USB2 hub and a C-Media audio chip; they
  enumerate as separate devices. Do not confuse them with the FL2000.

## Build and install

```bash
make clean && make
sudo cp fl2000.ko /lib/modules/$(uname -r)/extra/ && sudo depmod -a
```

`it66121` is built **into** `fl2000.ko` — there is no separate `it66121.ko`.
Reloading with `rmmod` fails while a compositor holds the DRM device open; the
reliable path is to install the module and reboot with the adapter connected.

## Testing

```bash
sudo bash scripts/fl2000-field-test.sh     # from a TTY (Ctrl+Alt+F3)
```

Captures module/USB/DRM state, connectors, modes, EDID, a modeset color-bar
test and dmesg into `docs/field-test-HH_MM.log`.

**Boot with the adapter already connected and the monitor powered on.** Hot
replug frequently fails: only the dongle's USB2 half re-enumerates and the
FL2000's SuperSpeed function never returns to the bus. If you must replug,
leave it unplugged ~10 s first and verify with `lsusb -d 1d5c:2000`.

## Non-obvious invariants — breaking these has caused real crashes

- **A URB completion handler must use `spin_lock_irqsave()`, never
  `spin_lock_irq()`.** The HCD calls the completion inside its own
  `local_irq_save()` section; `spin_unlock_irq()` re-enables interrupts there
  and lets the host controller ISR re-enter mid-giveback → hard lockup with an
  empty journal. This killed the laptop on every unplug.
- **`fl2000_stream_work()` never returns on its own.** It is an endless loop
  parked in `down_interruptible(&work_sem)`, fed only by URB completions, so
  anything that waits for it (`drain_workqueue()`) hangs unless the semaphore is
  posted by hand after clearing `enabled`.
- **`stream->work_sem` is the pipeline depth, not a wakeup flag.** It is
  replenished only by URB completions, so any path that takes a token without
  submitting a URB shrinks the pipeline for good; at zero the stream dies
  silently and the monitor blanks and flickers.
- **vblank must never be driven from URB completions.** The device has no
  vblank interrupt; a free-running `hrtimer` at the mode's refresh rate is the
  source. Tying it to URB completions paces the compositor to the USB rate and
  makes teardown wait for a vblank that cannot arrive — while holding the
  global component mutex.
- **Never do heavy work while holding `stream->list_lock`.** It is taken with
  `spin_lock_irq()`, so multi-MB copies/conversions under it disable interrupts
  for milliseconds and starve the whole system (amdgpu logs `Fence fallback
  timer expired`, the desktop turns laggy). Own the buffer off the lists, do the
  work unlocked, then re-insert. Watch for `spin_unlock()` mispaired with
  `spin_lock_irq()`.
- **Never call `component_del()` (i.e. `it66121_destroy()`) from the master
  unbind path.** `component_master_del()` holds the global component mutex
  across the unbind callback → self-deadlock, hard hang.
- **The IT66121 component must live as long as the USB device**, not per bind
  cycle. Destroying and re-creating it leaves dangling pointers in the aggregate
  match data and Oopses in `component_bind_all()` on the next bind.
- **Never let the compositor scan out an imported framebuffer.** If `fb_create`
  accepts a dma-buf from the primary GPU, every pixel is read from foreign VRAM
  over PCIe uncached (~104 MB/s, ~80 ms per 1080p frame) and the cursor stays on
  the primary GPU's hardware cursor plane, invisible on this output. Rejecting
  imports forces the compositor's copy path into our own SHMEM dumb buffer.
- **Damage lands in the shadow frame, never in a chain of URB buffers.**
  `fl2000_stream_compress()` converts only the damaged rectangle, so the pixels
  around it must come from somewhere authoritative. Seeding an outgoing buffer
  from "whichever list-mate looks newest" made frame age depend on list
  membership, and a frame dropped for lack of a free buffer took its damage
  with it — that is what left trails behind a quickly dragged window.
- **The cursor is blended on the way out, not into the shadow.** Moving the
  pointer then costs one 64x64 blend and never re-reads the source framebuffer.
  Without a cursor plane of our own the compositor keeps the pointer on the
  primary GPU's hardware cursor, where it never reaches this output —
  `drm_simple_display_pipe` could not provide one, which is why the driver now
  builds its own CRTC, planes and encoder.
- **Framebuffers must use GEM SHMEM, not GEM DMA/CMA.** A 1080p buffer needs
  ~8.3 MB physically contiguous, which cannot be allocated on x86 without CMA.
  The device never DMAs the framebuffer — the CPU repacks it into URB buffers.
- **`bridge->dev` is NULL while the bridge is detached.** Use `&priv->client->dev`
  in the polling work and logging.
- **EDID comes from the direct FL2000-bus DDC path**, not the IT66121 EDID FIFO
  (which always times out on this board). Both paths are kept; the FIFO one is
  tried first and fails, then the direct one succeeds. See `docs/DEVELOPMENT.md`.

## Open issues

1. **Verify the vblank rework on hardware** (highest priority). The unplug no
   longer kills the machine (confirmed 11:11 boot) but still produced a 122 s
   hung task on `usb_hub_wq`, and the display was still slow with a laggy
   cursor. Both had the same root cause, now fixed. Success looks like: a
   responsive cursor on the external screen, no `flip_done timed out` /
   `vblank wait timed out`, and an unplug with no hung-task splat.
2. **Read the new `Stream:` log line before theorising about speed.** The
   driver now reports achieved fps, MB/s and dropped frames every 5 s. If it is
   still slow, that line says whether the link is the limit (MB/s far below the
   296 MB/s the mode needs) or the frame supply is (high `dropped`).
3. The IT66121 EDID FIFO path never succeeds on this hardware (harmless: it
   costs ~500 ms of timeouts before the direct path runs, and it is kept because
   other board wirings may need it).
4. `sysfs` `edid` file has read empty while the connector property blob was
   populated. Unexplained, cosmetic so far.

## Workflow notes

- Field test logs are committed under `docs/` — that is how test results travel.
- The driver is loaded automatically at boot when the adapter is present
  (`depmod` registers its VID/PID), so a cold boot exercises the probe path.
- Keep commit messages in the conventional-commit style already used, and do not
  add co-author trailers (the maintainer publishes this fork under their own
  name, with upstream attribution kept in the README).
