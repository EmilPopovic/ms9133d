/* SPDX-License-Identifier: GPL-2.0
 *
 * convert.h - XRGB8888 -> UYVY (4:2:2) conversion for the MS9133 frame body.
 */
#ifndef MS9133_CONVERT_H
#define MS9133_CONVERT_H

#include <stddef.h>
#include <stdint.h>

/* Convert the rectangle [x1,x2) x [y1,y2) from an XRGB8888 source into a
 * packed UYVY destination frame body of @fb_width pixels per row.
 *
 * @src is the top-left of the source buffer; @src_stride in BYTES (evdi
 * buffers are 64-pixel aligned, so stride != width*4 in general).
 * x1/x2 are rounded outward to even so UYVY chroma pairs stay aligned
 * (odd offsets split the chroma - the red-turns-purple artifact).
 */
void ms9133_convert_rect(const uint8_t *src, int src_stride, uint8_t *dst_body,
			 int fb_width, int fb_height, int x1, int y1, int x2,
			 int y2);

#endif
