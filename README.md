<div align="center">

# 🖥️ FL2000 DRM — USB to HDMI and VGA on modern Linux

**Bring cheap Fresco Logic FL2000 USB 3.0 → HDMI/VGA adapters back to life on Linux kernel 7.x.**

A native DRM/KMS driver: your compositor sees a real display, with EDID, atomic modesetting and hot-plug — no DisplayLink, no proprietary blobs.

![Kernel](https://img.shields.io/badge/kernel-7.1%2B-2ea043?logo=linux&logoColor=white)
[![License: GPL v2](https://img.shields.io/badge/license-GPL%20v2-blue)](LICENSE)
![Chipset](https://img.shields.io/badge/chipset-FL2000DX%20%2B%20IT66121-orange)
![USB ID](https://img.shields.io/badge/USB-1d5c%3A2000-555)
![Status](https://img.shields.io/badge/status-working%20%C2%B7%201080p60-2ea043)
[![Stars](https://img.shields.io/github/stars/FaureGalliard/fl2000-drm?style=flat)](https://github.com/FaureGalliard/fl2000-drm/stargazers)

**[🚀 Quick start](#-quick-start)** · [Hardware](#-supported-hardware) · [Troubleshooting](#-troubleshooting) · [Changelog](CHANGELOG.md) · [Development notes](docs/DEVELOPMENT.md)

</div>

---

## ✨ Why this driver

Fresco Logic never shipped a mainline driver for the FL2000, and the community
drivers stopped building years ago. This fork ports
[klogg/fl2000_drm](https://github.com/klogg/fl2000_drm) to current kernels and
fixes the bugs that kept it from ever lighting up a monitor:

- **🐧 Builds on kernel 7.1 and newer** — written against the current DRM API,
  with no version guards: the build translates the few names older 7.x kernels
  spell differently, and bundles the DRM helpers distribution kernels leave out.
- **📺 HDMI and VGA** — the HDMI output through the IT66121, and the analog VGA
  output of adapters that have both connectors.
- **🖼️ Real DRM/KMS device** — atomic modesetting, damage clips and hot-plug
  detection. GNOME, KDE and any Wayland/X11 compositor treat it like a normal
  output.
- **📺 Reads your monitor's EDID** — native resolution instead of 1024x768
  fallback modes.
- **🔌 Survives unplug, USB resets and suspend** — fixed the deadlocks,
  use-after-frees and Oopses that took the whole kernel down on disconnect;
  the picture comes back by itself after a suspend, and a USB reset rebinds
  the driver cleanly.
- **🚀 Zero-copy with GNOME** — it takes the framebuffers the compositor renders
  on the GPU, including the 10-bit formats Mutter uses, and reads them at
  ~8 ms per 1080p frame.
- **⚡ Doesn't freeze your desktop** — pixel conversion no longer runs with
  interrupts disabled, so the rest of the system stays smooth while streaming.
- **🔐 Secure Boot ready** — `install.sh` signs the module with a MOK key.

> **Status:** works end-to-end on real hardware — GNOME on Wayland renders the
> desktop at **1920x1080@60** on HDMI and at the native 1366x768 of an old VGA
> monitor. Open work is tracked in [Known limitations](#-known-limitations).
>
> **Upstream:** the driver is being submitted to the mainline kernel (v3 on
> [dri-devel](https://lore.kernel.org/dri-devel/?q=fl2000), December 2026), and
> `main` builds exactly the driver under review. The only addition is
> `compat/patches/`, applied at build time: it brings back the 10-bit formats
> the maintainers asked to drop, as without them Mutter 51.1 leaks GPU memory
> until its fix is released.

---

## 🔧 Supported hardware

| Adapter | Chipset | USB ID | Status |
|---|---|---|---|
| Generic USB 3.0 → HDMI dongles (e.g. UGREEN) | Fresco Logic FL2000DX + ITE IT66121FN | `1d5c:2000` | ✅ 1920x1080@60 tested |
| Dongles with HDMI **and** VGA connectors (e.g. UGREEN) | same | `1d5c:2000` | ✅ VGA up to 1366x768 tested |
| VGA-only dongles (no IT66121) | FL2000DX | `1d5c:2000` | ❔ untested (see below) |

Check whether yours is one of them:

```bash
lsusb -d 1d5c:2000
```

Tested on Arch Linux, kernels 7.1.x to 7.3.x, HP Pavilion 15 (amdgpu), LG 22MP55
monitor on HDMI and LG 19EN43 on VGA.
Other boards with the same chips should work — reports are welcome in
[Issues](https://github.com/FaureGalliard/fl2000-drm/issues).

---

## 🚀 Quick start

### 1. Install build dependencies

```bash
sudo pacman -S --needed base-devel linux-headers          # Arch
```

```bash
sudo apt install build-essential linux-headers-$(uname -r) # Debian / Ubuntu
```

### 2. Build and install

```bash
git clone https://github.com/FaureGalliard/fl2000-drm.git && cd fl2000-drm && sudo ./install.sh
```

`install.sh` compiles the module, signs it if Secure Boot is enabled, installs
it to `/lib/modules/$(uname -r)/extra/` and loads it. On a kernel series it has
no bundled DRM helpers for yet, the first build downloads them from the stable
kernel tree, so it needs internet access once (see `compat/README`).

Out-of-tree modules belong to one kernel version: after a kernel update, run
`sudo ./install.sh` again.

<details>
<summary>Manual install</summary>

```bash
make clean && make
sudo cp fl2000.ko /lib/modules/$(uname -r)/extra/ && sudo depmod -a
sudo modprobe fl2000
```

The IT66121 bridge driver is built **into** `fl2000.ko` — there is no separate
`it66121.ko`. The module needs `cec` and `drm_display_helper`, which every
distribution kernel ships.

</details>

### 3. Stop the virtual CD-ROM from resetting the adapter (required)

These dongles also expose a fake CD drive with Windows drivers. Left alone, it
times out and the kernel resets the whole device ~30 s after plugging in.

```bash
echo 'options usb-storage quirks=1d5c:2000:i' | sudo tee /etc/modprobe.d/fl2000-storage.conf
```

```bash
sudo mkinitcpio -P    # Arch; on Debian/Ubuntu: sudo update-initramfs -u
```

### 4. Reboot with the adapter connected and the monitor on

```bash
dmesg | grep -i -e fl2000 -e it66121
```

```bash
cat /sys/class/drm/card*-HDMI-*/status /sys/class/drm/card*-VGA-*/status
```

You should see `[drm] Initialized fl2000` in `dmesg` and `connected` for the
connector the monitor is on. The driver is quiet when things work; for every
step of the probe, load it with `options fl2000 dyndbg=+p` in
`/etc/modprobe.d/fl2000-debug.conf`. Your desktop's display settings will now
list the new monitor.

---

## 🧩 How it works

```
USB 3.0 ──▶ FL2000DX ──┬── I²C (over USB control transfers)
                       │        ├── IT66121 HDMI bridge  @ 0x4C
                       │        └── monitor DDC / EDID   @ 0x50
                       ├── bulk EP1 OUT ── pixel stream ──┬─▶ IT66121 ──▶ HDMI
                       │                                  └─▶ DAC ──────▶ VGA
                       ├── interrupt EP3 ── hot-plug / status events
                       └── mass storage (virtual CD — ignored via quirk)
```

```
compositor → DRM/KMS (fl2000_drm.c) → pixel repack (fl2000_streaming.c) → USB bulk URBs → FL2000 → IT66121 → monitor
```

The sources live in `drivers/gpu/drm/fl2000/`, exactly as in the kernel tree;
the top-level `Makefile` only builds them out of tree (with `compat/` for older
7.x kernels).

```
fl2000.h                 shared definitions
fl2000_drv.c             USB probe / disconnect, suspend, resume and resets
fl2000_drm.c             DRM device, planes, CRTC, HDMI encoder, modesetting
fl2000_vga.c             analog VGA output: DAC encoder and connector
fl2000_streaming.c       framebuffer → shadow frame → USB pixel stream
fl2000_i2c.c             I²C adapter over USB control transfers
fl2000_interrupt.c       interrupt endpoint, hot-plug events
fl2000_registers.[ch]    FL2000 register map (regmap)
fl2000_it66121.[ch]      IT66121 HDMI bridge
compat/                  out-of-tree build: older 7.x kernels, DRM helpers,
                         and patches/ (the 10-bit formats for Mutter)
scripts/hw-test/         field tests on the adapter
scripts/dev/             register tool, framebuffer dump, frame layout test
scripts/upstream/        generates the kernel patch series
scripts/vm-test/         tests against an emulated FL2000 in a VM
docs/                    development notes; docs/logs/ has the field test logs
```

The full hardware map, the meaning of every DDC status code and the history of
each bug are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

---

## 🩺 Troubleshooting

<details>
<summary><b>The adapter disconnects ~30 seconds after plugging in</b></summary>

That is the virtual CD-ROM: the storage function stops responding once the
display driver initializes the chip, the SCSI layer times out and resets the
whole USB device. Apply the `usb-storage` quirk from
[step 3](#3-stop-the-virtual-cd-rom-from-resetting-the-adapter-required). To
apply it immediately without rebooting:

```bash
echo '1d5c:2000:i' | sudo tee /sys/module/usb_storage/parameters/quirks
```

The virtual CD only contains Windows/Mac drivers, so nothing is lost.

</details>

<details>
<summary><b>The usb-storage quirk is empty after reboot</b></summary>

`usb_storage` loads from the initramfs, which bundles its own copy of
`/etc/modprobe.d`. Regenerate it after creating `fl2000-storage.conf`:

```bash
sudo mkinitcpio -P
```

</details>

<details>
<summary><b>Nothing happens after unplugging and replugging</b></summary>

Leave the adapter unplugged ~10 s before replugging, and check that it is back:

```bash
lsusb -d 1d5c:2000
```

The driver comes back by itself after a replug (the colour bars of the field
test show on the monitor), but GNOME may not show the output again: with
Mutter 51.1 that depends on whether the adapter gets a new DRM node. Logging out
and in brings it back. Booting with the adapter already connected is the most
reliable path.

</details>

<details>
<summary><b>Only 1024x768 or no modes at all</b></summary>

The driver could not read the monitor's EDID. Check the log:

```bash
dmesg | grep -i -e edid -e ddc
```

`EDID read failed, using fallback modes` means the monitor did not answer on
the DDC bus. For the details, load the module with `dyndbg=+p` (see
[step 4](#4-reboot-with-the-adapter-connected-and-the-monitor-on)) and see
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

</details>

<details>
<summary><b>The monitor stays black</b></summary>

Check first that the monitor is on the right input: some monitors leave the
HDMI input while the signal is gone for a few seconds (the module reloading, the
display manager stopping) and do not come back by themselves. Their input
button brings the picture back.

</details>

<details>
<summary><b>Collecting a full report</b></summary>

Run the field test from a TTY (Ctrl+Alt+F3) and attach the log to an issue:

```bash
sudo bash scripts/hw-test/fl2000-field-test.sh
```

It captures module/USB/DRM state, connectors, modes, EDID, a modeset color-bar
test and `dmesg` into `docs/logs/YYYY-MM-DD_field-test-HH_MM.log`.

</details>

---

## 🚧 Known limitations

- Video only — HDMI audio is not implemented.
- One monitor at a time: the chip has a single monitor sense input, so a VGA
  monitor is not seen while one is on HDMI.
- VGA-only adapters (without an IT66121) are untested: no such dongle has been
  available. For now the driver does not bind when it finds no IT66121; the VGA
  output itself does not need it, so support is likely a small change.
  Reports are welcome.
- After a hot replug or a USB reset, GNOME may need a new login to show the
  output again (see [Troubleshooting](#-troubleshooting)).
- No hardware cursor plane: the compositor draws the pointer into the frame.
- Multiple adapters at once are untested.

---

## 🤝 Contributing

Bug reports with a field test log are the most useful contribution — every fix
in this driver came from a real log. Read [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)
before changing anything around locking, device lifetime or EDID; those
areas have caused real crashes. Much of it can be tested without the adapter:
see `scripts/vm-test/README`. Commits follow the
[Conventional Commits](https://www.conventionalcommits.org/) style.

---

## 📄 License

[GPL v2](LICENSE), like the Linux kernel.

## 👏 Credits

- **Artem Mygaiev** ([klogg/fl2000_drm](https://github.com/klogg/fl2000_drm)) — original DRM driver and maintainer
- **Marcus Comstedt** (@zeldin) and **Marcel Waldvogel** (@MarcelWaldvogel) — driver improvements
- **Samuel** ([Samuv5/fl2000_drm](https://github.com/Samuv5/fl2000_drm)) — modernization for kernel 6.x
- **Angel Gabriel Crispin Valdivia** ([@FaureGalliard](https://github.com/FaureGalliard)) — port to kernel 7.x and hardware bring-up
