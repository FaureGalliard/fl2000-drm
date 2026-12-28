# Changelog

History of the changes made to the driver since it was forked from
[klogg/fl2000_drm](https://github.com/klogg/fl2000_drm). For the reasoning
behind each fix (symptoms, root causes, rejected theories) see
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

## Review round v4 (December 2026)

`main` builds the driver of v4 exactly as sent to dri-devel on 28 December 2026,
with no out-of-tree patch: the 10-bit formats are gone, as Mutter 51.2 fixes the
leak they worked around (GNOME needs Mutter 51.2 or newer).

- EDID extension blocks are kept; the probe undoes itself on every error and sets
  the chip up before the I2C bus is registered; the register caches never trust
  stale values.
- The IT66121 is serialised by a mutex, reports its errors, masks every interrupt
  but HPD, and sends no HDMI packets to DVI monitors.
- 848x480 on VGA is rejected instead of programmed with a vsync of 0 (its 8-line
  sync does not fit the 3-bit field): that was the "no signal" blamed on the
  monitor.
- Host controllers without scatter-gather are refused; every read of the
  framebuffer stays on the fast streaming-load path, whatever its alignment.
- Verified in the VM under KASAN (107 checks) and on the adapter on 7.3.11:
  VGA, HDMI, both at once, suspend and USB reset.

## Review rounds v2 and v3 (November–December 2026)

`main` now builds the driver of v3 as sent to dri-devel, plus the out-of-tree
patch in `compat/patches/` that keeps the 10-bit formats for Mutter 51.1.

- Everything from Thomas Zimmermann's review of v1: no cursor plane, no vblank
  timer, no EDID cache (it is read on every probe), formats XRGB8888 and
  RGB565 only (the 10-bit ones come back through `compat/patches/`),
  mode_fixup, and the interrupt endpoint polled only once the device is
  registered.
- Each damage rectangle is converted on its own, instead of their bounding
  box: pointer trails behind a compositor that rotates its buffers.
- A USB reset unbinds and binds the driver again, as for the other USB display
  drivers: the suspend helpers used before raced a running compositor.
- Register errors are reported and checked in probe, chip setup and resume;
  whole frames are sent after a mode set that changes the geometry; monitor
  events taken by a status read during detection are no longer lost.
- Builds on kernel 7.3 (`compat/drm-helpers/7.3/`); verified on the adapter on
  7.3.5: VGA, HDMI, suspend and USB reset.
- Repository layout: field test logs in `docs/logs/`, scripts split into
  `scripts/hw-test/`, `dev/`, `upstream/` and `vm-test/`.

## Upstream preparation, VGA and review fixes (October–November 2026)

The driver was reworked to be submitted to the mainline kernel (RFC v1 on
dri-devel, 6 November 2026), and fixed on real hardware along the way.

### Layout and build

- The sources moved to `drivers/gpu/drm/fl2000/`, exactly as in the kernel
  tree, and follow the current DRM API with no version guards. The top-level
  `Makefile` builds them out of tree and translates the few names older 7.x
  kernels spell differently (`compat/`). Kernels older than 7.1 are no longer
  supported.
- `drm_bridge_connector` and the DRM display helpers it needs, which PC
  distribution kernels do not build, are compiled into `fl2000.ko` from the
  kernel's own sources (`compat/drm-helpers/`).

### New

- Analog VGA output, next to HDMI, on adapters that have both connectors.
- The 10-bit scanout formats Mutter 51 renders in are accepted, so GNOME keeps
  scanning out its own buffers instead of falling back to a copy path that
  leaked GPU memory.
- System sleep and resume, also when the adapter loses power.
- fbdev emulation, regular atomic plane/CRTC/encoder objects instead of the
  simple display pipe, and a vblank timer.
- The HDMI connector comes from `drm_bridge_connector`; the IT66121 is
  acknowledged from the FL2000 interrupt instead of being polled over USB.

### Fixes

- Frames are kept in a shadow buffer, only damage is converted, and imported
  framebuffers in VRAM are read with streaming loads (~8 ms instead of ~88 ms
  per 1080p frame).
- Every frame ends with a zero-length packet of its own, and the 64-bit word
  swap follows the whole frame: modes such as 1366x768 were black or garbled.
- Imported framebuffers are mapped, so amdgpu does not hand over split VRAM
  (only the bottom ~10 % of the desktop showed at 1360/1366x768).
- No more hangs on unplug: a URB left on its anchor after a failed submission,
  and a DRM device parented to the I2C adapter, which blocked the USB hub
  worker. Everything hangs off the binding of interface 0, without the
  component framework, so `rmmod` and unbinding no longer leave freed state
  behind.
- The IT66121 is really probed on the I2C bus (the old check never read it),
  and the EDID is read only through the FL2000 I2C engine.
- Modes larger than the chip can take are rejected, the plane's source
  rectangle is honoured, URB submission retries are bounded, and status events
  are no longer lost.
- The fixes of 6 November answer the review of the RFC by the Sashiko bot.
  They, and the unplug, unbind and reset paths, were checked against an
  emulated FL2000 in a VM under KASAN and lockdep (`scripts/vm-test/`).

## Port to kernel 7.x (2026)

### Refcounted DRM bridges (mandatory since kernel 6.16 / 7.x)

- The IT66121 bridge is now allocated with `devm_drm_bridge_alloc()` instead of
  `kzalloc()`; its lifetime is managed by the DRM core reference counting.
- Removed the manual `kfree()` of the bridge private structure (freed by the
  bridge release once the last reference is dropped).

### Fixed kernel Oops on rebind after USB reset

- The IT66121 component was destroyed and re-created on every unbind/rebind
  cycle, which leaves dangling component pointers in the aggregate match data
  (`free_aggregate_device()` clears `c->adev` but not
  `match->compare[i].component`, and `component_del()` on an unbound component
  skips `remove_component()`), crashing in `component_bind_all()` on the next
  bind. The component now persists for the lifetime of the USB device (created
  once, with retry on cold-boot detection failures; destroyed when the device
  is unplugged).
- The IT66121 polling work and log messages no longer dereference
  `bridge->dev`, which is NULL while the bridge is detached between bind cycles.

### Fixed DRM device teardown for hot-unplug

- Fixed a kernel deadlock on disconnect: `it66121_destroy()` calls
  `component_del()`, which takes the global component mutex — but it was
  invoked from the master unbind callback, which already runs with that mutex
  held (`component_master_del()` → unbind). It is now called from
  `fl2000_disconnect()` after `component_master_del()` returns.
- `drm_dev_unplug()` + `drm_atomic_helper_shutdown()` now run on unbind, before
  components are detached (same pattern as in-tree USB display drivers such as
  gm12u320).
- Removed a double `drm_mode_config_cleanup()` (already managed by
  `drmm_mode_config_init()`) and a double `drm_dev_put()` (already managed by
  `devm_drm_dev_alloc()`), both of which caused use-after-free on disconnect.
- Fixed unbind devres pairing so the teardown callback actually runs.

### Fixed system-wide stalls while streaming (interrupts disabled too long)

- `fl2000_stream_compress()` (full-frame pixel conversion) and the resend
  `memcpy()` in `fl2000_stream_work()` ran while holding `list_lock`, which is
  taken with `spin_lock_irq()`. Each is several MB of work per frame, so
  interrupts were disabled for milliseconds at a time, continuously — the AMD
  GPU logged `Fence fallback timer expired` and the whole desktop turned laggy.
  The heavy data operations now run with the buffer owned but the lock
  released; only the list pointer updates stay under the lock.
- Fixed two `spin_unlock()` calls that were paired with `spin_lock_irq()` (in
  the compress and disable paths), which left interrupts disabled on return.
- Enabled the plane's `FB_DAMAGE_CLIPS` property that the update path already
  relies on (silences a DRM warning).

### Switched framebuffers from GEM DMA (CMA) to GEM SHMEM helpers

- The DMA helpers allocate physically contiguous framebuffers
  (`dma_alloc_wc`), and a 1080p buffer (~8.3 MB) exceeds the kernel's maximum
  contiguous allocation on x86 without CMA — every dumb buffer creation failed
  with `Cannot allocate memory`, so no compositor or `modetest` could light up
  the display.
- The FL2000 never DMAs the framebuffer: `fl2000_stream_compress()` reads it
  with the CPU and repacks it into the driver's own URB buffers, so paged shmem
  memory (as used by the in-tree USB display drivers udl, gm12u320, gud) is the
  correct choice; the dirty path now vmaps the framebuffer with
  `drm_gem_fb_vmap()`.

### EDID / DDC fixes

- Restored EDID reading through the IT66121 DDC master (EDID FIFO), now via
  `drm_edid_read_custom()`. The 6.x modernization had replaced it with
  `drm_get_edid()` on the FL2000 I²C bus, which hit the adapter's 1-byte-read
  quirks (`msg too long (addr 0x0050)`), so only fallback modes (1024x768 etc.)
  were ever offered.
- Added a direct-DDC EDID fallback: on Fresco reference designs the monitor's
  DDC lines hang directly off the FL2000 I²C bus, and the vendor driver reads
  EDID at address 0x50 with the FL2000's own dword I²C engine. If the IT66121
  EDID FIFO path fails, the driver retries that way.
- `it66121_wait_ddc_ready()` now actually polls the DDC done flag (the poll
  condition was hardcoded to `true`), tolerates bus contention (`wait bus` /
  `arbitration lose` are transients on a shared bus) and polls sparsely.
- DDC engine access is serialized with a mutex: the interrupt polling work could
  issue a DDC abort in the middle of an ongoing EDID read.
- Restored the HDCP release sequence in the DDC abort path (clear CP_DESIRE +
  HDCP engine reset + host master re-select, as in the in-tree ite-it66121
  driver). The HDCP engine held the DDC bus after reset (status `0x1A`) and
  every EDID read timed out.
- EDID/DDC failures are logged with the failing step and raw DDC status, and
  HPD state changes are logged, so field debugging no longer needs dynamic
  debug flags.
- EDID reads no longer dereference a NULL I²C adapter.
- Interrupt polling work is initialized once at bridge creation, so
  `cancel_delayed_work_sync()` can no longer touch an uninitialized work.

### Build system and tooling

- Replaced deprecated `EXTRA_CFLAGS` with `ccflags-y`.
- Added `scripts/fl2000-field-test.sh` to capture driver state, EDID, a modeset
  test and dmesg into a log file.

## Modernization for kernel 6.x

- Removed deprecated headers (`drm_fbdev_generic.h`, `drm_crtc_helper.h`,
  `drm_ioctl.h`) and added the modern ones (`drm_device.h`, `drm_client.h`,
  `drm_damage_helper.h`).
- `lastclose` → `postclose` in `drm_driver`; `it66121_bridge_attach()` takes
  the encoder parameter; `drm_helper_hpd_irq_event()` →
  `drm_bridge_hpd_notify()`.
- Added `install.sh` with automatic Secure Boot module signing.
- Removed `drm_kms_helper_poll_init/fini` and `drm_fbdev_generic_setup`.
