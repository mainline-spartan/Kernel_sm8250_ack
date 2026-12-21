/* SPDX-License-Identifier: GPL-2.0 */
#ifndef CAMSS_RAWDUMP_480_H
#define CAMSS_RAWDUMP_480_H

#include <linux/types.h>

struct vfe_device;
struct csid_device;
struct camss_video;

enum raw480_state {
	RAW480_IDLE,
	RAW480_RUNNING,
	RAW480_COMPLETE,
	RAW480_FAULT,
};

/* Device-specific tap programming is required before any IPP transaction. */
struct raw480_ops {
	int (*prepare_tap)(struct vfe_device *vfe);
	int (*latch)(struct vfe_device *vfe);
};

extern const struct raw480_ops raw480_camif_ops;

struct raw480 {
	enum raw480_state state;
	struct vfe_device *owner;
};

/*
 * Exclusive, powered CSID0 + VFE0, stopped sensor, one mapped buffer.
 * Caller serializes start/stop, owns the IRQ masks and acknowledges status.
 * Completion alone never releases DMA ownership. Reset before unmapping.
 */
int raw480_start(struct raw480 *raw, struct vfe_device *vfe, u64 addr,
		 u32 capacity, u32 stride, const struct raw480_ops *ops);
bool raw480_done(struct raw480 *raw, u32 bus_status, bool error);
int raw480_halt(struct raw480 *raw);

void raw480_rx(struct csid_device *csid);
long raw480_capture(struct camss_video *video, u64 destination);

/* Shared with the FULL output experiment (camss-pixfull-480.c). */
struct vfe480_pix_plan;
struct media_pad;
void raw480_ipp_setup(void __iomem *csid_base, const struct vfe480_pix_plan *crop);
bool raw480_pads_linked(struct media_pad *sink, struct media_pad *source);
bool raw480_test_enabled(void);
void raw480_test_disable(void);

#define PIX480_FULL_MAX_REGS	8192
#define PIX480_FULL_C		BIT(0)	/* also write the C plane (WM1) */
#define PIX480_FULL_STATS	BIT(1)	/* stats WM 12..20 slots after the image */
#define PIX480_FULL_TWO		BIT(2)	/* wait for a second frame */
#define PIX480_FULL_READ	BIT(0)	/* in a register offset: read back */

/* Lab request, _IOWR('V', BASE_VIDIOC_PRIVATE + 18, struct pix480_full_req). */
struct pix480_full_req {
	__u32 nregs;
	__u32 flags;
	__u32 packer;		/* WM packer cfg */
	__u32 width;		/* WM0 width (pixels) */
	__u32 height;		/* WM0 lines; WM1 uses height / 2 */
	__u32 stride;		/* bytes */
	__u32 rup;		/* register update command, 0 = 0x41 */
	__u32 reserved;		/* input crop: width | height << 16, 0 = 2048x1536 */
	__u64 dst;		/* user buffer: Y plane, then C plane */
	__u64 regs;		/* user array of {offset, value}, read-backs filled in */
	__u32 result[16];	/* status snapshot, [15] = no completion */
};

long pix480_full_capture(struct camss_video *video, struct pix480_full_req *req);

#endif
