/* SPDX-License-Identifier: GPL-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libusb-1.0/libusb.h>

#include "ms9133_usb.h"

#define MS9133_VID 0x345f
#define MS9133_PID 0x9133

#define BULK_EP 0x04
#define BULK_IFACE 3

/* HID class report framing (recipient = interface), as on the wire in the
 * Windows captures and in the kernel driver.
 */
#define BM_OUT 0x21 /* DIR_OUT | TYPE_CLASS | RECIP_INTERFACE */
#define BM_IN 0xa1  /* DIR_IN  | TYPE_CLASS | RECIP_INTERFACE */
#define HID_GET_REPORT 0x01
#define HID_SET_REPORT 0x09
#define REPORT_WVALUE 0x0300

#define READ_OPCODE 0xb5  /* [b5, addr_hi, addr_lo, ...]; value @ byte 3 */
#define WRITE_OPCODE 0xa6 /* [a6, addr_lo, d0..d5] */

#define CTRL_TIMEOUT_MS 1000
/* A frame is ~11ms on the wire; a transfer that hasn't finished in 1s is a
 * jammed FIFO, not congestion. Keep it short so recovery keeps the cadence.
 */
#define BULK_TIMEOUT_MS 1000

#define EDID_BASE 0xc000
#define REG_DETECT 0x32
#define REG_LOCK_STATUS 0xfb07 /* 0x02 = HDMI engine locked */

#define PIXFMT_UYVY 0x2200

struct ms9133 {
	libusb_context *ctx;
	libusb_device_handle *handle;
	int claimed;
};

struct ms9133 *ms9133_open(void)
{
	struct ms9133 *dev;
	int ret, i;

	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return NULL;

	ret = libusb_init(&dev->ctx);
	if (ret) {
		fprintf(stderr, "libusb_init: %s\n", libusb_strerror(ret));
		free(dev);
		return NULL;
	}

	dev->handle = libusb_open_device_with_vid_pid(dev->ctx, MS9133_VID,
						      MS9133_PID);
	if (!dev->handle) {
		fprintf(stderr,
			"MS9133 (%04x:%04x) not found or not accessible "
			"(check the udev rule / permissions)\n",
			MS9133_VID, MS9133_PID);
		goto err_exit;
	}

	/* Detach any kernel driver (usbhid, or the old ms912x DRM driver) from
	 * every interface, like the pyusb harness does.
	 */
	for (i = 0; i < 4; i++) {
		if (libusb_kernel_driver_active(dev->handle, i) == 1) {
			ret = libusb_detach_kernel_driver(dev->handle, i);
			if (ret)
				fprintf(stderr,
					"warn: detach kernel driver from "
					"interface %d: %s\n",
					i, libusb_strerror(ret));
		}
	}

	ret = libusb_claim_interface(dev->handle, BULK_IFACE);
	if (ret) {
		fprintf(stderr, "claim interface %d: %s\n", BULK_IFACE,
			libusb_strerror(ret));
		goto err_close;
	}
	dev->claimed = 1;

	/* Comms check: the detect register must answer. */
	ret = ms9133_reg_read(dev, REG_DETECT);
	if (ret < 0) {
		fprintf(stderr, "control-transfer comms check failed\n");
		goto err_close;
	}

	return dev;

err_close:
	if (dev->claimed)
		libusb_release_interface(dev->handle, BULK_IFACE);
	libusb_close(dev->handle);
err_exit:
	libusb_exit(dev->ctx);
	free(dev);
	return NULL;
}

void ms9133_close(struct ms9133 *dev)
{
	if (!dev)
		return;
	if (dev->claimed)
		libusb_release_interface(dev->handle, BULK_IFACE);
	libusb_close(dev->handle);
	libusb_exit(dev->ctx);
	free(dev);
}

int ms9133_reg_read(struct ms9133 *dev, uint16_t addr)
{
	uint8_t setup[8] = { READ_OPCODE, addr >> 8, addr & 0xff };
	uint8_t data[8] = { 0 };
	int ret;

	ret = libusb_control_transfer(dev->handle, BM_OUT, HID_SET_REPORT,
				      REPORT_WVALUE, 0, setup, sizeof(setup),
				      CTRL_TIMEOUT_MS);
	if (ret < 0)
		return ret;
	ret = libusb_control_transfer(dev->handle, BM_IN, HID_GET_REPORT,
				      REPORT_WVALUE, 0, data, sizeof(data),
				      CTRL_TIMEOUT_MS);
	if (ret < 0)
		return ret;
	return data[3];
}

int ms9133_reg_write6(struct ms9133 *dev, uint8_t addr, const uint8_t *data,
		      size_t len)
{
	uint8_t payload[8] = { WRITE_OPCODE, addr };
	int ret;

	if (len > 6)
		return -1;
	memcpy(payload + 2, data, len);
	ret = libusb_control_transfer(dev->handle, BM_OUT, HID_SET_REPORT,
				      REPORT_WVALUE, 0, payload,
				      sizeof(payload), CTRL_TIMEOUT_MS);
	return ret < 0 ? ret : 0;
}

static int wr1(struct ms9133 *dev, uint8_t addr, uint8_t b0)
{
	return ms9133_reg_write6(dev, addr, &b0, 1);
}

static int wr2(struct ms9133 *dev, uint8_t addr, uint8_t b0, uint8_t b1)
{
	uint8_t d[2] = { b0, b1 };
	return ms9133_reg_write6(dev, addr, d, 2);
}

int ms9133_sink_detect(struct ms9133 *dev)
{
	return ms9133_reg_read(dev, REG_DETECT);
}

int ms9133_read_edid(struct ms9133 *dev, uint8_t edid[MS9133_EDID_LEN])
{
	static const uint8_t magic[8] = { 0x00, 0xff, 0xff, 0xff,
					  0xff, 0xff, 0xff, 0x00 };
	int i, v;

	for (i = 0; i < MS9133_EDID_LEN; i++) {
		v = ms9133_reg_read(dev, EDID_BASE + i);
		if (v < 0)
			return v;
		edid[i] = v;
	}
	if (memcmp(edid, magic, sizeof(magic)) != 0) {
		fprintf(stderr, "EDID read has bad header magic\n");
		return -1;
	}
	return 0;
}

/* Mode numbers confirmed for the MS9133 by Windows capture (1080p60) and
 * inherited from the ms912x kernel driver's table for the rest.
 */
static const struct {
	int w, h, hz, mode;
} mode_table[] = {
	{ 1920, 1080, 60, 0x8100 }, /* capture-confirmed */
	{ 1680, 1050, 60, 0x7800 }, { 1600, 1200, 60, 0x7300 },
	{ 1440, 900, 60, 0x6b00 },  { 1400, 1050, 60, 0x6700 },
	{ 1366, 768, 60, 0x6600 },  { 1360, 768, 60, 0x6400 },
	{ 1280, 1024, 60, 0x6000 }, { 1280, 960, 60, 0x5b00 },
	{ 1280, 800, 60, 0x5700 },  { 1280, 768, 60, 0x5400 },
	{ 1280, 720, 60, 0x4f00 },  { 1152, 864, 60, 0x4c00 },
	{ 1024, 768, 60, 0x4700 },  { 800, 600, 60, 0x4200 },
	{ 720, 576, 60, 0x1100 },   { 720, 480, 60, 0x0200 },
	{ 640, 480, 60, 0x4000 },
};

int ms9133_mode_number(int width, int height, int hz)
{
	size_t i;

	for (i = 0; i < sizeof(mode_table) / sizeof(mode_table[0]); i++)
		if (mode_table[i].w == width && mode_table[i].h == height &&
		    mode_table[i].hz == hz)
			return mode_table[i].mode;
	return -1;
}

int ms9133_cold_init(struct ms9133 *dev)
{
	/* Byte-for-byte replay of what the Windows driver does between plug
	 * and EDID read (plug_unplug.pcapng): enum reads, power-on preamble,
	 * then poll the sink-detect register until the monitor handshake
	 * completes. Reading the EDID / modesetting before this leaves the
	 * display engine dark even though fb07 may claim a lock.
	 */
	static const uint16_t regs[] = { 0xff00, 0xc424, 0xc650, 0xc30f,
					 0x5aa5, 0x31,	 0x30,	 0x32 };
	size_t i;
	int v = -1;

	fprintf(stderr, "enum reads:");
	for (i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
		fprintf(stderr, " %04x=0x%02x", regs[i],
			ms9133_reg_read(dev, regs[i]));
	fprintf(stderr, "\n");
	ms9133_reg_read(dev, 0xc008);
	ms9133_reg_read(dev, 0xc009);

	wr2(dev, 0x07, 1, 2); /* power on */
	wr1(dev, 0x03, 3);
	wr1(dev, 0x05, 0);
	ms9133_reg_read(dev, REG_LOCK_STATUS);

	/* Windows polls 0x32 until the sink is up before touching the EDID. */
	for (i = 0; i < 50; i++) {
		v = ms9133_reg_read(dev, REG_DETECT);
		if (v == 1)
			return 0;
		usleep(100 * 1000);
	}
	fprintf(stderr, "sink never came up (0x32=%d)\n", v);
	return -1;
}

int ms9133_set_resolution(struct ms9133 *dev, int width, int height, int mode)
{
	uint8_t res[6] = { width >> 8,  width & 0xff, height >> 8,
			   height & 0xff, PIXFMT_UYVY >> 8, PIXFMT_UYVY & 0xff };
	uint8_t md[6] = { mode >> 8,   mode & 0xff,  width >> 8,
			  width & 0xff, height >> 8,  height & 0xff };
	int ret = 0;

	/* Capture-exact Windows modeset (plug_unplug.pcapng), including the
	 * interleaved status reads. Requires ms9133_cold_init() once after
	 * plug, before the EDID read.
	 */
	ret |= wr2(dev, 0x07, 1, 2); /* power on (again, as Windows does) */
	ms9133_reg_read(dev, REG_DETECT);
	ms9133_reg_read(dev, REG_LOCK_STATUS);
	ret |= wr1(dev, 0x05, 0);
	ret |= wr1(dev, 0x04, 0);
	ret |= wr1(dev, 0x03, 3);
	ret |= ms9133_reg_write6(dev, 0x01, res, 6);
	ret |= ms9133_reg_write6(dev, 0x02, md, 6);
	ret |= wr1(dev, 0x04, 1);
	/* 0x05<=01 deliberately deferred to ms9133_lock_display(). */
	return ret ? -1 : 0;
}

int ms9133_lock_display(struct ms9133 *dev, const uint8_t *frame, size_t len,
			int width, int height, int mode)
{
	int attempt, poll, v;

	for (attempt = 0; attempt < 8; attempt++) {
		int ret = ms9133_bulk_send(dev, frame, len);

		if (ret == MS9133_EGONE)
			return ret;
		if (ret < 0) {
			/* jammed mid-frame: re-modeset and try again */
			ms9133_set_resolution(dev, width, height, mode);
			continue;
		}
		wr1(dev, 0x05, 1);
		for (poll = 0; poll < 25; poll++) {
			v = ms9133_reg_read(dev, REG_LOCK_STATUS);
			if (v == 0x02) {
				fprintf(stderr,
					"display locked after %d retries "
					"(fb07=0x02)\n",
					attempt);
				/* Windows reads 0x32 3x here before it
				 * resumes streaming; skipping this drops
				 * the fresh lock on the next frame.
				 */
				ms9133_reg_read(dev, REG_DETECT);
				ms9133_reg_read(dev, REG_DETECT);
				ms9133_reg_read(dev, REG_DETECT);
				return 0;
			}
			usleep(10 * 1000);
		}
		ms9133_set_resolution(dev, width, height, mode);
	}
	fprintf(stderr, "display did NOT lock (fb07 != 0x02)\n");
	return -1;
}

int ms9133_power_off(struct ms9133 *dev)
{
	int ret = 0;

	ret |= wr1(dev, 0x05, 0);
	ret |= wr1(dev, 0x04, 0);
	return ret ? -1 : 0;
}

int ms9133_bulk_send(struct ms9133 *dev, const uint8_t *buf, size_t len)
{
	int transferred = 0;
	int ret;

	ret = libusb_bulk_transfer(dev->handle, BULK_EP, (uint8_t *)buf, len,
				   &transferred, BULK_TIMEOUT_MS);
	if (ret == 0 && (size_t)transferred == len)
		return 0;

	fprintf(stderr, "bulk transfer: %s (%d/%zu bytes)\n",
		libusb_strerror(ret), transferred, len);
	if (ret == LIBUSB_ERROR_NO_DEVICE)
		return MS9133_EGONE;
	/* The device's frame FIFO sometimes stops draining and NAKs forever
	 * (the kernel driver saw the same; it cancelled and streamed on).
	 * Reset the endpoint so the next frame starts clean; the caller
	 * re-kicks the display engine via the lock sequence.
	 */
	libusb_clear_halt(dev->handle, BULK_EP);
	return -1;
}

uint8_t *ms9133_frame_init(uint8_t *buf, int width, int height)
{
	static const uint8_t term[MS9133_FRAME_TERM_LEN] = { 0xff, 0xc0 };
	uint8_t *body = buf + MS9133_FRAME_HEADER_LEN;

	buf[0] = 0xff;
	buf[1] = 0x00;
	buf[2] = 0; /* x / 16 */
	buf[3] = 0; /* y hi */
	buf[4] = 0; /* y lo */
	buf[5] = width / 16;
	buf[6] = height >> 8;
	buf[7] = height & 0xff;
	memcpy(body + (size_t)width * 2 * height, term, sizeof(term));
	return body;
}
