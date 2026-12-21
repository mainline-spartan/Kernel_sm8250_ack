// SPDX-License-Identifier: GPL-2.0
/* SM8250 full IFE, exclusive OV64B IPP -> pixel RAW_DUMP, one frame. */
#include <linux/iopoll.h>
#include "camss.h"
#include "camss-rawdump-480.h"
#include "camss-vfe-480-pix.h"

#define RAW_WIDTH	2048U
#define RAW_HEIGHT	1536U
#define IPP_CFG0	0x200
#define IPP_CFG1	0x204
#define IPP_CTRL	0x208
#define IPP_HCROP	0x21c
#define IPP_VCROP	0x220
#define IPP_STATUS	0x254
#define IPP_RECOVERY	0x2d0
#define IPP_ENABLE	BIT(31)
#define IPP_RAW10	((0x2bU << 16) | (2U << 12))
#define IPP_STORE_CROP	(BIT(7) | BIT(6) | BIT(5))
#define IPP_MEASURE	(BIT(1) | BIT(0))
#define WM10_BASE	0xb600
#define WM10_DONE	BIT(9)
#define WM10_PLAIN16_10	(5U | BIT(4))

/* Only VC0/CID0, decoded RAW10. Leave the receiver halted until WM is ready. */
void raw480_ipp_setup(void __iomem *base, const struct vfe480_pix_plan *crop)
{
	u32 cfg = IPP_RAW10 | IPP_STORE_CROP | IPP_MEASURE;

	writel(cfg, base + IPP_CFG0);
	writel(readl(base + IPP_CFG1) | 2, base + IPP_CFG1);
	writel(crop->hcrop, base + IPP_HCROP);
	writel(crop->vcrop, base + IPP_VCROP);
	/* Frame, IRQ, pixel and line drop pattern/period pairs. */
	writel(0, base + 0x20c);
	writel(1, base + 0x210);
	writel(0, base + 0x214);
	writel(1, base + 0x218);
	writel(0, base + 0x224);
	writel(1, base + 0x228);
	writel(0, base + 0x22c);
	writel(1, base + 0x230);
	writel(9, base + IPP_RECOVERY);
	writel(cfg | IPP_ENABLE, base + IPP_CFG0);
}

static void raw480_wm(void __iomem *wm, u32 addr, u32 stride)
{
	writel(0xf, wm + 0x64); /* burst limit */
	writel(RAW_HEIGHT << 16 | RAW_WIDTH, wm + 0x0c);
	writel(0, wm + 0x10);
	writel(stride, wm + 0x14);
	writel(WM10_PLAIN16_10, wm + 0x18);
	writel(0, wm + 0x30); /* IRQ subsample period */
	writel(1, wm + 0x34);
	writel(0, wm + 0x38); /* frame drop period */
	writel(1, wm + 0x3c);
	writel(stride * RAW_HEIGHT, wm + 0x08);
	writel(addr, wm + 0x04);
	writel(1, wm);
}

/*
 * Diagnostic use only until the PP mux, raw tap and update mask are
 * verified. Do not substitute a fourth RDI or expose a userspace switch.
 */
int raw480_start(struct raw480 *raw, struct vfe_device *vfe, u64 addr,
		 u32 capacity, u32 stride, const struct raw480_ops *ops)
{
	struct vfe480_pix_plan crop;
	struct csid_device *csid;
	u32 bytes;
	int ret;

	if (!ops || !ops->prepare_tap || !ops->latch)
		return -EOPNOTSUPP;

	if (raw->state != RAW480_IDLE || vfe->stream_count)
		return -EBUSY;
	if (vfe->camss->res->version != CAMSS_8250 || vfe->id || vfe_is_lite(vfe))
		return -EOPNOTSUPP;

	csid = &vfe->camss->csid[0];
	if (csid_is_lite(csid) || csid->phy.csiphy_id != 2 ||
	    csid->phy.en_vc != BIT(0) || csid->testgen.enabled || csid->tpg_linked)
		return -EOPNOTSUPP;
	if (csid->fmt[MSM_CSID_PAD_SINK].code != MEDIA_BUS_FMT_SBGGR10_1X10 ||
	    csid->fmt[MSM_CSID_PAD_SINK].width != 4624 ||
	    csid->fmt[MSM_CSID_PAD_SINK].height != 3468)
		return -EINVAL;

	/* Exact pitch until WM10 padding has been validated on this revision. */
	if (stride != RAW_WIDTH * 2 || !addr || (addr & 15))
		return -EINVAL;
	bytes = stride * RAW_HEIGHT;
	if (capacity < bytes || addr > U32_MAX - (bytes - 1))
		return -ERANGE;
	if (!vfe480_plan_pix(false, 4624, 3468, RAW_WIDTH, RAW_HEIGHT,
			     RAW_WIDTH, &crop))
		return -EINVAL;

	if (!(readl(csid->base + IPP_STATUS) & BIT(0)) ||
	    (readl(csid->base + IPP_CFG0) & IPP_ENABLE) ||
	    (readl(vfe->base + WM10_BASE) & BIT(0)))
		return -EBUSY;

	ret = ops->prepare_tap(vfe);
	if (ret)
		return ret;

	raw480_ipp_setup(csid->base, &crop);
	raw480_wm(vfe->base + WM10_BASE, addr, stride);
	raw->owner = vfe;
	ret = ops->latch(vfe);
	if (ret) {
		raw->state = RAW480_FAULT;
		return ret;
	}
	raw->state = RAW480_RUNNING;
	writel(1, csid->base + IPP_CTRL);
	return 0;
}

/* Caller supplies latched error state along with the bus IRQ snapshot. */
bool raw480_done(struct raw480 *raw, u32 bus_status, bool error)
{
	if (raw->state != RAW480_RUNNING)
		return false;
	if (error) {
		raw->state = RAW480_FAULT;
		return false;
	}
	if (!(bus_status & WM10_DONE))
		return false;

	raw->state = RAW480_COMPLETE;
	return true;
}

int raw480_halt(struct raw480 *raw)
{
	void __iomem *base;
	u32 val;
	int ret;

	if (raw->state == RAW480_IDLE)
		return -EINVAL;
	base = raw->owner->camss->csid[0].base;
	writel(readl(base + IPP_CTRL) & ~3U, base + IPP_CTRL);
	ret = readl_poll_timeout(base + IPP_STATUS, val, val & BIT(0), 1000, 100000);
	if (ret) {
		raw->state = RAW480_FAULT;
		return ret;
	}
	writel(0, raw->owner->base + WM10_BASE);
	writel(readl(base + IPP_CFG0) & ~IPP_ENABLE, base + IPP_CFG0);
	raw->owner = NULL;
	raw->state = RAW480_IDLE;
	return 0;
}

/*
 * CAMIFRaw is output 3 in the SM8250 CamX port table. CORE_CFG_1
 * selects the raw tap in bits 1:0 (CAMIF=0, LSC=1, GTM=2).
 * Single IFE only, after reset. IPP already supplied the crop.
 */
static int raw480_camif(struct vfe_device *vfe)
{
	void __iomem *base = vfe->base;

	writel(0x78000000, base + 0x2c); /* unused DS paths bypassed */
	writel(0x10, base + 0x30); /* CAMIF tap, no DSP */
	writel(0x101, base + 0x2660); /* CAMIF + IFE output, RGGB */
	writel(0, base + 0x2670);
	writel(0, base + 0x2674);
	writel(0, base + 0x2678);
	writel(~0U, base + 0x267c);
	writel((20U << 16) | ((RAW_HEIGHT - 1) / 4), base + 0x2680);

	/*
	 * Clamp before WM10 packing. A 10-bit ceiling here clips RAW10
	 * to 63 on Titan 480. Keep all 14 internal bits, no extra shift.
	 */
	writel(0xc01, base + 0x4260);
	writel(RAW_WIDTH - 1, base + 0x4268);
	writel(RAW_HEIGHT - 1, base + 0x426c);
	writel(16383U << 16, base + 0x4270);
	writel(6, base + 0x4274);
	writel(0x3ffffff, base + 0xaa08);
	return 0;
}

static int raw480_latch(struct vfe_device *vfe)
{
	/* Downstream VFE480 PP CAMIF reg_update_cmd_data. */
	writel(0x41, vfe->base + 0x34);
	return 0;
}

const struct raw480_ops raw480_camif_ops = {
	.prepare_tap = raw480_camif,
	.latch = raw480_latch,
};
