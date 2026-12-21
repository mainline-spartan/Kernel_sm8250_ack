// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include "camss-vfe-480-pix.h"

int main(void)
{
	struct vfe480_pix_plan p;
	unsigned int w, h, count = 0;

	assert(vfe480_rdi_count(false) == 3 && vfe480_rdi_count(true) == 4);
	assert(vfe480_plan_pix(false, 4624, 3468, 2048, 1536, 2048, &p));
	assert(p.hcrop == (3335U << 16 | 1288));
	assert(p.vcrop == (2501U << 16 | 966));
	assert(p.y_bytes == 3145728 && p.uv_bytes == 1572864);
	printf("OV64B H=%#x V=%#x Y=%u UV=%u\n", p.hcrop, p.vcrop, p.y_bytes, p.uv_bytes);
	assert(!vfe480_plan_pix(true, 4624, 3468, 2048, 1536, 2048, &p));
	assert(!vfe480_plan_pix(false, 4624, 3468, 4624, 3468, 4624, &p));
	assert(!vfe480_plan_pix(false, 640, 480, 640, 480, 639, &p));
	assert(!vfe480_plan_pix(false, 640, 480, 640, 480, 642, &p));
	assert(!vfe480_plan_pix(false, 640, 480, 640, 480, ~15U, &p));
	assert(!vfe480_plan_pix(false, 640, 480, 640, 480, 640, NULL));
	assert(!vfe480_plan_pix(false, 65537, 480, 640, 480, 640, &p));
	assert(vfe480_plan_pix(false, 4096, 4096, 4096, 4096, 4096, &p));
	for (w = 0; w <= 650; w++) {
		for (h = 0; h <= 490; h++) {
			bool ok = vfe480_plan_pix(false, 640, 480, w, h, 656, &p);

			assert(ok == (w && h && w <= 640 && h <= 480 && !(w % 4) && !(h % 2)));
			if (!ok)
				continue;
			assert(!(p.hcrop & 3) && !(p.vcrop & 1));
			assert((p.hcrop >> 16) < 640 && (p.vcrop >> 16) < 480);
			assert((p.hcrop >> 16) + 1 - (p.hcrop & 65535) == w);
			assert((p.vcrop >> 16) + 1 - (p.vcrop & 65535) == h);
			assert(p.y_bytes == 656 * h && p.uv_bytes == 328 * h);
			count++;
		}
	}
	printf("PASS %u accepted of %u geometries\n", count, 651 * 491);
	return 0;
}
