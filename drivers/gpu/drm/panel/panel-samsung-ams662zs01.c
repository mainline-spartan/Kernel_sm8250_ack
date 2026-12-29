// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung AMS662ZS01 6.62" 1080x2400 DSC command mode AMOLED panel,
 * as found in the realme GT Neo 3T (RMX3371).
 *
 * Init sequences taken from the vendor device tree
 * (dsi-panel-oplus21623-samsung-ams662zs01-1080-2400-dsc-cmd.dtsi), initial
 * driver generated with linux-mdss-dsi-panel-driver-generator.
 *
 * High brightness mode (HBM) lights the optical fingerprint sensor. Besides
 * the backlight, it is exposed through the interfaces of the vendor display
 * driver that fingerprint HALs use: /sys/kernel/oplus_display/hbm and
 * oplus_brightness, and the HBM, dim layer HBM and finger press ioctls of
 * /dev/oplus_display. With the dim layer armed, a finger press over the
 * sensor turns HBM on until the finger lifts.
 *
 * The vendor timings only differ in the frame rate register (0x60):
 * 0x08 = 120 Hz, 0x00 = 60 Hz. It can change while the panel runs, see
 * msm_panel_hbm.h. The front porch keeps the data rate of the link the same.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/kobject.h>
#include <linux/kstrtox.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <drm/msm_panel_hbm.h>

static unsigned int mode = 1;
module_param(mode, uint, 0444);
MODULE_PARM_DESC(mode, "Preferred mode: 0=1080x2400@60, 1=1080x2400@120 (default)");

static bool hbm_slow;
module_param(hbm_slow, bool, 0644);
MODULE_PARM_DESC(hbm_slow, "Use this device's own, slower HBM commands");

#define AMS662ZS01_MAX_BRIGHTNESS	2047	/* 4095 = HBM, not exposed */
#define AMS662ZS01_DEFAULT_BRIGHTNESS	400

/* /dev/oplus_display ioctls (vendor oplus_display_panel.h) */
#define OPLUS_PANEL_IOCTL_SET_HBM		_IOW('o', 0x0f, unsigned int)
#define OPLUS_PANEL_IOCTL_GET_HBM		_IOWR('o', 0x10, unsigned int)
#define OPLUS_PANEL_IOCTL_SET_DIMLAYER_HBM	_IOW('o', 0x1f, unsigned int)
#define OPLUS_PANEL_IOCTL_SET_FP_PRESS		_IOW('o', 0x29, unsigned int)

struct ams662zs01_desc {
	struct drm_display_mode mode;
	u8 refresh;
};

#define AMS662ZS01_MODE(hfp, refresh_hz)					\
	{									\
		/* Rounded up: Android cuts 119.9999 Hz to 119 */		\
		.clock = DIV_ROUND_UP((1080 + (hfp) + 10 + 40) *		\
				      (2400 + 21 + 2 + 9) * (refresh_hz), 1000),	\
		.hdisplay = 1080,						\
		.hsync_start = 1080 + (hfp),					\
		.hsync_end = 1080 + (hfp) + 10,					\
		.htotal = 1080 + (hfp) + 10 + 40,				\
		.vdisplay = 2400,						\
		.vsync_start = 2400 + 21,					\
		.vsync_end = 2400 + 21 + 2,					\
		.vtotal = 2400 + 21 + 2 + 9,					\
		.width_mm = 70,							\
		.height_mm = 153,						\
		.type = DRM_MODE_TYPE_DRIVER,					\
	}

static const struct ams662zs01_desc ams662zs01_descs[] = {
	{	/* vendor timing@1, which has 540 and with it 3 % more data rate */
		.mode = AMS662ZS01_MODE(510, 60),
		.refresh = 0x00,
	},
	{	/* vendor timing@0 */
		.mode = AMS662ZS01_MODE(50, 120),
		.refresh = 0x08,
	},
};

struct ams662zs01 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	const struct ams662zs01_desc *desc;
	struct regulator_bulk_data *supplies;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *enable_gpio;
	struct mutex hbm_lock;	/* on, hbm and the DCS sent for them */
	bool on;
	bool hbm;
	bool fp_armed;		/* dim layer HBM: a finger press turns HBM on */
	struct msm_panel_hbm frame_hbm;
};

/* The panel behind the vendor-compatible /sys/kernel/oplus_display nodes */
static struct ams662zs01 *ams662zs01_oplus;

static const struct regulator_bulk_data ams662zs01_supplies[] = {
	{ .supply = "vddio" },	/* 1.8 V */
	{ .supply = "vci" },	/* 3.008 V */
	{ .supply = "vout" },	/* 1.152 V */
};

static inline struct ams662zs01 *to_ams662zs01(struct drm_panel *panel)
{
	return container_of_const(panel, struct ams662zs01, panel);
}

/* qcom,mdss-dsi-reset-sequence = <1 10>, <0 2>, <1 5>; (reset is active low) */
static void ams662zs01_reset(struct ams662zs01 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(5000, 6000);
}

static int ams662zs01_on(struct ams662zs01 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	/* DSC PPS (vendor, Samsung 0x9e) */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9e,
				     0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09,
				     0x60, 0x04, 0x38, 0x00, 0x1e, 0x02, 0x1c,
				     0x02, 0x1c, 0x02, 0x00, 0x02, 0x0e, 0x00,
				     0x20, 0x02, 0xe3, 0x00, 0x07, 0x00, 0x0c,
				     0x03, 0x50, 0x03, 0x64, 0x18, 0x00, 0x10,
				     0xf0, 0x03, 0x0c, 0x20, 0x00, 0x06, 0x0b,
				     0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38, 0x46,
				     0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
				     0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09,
				     0x40, 0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa,
				     0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a,
				     0xb6, 0x2a, 0xf6, 0x2b, 0x34, 0x2b, 0x74,
				     0x3b, 0x74, 0x6b, 0xf4, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x14);
	/* Compression enable */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d, 0x01);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 121);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_set_column_address_multi(&dsi_ctx, 0x0000, 1080 - 1);
	mipi_dsi_dcs_set_page_address_multi(&dsi_ctx, 0x0000, 2400 - 1);
	/* FQ CON */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x27, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	/* Frame rate */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, 0x60, ctx->desc->refresh, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	/* Brightness control on */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x20);

	return dsi_ctx.accum_err;
}

static int ams662zs01_off(struct ams662zs01 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	/* AOD off */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_usleep_range(&dsi_ctx, 11000, 12000);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 121);

	return dsi_ctx.accum_err;
}

/*
 * qcom,mdss-dsi-hbm-on-command / -hbm-off-command (HS mode). 0x53 0xe0 enters
 * HBM and 0x51 then takes the 12-bit HBM level; 0x91/0x90 switch the ELVSS
 * setting with it. Leaving HBM restores the backlight level.
 */
static int ams662zs01_send_hbm_slow(struct ams662zs01 *ctx, bool on)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	u16 level = backlight_get_brightness(ctx->panel.backlight);
	int ret;

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	if (on) {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
					     0x07, 0xff);
		mipi_dsi_msleep(&dsi_ctx, 10);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91, 0x02, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x02, 0x90);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90, 0x1c);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
					     0xe0);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
					     0x0f, 0xff);
	} else {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
					     0x20);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
					     0x07, 0xff);
		mipi_dsi_msleep(&dsi_ctx, 10);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91, 0x02, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x02, 0x90);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90, 0x18);
	}
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	ret = dsi_ctx.accum_err;
	if (!ret && !on)
		ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi, level);

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return ret;
}

/*
 * The commands of another device with this panel (dsi_oppo21619samsung_ams662zs01).
 * They take effect with one refresh. The ones above go through the normal
 * maximum first and take 10 ms, which is visible.
 */
static int ams662zs01_send_hbm(struct ams662zs01 *ctx, bool on)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	u16 level = backlight_get_brightness(ctx->panel.backlight);

	if (hbm_slow)
		return ams662zs01_send_hbm_slow(ctx, on);

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	if (on) {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
					     0xe0);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
					     0x0f, 0xff);
	} else {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
					     0x20);
		mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
						 level >> 8, level & 0xff);
	}

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return dsi_ctx.accum_err;
}

static int ams662zs01_set_hbm(struct ams662zs01 *ctx, bool on)
{
	int ret = 0;

	mutex_lock(&ctx->hbm_lock);
	if (!ctx->on)
		ret = -ENODEV;
	else if (ctx->hbm != on) {
		ret = ams662zs01_send_hbm(ctx, on);
		if (!ret)
			ctx->hbm = on;
	}
	mutex_unlock(&ctx->hbm_lock);

	return ret;
}

/* Frames that want HBM, see msm_panel_hbm.c */
static bool ams662zs01_frame_hbm_is_on(struct msm_panel_hbm *hbm)
{
	return READ_ONCE(container_of(hbm, struct ams662zs01, frame_hbm)->hbm);
}

static int ams662zs01_frame_hbm_set(struct msm_panel_hbm *hbm, bool on)
{
	return ams662zs01_set_hbm(container_of(hbm, struct ams662zs01, frame_hbm), on);
}

static int ams662zs01_get_refresh(struct msm_panel_hbm *hbm)
{
	struct ams662zs01 *ctx = container_of(hbm, struct ams662zs01, frame_hbm);

	return drm_mode_vrefresh(&READ_ONCE(ctx->desc)->mode);
}

/* qcom,mdss-dsi-timing-switch-command. A panel that is off gets it when it starts. */
static int ams662zs01_set_refresh(struct msm_panel_hbm *hbm, int hz)
{
	struct ams662zs01 *ctx = container_of(hbm, struct ams662zs01, frame_hbm);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	const struct ams662zs01_desc *desc = NULL;
	int i;

	for (i = 0; i < ARRAY_SIZE(ams662zs01_descs); i++)
		if (drm_mode_vrefresh(&ams662zs01_descs[i].mode) == hz)
			desc = &ams662zs01_descs[i];
	if (!desc)
		return -EINVAL;

	mutex_lock(&ctx->hbm_lock);
	if (ctx->on) {
		ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, 0x60, desc->refresh, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	}
	if (!dsi_ctx.accum_err)
		WRITE_ONCE(ctx->desc, desc);
	mutex_unlock(&ctx->hbm_lock);

	return dsi_ctx.accum_err;
}

static ssize_t hbm_show(struct kobject *kobj, struct kobj_attribute *attr,
			char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(ams662zs01_oplus->hbm));
}

static ssize_t hbm_store(struct kobject *kobj, struct kobj_attribute *attr,
			 const char *buf, size_t count)
{
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;

	ret = ams662zs01_set_hbm(ams662zs01_oplus, val);
	return ret ? ret : count;
}

static ssize_t oplus_brightness_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	struct backlight_device *bl = ams662zs01_oplus->panel.backlight;

	return sysfs_emit(buf, "%d\n", bl->props.brightness);
}

static ssize_t oplus_brightness_store(struct kobject *kobj,
				      struct kobj_attribute *attr,
				      const char *buf, size_t count)
{
	struct backlight_device *bl = ams662zs01_oplus->panel.backlight;
	unsigned long val;
	int ret;

	ret = kstrtoul(buf, 0, &val);
	if (ret)
		return ret;

	ret = backlight_device_set_brightness(bl, val);
	return ret ? ret : count;
}

static struct kobj_attribute ams662zs01_hbm_attr = __ATTR_RW_MODE(hbm, 0664);
static struct kobj_attribute ams662zs01_oplus_brightness_attr =
	__ATTR_RW_MODE(oplus_brightness, 0664);

static struct attribute *ams662zs01_oplus_attrs[] = {
	&ams662zs01_hbm_attr.attr,
	&ams662zs01_oplus_brightness_attr.attr,
	NULL
};

static const struct attribute_group ams662zs01_oplus_group = {
	.attrs = ams662zs01_oplus_attrs,
};

static long ams662zs01_oplus_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	struct ams662zs01 *ctx = ams662zs01_oplus;
	unsigned int __user *uval = (unsigned int __user *)arg;
	unsigned int val;
	bool hbm;

	switch (cmd) {
	case OPLUS_PANEL_IOCTL_GET_HBM:
		return put_user(READ_ONCE(ctx->hbm), uval);
	case OPLUS_PANEL_IOCTL_SET_HBM:
	case OPLUS_PANEL_IOCTL_SET_DIMLAYER_HBM:
	case OPLUS_PANEL_IOCTL_SET_FP_PRESS:
		break;
	default:
		return -ENOTTY;
	}

	if (get_user(val, uval))
		return -EFAULT;

	switch (cmd) {
	case OPLUS_PANEL_IOCTL_SET_HBM:
		return ams662zs01_set_hbm(ctx, val);
	case OPLUS_PANEL_IOCTL_SET_DIMLAYER_HBM:
		WRITE_ONCE(ctx->fp_armed, val);
		/* Disarming also ends HBM left on by a press */
		return val ? 0 : ams662zs01_set_hbm(ctx, false);
	default:	/* OPLUS_PANEL_IOCTL_SET_FP_PRESS */
		hbm = val && READ_ONCE(ctx->fp_armed);
		return ams662zs01_set_hbm(ctx, hbm);
	}
}

static const struct file_operations ams662zs01_oplus_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = ams662zs01_oplus_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice ams662zs01_oplus_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "oplus_display",
	.fops = &ams662zs01_oplus_fops,
};

static void ams662zs01_oplus_remove(void *data)
{
	struct kobject *kobj = data;

	msm_panel_hbm_register(NULL);
	misc_deregister(&ams662zs01_oplus_misc);
	sysfs_remove_group(kobj, &ams662zs01_oplus_group);
	kobject_put(kobj);
	ams662zs01_oplus = NULL;
}

static int ams662zs01_oplus_add(struct device *dev, struct ams662zs01 *ctx)
{
	struct kobject *kobj;
	int ret;

	if (ams662zs01_oplus)
		return 0;

	kobj = kobject_create_and_add("oplus_display", kernel_kobj);
	if (!kobj)
		return -ENOMEM;

	ctx->frame_hbm.is_on = ams662zs01_frame_hbm_is_on;
	ctx->frame_hbm.set = ams662zs01_frame_hbm_set;
	ctx->frame_hbm.get_refresh = ams662zs01_get_refresh;
	ctx->frame_hbm.set_refresh = ams662zs01_set_refresh;

	ams662zs01_oplus = ctx;
	ret = sysfs_create_group(kobj, &ams662zs01_oplus_group);
	if (ret)
		goto err_put;

	ret = misc_register(&ams662zs01_oplus_misc);
	if (ret) {
		sysfs_remove_group(kobj, &ams662zs01_oplus_group);
		goto err_put;
	}

	msm_panel_hbm_register(&ctx->frame_hbm);

	return devm_add_action_or_reset(dev, ams662zs01_oplus_remove, kobj);

err_put:
	kobject_put(kobj);
	ams662zs01_oplus = NULL;
	return ret;
}

static void ams662zs01_power_off(struct ams662zs01 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	gpiod_set_value_cansleep(ctx->enable_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(ams662zs01_supplies), ctx->supplies);
}

static int ams662zs01_prepare(struct drm_panel *panel)
{
	struct ams662zs01 *ctx = to_ams662zs01(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ams662zs01_supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}

	/* qcom,platform-panel-vout-gpio, set after the supplies downstream */
	gpiod_set_value_cansleep(ctx->enable_gpio, 1);

	ams662zs01_reset(ctx);

	ret = ams662zs01_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		ams662zs01_power_off(ctx);
		return ret;
	}

	return 0;
}

static int ams662zs01_enable(struct drm_panel *panel)
{
	struct ams662zs01 *ctx = to_ams662zs01(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	/* qcom,mdss-dsi-post-on-backlight */
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);

	mutex_lock(&ctx->hbm_lock);
	ctx->on = !dsi_ctx.accum_err;
	mutex_unlock(&ctx->hbm_lock);

	return dsi_ctx.accum_err;
}

static int ams662zs01_unprepare(struct drm_panel *panel)
{
	struct ams662zs01 *ctx = to_ams662zs01(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	/* The panel forgets HBM when it powers off */
	mutex_lock(&ctx->hbm_lock);
	ctx->on = false;
	ctx->hbm = false;
	mutex_unlock(&ctx->hbm_lock);

	ret = ams662zs01_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	ams662zs01_power_off(ctx);

	return 0;
}

static int ams662zs01_get_modes(struct drm_panel *panel,
				struct drm_connector *connector)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ams662zs01_descs); i++) {
		struct drm_display_mode *m;

		m = drm_mode_duplicate(connector->dev, &ams662zs01_descs[i].mode);
		if (!m)
			return -ENOMEM;
		drm_mode_set_name(m);
		if (i == mode)
			m->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, m);
	}

	connector->display_info.width_mm = ams662zs01_descs[mode].mode.width_mm;
	connector->display_info.height_mm = ams662zs01_descs[mode].mode.height_mm;

	return ARRAY_SIZE(ams662zs01_descs);
}

static const struct drm_panel_funcs ams662zs01_panel_funcs = {
	.prepare = ams662zs01_prepare,
	.enable = ams662zs01_enable,
	.unprepare = ams662zs01_unprepare,
	.get_modes = ams662zs01_get_modes,
};

static int ams662zs01_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct ams662zs01 *ctx = mipi_dsi_get_drvdata(dsi);
	u16 brightness = backlight_get_brightness(bl);
	int ret = 0;

	mutex_lock(&ctx->hbm_lock);

	/*
	 * In HBM the level is held; leaving HBM applies the current one.
	 * While the panel is off nothing can be sent; the backlight is
	 * updated again once the panel is enabled.
	 */
	if (!ctx->on || ctx->hbm)
		goto out;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	/* 0x51 takes the 11/12-bit value big endian */
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

out:
	mutex_unlock(&ctx->hbm_lock);
	return ret;
}

static const struct backlight_ops ams662zs01_bl_ops = {
	.update_status = ams662zs01_bl_update_status,
};

static struct backlight_device *
ams662zs01_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = AMS662ZS01_DEFAULT_BRIGHTNESS,
		.max_brightness = AMS662ZS01_MAX_BRIGHTNESS,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &ams662zs01_bl_ops, &props);
}

static int ams662zs01_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct ams662zs01 *ctx;
	int ret;

	if (mode >= ARRAY_SIZE(ams662zs01_descs))
		return dev_err_probe(dev, -EINVAL, "Invalid mode %u\n", mode);

	ctx = devm_drm_panel_alloc(dev, struct ams662zs01, panel,
				   &ams662zs01_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = &ams662zs01_descs[mode];
	mutex_init(&ctx->hbm_lock);

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(ams662zs01_supplies),
					    ams662zs01_supplies, &ctx->supplies);
	if (ret < 0)
		return ret;

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->enable_gpio),
				     "Failed to get enable-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = ams662zs01_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret)
		return ret;

	/*
	 * DSC 1.1, 540x30 slices, 8 bpc, 8 bpp. The PPS itself is sent as part
	 * of the vendor init sequence; this only configures the DPU encoder.
	 * Vendor uses 2 slices per packet.
	 */
	dsi->dsc = &ctx->dsc;
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 30;
	ctx->dsc.slice_width = 540;
	ctx->dsc.slice_count = 1080 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 8;
	ctx->dsc.bits_per_pixel = 8 << 4; /* 4 fractional bits */
	ctx->dsc.block_pred_enable = true;

	dev_info(dev, "Using mode %ux%u@%d\n", ctx->desc->mode.hdisplay,
		 ctx->desc->mode.vdisplay, drm_mode_vrefresh(&ctx->desc->mode));

	ret = ams662zs01_oplus_add(dev, ctx);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add oplus_display nodes\n");

	return devm_mipi_dsi_attach(dev, dsi);
}

static const struct of_device_id ams662zs01_of_match[] = {
	{ .compatible = "samsung,ams662zs01" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ams662zs01_of_match);

static struct mipi_dsi_driver ams662zs01_driver = {
	.probe = ams662zs01_probe,
	.driver = {
		.name = "panel-samsung-ams662zs01",
		.of_match_table = ams662zs01_of_match,
	},
};
module_mipi_dsi_driver(ams662zs01_driver);

MODULE_DESCRIPTION("DRM driver for Samsung AMS662ZS01 DSC command mode panel");
MODULE_LICENSE("GPL");
