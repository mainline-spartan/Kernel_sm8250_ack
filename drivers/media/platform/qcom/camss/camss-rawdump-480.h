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

#endif
