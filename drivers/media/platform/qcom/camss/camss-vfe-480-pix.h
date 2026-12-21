/* SPDX-License-Identifier: GPL-2.0 */
#ifndef CAMSS_VFE_480_PIX_H
#define CAMSS_VFE_480_PIX_H

/* Full IFE has WM23..25. Line 3 on Lite is a fourth RDI, never PIX. */
static inline unsigned int vfe480_rdi_count(bool lite)
{
	return lite ? 4 : 3;
}

struct vfe480_pix_plan {
	unsigned int hcrop;
	unsigned int vcrop;
	unsigned int y_bytes;
	unsigned int uv_bytes;
};

/*
 * Offline geometry for a single full IFE, 1:1 linear NV12, no scaling.
 * Keep Bayer phase and a complete RAW10 packing group at each X boundary.
 * Stride is supplied by the caller. DMA alignment still needs validation.
 */
static inline bool vfe480_plan_pix(bool lite, unsigned int sensor_w,
				   unsigned int sensor_h, unsigned int width,
				   unsigned int height, unsigned int stride,
				   struct vfe480_pix_plan *plan)
{
	unsigned int x, y;

	if (lite || !plan || !width || !height || width > 4096 || height > 4096 ||
	    sensor_w > 65536 || sensor_h > 65536 || width > sensor_w ||
	    height > sensor_h || (width & 3) || (height & 1) ||
	    stride < width || (stride & 15) || stride > ~0U / height)
		return false;

	x = ((sensor_w - width) / 2) & ~3U;
	y = ((sensor_h - height) / 2) & ~1U;
	plan->hcrop = ((x + width - 1) << 16) | x;
	plan->vcrop = ((y + height - 1) << 16) | y;
	plan->y_bytes = stride * height;
	plan->uv_bytes = plan->y_bytes / 2;

	return true;
}

#endif
