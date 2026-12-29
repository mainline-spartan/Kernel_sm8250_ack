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
 * @get_refresh: the refresh rate in Hz the panel runs at
 * @set_refresh: change the refresh rate of the running panel, may sleep. All
 *	modes of the panel need the same data rate for this. NULL if it can't.
 */
struct msm_panel_hbm {
	bool (*is_on)(struct msm_panel_hbm *hbm);
	int (*set)(struct msm_panel_hbm *hbm, bool on);
	int (*get_refresh)(struct msm_panel_hbm *hbm);
	int (*set_refresh)(struct msm_panel_hbm *hbm, int hz);
};

/* There is one such panel. NULL removes it. */
void msm_panel_hbm_register(struct msm_panel_hbm *hbm);

/* For the display driver, right before it starts a frame */
void msm_panel_hbm_prepare(struct drm_crtc *crtc, bool on);

/* The same for the refresh rate */
bool msm_panel_can_set_refresh(void);
void msm_panel_refresh_prepare(struct drm_crtc *crtc, int hz);

#endif /* _MSM_PANEL_HBM_H_ */
