# FL2000 USB→HDMI driver — working context

Out-of-tree Linux kernel driver for USB-to-HDMI adapters based on Fresco Logic
FL2000DX + ITE IT66121 bridge. Forked from klogg/fl2000_drm (kernel 4.x era),
modernized for 6.x by Samuv5, ported to kernel 7.x here.

**Read `docs/DEVELOPMENT.md` before debugging anything** — it holds the hardware
map, the meaning of the driver's error messages, and the history of which
theories were tested and rejected. It will save you from re-deriving it.

## Current status (August 2026)

The display **works end-to-end**: EDID, modeset, PLL, USB streaming and HDMI
output all function, GNOME renders the desktop at 1920x1080, and the cursor is
visible on the external screen.

Verified on hardware: the IRQ-starvation fix, the hrtimer vblank source, the
rejection of imported framebuffers (conversion dropped from 81 ms to 9.6 ms per
full frame), and the driver's own CRTC/planes/encoder with a cursor plane.

**The remaining problem is throughput, and it is not in this driver.** A
continuous window drag measures `8 rendered/s` with `conv 4000 us` — about 3% of
one core. The other ~120 ms per frame is spent inside gnome-shell. Trails behind
a quickly dragged window are a symptom of that low frame supply, not of damage
tracking: mutter frequently reports full-frame damage anyway, and the
`full_frame` module parameter changed nothing. See "Open issues".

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
- **Judge an imported framebuffer by where it lives, not by the fact that it
  was imported.** A dma-buf in the primary GPU's VRAM is read over PCIe
  uncached (~104 MB/s, ~80 ms per 1080p frame) and must be refused. But
  refusing *all* imports forces the compositor into its CPU copy path, which
  allocates per frame and never gives the memory back — measured at ~1.7 GB/min
  of amdgpu GTT while frames are produced, until TTM evicts with the CPU (89%
  of gnome-shell's time in `copy_page`) and the whole desktop stalls. The
  `allow_import` module parameter selects the policy (0 refuse, 1 accept — the
  default — 2 accept only system memory) and is writable at runtime. Accepting
  everything became the right default once streaming loads made a VRAM frame
  cost ~8 ms instead of ~88 ms.
- **Read I/O memory with streaming loads, cached RAM with a plain memcpy.**
  The primary GPU's VRAM is mapped write-combining, where `memcpy_fromio()`
  costs one partial cache-line transaction per access (~100 MB/s, a latency
  limit, not a bandwidth one). `drm_memcpy_from_wc()` uses MOVNTDQA to pull a
  whole line at a time. It only helps on I/O memory — a non-temporal load from
  cached RAM is worse than a plain memcpy — so `fl2000_read_span()` chooses per
  source. Spans are aligned to 4 source pixels because the fast path needs
  16 bytes.
- **The send path must never wait for a conversion.** `fl2000_stream_compress()`
  holds `shadow_lock` for as long as one conversion takes — ~88 ms when the
  source is the primary GPU's VRAM. `fl2000_stream_build()` therefore uses
  `mutex_trylock()` and resends the buffer as it stands: blocking there stops
  URB submission for that whole time, `sent/s` falls from 60 to 49 and the
  monitor visibly blinks. Same lesson as `list_lock`, one lock later.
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

1. **~8 fps ceiling, and it is the compositor's copy** (highest priority).
   Every pixel path across PCIe in the slow direction costs about the same:
   accepting the compositor's imported dma-buf meant *we* read amdgpu VRAM
   uncached (~104 MB/s, ~12 fps, no cursor); rejecting it means *mutter* does a
   CPU copy into our shmem dumb buffer (~8 fps, cursor works). Rejecting is the
   better trade, but it moved the bottleneck rather than removing it. mutter
   cannot use its accelerated path because a USB display driver has no render
   node — at startup it logs `Failed to initialize accelerated iGPU/dGPU
   framebuffer sharing: Not hardware accelerated`. Next step is a `perf` profile
   of gnome-shell during a drag, to see whether those 120 ms are the readback
   itself or a per-frame failed path. This is a known-hard problem for USB
   display adapters under Wayland; DisplayLink solves it with a userspace
   daemon, not in the kernel.
2. **`amdgpu ... bind failed` is new.** Zero occurrences before the `fb_create`
   change, 240 in the boot after it, in bursts during a drag. If mutter is
   retrying a path that fails every frame, that could be the 120 ms — and unlike
   the readback, it would be ours to fix, likely by accepting imported buffers
   selectively (those whose mapping is system memory rather than I/O memory)
   instead of rejecting all of them.
3. **Read the `Stream:` line before theorising about speed.** `rendered/s` is
   the frame supply, `sent/s` the link rate, `conv` our own cost. The
   `full_frame` module parameter (writable at runtime, no reboot needed)
   converts the whole frame regardless of damage clips.
4. **A black monitor after enabling the output was seen on 26 Aug 2026 and is
   gone.** It happened both at login and after a disable/enable cycle, and only
   a power cycle of the monitor itself brought the picture back — while the
   driver logged a clean disable, a full re-programme and enable, and kept
   streaming at 59 sent/s with real frames. It stopped happening once the
   compositor's memory leak was fixed, so it was most likely a symptom of a
   session that was thrashing, not of the modeset. Recorded because if it comes
   back, the driver side has already been ruled out once.
5. The IT66121 EDID FIFO path never succeeds on this hardware (harmless: it
   costs ~500 ms of timeouts before the direct path runs, and it is kept because
   other board wirings may need it).
6. `sysfs` `edid` file has read empty while the connector property blob was
   populated. Unexplained, cosmetic so far.
7. **Upstreaming: `checkpatch.pl --strict` is down to 7 findings, all
   deliberate.** Do not "fix" them without reading this first:
   - `bInterfaceNumber` / `bInterval` CamelCase — USB descriptor field names
     from the specification. Renaming them would be worse.
   - two "consider using a completion" — `work_sem` is a *counting* semaphore
     holding the pipeline depth, replenished only by URB completions. A
     completion cannot count, and this is a documented invariant.
   - three `kmalloc_obj`/`kzalloc_obj` — the idiom postdates 6.16, the minimum
     this fork supports. Convert them when the patch is actually posted, not
     before.

   Already done: `drm_device.dev_private` replaced by `to_fl2000_drm_if()`
   (container_of on the embedded `drm_device`), both `BUG_ON()`s turned into
   `WARN_ON()` plus recovery, redundant out-of-memory messages dropped, and the
   `EXPORT_SYMBOL()`s removed from `it66121_drv.c` — it links into `fl2000.ko`,
   so nothing was ever importing them.

## Workflow notes

- Field test logs are committed under `docs/` — that is how test results travel.
- The driver is loaded automatically at boot when the adapter is present
  (`depmod` registers its VID/PID), so a cold boot exercises the probe path.
- Keep commit messages in the conventional-commit style already used, and do not
  add co-author trailers (the maintainer publishes this fork under their own
  name, with upstream attribution kept in the README).
