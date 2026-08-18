# Development notes — hardware map and debugging history

Companion to `CLAUDE.md`. This file records *why* the driver looks the way it
does, so the same dead ends are not explored twice.

## Hardware map

```
USB 3.0 ──▶ FL2000DX ──┬── I²C master (regmap over USB control transfers)
                       │        │
                       │        ├── IT66121 HDMI bridge  @ 0x4C
                       │        └── monitor DDC/EDID     @ 0x50   ← EDID comes from here
                       │
                       ├── bulk EP1 OUT ── pixel stream ──▶ IT66121 ──▶ HDMI
                       │
                       ├── interrupt EP3 ── HPD / status events
                       │
                       └── mass storage function (virtual CD with Windows drivers)
```

The dongle additionally contains an unrelated **USB2 hub + C-Media audio chip**
that enumerate as their own USB devices.

Two things about this topology are counter-intuitive and cost a lot of time:

1. **The monitor's DDC lines hang off the FL2000 I²C bus (address 0x50), not off
   the IT66121's DDC master.** The IT66121 EDID FIFO path — which the in-tree
   `ite-it66121` driver uses, and which the original klogg driver implemented —
   never completes on this board. The vendor (Fresco) driver reads EDID at 0x50
   with the FL2000's own dword I²C engine, and that is what works here.
   `it66121_get_edid_block_direct()` implements it.

2. **The virtual CD-ROM function actively breaks the display.** `udisks` probes
   it, the storage function stops responding once the display driver resets the
   chip, and 30 s later the SCSI error handler issues `usb_reset_device()` on the
   *whole* device, tearing the display down. The `usb-storage` quirk
   (`1d5c:2000:i`) is not optional — see the README troubleshooting section, and
   note that `usb_storage` loads from the initramfs, so `mkinitcpio -P` is
   required after creating the modprobe.d file.

## Decoding the driver's DDC messages

`it66121_wait_ddc_ready()` logs the raw `IT66121_DDC_STATUS` (0x16) register:

| Bit | Mask | Meaning |
|-----|------|---------|
| 7 | 0x80 | TX done — the only reliable success signal |
| 6 | 0x40 | Engine active (transfer in progress) |
| 5 | 0x20 | NOACK — the target did not acknowledge |
| 4 | 0x10 | Waiting for bus |
| 3 | 0x08 | Arbitration lost |

Values seen in the field:

- `0x1A` (wait bus + arbitration lose, idle) — the DDC master cannot get the
  bus. Originally caused by the HDCP engine holding it after chip reset; fixed
  by restoring the ITE release sequence in `it66121_abort_ddc_ops()`.
- `0x4A` (active + arbitration lose) — the engine is running but keeps losing
  arbitration. On this board the FL2000 I²C master and the IT66121 DDC master
  share the physical bus, so **arbitration loss is a normal transient** caused
  partly by our own status polling. Do not treat error bits as fatal; wait for
  `TX_DONE` or the timeout, and poll sparsely.

`DDC not done (-110)` on the FIFO path followed by `EDID read ok` is the
**expected** sequence on this hardware: the FIFO attempt fails, the direct path
succeeds.

## Bug history (symptom → root cause)

Each of these was a real failure observed on hardware, in the order they were
found. All are fixed.

| Symptom | Root cause |
|---|---|
| Hard kernel hang on disconnect | `it66121_destroy()` → `component_del()` called from the master unbind callback, which already holds the global component mutex → self-deadlock |
| Display torn down ~30 s after every plug | SCSI timeout on the virtual CD → `usb_reset_device()` on the whole dongle |
| Driver never re-binds after a USB reset | Probe bailed out with `-ENODEV` because the bridge had been destroyed on disconnect while `devs` survived |
| `modprobe` appears to freeze the terminal | Probe runs synchronously in modprobe context while the device is stuck in the reset cycle; not a driver hang. Load the module with the adapter unplugged, then plug it (probe runs in a udev worker) |
| Only fallback modes (1024x768…), EDID empty | `drm_get_edid()` on the FL2000 I²C bus hit the adapter's 1-byte-read quirks (`msg too long (addr 0x0050)`). The 6.x modernization had replaced the working DDC-FIFO reader with it |
| EDID reads failing silently | No error logging anywhere in the DDC path; added logging first, then fixed the actual failures |
| `DDC not ready`, status `0x1A` | HDCP engine holding the DDC bus after chip reset; the original driver had deleted the ITE release sequence as "HDCP is not supported" |
| `DDC ... 0x4A`, EDID still failing | Fail-fast on error bits aborted healthy transfers on a shared, contended bus |
| Kernel Oops in `component_bind_all()` on rebind | Destroying/re-creating the component per bind cycle leaves dangling pointers in the aggregate match data |
| `failed to create dumb buffer: Cannot allocate memory` | GEM DMA (CMA) helpers require ~8.3 MB physically contiguous for 1080p; impossible on x86 without CMA. Switched to GEM SHMEM |
| Desktop-wide lag, amdgpu `Fence fallback timer expired` | Multi-MB `memcpy`/pixel conversion executed while holding `list_lock`, which disables interrupts. The resend copy runs continuously even on a static desktop |
| Machine dies on unplug, nothing in the journal | `fl2000_stream_data_completion()` used `spin_lock_irq()`/`spin_unlock_irq()`. A URB completion runs inside the HCD's own `local_irq_save()` section, so the unlock re-enabled interrupts and let the xHCI ISR re-enter mid-giveback. Fixed with `spin_lock_irqsave()`. A hard lockup like this leaves **no** log: the journal simply stops at the last line written before the unplug |
| (Same unplug, second latent hang) | `fl2000_stream_work()` is an endless loop sleeping in `down_interruptible(&work_sem)`; only a URB completion posts that semaphore. Once the last URB is reaped nothing wakes it, so `drain_workqueue()` in `fl2000_stream_disable()` waits forever. Fixed by posting the semaphore in `disable()` and re-checking `enabled` after the `down()` |
| External display slow/choppy while the rest of the system is fine | Two independent causes, both in bandwidth accounting and buffer supply — see "Bandwidth budget" below |
| Monitor blanks/flickers, cursor appears late or not at all, `flip_done timed out` | vblank was signalled from the URB completion handler, so the CRTC's refresh followed the USB transfer rate instead of the mode. See "Where vblank comes from" below |
| 122 s hung task on `usb_hub_wq` after unplug (machine survives) | Same root cause: `drm_atomic_helper_shutdown()` waited for a vblank that could not arrive once the device was gone, and it did so while `component_master_del()` held the **global component mutex** — blocking the USB hub's own `component_del()` |

## Bandwidth budget (why RGB565, not RGB888)

`fl2000_get_bytes_pix()` decides bytes per pixel by dividing the link budget by
the pixel clock. Two bugs made that decision meaningless:

1. **Unit mismatch.** `drm_display_mode.clock` is in **kHz**, but the function
   compared it against a budget in **bytes per second** — overstating the
   budget by 1000x, so the answer was always "plenty, use 3 bytes".
2. **Inverted percentage.** `FL2000_BULK_BW_PERCENT` is documented as the share
   of the link a bulk stream can use, but the macros computed
   `rate * 100 / PERCENT`, i.e. *divided* by 0.8 instead of multiplying.

The two errors both pushed the same way, so 1080p60 always selected RGB888:
148.3 MHz x 3 B = **445 MB/s**, which USB 3.0 Gen 1 cannot carry (500 MB/s is
the raw 8b/10b line rate; real bulk throughput is well under 400 MB/s). The
stream could never keep up, and that is what "the monitor works but is slow"
looks like.

With the units fixed and the share set to a realistic 60% (375 MB/s), 1080p60
selects **RGB565**: 148.3 MHz x 2 B = 297 MB/s, comfortably inside the link.
The FL2000 supports this natively (`pxclk.vga565_mode`) and the converter
(`fl2000_xrgb888_to_rgb565_line`) was already there.

If a future test shows the link sustaining more, raise `FL2000_BULK_BW_PERCENT`
— but note the failure mode is not graceful degradation: overcommitting the
link does not lower the frame rate cleanly, it just makes the display lag.

## Where vblank comes from

The FL2000 has **no vblank interrupt**. It is fed by bulk URBs and has no back
channel that reports "a frame was scanned out". The driver originally called
`drm_crtc_handle_vblank()` from `fl2000_stream_data_completion()`, which is
wrong in two separate ways:

1. It ties the CRTC's refresh to the **USB transfer rate**. The compositor
   paces itself to whatever the link delivers rather than to the mode's 60 Hz,
   so damage arrives late and unevenly — the cursor lags or never shows up on
   the external screen.
2. It stops the instant the device stops completing URBs. On unplug that left
   `drm_atomic_helper_shutdown()` waiting for a vblank that could never come:
   `vblank wait timed out`, then two 10 s `flip_done timed out`. All of it
   **while holding the global component mutex**, which blocked the USB hub's
   own `component_del()` and produced a 122 s hung task on `usb_hub_wq`.

It is now a free-running `hrtimer` at the mode's real refresh rate
(`htotal * vtotal / clock`, so blanking is included), started in
`fl2000_display_enable()` and cancelled in `fl2000_display_disable()` before
the stream is torn down. The compositor gets an honest 60 Hz clock and teardown
never waits on hardware that is already gone.

**Teardown order matters:** `drm_crtc_vblank_off()` first (releases waiters),
then `hrtimer_cancel()`, then `fl2000_stream_disable()`. Stopping the clock
before releasing the waiters reintroduces the stall.

## The semaphore is the pipeline depth

`stream->work_sem` counts how many URBs `fl2000_stream_work()` is allowed to
have in flight. `fl2000_stream_enable()` posts `FL2000_SB_MIN` tokens and
**only URB completions replenish it**. Therefore:

> Any path that consumes a token without submitting a URB shrinks the pipeline
> by one permanently. Once it reaches zero, no completion can ever arrive, so
> no token is ever posted again — the stream dies silently, the monitor loses
> its feed and starts to blank and flicker.

A "reserve one free buffer for new frames" heuristic was tried here and had
exactly that failure mode; it was reverted. The right way to stop
`fl2000_stream_compress()` dropping frames is a bigger buffer pool
(`FL2000_SB_NUM`), not a path that declines to submit.

## Rejected theories

- *"Kernel 7.x broke the DRM API broadly."* It did not. Almost everything the
  driver uses still exists in 7.1 (`drm_simple_display_pipe`, legacy bridge
  callbacks, `drm_get_edid`, `create_workqueue`, `REGCACHE_RBTREE`). The only
  mandatory change was bridge refcounting.
- *"The hardware or the monitor is faulty."* The same adapter and monitor work
  under Windows; every failure was driver-side.
- *"The EDID FIFO path just needs better timing."* It never completes on this
  board regardless of timing; the wiring is different (see Hardware map).

## Verifying kernel APIs

`git.kernel.org` blocks automated fetches (Anubis). Use the GitHub mirror:

```
https://raw.githubusercontent.com/torvalds/linux/v7.1/<path>
```

Download headers locally and grep them rather than trusting search results or
recollection — several of the fixes above came from reading
`drivers/base/component.c` and `drivers/gpu/drm/drm_bridge.c` directly.
