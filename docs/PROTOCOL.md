# MacroSilicon MS9133 protocol notes

Reverse-engineered from USBPcap captures of the Windows 11 driver
(cold plug → desktop, unplug, solid colors, video playback) against a
`345f:9133` USB 3.0 → HDMI adapter, plus register probing on Linux.
Everything below is confirmed working in ms9133d unless marked otherwise.

## Device layout

- USB ID `345f:9133`, links at SuperSpeed (5 Gbps)
- Interface 3: **bulk OUT endpoint 0x04** — framebuffer stream
  (also the interface the control transfers are directed at)
- ISO endpoint 0x03: HDMI audio, 48 kHz / 16-bit / stereo PCM
  (decoded from captures; not implemented in ms9133d)
- Interrupt endpoint 0x81: never used by the Windows driver

## Register access (control transfers)

HID class-report framing, `wValue 0x0300`, `wIndex 0`:

- **Read** (16-bit address): `SET_REPORT` with
  `[0xb5, addr_hi, addr_lo, 0...]` (8 bytes), then `GET_REPORT` (8 bytes);
  the value is byte `[3]` of the response.
- **Write** (8-bit address, up to 6 data bytes): `SET_REPORT` with
  `[0xa6, addr, d0..d5]` (8 bytes).

## Register map (as far as known)

| reg | dir | meaning |
| --- | --- | --- |
| `0x01` | W | resolution: `w_be16, h_be16, pixfmt_be16` (`0x2200` = UYVY, `0x1100` = RGB untested) |
| `0x02` | W | mode select: `mode_be16, w_be16, h_be16` (mode numbers below) |
| `0x03` | W | `03` — part of init/modeset liturgy (function unknown) |
| `0x04` | W | input/stream enable: `00` off, `01` on |
| `0x05` | W | display engine enable: `00` off, `01` on — **order-sensitive, see lock dance** |
| `0x07` | W | power: `01 02` on (no off write ever seen; teardown uses 05/04) |
| `0x30`,`0x31` | R | status (values `0x02`/`0x05` observed; read at cold plug) |
| `0x32` | R | **sink detect**: 1 = monitor attached; polled during init and every ~18 frames while streaming |
| `0xfb07` | R | **display engine lock status**: `0x02` = HDMI up and locked |
| `0xc000..0xc0ff` | R | EDID of the attached monitor (byte per read; Windows reads every 4th address, so reads may return 4 bytes) |
| `0xff00`, `0xc424`, `0xc650`, `0xc30f`, `0x5aa5`, `0xc008`, `0xc009` | R | cold-plug enum reads (`ff00`=0xa7 looks like a chip/rev ID; `0x5aa5` smells like a magic knock). Possibly side-effectful — Windows always issues them first |

## Cold-plug initialization (order matters!)

The device is **stateful across the USB session**: skip parts of this on a
truly cold device and you get either no lock at all, or — worse — a *fake*
lock (`fb07 == 0x02` with no TMDS signal, bulk FIFO jamming after ~60 KB).
Byte-for-byte from the capture:

```txt
READ  ff00 c424 c650 c30f 5aa5 31 30 32      # enum reads
READ  c008 c009
WRITE 07 <= 01 02                            # power on
WRITE 03 <= 03
WRITE 05 <= 00
READ  fb07                                   # (reads 0x00 here)
READ  32   ...poll until == 1                # wait for monitor handshake
READ  c000..c0ff                             # EDID
```

## Modeset + the lock dance

```txt
WRITE 07 <= 01 02                            # power on (again)
READ  32, fb07
WRITE 05 <= 00
WRITE 04 <= 00
WRITE 01 <= w_be16 h_be16 22 00              # 1920x1080 UYVY: 07 80 04 38 22 00
WRITE 02 <= mode_be16 w_be16 h_be16          # 1080p60:        81 00 07 80 04 38
WRITE 04 <= 01
[send one FULL frame on bulk 0x04]           # frame FIRST...
WRITE 05 <= 01                               # ...THEN enable the engine
READ  fb07  -> 0x02                          # locked
READ  32 x3                                  # settle reads (skipping these
                                             #  drops the fresh lock)
```

**The single most important finding:** `0x05 <= 01` must be written *after*
the first bulk frame is in the device. Writing it before any frame exists
leaves `fb07` at `0x00` and the panel dark. The lock also races the sink
handshake, so ms9133d retries the whole `[frame, 05<=01, poll fb07]`
sequence (re-running the modeset between attempts) up to 8 times; 0–2
retries is normal.

## Frame format (bulk EP 0x04)

```txt
header (8B):  ff 00 | x/16 | y_be16 | w/16 | h_be16
body:         UYVY 4:2:2, 2 bytes/pixel, w*2 bytes per row, h rows
terminator:   ff c0 00 00 00 00 00 00
```

- x and width are in **multiples of 16 pixels**; y/height are free.
- Partial updates are first-class: Windows streams damage-rect partial
  frames during normal desktop use, full frames otherwise. A full 1080p
  frame is 4,147,216 bytes.
- UYVY byte order per 2-pixel pair: `U Y0 V Y1` (BT.601, chroma averaged
  over the pair — odd-x rects split chroma and shift colors, so align
  damage to even x).

## Steady state

- The device **blanks without a continuous feed** (a few seconds of
  nothing → no signal); the Windows driver streams ~30 fps even for a
  static desktop. ms9133d sends damage partials when dirty and full-frame
  keep-alives when idle, at 60 fps by default. 60 fps full frames
  (~250 MB/s) is fine on a SuperSpeed link.
- Windows reads reg `0x32` about every 18 frames while streaming; ms9133d
  mirrors that.
- **Stall behavior:** occasionally the bulk FIFO stops draining mid-frame
  (accepts ~60 KB then NAKs forever). Recovery: cancel/clear-halt the
  endpoint and re-run the lock dance. The engine usually reports
  `fb07 == 0x00` at that point.

## Teardown (unplug capture)

```txt
WRITE 05 <= 00
WRITE 04 <= 00
```

Never `0x07 <= 00`. Wrong teardown leaves the device wedged so that the
next session's modeset silently fails (the "only the first plug works"
syndrome).

## Mode numbers (reg 0x02)

Confirmed by capture: `0x8100` = 1920×1080@60. Inherited from the ms912x
driver's table for the related `534d:6021` device (spot-checked working):

| mode | resolution | | mode | resolution |
| --- | --- | --- | --- | --- |
| `0x8100` | 1920×1080@60 | | `0x5b00` | 1280×960@60 |
| `0x7800` | 1680×1050@60 | | `0x5700` | 1280×800@60 |
| `0x7300` | 1600×1200@60 | | `0x5400` | 1280×768@60 |
| `0x6b00` | 1440×900@60 | | `0x4f00` | 1280×720@60 |
| `0x6700` | 1400×1050@60 | | `0x4c00` | 1152×864@60 |
| `0x6600` | 1366×768@60 | | `0x4700` | 1024×768@60 |
| `0x6400` | 1360×768@60 | | `0x4200` | 800×600@60 |
| `0x6000` | 1280×1024@60 | | `0x4000` | 640×480@60 |
| | | | `0x1100` | 720×576@60 |
| | | | `0x0200` | 720×480@60 |
