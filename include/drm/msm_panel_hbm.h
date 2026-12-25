/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MSM_PANEL_HBM_H_
#define _MSM_PANEL_HBM_H_

#include <linux/kconfig.h>
#include <linux/types.h>

struct drm_crtc;

/**
 * struct msm_panel_hbm - high brightness mode of a panel, switched with a frame
 * @is_on: whether the panel is in the mode
 * @set: enter or leave the mode, may sleep
 */
struct msm_panel_hbm {
	bool (*is_on)(struct msm_panel_hbm *hbm);
	int (*set)(struct msm_panel_hbm *hbm, bool on);
};

/* There is one such panel. NULL removes it. */
void msm_panel_hbm_register(struct msm_panel_hbm *hbm);

/* For the display driver, around the commit of a frame */
void msm_panel_hbm_prepare(struct drm_crtc *crtc, bool on);
void msm_panel_hbm_complete(struct drm_crtc *crtc, bool on);

#endif /* _MSM_PANEL_HBM_H_ */
