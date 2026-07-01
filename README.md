# ms9133d

Userspace Linux display driver for **MacroSilicon MS9133** USB 3.0 → HDMI
adapters (USB ID `345f:9133`). Gives you a working external monitor at
**1920×1080@60** (and lower modes) on **any Wayland compositor** —
Hyprland, GNOME/mutter, KDE/KWin, sway — with a mouse cursor, at 60 fps.

The protocol was reverse-engineered from USB captures of the Windows
driver; see [docs/PROTOCOL.md](docs/PROTOCOL.md).

## How it works

The obvious approach — a kernel DRM/KMS driver — dead-ends on modern
compositors: the adapter is a dumb scanout device with **no GPU/render
node**, and Hyprland (Aquamarine) and KWin refuse to drive outputs they
cannot GPU-blit to (`No renderer attached to backend when required for
blitting`). Only mutter has a CPU-copy fallback.

So ms9133d does what DisplayLink does instead:

```txt
compositor  ──renders──►  evdi virtual GPU (shows as DVI-I-1, real monitor EDID)
                              │ grab XRGB + damage rects
                              ▼
                          ms9133d ── XRGB→UYVY (damage only) ──►  persistent frame
                              │
                              └── libusb bulk ──►  MS9133 ──►  HDMI monitor
```

The compositor sees a normal render-capable output and composites to it
(cursor included — the evdi kernel module blends it into grabbed frames).
The daemon converts damaged regions to the device's UYVY format and streams
frames over USB: damage-rect partial frames in steady state (as the Windows
driver does), full frames as idle keep-alive, from a dedicated sender
thread so USB transfer overlaps grab+convert. Full-screen 1080p60 fits
comfortably in USB 3.0 bandwidth (~250 MB/s of ~400 practical).

## Requirements

- The adapter (`lsusb | grep 345f:9133`), plugged into a **USB 3** port
- Kernel headers, gcc/make, `libusb-1.0-0-dev` (Debian/Ubuntu name)
- [evdi](https://github.com/DisplayLink/evdi) — vendored as a submodule
- A Wayland session (any compositor)

## Install

```sh
git clone --recursive https://github.com/EmilPopovic/ms9133d
cd ms9133d

# 1. evdi kernel module via DKMS (rebuilds itself on kernel updates;
#    on Secure Boot systems DKMS signs with your enrolled MOK automatically)
sudo apt install dkms libusb-1.0-0-dev
sudo make -C evdi/module install_dkms
sudo modprobe evdi initial_device_count=1

# 2. system config: udev rule (unprivileged device access) + module autoload
sudo make install-system

# 3. the daemon: builds the evdi userspace library + ms9133d, installs to
#    ~/.local/bin and a systemd user unit
make
make install
systemctl --user enable --now ms9133d
```

Plug the adapter in (monitor attached) and the display should light up
within a few seconds. The service retries every 3 s while the adapter is
absent, so it doubles as plug-and-play.

### Secure Boot

The only kernel-mode piece is evdi. If DKMS is set up for module signing
(on Ubuntu: `shim-signed` + an enrolled MOK — the standard flow any DKMS
package triggers), everything works with Secure Boot enabled. `sudo dkms
status` should list evdi as installed; `modprobe evdi` failing with "Key
was rejected by service" means the module is unsigned — enroll a MOK
(`sudo update-secureboot-policy --enroll-key` or see your distro docs).

### After a kernel update

Nothing manual: DKMS rebuilds and re-signs evdi for the new kernel at
update time, and the daemon itself is pure userspace. If you skipped DKMS
and built evdi manually, you must rebuild/re-sign/reinstall
`evdi/module` per kernel — use DKMS, really.

### Updating ms9133d

```sh
git pull --recurse-submodules
make clean && make && make install
systemctl --user restart ms9133d
```

## Usage

The service runs `ms9133d` with defaults (60 fps, EDID read from the
monitor through the adapter). Run it by hand for diagnostics:

```txt
ms9133d [--fps N] [--edid FILE] [--hello N]
```

- Stage timings print to stderr every 5 s
  (`stats: 59.8 sends/s (avg 3.1 ms), ...`) — via journald:
  `journalctl --user -fu ms9133d`
- `--edid FILE` overrides the EDID passed to the compositor
- `--hello N` is a no-USB diagnostic: dumps N grabbed compositor frames
  as PPM files (proves the evdi side alone)

### Compositor notes

The output appears as **DVI-I-1** (evdi connector) with your monitor's
real EDID. Treat it like any other output. Hyprland example:

```txt
monitor = DVI-I-1, 1920x1080@60, auto-right, 1
workspace = 6, monitor:DVI-I-1, default:true, persistent:true
```

Wallpaper daemons that only apply to outputs present at startup (e.g.
swww) miss hotplugged evdi outputs; re-apply on Hyprland's
`monitoradded` event — see
[dist/wallpaper-on-monitor-add.sh](dist/wallpaper-on-monitor-add.sh)
for a ready-made listener (run it from an `exec-once`).

## Troubleshooting

- **Black screen, `display did NOT lock (fb07 != 0x02)` repeating** — the
  device is in a wedged state from an earlier crash/kill: unplug and
  replug the adapter. The daemon's cold-plug init (see PROTOCOL.md) needs
  to run on a fresh device; systemd will do everything automatically after
  a replug.
- **`stall on frame N ... re-kicking display`** — occasional stalls are a
  quirk of the device's frame FIFO; the daemon recovers by re-running the
  lock sequence (a brief flash). Constant stalls: check the USB port is
  actually USB 3 (`lsusb -t`, the device must link at 5000M).
- **`MS9133 not found or not accessible`** — udev rule not applied (`sudo
  make install-system`, then replug) or another driver claimed the device
  (an old `ms912x` kernel module — unload/blacklist it).
- **`no available evdi device`** — `sudo modprobe evdi
  initial_device_count=1`; permanent config comes from
  `make install-system`.
- **`evdi_open failed`** — your user can't open `/dev/dri/cardN`: you need
  to be logged in at the seat (logind grants an ACL) or in the `video`
  group.
- **Monitor shows the desktop but a mode other than 1080p60 fails** — only
  modes in the device's table work (see PROTOCOL.md §modes); the daemon
  logs `no MS9133 mode for WxH@Hz` for unsupported ones.

## Credits

- Protocol groundwork: the [ms912x](https://github.com/rhgndf/ms912x)
  kernel driver by rhgndf (for the related USB2 `534d:6021` device), whose
  register access framing and UYVY conversion this project builds on.
- [DisplayLink evdi](https://github.com/DisplayLink/evdi) — the virtual
  display interface that makes the userspace architecture possible.

## License

GPL-2.0 (see [LICENSE](LICENSE)).
