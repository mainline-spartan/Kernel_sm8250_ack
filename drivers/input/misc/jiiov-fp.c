// SPDX-License-Identifier: GPL-2.0-only
/*
 * JIIOV optical under-display fingerprint sensor: supply, reset and events.
 *
 * The sensor is operated by a trusted application in QSEE. The normal world
 * only switches its supply, pulses its reset line and passes events (finger
 * down/up over the sensor, UI ready, screen on/off) to the HAL.
 *
 * The interface is the one the vendor HAL was written for:
 *  - /dev/jiiov_fp with the 'a' ioctls below;
 *  - events on netlink protocol 30, unicast to port 100: one byte (the event)
 *    or, for touch events, the packed struct jiiov_fp_touch_msg;
 *  - sysfs: netlink_event, device_power and hw_reset on the platform device.
 *
 * Without the vendor touch and display drivers, touch, UI and screen events
 * come from userspace through netlink_event.
 *
 * /proc/touchpanel/fp_enable is created too when no touchscreen driver
 * provides it: Oplus fingerprint HALs write 1/0 there around every
 * enroll/authenticate (on stock, it arms the touch panel's fingerprint area
 * reporting) and fail if it is missing. Here it only keeps the value.
 */

#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/limits.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netlink.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/regulator/consumer.h>
#include <linux/skbuff.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <net/net_namespace.h>
#include <net/netlink.h>
#include <net/sock.h>

#define JIIOV_FP_NETLINK_PROTO		30
#define JIIOV_FP_NETLINK_PORT		100

#define JIIOV_FP_IOC_MAGIC		'a'
#define JIIOV_FP_IOC_RESET		_IO(JIIOV_FP_IOC_MAGIC, 2)
#define JIIOV_FP_IOC_ENABLE_POWER	_IO(JIIOV_FP_IOC_MAGIC, 7)
#define JIIOV_FP_IOC_DISABLE_POWER	_IO(JIIOV_FP_IOC_MAGIC, 8)
#define JIIOV_FP_IOC_CLEAR_FLAG		_IO(JIIOV_FP_IOC_MAGIC, 20)

/* Reset low and settle times of the vendor driver (T2 >= 10 ms) */
#define JIIOV_FP_RESET_MS		10

enum jiiov_fp_event {
	JIIOV_FP_EVENT_TEST,
	JIIOV_FP_EVENT_IRQ,
	JIIOV_FP_EVENT_SCREEN_OFF,
	JIIOV_FP_EVENT_SCREEN_ON,
	JIIOV_FP_EVENT_TOUCH_DOWN,
	JIIOV_FP_EVENT_TOUCH_UP,
	JIIOV_FP_EVENT_UI_READY,
	JIIOV_FP_EVENT_EXIT,
};

struct jiiov_fp_touch_msg {
	u8 event;
	u8 area_rate;
	u16 x;
	u16 y;
} __packed;

struct jiiov_fp {
	struct device *dev;
	struct miscdevice misc;
	struct regulator *vdd;
	struct gpio_desc *reset_gpio;
	struct mutex lock;	/* power state and reset sequence */
	bool powered;
};

/* Netlink protocols are global, so there is one socket for one sensor. */
static struct sock *jiiov_fp_sock;

static struct proc_dir_entry *jiiov_fp_tp_dir;
static int jiiov_fp_tp_enable;

static ssize_t jiiov_fp_tp_read(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	char s[4];
	int n = scnprintf(s, sizeof(s), "%d\n", READ_ONCE(jiiov_fp_tp_enable));

	return simple_read_from_buffer(buf, count, ppos, s, n);
}

static ssize_t jiiov_fp_tp_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	int val, ret;

	ret = kstrtoint_from_user(buf, count, 0, &val);
	if (ret)
		return ret;
	WRITE_ONCE(jiiov_fp_tp_enable, val);
	return count;
}

static const struct proc_ops jiiov_fp_tp_ops = {
	.proc_read = jiiov_fp_tp_read,
	.proc_write = jiiov_fp_tp_write,
	.proc_lseek = default_llseek,
};

static void jiiov_fp_tp_create(struct device *dev)
{
	jiiov_fp_tp_dir = proc_mkdir("touchpanel", NULL);
	if (!jiiov_fp_tp_dir) {
		dev_info(dev, "/proc/touchpanel exists, not adding fp_enable\n");
		return;
	}
	if (!proc_create("fp_enable", 0666, jiiov_fp_tp_dir, &jiiov_fp_tp_ops)) {
		proc_remove(jiiov_fp_tp_dir);
		jiiov_fp_tp_dir = NULL;
		dev_warn(dev, "could not create /proc/touchpanel/fp_enable\n");
	}
}

static int jiiov_fp_send(const void *data, size_t len)
{
	struct nlmsghdr *nlh;
	struct sk_buff *skb;
	int ret;

	skb = nlmsg_new(len, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	nlh = nlmsg_put(skb, 0, 0, JIIOV_FP_NETLINK_PROTO, len, 0);
	if (!nlh) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	memcpy(nlmsg_data(nlh), data, len);

	/* Consumes the skb; fails with -ECONNREFUSED while the HAL is not up */
	ret = netlink_unicast(jiiov_fp_sock, skb, JIIOV_FP_NETLINK_PORT,
			      MSG_DONTWAIT);
	return ret < 0 ? ret : 0;
}

/* The vendor HAL checks the channel by sending a string; echo it back. */
static void jiiov_fp_netlink_input(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;
	int len;

	if (skb->len < nlmsg_total_size(0))
		return;

	nlh = nlmsg_hdr(skb);
	len = nlmsg_len(nlh);
	if (len <= 0)
		return;

	len = strnlen(nlmsg_data(nlh), len);
	if (len)
		jiiov_fp_send(nlmsg_data(nlh), len);
}

static int jiiov_fp_set_power(struct jiiov_fp *fp, bool on)
{
	int ret = 0;

	mutex_lock(&fp->lock);
	if (on && !fp->powered) {
		ret = regulator_enable(fp->vdd);
		if (!ret)
			fp->powered = true;
	} else if (!on && fp->powered) {
		/* Keep the sensor in reset while unpowered */
		gpiod_set_value_cansleep(fp->reset_gpio, 1);
		ret = regulator_disable(fp->vdd);
		if (!ret)
			fp->powered = false;
	}
	mutex_unlock(&fp->lock);

	return ret;
}

static void jiiov_fp_reset(struct jiiov_fp *fp)
{
	mutex_lock(&fp->lock);
	gpiod_set_value_cansleep(fp->reset_gpio, 1);
	msleep(JIIOV_FP_RESET_MS);
	gpiod_set_value_cansleep(fp->reset_gpio, 0);
	msleep(JIIOV_FP_RESET_MS);
	mutex_unlock(&fp->lock);
}

static long jiiov_fp_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	struct jiiov_fp *fp = container_of(file->private_data,
					   struct jiiov_fp, misc);

	if (_IOC_TYPE(cmd) != JIIOV_FP_IOC_MAGIC)
		return -ENOTTY;

	switch (cmd) {
	case JIIOV_FP_IOC_RESET:
		jiiov_fp_reset(fp);
		return 0;
	case JIIOV_FP_IOC_ENABLE_POWER:
		return jiiov_fp_set_power(fp, true);
	case JIIOV_FP_IOC_DISABLE_POWER:
		return jiiov_fp_set_power(fp, false);
	case JIIOV_FP_IOC_CLEAR_FLAG:
		/* Touch state is tracked by the event source, not here */
		return 0;
	default:
		/* IRQ, SPI clock and SPI speed: the sensor bus belongs to TZ */
		return -EINVAL;
	}
}

static const struct file_operations jiiov_fp_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = jiiov_fp_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static const char * const jiiov_fp_event_names[] = {
	[JIIOV_FP_EVENT_TEST] = "test",
	[JIIOV_FP_EVENT_IRQ] = "irq",
	[JIIOV_FP_EVENT_SCREEN_OFF] = "screen_off",
	[JIIOV_FP_EVENT_SCREEN_ON] = "screen_on",
	[JIIOV_FP_EVENT_TOUCH_DOWN] = "touch_down",
	[JIIOV_FP_EVENT_TOUCH_UP] = "touch_up",
	[JIIOV_FP_EVENT_UI_READY] = "ui_ready",
	[JIIOV_FP_EVENT_EXIT] = "exit",
};

/*
 * "<event>" sends the one-byte event. "touch_down X Y [AREA]" and
 * "touch_up X Y [AREA]" send the touch message with the finger position.
 */
static ssize_t netlink_event_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct jiiov_fp_touch_msg msg = { };
	unsigned int x, y, area = 0;
	char name[16];
	int fields, ret;
	u8 event;

	fields = sscanf(buf, "%15s %u %u %u", name, &x, &y, &area);
	if (fields < 1)
		return -EINVAL;

	ret = match_string(jiiov_fp_event_names,
			   ARRAY_SIZE(jiiov_fp_event_names), name);
	if (ret < 0)
		return ret;
	event = ret;

	if (fields == 1) {
		ret = jiiov_fp_send(&event, sizeof(event));
	} else {
		if (fields < 3 || (event != JIIOV_FP_EVENT_TOUCH_DOWN &&
				   event != JIIOV_FP_EVENT_TOUCH_UP) ||
		    x > U16_MAX || y > U16_MAX || area > U8_MAX)
			return -EINVAL;

		msg.event = event;
		msg.area_rate = area;
		msg.x = x;
		msg.y = y;
		ret = jiiov_fp_send(&msg, sizeof(msg));
	}

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(netlink_event);

static ssize_t device_power_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct jiiov_fp *fp = dev_get_drvdata(dev);
	int ret;

	if (sysfs_streq(buf, "on"))
		ret = jiiov_fp_set_power(fp, true);
	else if (sysfs_streq(buf, "off"))
		ret = jiiov_fp_set_power(fp, false);
	else
		ret = -EINVAL;

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(device_power);

static ssize_t hw_reset_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct jiiov_fp *fp = dev_get_drvdata(dev);

	if (!sysfs_streq(buf, "reset"))
		return -EINVAL;

	jiiov_fp_reset(fp);
	return count;
}
static DEVICE_ATTR_WO(hw_reset);

static struct attribute *jiiov_fp_attrs[] = {
	&dev_attr_netlink_event.attr,
	&dev_attr_device_power.attr,
	&dev_attr_hw_reset.attr,
	NULL
};
ATTRIBUTE_GROUPS(jiiov_fp);

static int jiiov_fp_probe(struct platform_device *pdev)
{
	struct netlink_kernel_cfg cfg = {
		.input = jiiov_fp_netlink_input,
	};
	struct device *dev = &pdev->dev;
	struct jiiov_fp *fp;
	int ret;

	if (jiiov_fp_sock)
		return dev_err_probe(dev, -EBUSY, "only one sensor is supported\n");

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;

	fp->dev = dev;
	mutex_init(&fp->lock);

	fp->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(fp->vdd))
		return dev_err_probe(dev, PTR_ERR(fp->vdd), "failed to get vdd\n");

	/* Held in reset until the HAL powers and resets the sensor */
	fp->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(fp->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(fp->reset_gpio),
				     "failed to get reset gpio\n");

	jiiov_fp_sock = netlink_kernel_create(&init_net, JIIOV_FP_NETLINK_PROTO,
					      &cfg);
	if (!jiiov_fp_sock)
		return dev_err_probe(dev, -EBUSY, "netlink protocol %d is taken\n",
				     JIIOV_FP_NETLINK_PROTO);

	fp->misc.minor = MISC_DYNAMIC_MINOR;
	fp->misc.name = "jiiov_fp";
	fp->misc.fops = &jiiov_fp_fops;
	fp->misc.parent = dev;

	ret = misc_register(&fp->misc);
	if (ret) {
		netlink_kernel_release(jiiov_fp_sock);
		jiiov_fp_sock = NULL;
		return dev_err_probe(dev, ret, "failed to register /dev/jiiov_fp\n");
	}

	platform_set_drvdata(pdev, fp);
	jiiov_fp_tp_create(dev);

	return 0;
}

static void jiiov_fp_remove(struct platform_device *pdev)
{
	struct jiiov_fp *fp = platform_get_drvdata(pdev);

	misc_deregister(&fp->misc);
	netlink_kernel_release(jiiov_fp_sock);
	jiiov_fp_sock = NULL;
	jiiov_fp_set_power(fp, false);
	proc_remove(jiiov_fp_tp_dir);
	jiiov_fp_tp_dir = NULL;
}

static const struct of_device_id jiiov_fp_of_match[] = {
	{ .compatible = "jiiov,jv0301" },
	{ }
};
MODULE_DEVICE_TABLE(of, jiiov_fp_of_match);

static struct platform_driver jiiov_fp_driver = {
	.probe = jiiov_fp_probe,
	.remove = jiiov_fp_remove,
	.driver = {
		.name = "jiiov-fp",
		.of_match_table = jiiov_fp_of_match,
		.dev_groups = jiiov_fp_groups,
	},
};
module_platform_driver(jiiov_fp_driver);

MODULE_DESCRIPTION("JIIOV optical fingerprint sensor power, reset and events");
MODULE_LICENSE("GPL");
