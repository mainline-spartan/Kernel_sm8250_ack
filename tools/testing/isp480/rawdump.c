// SPDX-License-Identifier: GPL-2.0
/* Host fixture. run-rawdump.sh includes the actual driver with mocked MMIO. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <linux/media-bus-format.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define __iomem
#define U32_MAX UINT32_MAX
#define BIT(n) (1U << (n))
#define CAMSS_8250 8250
#define MSM_CSID_PAD_SINK 0
struct csid_device {
	void *base;
	bool lite, tpg_linked;
	struct { bool enabled; } testgen;
	struct { unsigned int csiphy_id, en_vc; } phy;
	struct { unsigned int code, width, height; } fmt[1];
};
struct vfe_device {
	void *base;
	bool lite;
	unsigned int id, stream_count;
	struct {
		struct csid_device *csid;
		struct { int version; } *res;
	} *camss;
};
#define csid_is_lite(c) ((c)->lite)
#define vfe_is_lite(v) ((v)->lite)

static u32 ipp[0x300 / 4], bus[0xb700 / 4];
static unsigned int writes;
static bool latched, fail_latch, fail_tap;
#define I(off) ipp[(off) / 4]
#define V(off) bus[(off) / 4]
#define readl(ptr) (*(u32 *)(ptr))
#define readl_poll_timeout(ptr, val, cond, delay, limit) \
	((val) = readl(ptr), (cond) ? 0 : -ETIMEDOUT)

static void writel(u32 val, void *ptr)
{
	uintptr_t c = (uintptr_t)ptr - (uintptr_t)ipp;
	uintptr_t v = (uintptr_t)ptr - (uintptr_t)bus;

	assert(!(c & 3));
	assert((c >= 0x200 && c <= 0x2d0) || (v >= 0xb600 && v <= 0xb664) ||
	       v == 0x2c || v == 0x30 || v == 0x34 || v == 0xaa08 ||
	       (v >= 0x2660 && v <= 0x2680) || (v >= 0x4260 && v <= 0x4274));
	if (v == 0x34) {
		assert(val == 0x41 && V(0xb600) == 1 && !I(0x208));
		latched = true;
	}
	if (c == 0x208 && val)
		assert(latched && V(0xb600) && V(0xb604));
	if (v == 0xb600 && val)
		assert(V(0xb604) && V(0xb608) && V(0xb618));
	*(u32 *)ptr = val;
	writes++;
}

#include "rawdump-under-test.inc"

static int tap(struct vfe_device *vfe)
{
	assert(vfe->base == bus);
	return fail_tap ? -EIO : 0;
}

static int latch(struct vfe_device *vfe)
{
	assert(vfe->base == bus && V(0xb600) && !I(0x208));
	latched = !fail_latch;
	return fail_latch ? -EIO : 0;
}

int main(void)
{
	struct raw480 raw = {0};
	struct raw480_ops ops = { tap, latch };
	struct csid_device cs = {
		.base = ipp, .phy.csiphy_id = 2, .phy.en_vc = 1,
		.fmt = {{ MEDIA_BUS_FMT_SBGGR10_1X10, 4624, 3468 }},
	};
	struct vfe_device v = { .base = bus };
	typeof(*v.camss->res) res = { CAMSS_8250 };
	typeof(*v.camss) cam = { &cs, &res };

	v.camss = &cam;
	I(0x254) = 1;
#define START(a, b, s) raw480_start(&raw, &v, a, b, s, &ops)
#define BEGIN() START(0x100000, 0x600000, 4096)
	assert(raw480_start(&raw, &v, 0x100000, 0x600000, 4096, NULL) == -EOPNOTSUPP);
	assert(raw480_halt(&raw) == -EINVAL);
	assert(START(0x100001, 0x600000, 4096) == -EINVAL);
	assert(START(0xffa00010, 0x600000, 4096) == -ERANGE);
	assert(START(0x100000000ULL, 0x600000, 4096) == -ERANGE);
	assert(START(0x100000, 0x5fffff, 4096) == -ERANGE);
	assert(START(0x100000, 0x600000, 2048) == -EINVAL);
#define REJECT(field, bad, good, err) do { field = bad; assert(BEGIN() == -err); field = good; } while (0)
	REJECT(v.lite, true, false, EOPNOTSUPP);
	REJECT(cs.lite, true, false, EOPNOTSUPP);
	REJECT(v.id, 1, 0, EOPNOTSUPP);
	REJECT(res.version, 845, CAMSS_8250, EOPNOTSUPP);
	REJECT(cs.phy.csiphy_id, 3, 2, EOPNOTSUPP);
	REJECT(cs.phy.en_vc, 3, 1, EOPNOTSUPP);
	REJECT(cs.testgen.enabled, true, false, EOPNOTSUPP);
	REJECT(cs.fmt[0].code, MEDIA_BUS_FMT_SRGGB10_1X10, MEDIA_BUS_FMT_SBGGR10_1X10, EINVAL);
	REJECT(cs.fmt[0].width, 1600, 4624, EINVAL);
	REJECT(v.stream_count, 1, 0, EBUSY);
	REJECT(I(0x254), 0, 1, EBUSY);
	REJECT(I(0x200), BIT(31), 0, EBUSY);
	REJECT(V(0xb600), 1, 0, EBUSY);
	REJECT(fail_tap, true, false, EIO);
	assert(!writes);
	assert(BEGIN() == 0 && raw.state == RAW480_RUNNING);
	assert(BEGIN() == -EBUSY);
	assert(I(0x200) == 0x802b20e3 && I(0x208) == 1);
	assert(I(0x21c) == 0x0d070508 && I(0x220) == 0x09c503c6);
	assert(V(0xb60c) == 0x06000800 && V(0xb614) == 4096);
	assert(V(0xb618) == 0x15 && V(0xb608) == 6291456);
	assert(V(0xb604) == 0x100000 && V(0xb600) == 1);
	for (unsigned int i = 0; i < 32; i++)
		if (i != 9)
			assert(!raw480_done(&raw, BIT(i), false));
	assert(raw480_done(&raw, BIT(9), false));
	assert(!raw480_done(&raw, BIT(9), false));
	I(0x254) = 0;
	assert(raw480_halt(&raw) == -ETIMEDOUT && raw.owner == &v);
	assert(raw.state == RAW480_FAULT && V(0xb600) == 1);
	I(0x254) = 1;
	assert(!raw480_halt(&raw) && !V(0xb600) && !raw.owner);
	assert(!(I(0x200) & BIT(31)));
	fail_latch = true;
	assert(BEGIN() == -EIO && raw.state == RAW480_FAULT && !I(0x208));
	assert(!raw480_halt(&raw));
	fail_latch = false;
	assert(!START(0xffa00000, 0x600000, 4096));
	assert(!raw480_done(&raw, BIT(9), true) && raw.state == RAW480_FAULT);
	assert(!raw480_halt(&raw));
	latched = false;
	assert(!raw480_start(&raw, &v, 0x100000, 0x600000, 4096, &raw480_camif_ops));
	assert(latched && V(0x30) == 0x10 && V(0x2660) == 0x101);
	assert(V(0x2680) == 0x14017f && V(0x4260) == 0xc01);
	assert(V(0x4268) == 2047 && V(0x426c) == 1535);
	assert(V(0x4270) == 0x3fff0000 && V(0x4274) == 6);
	assert(raw480_done(&raw, BIT(9), false));
	assert(!raw480_halt(&raw));
	puts("PASS CAMIFRaw tap, crop, clamp, PP latch before resume");
	puts("PASS RAW_DUMP guards, IPP, WM10, DMA bounds, IRQ, errors and stop");
}
