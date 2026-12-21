// SPDX-License-Identifier: GPL-2.0
/*
 * Isolated one-shot Titan 480 FULL (video) output experiment.
 *
 * Lab interface for bringing up the IFE pixel pipeline: CSID0 IPP crops the
 * OV64B frame, userspace supplies the pixel pipeline module programming
 * (bounded to the core configuration words and the CAMIF/PP register window),
 * and WM0 (Y) / WM1 (C) write one frame into a coherent kernel buffer that is
 * copied out after a clean halt. Shares the gating of the RAW_DUMP experiment:
 * raw480_test must be set, CAP_SYS_ADMIN, idle OV64B graph on VFE0 line 0.
 */
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <media/v4l2-mc.h>
#include "camss.h"
#include "camss-rawdump-480.h"
#include "camss-vfe-480-pix.h"

#define PIX_WIDTH	2048U
#define PIX_HEIGHT	1536U
#define PIX_MAX_BYTES	(33 * SZ_1M)	/* full 16-bit raw frame fits */
#define PIX_GUARD	SZ_4K
#define IPP_CTRL	0x208
#define IPP_STATUS	0x254
#define IPP_CFG0	0x200
#define IPP_ENABLE	BIT(31)
#define BUS_IRQ_MASK0	0xaa18
#define BUS_IRQ_CLEAR0	0xaa20
#define BUS_IRQ_STATUS0	0xaa28
#define BUS_IRQ_GCLEAR	0xaa30
#define WM0_BASE	0xac00
#define WM1_BASE	0xad00
#define FULL_DONE	BIT(6)	/* composite group 0: WM0/WM1 */
/* Statistics write masters 12..20 (HDR BE .. BF), one kernel-owned slot each. */
#define STATS_WM_FIRST	12U
#define STATS_WM_NUM	9U
#define STATS_WM_BASE(n)	(0xac00 + 0x100 * (n))
#define STATS_SLOT	SZ_512K
#define STATS_BYTES	(STATS_WM_NUM * STATS_SLOT)

static bool pix480_reg_allowed(u32 off, bool stats)
{
	bool read = off & PIX480_FULL_READ;
	u32 wm;

	off &= ~PIX480_FULL_READ;
	if (off & 3)
		return false;
	/* Top status/debug may be read; core clock gating overrides written. */
	if ((read && off < 0x100) || off == 0x20 || off == 0x94)
		return true;
	/* CORE_CFG_0/1, CAMIF + pixel pipeline and the statistics modules. */
	if (off == 0x2c || off == 0x30 || (off >= 0x2600 && off <= 0x8ffc))
		return true;
	/* Statistics WMs: everything but the addresses the kernel owns. */
	if (!stats || off < STATS_WM_BASE(STATS_WM_FIRST) ||
	    off >= STATS_WM_BASE(STATS_WM_FIRST + STATS_WM_NUM))
		return false;
	wm = off & 0xff;
	return wm != 0x04 && wm != 0x08 && (wm < 0x20 || wm > 0x28);
}

static void pix480_stats_wm(void __iomem *base, dma_addr_t addr)
{
	unsigned int n;

	for (n = 0; n < STATS_WM_NUM; n++) {
		void __iomem *wm = base + STATS_WM_BASE(STATS_WM_FIRST + n);

		writel(0, wm);				/* userspace enables it */
		writel(0xf, wm + 0x64);
		writel(0, wm + 0x0c);
		writel(1, wm + 0x14);
		writel(0, wm + 0x18);
		writel(0, wm + 0x28);			/* no frame header */
		writel(0, wm + 0x30);
		writel(1, wm + 0x34);
		writel(0, wm + 0x38);
		writel(1, wm + 0x3c);
		writel(0, wm + 0x08);			/* one frame: no increment */
		writel(addr + n * STATS_SLOT, wm + 0x04);
	}
}

static void pix480_wm(void __iomem *wm, u32 addr, u32 width, u32 height,
		      u32 stride, u32 packer)
{
	writel(0xf, wm + 0x64);			/* burst limit */
	writel(height << 16 | width, wm + 0x0c);
	writel(0, wm + 0x10);
	writel(stride, wm + 0x14);
	writel(packer, wm + 0x18);
	writel(0, wm + 0x30);			/* IRQ subsample period/pattern */
	writel(1, wm + 0x34);
	writel(0, wm + 0x38);			/* frame drop period/pattern */
	writel(1, wm + 0x3c);
	writel(stride * height, wm + 0x08);	/* frame increment */
	writel(addr, wm + 0x04);
	writel(1, wm);				/* enable, frame based */
}

/* Defaults for a single full IFE fed by IPP. Userspace overrides follow. */
static void pix480_camif(void __iomem *base, u32 in_h)
{
	writel(0x78000000, base + 0x2c);
	writel(0, base + 0x30);			/* no RAW_DUMP tap */
	writel(0x101, base + 0x2660);		/* CAMIF + IFE output, RGGB */
	writel(0, base + 0x2670);
	writel(0, base + 0x2674);
	writel(0, base + 0x2678);
	writel(~0U, base + 0x267c);
	writel((20U << 16) | ((in_h - 1) / 4), base + 0x2680);
	writel(0x3ffffff, base + 0xaa08);	/* WM clock gating override */
}

static int pix480_halt(struct vfe_device *vfe, bool *running)
{
	void __iomem *csid = vfe->camss->csid[0].base;
	u32 val;
	int ret;

	if (!*running)
		return 0;
	writel(readl(csid + IPP_CTRL) & ~3U, csid + IPP_CTRL);
	ret = readl_poll_timeout(csid + IPP_STATUS, val, val & BIT(0), 1000, 100000);
	writel(0, vfe->base + WM0_BASE);
	writel(0, vfe->base + WM1_BASE);
	for (val = 0; val < STATS_WM_NUM; val++)
		writel(0, vfe->base + STATS_WM_BASE(STATS_WM_FIRST + val));
	writel(readl(csid + IPP_CFG0) & ~IPP_ENABLE, csid + IPP_CFG0);
	*running = false;
	return ret;
}

static void pix480_snapshot(struct vfe_device *vfe, struct pix480_full_req *req)
{
	void __iomem *base = vfe->base, *csid = vfe->camss->csid[0].base;

	req->result[0] = readl(base + BUS_IRQ_STATUS0);
	req->result[1] = readl(base + 0xaa2c);		/* bus status 1 */
	req->result[2] = readl(base + 0x54);		/* top status 0..2 */
	req->result[3] = readl(base + 0x58);
	req->result[4] = readl(base + 0x5c);
	req->result[5] = readl(base + 0xaa68);		/* overflow */
	req->result[6] = readl(base + 0xaa70);		/* image size violation */
	req->result[7] = readl(base + 0x74);		/* PP violation id */
	req->result[8] = readl(csid + IPP_STATUS);
	req->result[9] = readl(csid + 0x20);		/* RX IRQ status */
	req->result[10] = readl(csid + 0x30);		/* IPP IRQ status */
	req->result[11] = readl(base + 0x2604);		/* CAMIF status */
	req->result[12] = readl(base + 0x68);		/* diag */
	req->result[13] = readl(base + 0xaa64);		/* CCIF violation */
}

/* Called with the pipeline pinned and vfe->stream_lock held. */
static int pix480_run(struct vfe_device *vfe, struct v4l2_subdev *sensor,
		      struct pix480_full_req *req, u32 (*regs)[2],
		      u32 in_w, u32 in_h, dma_addr_t addr, dma_addr_t stats,
		      bool *quarantine)
{
	struct csid_device *csid = &vfe->camss->csid[0];
	struct v4l2_subdev *phy = &vfe->camss->csiphy[2].subdev;
	void __iomem *base = vfe->base;
	struct vfe480_pix_plan crop;
	bool running = false;
	u32 y_bytes = req->stride * req->height, status, cgc0 = 0, cgc1 = 0;
	int ret, stop, reset;
	unsigned int i;

	if (vfe->stream_count || csid->phy.en_vc != BIT(0))
		return -EBUSY;
	if (csid_is_lite(csid) || csid->phy.csiphy_id != 2 ||
	    csid->testgen.enabled || csid->tpg_linked)
		return -EOPNOTSUPP;
	if (csid->fmt[MSM_CSID_PAD_SINK].code != MEDIA_BUS_FMT_SBGGR10_1X10 ||
	    csid->fmt[MSM_CSID_PAD_SINK].width != 4624 ||
	    csid->fmt[MSM_CSID_PAD_SINK].height != 3468)
		return -EINVAL;
	/* Centred input crop (in sensor pixels); keep Bayer phase and RAW10 groups. */
	crop.hcrop = ((4624 - in_w) / 2) & ~3U;
	crop.vcrop = ((3468 - in_h) / 2) & ~1U;
	crop.hcrop |= (crop.hcrop + in_w - 1) << 16;
	crop.vcrop |= (crop.vcrop + in_h - 1) << 16;

	ret = vfe_reset(vfe);
	if (ret)
		return ret;
	disable_irq(vfe->irq);
	writel(~0U, base + BUS_IRQ_CLEAR0);
	writel(1, base + BUS_IRQ_GCLEAR);
	/* The IRQ line is off: unmask all so the status shows every group. */
	writel(stats ? ~0U : FULL_DONE, base + BUS_IRQ_MASK0);
	raw480_rx(csid);

	ret = -EBUSY;
	if (!(readl(csid->base + IPP_STATUS) & BIT(0)) ||
	    (readl(csid->base + IPP_CFG0) & IPP_ENABLE) ||
	    (readl(base + WM0_BASE) & BIT(0)) || (readl(base + WM1_BASE) & BIT(0)))
		goto restore;

	pix480_camif(base, in_h);
	cgc0 = readl(base + 0x20);
	cgc1 = readl(base + 0x94);
	if (stats)
		pix480_stats_wm(base, stats);
	/* In order; an offset with bit 0 set reads the register back instead. */
	for (i = 0; i < req->nregs; i++) {
		if (regs[i][0] & PIX480_FULL_READ)
			regs[i][1] = readl(base + (regs[i][0] & ~PIX480_FULL_READ));
		else
			writel(regs[i][1], base + regs[i][0]);
	}
	raw480_ipp_setup(csid->base, &crop);
	pix480_wm(base + WM0_BASE, addr, req->width, req->height, req->stride,
		  req->packer);
	if (req->flags & PIX480_FULL_C)
		pix480_wm(base + WM1_BASE, addr + y_bytes, req->width,
			  req->height / 2, req->stride, req->packer);
	running = true;
	writel(req->rup ?: 0x41, base + 0x34);
	writel(1, csid->base + IPP_CTRL);

	ret = v4l2_subdev_call(phy, video, s_stream, 1);
	if (ret)
		goto halt;
	ret = v4l2_subdev_call(sensor, video, s_stream, 1);
	if (!ret) {
		ret = readl_poll_timeout(base + BUS_IRQ_STATUS0, status,
					 status & FULL_DONE, 200, 750000);
		/* Optionally let a second frame through (same buffers, overwritten). */
		if (!ret && (req->flags & PIX480_FULL_TWO)) {
			writel(~0U, base + BUS_IRQ_CLEAR0);
			writel(1, base + BUS_IRQ_GCLEAR);
			/* Each WM consumes one address per frame: re-arm, then update. */
			writel(addr, base + WM0_BASE + 0x04);
			if (req->flags & PIX480_FULL_C)
				writel(addr + y_bytes, base + WM1_BASE + 0x04);
			if (stats)
				for (i = 0; i < STATS_WM_NUM; i++)
					writel(stats + i * STATS_SLOT, base +
					       STATS_WM_BASE(STATS_WM_FIRST + i) + 0x04);
			writel(req->rup ?: 0x41, base + 0x34);
			ret = readl_poll_timeout(base + BUS_IRQ_STATUS0, status,
						 status & FULL_DONE, 200, 750000);
		}
		if (stats)	/* statistics complete around the end of frame */
			usleep_range(20000, 25000);
		pix480_snapshot(vfe, req);
		/* A boundary halt needs SOF/EOF from a still-running source. */
		stop = pix480_halt(vfe, &running);
		if (!ret)
			ret = stop;
		stop = v4l2_subdev_call(sensor, video, s_stream, 0);
		if (!ret)
			ret = stop;
	}
	stop = v4l2_subdev_call(phy, video, s_stream, 0);
	if (!ret)
		ret = stop;
halt:
	stop = pix480_halt(vfe, &running);
	if (!ret)
		ret = stop;
restore:
	writel(0, base + BUS_IRQ_MASK0);
	writel(~0U, base + BUS_IRQ_CLEAR0);
	writel(1, base + BUS_IRQ_GCLEAR);
	writel(cgc0, base + 0x20);
	writel(cgc1, base + 0x94);
	enable_irq(vfe->irq);
	reset = vfe_reset(vfe);
	synchronize_irq(vfe->irq);
	csid->phy.need_vc_update = true;
	if (reset) {
		*quarantine = true;
		dev_err(vfe->camss->dev, "PIX FULL reset failed, retaining DMA allocation\n");
		return reset;
	}
	dev_info(vfe->camss->dev,
		 "PIX FULL %d bus=%#x top=%#x/%#x/%#x ovf=%#x size=%#x viol=%#x ipp=%#x\n",
		 ret, req->result[0], req->result[2], req->result[3], req->result[4],
		 req->result[5], req->result[6], req->result[7], req->result[10]);
	return ret;
}

long pix480_full_capture(struct camss_video *video, struct pix480_full_req *req)
{
	struct camss *camss = video->camss;
	struct media_entity *entity = &video->vdev.entity;
	struct media_pad *sensor_pad;
	struct v4l2_subdev *sensor;
	struct vfe_device *vfe;
	struct csid_device *csid;
	bool quarantine = false;
	u32 (*regs)[2] = NULL;
	size_t regs_len;
	u32 y_bytes, total, in_w, in_h, stats_len;
	size_t alloc, img;
	dma_addr_t dma;
	unsigned int i;
	u8 *buf;
	long ret;

	if (!raw480_test_enabled() || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (camss->res->version != CAMSS_8250)
		return -ENODEV;
	vfe = &camss->vfe[0];
	csid = &camss->csid[0];
	if (video != &vfe->line[0].video_out || !req->dst)
		return -EINVAL;
	/* reserved = input crop, width | height << 16; 0 = 2048x1536. */
	in_w = req->reserved ? req->reserved & 0xffff : PIX_WIDTH;
	in_h = req->reserved ? req->reserved >> 16 : PIX_HEIGHT;
	if (in_w < 64 || in_w > 4624 || (in_w & 3) || in_h < 64 || in_h > 3468 ||
	    (in_h & 1))
		return -EINVAL;
	if (req->nregs > PIX480_FULL_MAX_REGS || req->packer > 0x1f ||
	    !req->width || req->width > in_w || !req->height ||
	    req->height > in_h || (req->height & 1) ||
	    req->stride < req->width || req->stride > 16384 || (req->stride & 15))
		return -EINVAL;
	y_bytes = req->stride * req->height;
	total = y_bytes + ((req->flags & PIX480_FULL_C) ? y_bytes / 2 : 0);
	if (total > PIX_MAX_BYTES)
		return -ERANGE;
	stats_len = (req->flags & PIX480_FULL_STATS) ? STATS_BYTES : 0;
	img = PAGE_ALIGN(total);
	alloc = img + stats_len + 2 * PIX_GUARD;
	regs_len = array_size(req->nregs, sizeof(*regs));
	if (req->nregs) {
		regs = vmemdup_user(u64_to_user_ptr(req->regs), regs_len);
		if (IS_ERR(regs))
			return PTR_ERR(regs);
	}
	for (i = 0; i < req->nregs; i++) {
		if (!pix480_reg_allowed(regs[i][0], stats_len)) {
			kvfree(regs);
			return -EACCES;
		}
	}
	memset(req->result, 0, sizeof(req->result));

	mutex_lock(&video->q_lock);
	ret = -EBUSY;
	if (vb2_is_busy(&video->vb2_q))
		goto unlock;
	ret = video_device_pipeline_alloc_start(&video->vdev);
	if (ret)
		goto unlock;
	ret = -ENOLINK;
	if (!raw480_pads_linked(&vfe->line[0].subdev.entity.pads[0],
				&csid->pads[MSM_CSID_PAD_FIRST_SRC]) ||
	    !raw480_pads_linked(&csid->pads[0],
				&camss->csiphy[2].subdev.entity.pads[1]))
		goto unpin;
	sensor_pad = camss_find_sensor_pad(entity);
	if (!sensor_pad || strncmp(sensor_pad->entity->name, "ov64b ", 6))
		goto unpin;
	sensor = media_entity_to_v4l2_subdev(sensor_pad->entity);
	ret = v4l2_pipeline_pm_get(entity);
	if (ret)
		goto unpin;
	buf = dma_alloc_coherent(camss->dev, alloc, &dma, GFP_KERNEL);
	if (!buf) {
		ret = -ENOMEM;
		goto power;
	}
	if (dma + alloc - 1 > U32_MAX) {
		ret = -ERANGE;
		goto free;
	}
	memset(buf, 0xa5, alloc);
	mutex_lock(&vfe->stream_lock);
	ret = pix480_run(vfe, sensor, req, regs, in_w, in_h, dma + PIX_GUARD,
			 stats_len ? dma + PIX_GUARD + img : 0, &quarantine);
	mutex_unlock(&vfe->stream_lock);
	if (quarantine) {
		raw480_test_disable();
		goto power;
	}
	if (!ret && (memchr_inv(buf, 0xa5, PIX_GUARD) ||
		     memchr_inv(buf + alloc - PIX_GUARD, 0xa5, PIX_GUARD)))
		ret = -EOVERFLOW;
	if (!ret && !memchr_inv(buf + PIX_GUARD, 0xa5, total))
		ret = -ENODATA;
	/* Copy the frame out even on timeout: partial output aids bring-up. */
	if ((!ret || ret == -ETIMEDOUT) &&
	    copy_to_user(u64_to_user_ptr(req->dst), buf + PIX_GUARD, total))
		ret = -EFAULT;
	/* Statistics follow the image in the user buffer, at dst + total. */
	if ((!ret || ret == -ETIMEDOUT) && stats_len &&
	    copy_to_user(u64_to_user_ptr(req->dst) + total, buf + PIX_GUARD + img,
			 stats_len))
		ret = -EFAULT;
	/*
	 * The V4L2 core copies the request (and its status snapshot) back only
	 * on success: report a missing completion through result[15] instead.
	 */
	if (ret == -ETIMEDOUT) {
		req->result[15] = 1;
		ret = 0;
	}
	/* Return the read-back values in place. */
	if (!ret && req->nregs &&
	    copy_to_user(u64_to_user_ptr(req->regs), regs, regs_len))
		ret = -EFAULT;
free:
	dma_free_coherent(camss->dev, alloc, buf, dma);
power:
	v4l2_pipeline_pm_put(entity);
unpin:
	video_device_pipeline_stop(&video->vdev);
unlock:
	mutex_unlock(&video->q_lock);
	kvfree(regs);
	return ret;
}
