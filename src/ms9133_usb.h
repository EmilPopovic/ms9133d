/* SPDX-License-Identifier: GPL-2.0
 *
 * ms9133_usb.h - USB device layer for the MacroSilicon MS9133 (345f:9133).
 *
 * Userspace port of the proven protocol from the ms912x kernel driver and the
 * re_notes/ms9133/ms9133.py harness: HID-report control transfers for register
 * access, bulk EP 0x04 for UYVY frames, and the capture-derived modeset/lock
 * sequences (0x05<=01 only AFTER the first frame, poll 0xfb07 for 0x02).
 *
 * Public header is libusb-free on purpose; the handle is opaque.
 */
#ifndef MS9133_USB_H
#define MS9133_USB_H

#include <stddef.h>
#include <stdint.h>

struct ms9133;

#define MS9133_EDID_LEN 256

/* Return code: the device left the bus (unplug) - not recoverable. */
#define MS9133_EGONE (-1000)

/* Frame framing (bulk EP 0x04). Body is UYVY, 2 bytes/pixel. */
#define MS9133_FRAME_HEADER_LEN 8
#define MS9133_FRAME_TERM_LEN 8
#define MS9133_FRAME_LEN(w, h) \
	(MS9133_FRAME_HEADER_LEN + (size_t)(w) * 2 * (h) + MS9133_FRAME_TERM_LEN)

/* Open the first 345f:9133 on the bus, detach kernel drivers, claim the bulk
 * interface. Returns NULL (with a message on stderr) on failure.
 */
struct ms9133 *ms9133_open(void);
void ms9133_close(struct ms9133 *dev);

/* Register access (control transfers). Both return negative on USB error. */
int ms9133_reg_read(struct ms9133 *dev, uint16_t addr); /* value 0..255 */
int ms9133_reg_write6(struct ms9133 *dev, uint8_t addr, const uint8_t *data,
		      size_t len);

/* 1 = sink connected. Mirrors reg 0x32. */
int ms9133_sink_detect(struct ms9133 *dev);

/* Read the attached monitor's EDID through the device (regs 0xc000+). */
int ms9133_read_edid(struct ms9133 *dev, uint8_t edid[MS9133_EDID_LEN]);

/* Look up the device mode number for w x h @ hz; negative if unsupported. */
int ms9133_mode_number(int width, int height, int hz);

/* Capture-exact cold-plug init: enum reads, power-on preamble, then poll
 * sink detect until the monitor handshake completes. Run once after open,
 * BEFORE reading the EDID or modesetting. Returns -1 if no sink appears.
 */
int ms9133_cold_init(struct ms9133 *dev);

/* Capture-derived modeset. Ends at 0x04<=01: the display engine (0x05) must
 * only be enabled after the first frame - use ms9133_lock_display().
 */
int ms9133_set_resolution(struct ms9133 *dev, int width, int height, int mode);

/* Send @frame, write 0x05<=01, poll 0xfb07 for lock (0x02), retrying the
 * whole modeset up to 8 times. Returns 0 once locked, -1 if never locked.
 */
int ms9133_lock_display(struct ms9133 *dev, const uint8_t *frame, size_t len,
			int width, int height, int mode);

/* Windows teardown order: 0x05<=00 then 0x04<=00. */
int ms9133_power_off(struct ms9133 *dev);

/* Blocking bulk write of one framed UYVY frame. */
int ms9133_bulk_send(struct ms9133 *dev, const uint8_t *buf, size_t len);

/* Fill the 8-byte frame header + return pointer to body; @buf must hold
 * MS9133_FRAME_LEN(w, h). Also writes the terminator after the body.
 */
uint8_t *ms9133_frame_init(uint8_t *buf, int width, int height);

#endif
