/* SPDX-License-Identifier: GPL-2.0
 *
 * ms9133d - userspace display daemon for the MacroSilicon MS9133.
 *
 * Architecture (the DisplayLink model): an evdi virtual GPU gives the
 * compositor a normal render-capable output; this daemon grabs the rendered
 * XRGB frames from evdi, converts damage rects to UYVY into a persistent
 * shadow frame, and streams to the MS9133 over USB.
 *
 * Two-thread pipeline for 60 fps: the main thread grabs/converts and
 * assembles outgoing frames (damage-rect partials when possible, like the
 * Windows driver; full frames otherwise), the sender thread owns the bulk
 * pipe so USB transmission overlaps grab+convert. Latest-wins: if the sender
 * is mid-transfer when a new frame is assembled, the staged one is simply
 * overwritten - frames drop instead of queueing latency.
 *
 * This replaces the in-kernel ms912x DRM driver, which only mutter could
 * drive (bare KMS scanout, no render node -> Hyprland/KWin refuse to blit).
 *
 * Modes:
 *   ms9133d                      full daemon (USB device required)
 *   ms9133d --hello N --edid F   Phase-1 test: no USB; grab N frames from the
 *                                compositor and dump them as PPM files
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <evdi_lib.h>

#include "convert.h"
#include "ms9133_usb.h"

#define MS9133D_VERSION "0.1.0"

#define NUM_BUFFERS 2
#define MAX_RECTS 16

struct dirty_box {
	int x1, y1, x2, y2; /* x1 > x2 means empty */
};

struct app {
	struct ms9133 *usb; /* NULL in hello mode */
	evdi_handle evdi;

	struct evdi_mode mode;
	int mode_no; /* MS9133 mode number for current mode */

	struct evdi_buffer bufs[NUM_BUFFERS];
	int bufs_registered;
	int cur;	  /* next buffer to request into */
	int requested_id; /* buffer id with a pending update, -1 = none */

	/* Persistent full-frame UYVY shadow (header + body + terminator),
	 * updated in place by damage-rect conversion. Main thread only.
	 */
	uint8_t *tx;
	size_t tx_len;
	uint8_t *tx_body;
	int have_frame;
	struct dirty_box dirty; /* damage since last assembled frame */

	int hello; /* >0: dump this many frames, no USB */
	int hello_dumped;

	/* ---- shared with the sender thread (guarded by lock) ---- */
	pthread_mutex_t lock;
	pthread_cond_t cond;   /* signalled when staged/stop changes */
	pthread_t sender;
	int sender_started;
	uint8_t *stage;	       /* frame staged for sending (main writes) */
	uint8_t *inflight;     /* frame the sender is transmitting */
	size_t stage_cap;      /* alloc size of both buffers */
	size_t stage_len;      /* valid bytes in stage; 0 = nothing staged */
	int locked;	       /* HDMI engine locked (fb07 == 0x02) */
	int dpms_on;
	int reconfig;	       /* main wants the sender parked */
	int sender_busy;       /* sender is outside cond_wait */
	int stalls;	       /* consecutive failed re-locks */
	unsigned int frames_sent;
	/* stage timing stats, reported every 5s */
	int64_t t_grab, t_conv, t_send;
	int n_grab, n_send;
	int64_t last_report;
};

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static int64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void dirty_reset(struct dirty_box *d)
{
	d->x1 = d->y1 = 1 << 30;
	d->x2 = d->y2 = -1;
}

static int dirty_empty(const struct dirty_box *d)
{
	return d->x2 < d->x1 || d->y2 < d->y1;
}

/* ---------------- evdi buffers (main thread) ---------------- */

static void free_buffers(struct app *a)
{
	int i;

	if (!a->bufs_registered)
		return;
	for (i = 0; i < NUM_BUFFERS; i++) {
		evdi_unregister_buffer(a->evdi, a->bufs[i].id);
		free(a->bufs[i].buffer);
		free(a->bufs[i].rects);
	}
	memset(a->bufs, 0, sizeof(a->bufs));
	a->bufs_registered = 0;
	a->requested_id = -1;
}

static int make_buffers(struct app *a)
{
	static int next_id;
	int i, stride;

	free_buffers(a);
	/* evdi convention (pyevdi/Buffer.cpp): stride 64-pixel aligned. */
	stride = ((a->mode.width + 63) & ~63) * 4;
	for (i = 0; i < NUM_BUFFERS; i++) {
		struct evdi_buffer *b = &a->bufs[i];

		b->id = next_id++;
		b->width = a->mode.width;
		b->height = a->mode.height;
		b->stride = stride;
		b->buffer = calloc(1, (size_t)stride * a->mode.height);
		b->rects = calloc(MAX_RECTS, sizeof(struct evdi_rect));
		b->rect_count = MAX_RECTS;
		if (!b->buffer || !b->rects) {
			fprintf(stderr, "buffer alloc failed\n");
			return -1;
		}
		evdi_register_buffer(a->evdi, *b);
	}
	a->bufs_registered = 1;
	a->cur = 0;
	a->requested_id = -1;
	return 0;
}

static struct evdi_buffer *buf_by_id(struct app *a, int id)
{
	int i;

	for (i = 0; i < NUM_BUFFERS; i++)
		if (a->bufs[i].id == id)
			return &a->bufs[i];
	return NULL;
}

/* ---------------- frame handling (main thread) ---------------- */

static void dump_ppm(struct app *a, const struct evdi_buffer *b)
{
	char name[64];
	FILE *f;
	int x, y;

	snprintf(name, sizeof(name), "frame_%03d.ppm", a->hello_dumped);
	f = fopen(name, "w");
	if (!f)
		return;
	fprintf(f, "P6\n%d %d\n255\n", b->width, b->height);
	for (y = 0; y < b->height; y++) {
		const uint32_t *row =
			(const uint32_t *)((const uint8_t *)b->buffer +
					   (size_t)y * b->stride);
		for (x = 0; x < b->width; x++) {
			uint8_t rgb[3] = { row[x] >> 16, row[x] >> 8,
					   row[x] };
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
	printf("wrote %s\n", name);
	a->hello_dumped++;
}

static void grab(struct app *a)
{
	struct evdi_buffer *b = buf_by_id(a, a->requested_id);
	struct evdi_rect rects[MAX_RECTS];
	int n = MAX_RECTS, i;
	int64_t t0, t1;

	if (!b)
		return;
	t0 = now_us();
	evdi_grab_pixels(a->evdi, rects, &n);
	t1 = now_us();
	a->t_grab += t1 - t0;
	a->n_grab++;

	if (a->tx_body) {
		for (i = 0; i < n; i++) {
			ms9133_convert_rect(b->buffer, b->stride, a->tx_body,
					    a->mode.width, a->mode.height,
					    rects[i].x1, rects[i].y1,
					    rects[i].x2, rects[i].y2);
			if (rects[i].x1 < a->dirty.x1)
				a->dirty.x1 = rects[i].x1;
			if (rects[i].y1 < a->dirty.y1)
				a->dirty.y1 = rects[i].y1;
			if (rects[i].x2 > a->dirty.x2)
				a->dirty.x2 = rects[i].x2;
			if (rects[i].y2 > a->dirty.y2)
				a->dirty.y2 = rects[i].y2;
		}
		if (n > 0)
			a->have_frame = 1;
		a->t_conv += now_us() - t1;
	}

	if (a->hello && a->hello_dumped < a->hello && n > 0)
		dump_ppm(a, b);

	a->requested_id = -1;
	a->cur = (a->cur + 1) % NUM_BUFFERS;
	/* Deliberately NOT re-requesting here: with a hot cursor the
	 * request->ready->grab chain recurses hundreds of times per second
	 * and starves the loop. The main loop re-arms once per iteration;
	 * damage coalesces in the compositor meanwhile.
	 */
}

static void request_update(struct app *a)
{
	if (a->requested_id >= 0 || !a->bufs_registered)
		return;
	a->requested_id = a->bufs[a->cur].id;
	if (evdi_request_update(a->evdi, a->requested_id))
		grab(a); /* one immediate grab; no recursion (see above) */
}

/* Assemble the staged outgoing frame from the shadow. Called with a->lock
 * held. Full frame when @full (needed for the lock sequence and as the
 * static-content keep-alive), else the dirty bounding box as a partial
 * frame - the same damage-rect frames the Windows driver streams.
 */
static void stage_frame(struct app *a, int full)
{
	int w = a->mode.width, h = a->mode.height;
	int x1, y1, x2, y2, pw, ph, y;
	uint8_t *dst;

	if (full || dirty_empty(&a->dirty)) {
		memcpy(a->stage, a->tx, a->tx_len);
		a->stage_len = a->tx_len;
		dirty_reset(&a->dirty);
		return;
	}

	/* Horizontal bounds in multiples of 16 (device requirement). */
	x1 = a->dirty.x1 & ~15;
	x2 = (a->dirty.x2 + 15) & ~15;
	if (x2 > w)
		x2 = w & ~15;
	y1 = a->dirty.y1 < 0 ? 0 : a->dirty.y1;
	y2 = a->dirty.y2 > h ? h : a->dirty.y2;
	pw = x2 - x1;
	ph = y2 - y1;
	if (pw <= 0 || ph <= 0) { /* degenerate; fall back to full */
		memcpy(a->stage, a->tx, a->tx_len);
		a->stage_len = a->tx_len;
		dirty_reset(&a->dirty);
		return;
	}

	dst = a->stage;
	dst[0] = 0xff;
	dst[1] = 0x00;
	dst[2] = x1 / 16;
	dst[3] = y1 >> 8;
	dst[4] = y1 & 0xff;
	dst[5] = pw / 16;
	dst[6] = ph >> 8;
	dst[7] = ph & 0xff;
	dst += MS9133_FRAME_HEADER_LEN;
	for (y = y1; y < y2; y++) {
		memcpy(dst, a->tx_body + ((size_t)y * w + x1) * 2,
		       (size_t)pw * 2);
		dst += (size_t)pw * 2;
	}
	memset(dst, 0, MS9133_FRAME_TERM_LEN);
	dst[0] = 0xff;
	dst[1] = 0xc0;
	a->stage_len = MS9133_FRAME_HEADER_LEN + (size_t)pw * 2 * ph +
		       MS9133_FRAME_TERM_LEN;
	dirty_reset(&a->dirty);
}

/* ---------------- sender thread ---------------- */

static void *sender_thread(void *arg)
{
	struct app *a = arg;

	pthread_mutex_lock(&a->lock);
	for (;;) {
		while (!stop && !a->reconfig &&
		       (!a->stage_len || !a->dpms_on))
			pthread_cond_wait(&a->cond, &a->lock);
		if (stop)
			break;
		if (a->reconfig) {
			/* Park until main finishes reallocating. */
			pthread_cond_wait(&a->cond, &a->lock);
			continue;
		}

		/* Swap staged -> inflight; release the lock while on USB so
		 * the main thread keeps grabbing/staging.
		 */
		uint8_t *tmp = a->inflight;
		size_t len = a->stage_len;
		int locked = a->locked;
		int w = a->mode.width, h = a->mode.height;
		int mode_no = a->mode_no;
		int e;
		int64_t t0;

		a->inflight = a->stage;
		a->stage = tmp;
		a->stage_len = 0;
		a->sender_busy = 1;
		pthread_mutex_unlock(&a->lock);

		t0 = now_us();
		if (!locked) {
			/* Locking needs a full frame; partials are only
			 * staged while locked, and a stall resets stage_len,
			 * so inflight is full here by construction.
			 */
			e = ms9133_lock_display(a->usb, a->inflight, len, w,
						h, mode_no);
		} else {
			e = ms9133_bulk_send(a->usb, a->inflight, len);
		}

		pthread_mutex_lock(&a->lock);
		a->t_send += now_us() - t0;
		a->n_send++;
		a->sender_busy = 0;

		if (e == MS9133_EGONE) {
			fprintf(stderr, "device unplugged\n");
			stop = 1;
			break;
		}
		if (!locked) {
			if (e == 0) {
				a->locked = 1;
				a->stalls = 0;
			} else if (++a->stalls >= 10) {
				fprintf(stderr,
					"10 failed re-locks, giving up\n");
				stop = 1;
				break;
			}
		} else if (e < 0) {
			fprintf(stderr,
				"stall on frame %u (fb07=0x%02x); "
				"re-kicking display\n",
				a->frames_sent,
				ms9133_reg_read(a->usb, 0xfb07));
			a->locked = 0;
			a->stage_len = 0; /* next staged frame must be full */
		} else {
			if (++a->frames_sent % 18 == 0)
				ms9133_sink_detect(a->usb);
		}
		pthread_cond_broadcast(&a->cond);
	}
	a->sender_busy = 0;
	pthread_cond_broadcast(&a->cond);
	pthread_mutex_unlock(&a->lock);
	return NULL;
}

/* Park the sender and (re)allocate the shadow + staging buffers for the
 * current mode. Main thread only.
 */
static int reconfigure_buffers(struct app *a)
{
	size_t cap = MS9133_FRAME_LEN(a->mode.width, a->mode.height);

	pthread_mutex_lock(&a->lock);
	a->reconfig = 1;
	pthread_cond_broadcast(&a->cond);
	while (a->sender_busy)
		pthread_cond_wait(&a->cond, &a->lock);

	free(a->tx);
	free(a->stage);
	free(a->inflight);
	a->tx = calloc(1, cap);
	a->stage = malloc(cap);
	a->inflight = malloc(cap);
	a->tx_len = cap;
	a->stage_cap = cap;
	a->stage_len = 0;
	a->tx_body = NULL;
	if (a->tx && a->stage && a->inflight)
		a->tx_body = ms9133_frame_init(a->tx, a->mode.width,
					       a->mode.height);
	a->locked = 0;
	a->have_frame = 0;
	dirty_reset(&a->dirty);

	a->reconfig = 0;
	pthread_cond_broadcast(&a->cond);
	pthread_mutex_unlock(&a->lock);
	return a->tx_body ? 0 : -1;
}

/* ---------------- evdi event handlers (main thread) ---------------- */

static void on_mode_changed(struct evdi_mode mode, void *user_data)
{
	struct app *a = user_data;

	printf("mode changed: %dx%d@%d (%d bpp)\n", mode.width, mode.height,
	       mode.refresh_rate, mode.bits_per_pixel);
	a->mode = mode;

	if (reconfigure_buffers(a) < 0)
		return;
	if (make_buffers(a) < 0)
		return;

	if (a->usb) {
		a->mode_no = ms9133_mode_number(mode.width, mode.height,
						mode.refresh_rate);
		if (a->mode_no < 0) {
			fprintf(stderr,
				"no MS9133 mode for %dx%d@%d - not setting\n",
				mode.width, mode.height, mode.refresh_rate);
		} else {
			ms9133_set_resolution(a->usb, mode.width, mode.height,
					      a->mode_no);
		}
	}
	request_update(a);
}

static void on_update_ready(int buffer_id, void *user_data)
{
	struct app *a = user_data;

	if (buffer_id != a->requested_id)
		fprintf(stderr, "update_ready for %d, expected %d\n",
			buffer_id, a->requested_id);
	grab(a);
}

static void on_dpms(int dpms_mode, void *user_data)
{
	struct app *a = user_data;

	printf("dpms: %d (%s)\n", dpms_mode, dpms_mode == 0 ? "on" : "off");
	pthread_mutex_lock(&a->lock);
	a->dpms_on = (dpms_mode == 0);
	pthread_cond_broadcast(&a->cond);
	pthread_mutex_unlock(&a->lock);
}

static void on_crtc_state(int state, void *user_data)
{
	(void)user_data;
	printf("crtc state: %d\n", state);
}

/* ---------------- EDID ---------------- */

static int load_edid_file(const char *path, uint8_t *edid, unsigned int *len)
{
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f) {
		fprintf(stderr, "cannot open EDID file %s\n", path);
		return -1;
	}
	n = fread(edid, 1, MS9133_EDID_LEN, f);
	fclose(f);
	if (n < 128) {
		fprintf(stderr, "EDID file %s too short (%zu bytes)\n", path,
			n);
		return -1;
	}
	*len = (n >= 256) ? 256 : 128;
	return 0;
}

/* ---------------- main ---------------- */

static int find_evdi_card(void)
{
	int i;

	for (i = 0; i < 32; i++)
		if (evdi_check_device(i) == AVAILABLE)
			return i;
	return -1;
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"ms9133d %s - userspace display driver for the MacroSilicon "
		"MS9133\n"
		"usage: %s [--fps N] [--edid FILE] [--hello N]\n"
		"  --fps N      staging rate (default 60)\n"
		"  --edid FILE  use this EDID instead of reading it from the "
		"device\n"
		"  --hello N    diagnostic: no USB, dump N grabbed frames "
		"as PPM\n",
		MS9133D_VERSION, argv0);
}

int main(int argc, char **argv)
{
	struct app a = { .requested_id = -1, .dpms_on = 1, .mode_no = -1 };
	struct evdi_event_context ctx = {
		.dpms_handler = on_dpms,
		.mode_changed_handler = on_mode_changed,
		.update_ready_handler = on_update_ready,
		.crtc_state_handler = on_crtc_state,
		.user_data = &a,
	};
	uint8_t edid[MS9133_EDID_LEN];
	unsigned int edid_len = 0;
	const char *edid_path = NULL;
	int fps = 60;
	int i, card, tfd, ret = 1;
	struct itimerspec its;
	struct pollfd pfd[2];

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--fps") && i + 1 < argc)
			fps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--edid") && i + 1 < argc)
			edid_path = argv[++i];
		else if (!strcmp(argv[i], "--hello") && i + 1 < argc)
			a.hello = atoi(argv[++i]);
		else {
			usage(argv[0]);
			return 1;
		}
	}
	if (fps < 1 || fps > 60) {
		fprintf(stderr, "fps must be 1..60\n");
		return 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	pthread_mutex_init(&a.lock, NULL);
	pthread_cond_init(&a.cond, NULL);
	dirty_reset(&a.dirty);

	/* --- USB (skipped in hello mode) --- */
	if (!a.hello) {
		a.usb = ms9133_open();
		if (!a.usb)
			return 1;
		printf("MS9133 opened, sink detect = %d\n",
		       ms9133_sink_detect(a.usb));
		if (ms9133_cold_init(a.usb)) {
			ms9133_close(a.usb);
			return 1;
		}
	}

	/* --- EDID: file override, else read through the device --- */
	if (edid_path) {
		if (load_edid_file(edid_path, edid, &edid_len))
			goto out_usb;
	} else if (a.usb) {
		if (ms9133_read_edid(a.usb, edid)) {
			fprintf(stderr,
				"EDID read failed - is a monitor attached?\n");
			goto out_usb;
		}
		edid_len = MS9133_EDID_LEN;
	} else {
		fprintf(stderr, "--hello requires --edid FILE\n");
		goto out_usb;
	}

	/* --- evdi --- */
	card = find_evdi_card();
	if (card < 0) {
		fprintf(stderr,
			"no available evdi device; is the evdi module loaded? "
			"(sudo modprobe evdi initial_device_count=1)\n");
		goto out_usb;
	}
	a.evdi = evdi_open(card);
	if (!a.evdi) {
		fprintf(stderr,
			"evdi_open(card%d) failed (module/library version "
			"mismatch?)\n",
			card);
		goto out_usb;
	}
	printf("opened evdi card%d\n", card);

	if (a.usb) {
		if (pthread_create(&a.sender, NULL, sender_thread, &a)) {
			perror("pthread_create");
			goto out_evdi;
		}
		a.sender_started = 1;
	}

	evdi_connect2(a.evdi, edid, edid_len,
		      1920u * 1080u, 1920u * 1080u * 60u);
	printf("evdi connected (EDID %u bytes) - the compositor should now "
	       "see a new output\n",
	       edid_len);

	/* --- pacing timer + event loop --- */
	tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
	memset(&its, 0, sizeof(its));
	its.it_interval.tv_nsec = 1000000000L / fps;
	its.it_value.tv_nsec = its.it_interval.tv_nsec;
	timerfd_settime(tfd, 0, &its, NULL);

	pfd[0].fd = evdi_get_event_ready(a.evdi);
	pfd[0].events = POLLIN;
	pfd[1].fd = tfd;
	pfd[1].events = POLLIN;

	a.last_report = now_us();
	while (!stop) {
		if (poll(pfd, 2, 1000) < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}

		if (pfd[0].revents & POLLIN)
			evdi_handle_events(a.evdi, &ctx);

		if (pfd[1].revents & POLLIN) {
			uint64_t expirations;
			ssize_t r = read(tfd, &expirations,
					 sizeof(expirations));
			(void)r;

			if (a.usb && a.have_frame && a.mode_no >= 0) {
				pthread_mutex_lock(&a.lock);
				if (!a.reconfig && a.tx_body) {
					/* full frame when unlocked (the lock
					 * sequence needs one) or when idle
					 * (keep-alive); partial otherwise
					 */
					stage_frame(&a, !a.locked);
					pthread_cond_broadcast(&a.cond);
				}
				pthread_mutex_unlock(&a.lock);
			}
			request_update(&a);

			if (now_us() - a.last_report > 5000000) {
				pthread_mutex_lock(&a.lock);
				fprintf(stderr,
					"stats: %.1f sends/s (avg %.1f ms), "
					"%.1f grabs/s (avg %.1f ms grab, "
					"%.1f ms convert)\n",
					a.n_send / 5.0,
					a.n_send ? a.t_send / 1000.0 /
							   a.n_send : 0,
					a.n_grab / 5.0,
					a.n_grab ? a.t_grab / 1000.0 /
							   a.n_grab : 0,
					a.n_grab ? a.t_conv / 1000.0 /
							   a.n_grab : 0);
				a.t_grab = a.t_conv = a.t_send = 0;
				a.n_grab = a.n_send = 0;
				a.last_report = now_us();
				pthread_mutex_unlock(&a.lock);
			}
		}

		if (a.hello && a.hello_dumped >= a.hello) {
			printf("hello: dumped %d frames, exiting\n",
			       a.hello_dumped);
			break;
		}
	}

	ret = 0;
	printf("shutting down (%u frames sent)\n", a.frames_sent);

	close(tfd);
	if (a.sender_started) {
		pthread_mutex_lock(&a.lock);
		stop = 1;
		pthread_cond_broadcast(&a.cond);
		pthread_mutex_unlock(&a.lock);
		pthread_join(a.sender, NULL);
	}
	free_buffers(&a);
	evdi_disconnect(a.evdi);
out_evdi:
	evdi_close(a.evdi);
	free(a.tx);
	free(a.stage);
	free(a.inflight);
out_usb:
	if (a.usb) {
		ms9133_power_off(a.usb);
		ms9133_close(a.usb);
	}
	return ret;
}
