// SPDX-License-Identifier: GPL-2.0-only
/*
 * High brightness mode (HBM) of a command mode panel, in step with the frames
 *
 * An optical fingerprint sensor under the panel needs more light than the
 * screen normally has. Panels without a local mode light the whole screen, so
 * user space draws a dim layer around the sensor. Both have to change in the
 * same refresh, or the screen flashes.
 *
 * A frame that is started now is sent with the next tearing effect pulse and is
 * visible with that refresh. The panel needs longer for the commands of the
 * mode: on the AMS662ZS01 they are visible a refresh later than a frame that is
 * started in the same slot (seen in a video: one dark refresh when the light
 * came on, one with the full light on the whole screen when it went off). So
 * they are sent right after a pulse, and the frame waits for the next one.
 */

#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>

#include <drm/drm_crtc.h>
#include <drm/drm_vblank.h>
#include <drm/msm_panel_hbm.h>

#define HBM_MAX_AHEAD	4

static unsigned int enter;
module_param(enter, uint, 0644);
MODULE_PARM_DESC(enter, "Refreshes between the commands to enter HBM and the frame (default 0)");

static unsigned int leave = 1;
module_param(leave, uint, 0644);
MODULE_PARM_DESC(leave, "Refreshes between the commands to leave HBM and the frame (default 1)");

static DEFINE_MUTEX(hbm_lock);
static struct msm_panel_hbm *hbm_panel;

void msm_panel_hbm_register(struct msm_panel_hbm *hbm)
{
	mutex_lock(&hbm_lock);
	hbm_panel = hbm;
	mutex_unlock(&hbm_lock);
}
EXPORT_SYMBOL_GPL(msm_panel_hbm_register);

/**
 * msm_panel_hbm_prepare - switch the mode for the frame that is started next
 * @crtc: the CRTC of the frame, active and with its vblank on
 * @on: whether the frame wants the mode
 */
void msm_panel_hbm_prepare(struct drm_crtc *crtc, bool on)
{
	unsigned int ahead;

	mutex_lock(&hbm_lock);
	if (hbm_panel && hbm_panel->is_on(hbm_panel) != on) {
		ahead = min(on ? READ_ONCE(enter) : READ_ONCE(leave), HBM_MAX_AHEAD);

		drm_crtc_wait_one_vblank(crtc);
		hbm_panel->set(hbm_panel, on);
		while (ahead--)
			drm_crtc_wait_one_vblank(crtc);
	}
	mutex_unlock(&hbm_lock);
}

/**
 * msm_panel_can_set_refresh - whether the refresh rate can change without a modeset
 */
bool msm_panel_can_set_refresh(void)
{
	bool ret;

	mutex_lock(&hbm_lock);
	ret = hbm_panel && hbm_panel->set_refresh;
	mutex_unlock(&hbm_lock);

	return ret;
}

/**
 * msm_panel_refresh_prepare - change the refresh rate before the next frame
 * @crtc: the CRTC of the frame, active and with its vblank on
 * @hz: the refresh rate of the mode of the CRTC
 */
void msm_panel_refresh_prepare(struct drm_crtc *crtc, int hz)
{
	mutex_lock(&hbm_lock);
	if (hbm_panel && hbm_panel->set_refresh &&
	    hbm_panel->get_refresh(hbm_panel) != hz) {
		drm_crtc_wait_one_vblank(crtc);
		hbm_panel->set_refresh(hbm_panel, hz);
		/* The refresh that is running ends at the old rate */
		drm_crtc_wait_one_vblank(crtc);
	}
	mutex_unlock(&hbm_lock);
}
