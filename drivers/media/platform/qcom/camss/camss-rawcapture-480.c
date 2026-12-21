// SPDX-License-Identifier: GPL-2.0
/* Isolated one-shot Titan 480 experiment. No vb2 buffer is a DMA target. */
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/moduleparam.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <media/v4l2-mc.h>
#include "camss.h"
#include "camss-rawdump-480.h"

#define FRAME_BYTES (6 * SZ_1M)
#define GUARD_BYTES SZ_4K
#define ALLOC_BYTES (FRAME_BYTES + 2 * GUARD_BYTES)

static bool raw480_test;
module_param(raw480_test, bool, 0600);
MODULE_PARM_DESC(raw480_test, "Allow privileged SM8250 OV64B PIX one-shot test");

static bool raw480_link(struct media_pad *sink, struct media_pad *source)
{
	return media_pad_remote_pad_first(sink) == source &&
	       media_pad_remote_pad_unique(source) == sink;
}

bool raw480_pads_linked(struct media_pad *sink, struct media_pad *source)
{
	return raw480_link(sink, source);
}

bool raw480_test_enabled(void)
{
	return READ_ONCE(raw480_test);
}

void raw480_test_disable(void)
{
	WRITE_ONCE(raw480_test, false);
}

static int raw480_wait(struct vfe_device *vfe, struct raw480 *raw)
{
	void __iomem *base = vfe->base;
	u32 status, top, top2, overflow, size, violation;
	int ret;

	ret = readl_poll_timeout(base + 0xaa28, status, status & BIT(9),
				 200, 750000);
	top = readl(base + 0x54);
	top2 = readl(base + 0x5c);
	overflow = readl(base + 0xaa68);
	size = readl(base + 0xaa70);
	violation = readl(base + 0x74);
	dev_info(vfe->camss->dev,
		 "PIX bus=%#x top=%#x overflow=%#x size=%#x violation=%#x ipp=%#x\n",
		 status, top, overflow, size, violation,
		 readl(vfe->camss->csid[0].base + 0x254));
	dev_info(vfe->camss->dev,
		 "PIX top1=%#x top2=%#x rx=%#x ipp_irq=%#x camif=%#x diag=%#x\n",
		 readl(base + 0x58), top2, readl(vfe->camss->csid[0].base + 0x20),
		 readl(vfe->camss->csid[0].base + 0x30), readl(base + 0x2604),
		 readl(base + 0x68));
	if (!raw480_done(raw, status, ret || overflow || size ||
			 (top & 0x82000200) || (top2 & 0x30301f80)))
		return ret ?: -EIO;
	return 0;
}

/* Called with the pipeline pinned and vfe->stream_lock held. */
static int raw480_run(struct vfe_device *vfe, struct v4l2_subdev *sensor,
		      dma_addr_t addr, bool *quarantine)
{
	struct csid_device *csid = &vfe->camss->csid[0];
	struct v4l2_subdev *phy = &vfe->camss->csiphy[2].subdev;
	struct raw480 raw = {};
	void __iomem *base = vfe->base;
	int ret, stop, reset;

	if (vfe->stream_count || csid->phy.en_vc != BIT(0))
		return -EBUSY;
	ret = vfe_reset(vfe);
	if (ret)
		return ret;

	/* Poll latched status without the RDI ISR consuming the snapshot. */
	disable_irq(vfe->irq);
	writel(~0U, base + 0xaa20);
	writel(1, base + 0xaa30);
	writel(BIT(9), base + 0xaa18);
	dev_info(vfe->camss->dev,
		 "PIX version=%#x titan=%#x ipp=%#x cfg=%#x wm=%#x\n",
		 readl(base), readl(base + 4), readl(csid->base + 0x254),
		 readl(csid->base + 0x200), readl(base + 0xb600));
	raw480_rx(csid);
	ret = raw480_start(&raw, vfe, addr, FRAME_BYTES, 4096, &raw480_camif_ops);
	if (ret)
		goto halt;

	ret = v4l2_subdev_call(phy, video, s_stream, 1);
	if (ret)
		goto halt;
	ret = v4l2_subdev_call(sensor, video, s_stream, 1);
	if (!ret) {
		ret = raw480_wait(vfe, &raw);
		/* A boundary halt needs SOF/EOF from a still-running source. */
		stop = raw480_halt(&raw);
		if (stop)
			dev_err(vfe->camss->dev, "PIX live halt failed %d\n", stop);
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
	if (raw.owner) {
		stop = raw480_halt(&raw);
		if (stop)
			dev_err(vfe->camss->dev, "PIX halt failed %d\n", stop);
		if (!ret)
			ret = stop;
	}
	writel(0, base + 0xaa18);
	writel(~0U, base + 0xaa20);
	writel(1, base + 0xaa30);
	enable_irq(vfe->irq);
	reset = vfe_reset(vfe);
	synchronize_irq(vfe->irq);
	csid->phy.need_vc_update = true;
	if (reset) {
		*quarantine = true;
		dev_err(vfe->camss->dev, "PIX reset failed, retaining DMA allocation\n");
		return reset;
	}
	return ret;
}

long raw480_capture(struct camss_video *video, u64 destination)
{
	struct camss *camss = video->camss;
	struct vfe_device *vfe;
	struct media_pad *sensor_pad;
	struct v4l2_subdev *sensor;
	struct csid_device *csid;
	struct media_entity *entity = &video->vdev.entity;
	bool quarantine = false;
	dma_addr_t dma;
	u8 *buf;
	int ret;

	if (!READ_ONCE(raw480_test) || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (camss->res->version != CAMSS_8250)
		return -ENODEV;
	vfe = &camss->vfe[0];
	csid = &camss->csid[0];
	if (video != &vfe->line[0].video_out || !destination)
		return -EINVAL;

	mutex_lock(&video->q_lock);
	ret = -EBUSY;
	if (vb2_is_busy(&video->vb2_q))
		goto unlock;
	ret = video_device_pipeline_alloc_start(&video->vdev);
	if (ret)
		goto unlock;
	ret = -ENOLINK;
	if (!raw480_link(&vfe->line[0].subdev.entity.pads[0],
			 &csid->pads[MSM_CSID_PAD_FIRST_SRC]) ||
	    !raw480_link(&csid->pads[0], &camss->csiphy[2].subdev.entity.pads[1]))
		goto unpin;
	sensor_pad = camss_find_sensor_pad(entity);
	if (!sensor_pad || strncmp(sensor_pad->entity->name, "ov64b ", 6))
		goto unpin;
	sensor = media_entity_to_v4l2_subdev(sensor_pad->entity);
	ret = v4l2_pipeline_pm_get(entity);
	if (ret)
		goto unpin;
	buf = dma_alloc_coherent(camss->dev, ALLOC_BYTES, &dma, GFP_KERNEL);
	if (!buf) {
		ret = -ENOMEM;
		goto power;
	}
	memset(buf, 0xa5, ALLOC_BYTES);
	mutex_lock(&vfe->stream_lock);
	ret = raw480_run(vfe, sensor, dma + GUARD_BYTES, &quarantine);
	mutex_unlock(&vfe->stream_lock);
	if (quarantine) {
		WRITE_ONCE(raw480_test, false);
		goto power;
	}
	if (!ret && (memchr_inv(buf, 0xa5, GUARD_BYTES) ||
		     memchr_inv(buf + GUARD_BYTES + FRAME_BYTES, 0xa5, GUARD_BYTES)))
		ret = -EOVERFLOW;
	if (!ret && !memchr_inv(buf + GUARD_BYTES, 0xa5, FRAME_BYTES))
		ret = -ENODATA;
	if (!ret && copy_to_user(u64_to_user_ptr(destination), buf + GUARD_BYTES, FRAME_BYTES))
		ret = -EFAULT;
	dma_free_coherent(camss->dev, ALLOC_BYTES, buf, dma);
power:
	v4l2_pipeline_pm_put(entity);
unpin:
	video_device_pipeline_stop(&video->vdev);
unlock:
	mutex_unlock(&video->q_lock);
	return ret;
}
