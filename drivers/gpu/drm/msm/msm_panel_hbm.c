// SPDX-License-Identifier: GPL-2.0-only
/*
 * High brightness mode (HBM) of a command mode panel, in step with the frames
 *
 * An optical fingerprint sensor under the panel needs more light than the
 * screen normally has. Panels without a local mode light the whole screen, so
 * user space draws a dim layer around the sensor. Both have to change in the
 * same refresh, or the screen flashes.
 *
 * The panel applies its brightness registers with its next refresh, and a
 * frame that is committed now is sent with the next tearing effect pulse. So
 * the commands go out right after a pulse, before the frame is started: both
 * then become visible with the same refresh.
 */

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>

#include <drm/drm_crtc.h>
#include <drm/drm_vblank.h>
#include <drm/msm_panel_hbm.h>

/* How the mode is timed against the frame: for panels that need a refresh more */
enum { HBM_WITH_FRAME, HBM_BEFORE_FRAME, HBM_AFTER_FRAME };

static unsigned int enter = HBM_WITH_FRAME;
module_param(enter, uint, 0644);
MODULE_PARM_DESC(enter, "Enter HBM 0 = with the frame, 1 = a refresh before, 2 = a refresh after");

static unsigned int leave = HBM_WITH_FRAME;
module_param(leave, uint, 0644);
MODULE_PARM_DESC(leave, "Leave HBM 0 = with the frame, 1 = a refresh before, 2 = a refresh after");

static DEFINE_MUTEX(hbm_lock);
static struct msm_panel_hbm *hbm_panel;

void msm_panel_hbm_register(struct msm_panel_hbm *hbm)
{
	mutex_lock(&hbm_lock);
	hbm_panel = hbm;
	mutex_unlock(&hbm_lock);
}
EXPORT_SYMBOL_GPL(msm_panel_hbm_register);

static void msm_panel_hbm_set(struct drm_crtc *crtc, bool on, bool after)
{
	unsigned int timing = on ? READ_ONCE(enter) : READ_ONCE(leave);

	if (!after && timing == HBM_AFTER_FRAME)
		return;

	mutex_lock(&hbm_lock);
	if (hbm_panel && hbm_panel->is_on(hbm_panel) != on) {
		if (!after)
			drm_crtc_wait_one_vblank(crtc);
		hbm_panel->set(hbm_panel, on);
		if (!after && timing == HBM_BEFORE_FRAME)
			drm_crtc_wait_one_vblank(crtc);
	}
	mutex_unlock(&hbm_lock);
}

void msm_panel_hbm_prepare(struct drm_crtc *crtc, bool on)
{
	msm_panel_hbm_set(crtc, on, false);
}

/* Also catches up after the frame that turned the screen on */
void msm_panel_hbm_complete(struct drm_crtc *crtc, bool on)
{
	msm_panel_hbm_set(crtc, on, true);
}
