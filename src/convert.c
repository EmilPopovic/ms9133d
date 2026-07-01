/* SPDX-License-Identifier: GPL-2.0
 *
 * XRGB8888 -> UYVY, same fixed-point BT.601 coefficients as the ms912x
 * kernel driver (proven on the device). Chroma is averaged per 2-pixel pair.
 * Plain scalar C; -O3 autovectorizes it well enough for 1080p60.
 */
#include "convert.h"

static inline unsigned int rgb_to_y(unsigned int r, unsigned int g,
				    unsigned int b)
{
	return ((16u << 16) + 16763 * r + 32904 * g + 6391 * b) >> 16;
}

static inline unsigned int rgb_to_u(unsigned int r, unsigned int g,
				    unsigned int b)
{
	return ((128u << 16) - 9676 * r - 18996 * g + 28672 * b) >> 16;
}

static inline unsigned int rgb_to_v(unsigned int r, unsigned int g,
				    unsigned int b)
{
	return ((128u << 16) + 28672 * r - 24009 * g - 4663 * b) >> 16;
}

void ms9133_convert_rect(const uint8_t *src, int src_stride, uint8_t *dst_body,
			 int fb_width, int fb_height, int x1, int y1, int x2,
			 int y2)
{
	int x, y;

	/* Clamp, then round x outward to even for UYVY pair alignment. */
	if (x1 < 0)
		x1 = 0;
	if (y1 < 0)
		y1 = 0;
	if (x2 > fb_width)
		x2 = fb_width;
	if (y2 > fb_height)
		y2 = fb_height;
	x1 &= ~1;
	x2 = (x2 + 1) & ~1;
	if (x2 > fb_width)
		x2 = fb_width & ~1;
	if (x1 >= x2 || y1 >= y2)
		return;

	for (y = y1; y < y2; y++) {
		const uint32_t *s =
			(const uint32_t *)(src + (size_t)y * src_stride) + x1;
		uint8_t *d = dst_body + ((size_t)y * fb_width + x1) * 2;

		for (x = x1; x < x2; x += 2) {
			uint32_t p1 = s[0], p2 = s[1];
			unsigned int r1 = (p1 >> 16) & 0xff,
				     g1 = (p1 >> 8) & 0xff, b1 = p1 & 0xff;
			unsigned int r2 = (p2 >> 16) & 0xff,
				     g2 = (p2 >> 8) & 0xff, b2 = p2 & 0xff;

			d[0] = (rgb_to_u(r1, g1, b1) + rgb_to_u(r2, g2, b2)) /
			       2;
			d[1] = rgb_to_y(r1, g1, b1);
			d[2] = (rgb_to_v(r1, g1, b1) + rgb_to_v(r2, g2, b2)) /
			       2;
			d[3] = rgb_to_y(r2, g2, b2);
			s += 2;
			d += 4;
		}
	}
}
