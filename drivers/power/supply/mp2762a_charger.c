// SPDX-License-Identifier: GPL-2.0-only
/*
 * MPS MP2762A buck-boost charger for two cells in series
 *
 * The chip charges on its own, but it knows neither the temperature of the
 * battery nor what the source can deliver. This driver
 *
 *  - takes the input limit from the Type-C port and the USB controller,
 *  - takes the charge current from the temperature that the fuel gauge measures
 *    and from the thermal framework,
 *  - stops charging when the battery is too hot or too cold, or when nobody
 *    knows how warm it is,
 *  - keeps the watchdog of the chip running for most of the charge, so that a
 *    system that hangs can't leave these settings in place.
 *
 * End of charge, recharge and the safety timer stay with the chip.
 *
 * Copyright (c) 2026 bibindasb
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/units.h>
#include <linux/workqueue.h>

#define MP2762A_IIN_LIM1		0x00
#define MP2762A_VIN_MIN			0x01
#define MP2762A_ICHG			0x02
#define MP2762A_VBATT			0x04
#define   MP2762A_VBATT_REG		GENMASK(6, 1)
#define MP2762A_CFG0			0x08
#define   MP2762A_CFG0_WTD_RST		BIT(6)
#define   MP2762A_CFG0_CHG_EN		BIT(4)
#define MP2762A_CFG1			0x09
#define   MP2762A_CFG1_EN_TERM		BIT(6)
#define   MP2762A_CFG1_WTD		GENMASK(5, 4)
#define   MP2762A_CFG1_EN_TMR		BIT(3)
#define   MP2762A_CFG1_TMR2X_EN		BIT(0)
#define MP2762A_IIN_LIM2		0x0f
#define MP2762A_LIM2_TIME		0x10
#define MP2762A_LIM_PERIOD		0x11
#define MP2762A_STATUS			0x13
#define   MP2762A_STATUS_PPM		BIT(4)
#define   MP2762A_STATUS_CHG		GENMASK(3, 2)
#define   MP2762A_STATUS_ACOK		BIT(1)
#define MP2762A_FAULT			0x14
#define   MP2762A_FAULT_WATCHDOG	BIT(7)
#define   MP2762A_FAULT_CHG		GENMASK(5, 4)
#define   MP2762A_FAULT_BATT		BIT(3)
#define MP2762A_ADC_VBATT		0x16
#define MP2762A_ADC_ICHG		0x1a
#define MP2762A_ADC_VIN			0x1c
#define MP2762A_ADC_IIN			0x1e
#define MP2762A_ADC_TJ			0x24
#define MP2762A_MAX_REG			0x53

#define MP2762A_LIM_MASK		GENMASK(6, 0)
#define MP2762A_CURRENT_STEP		50000
#define MP2762A_VBATT_OFFSET		7425000
#define MP2762A_VBATT_STEP		25000
#define MP2762A_VIN_MIN_4500MV		45

/* A two cell pack of this kind never gets more, whatever the device tree says */
#define MP2762A_VBATT_MAX		8725000
#define MP2762A_ICHG_MAX		1100000
#define MP2762A_IIN_MAX			2000000

/* Charge current while nobody watches the temperature of the battery */
#define MP2762A_ICHG_REST		300000
/* A PC has set the phone up; USB 2 allows this much, and a hub no more */
#define MP2762A_IIN_USB			500000
/* The source is silent on CC and on D+/D-: a wall charger on a USB-A cable */
#define MP2762A_IIN_WALL		2000000
/* What the boot loader sets, and the limit when the device tree has none */
#define MP2762A_IIN_DEFAULT		1500000
#define MP2762A_IIN_STEP		250000
/* Two steps of the ADC above the input floor. The vendor stops at 4535 mV. */
#define MP2762A_VIN_WEAK		4550000

#define MP2762A_VBATT_STOP		8800000
#define MP2762A_VBATT_RESUME		8600000

/*
 * When the watchdog runs out, the chip goes back to 8.4 V and 1 A. It then takes
 * a battery with more than 8.6 V for a fault and opens the battery FET, so the
 * phone lives on the cable alone. That is worse than what the watchdog is for:
 * a battery this full takes little current anyway.
 */
#define MP2762A_VBATT_WATCHDOG_ON	8350000
#define MP2762A_VBATT_WATCHDOG_OFF	8450000

#define MP2762A_PERIOD			(10 * HZ)
#define MP2762A_ENUM_TIME		(5 * HZ)
#define MP2762A_BOOT_TIME		(30 * HZ)
#define MP2762A_WEAK_TIME		(15 * 60 * HZ)
#define MP2762A_GAUGE_RETRIES		3

struct mp2762a {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct power_supply *gauge;
	struct iio_channel *port_temp;
	struct delayed_work work;

	/* Protects the state below and the order of the register writes */
	struct mutex lock;
	bool ready;
	bool online;
	bool inhibit;
	bool enough;
	bool overvolt;
	bool watchdog;
	unsigned int gauge_errors;
	unsigned int cooling;
	unsigned int fault;
	unsigned long plugged;
	unsigned long weak;
	int start_percent;
	int end_percent;
	int health;
	u32 vbatt_uv;
	u32 ichg_max_ua;
	u32 iin_max_ua;
	u32 host_ua;
	u32 source_ua;
	u32 limit_ua;
	u32 temp_ua;
	u32 iin_ua;
	u32 ichg_ua;
};

/* Charge current by the temperature of the battery in 0.1 degrees Celsius */
static const struct {
	int below;
	u32 ua;
} mp2762a_temp_steps[] = {
	{ 0, 0 },
	{ 100, 500000 },
	{ 400, 1100000 },
	{ 420, 700000 },
	{ 435, 500000 },
	{ 450, 300000 },
};

/* Charge current by the state of the cooling device */
static const u32 mp2762a_cooling_ua[] = { 1100000, 800000, 600000, 400000, 200000, 0 };

/* Input limit by the temperature of the USB port in degrees Celsius */
#define MP2762A_PORT_WARM		50
#define MP2762A_PORT_HOT		57

static bool mp2762a_precious_reg(struct device *dev, unsigned int reg)
{
	/* Reading clears the faults */
	return reg == MP2762A_FAULT;
}

static const struct regmap_config mp2762a_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = MP2762A_MAX_REG,
	.precious_reg = mp2762a_precious_reg,
};

/* Write only what differs, and only trust what can be read back */
static int mp2762a_set(struct mp2762a *m, unsigned int reg, unsigned int mask,
		       unsigned int val)
{
	unsigned int old, now;
	int ret;

	ret = regmap_read(m->regmap, reg, &old);
	if (ret)
		return ret;
	if ((old & mask) == val)
		return 0;

	ret = regmap_write(m->regmap, reg, (old & ~mask) | val);
	if (ret)
		return ret;

	ret = regmap_read(m->regmap, reg, &now);
	if (ret)
		return ret;
	if ((now & mask) != val) {
		dev_err(m->dev, "register %02x is %02x instead of %02x\n",
			reg, now, (old & ~mask) | val);
		return -EIO;
	}

	return 0;
}

static int mp2762a_adc_once(struct mp2762a *m, unsigned int reg, unsigned int *code)
{
	unsigned int low, high, again;
	int ret, i;

	/* The two halves are not latched together */
	for (i = 0; i < 3; i++) {
		ret = regmap_read(m->regmap, reg + 1, &high);
		if (!ret)
			ret = regmap_read(m->regmap, reg, &low);
		if (!ret)
			ret = regmap_read(m->regmap, reg + 1, &again);
		if (ret)
			return ret;
		if (high == again)
			break;
	}
	*code = (again << 8 | low) >> 6;

	return 0;
}

static int mp2762a_adc(struct mp2762a *m, unsigned int reg, unsigned int *code)
{
	unsigned int last;
	int ret, i;

	/* Now and then a single value is far off: believe what comes back twice */
	ret = mp2762a_adc_once(m, reg, code);
	for (i = 0; !ret && i < 4; i++) {
		last = *code;
		ret = mp2762a_adc_once(m, reg, code);
		if (!ret && abs_diff(last, *code) <= 16)
			break;
	}

	return ret;
}

static int mp2762a_adc_scaled(struct mp2762a *m, unsigned int reg, int scale,
			      int *val)
{
	unsigned int code;
	int ret;

	ret = mp2762a_adc(m, reg, &code);
	if (!ret)
		*val = code * scale;

	return ret;
}

static int mp2762a_get_vin(struct mp2762a *m, int *uv)
{
	return mp2762a_adc_scaled(m, MP2762A_ADC_VIN, 25000, uv);
}

static int mp2762a_set_iin(struct mp2762a *m, u32 ua)
{
	unsigned int code = min(ua, m->iin_max_ua) / MP2762A_CURRENT_STEP;
	int ret;

	ret = mp2762a_set(m, MP2762A_IIN_LIM2, MP2762A_LIM_MASK, code);
	if (!ret)
		ret = mp2762a_set(m, MP2762A_IIN_LIM1, MP2762A_LIM_MASK, code);
	if (!ret)
		m->iin_ua = code * MP2762A_CURRENT_STEP;

	return ret;
}

/*
 * Ask for more in small steps and stop when the voltage drops. The chip holds
 * the input at 4.5 V by itself, this only keeps a weak source away from that.
 */
static int mp2762a_raise_iin(struct mp2762a *m, u32 ua)
{
	int ret, uv;
	u32 last;

	if (ua <= m->iin_ua)
		return mp2762a_set_iin(m, ua);

	while (m->iin_ua < ua) {
		last = m->iin_ua;
		ret = mp2762a_set_iin(m, min(last + MP2762A_IIN_STEP, ua));
		if (ret)
			return ret;
		if (m->iin_ua == last)
			break;
		msleep(100);
		ret = mp2762a_get_vin(m, &uv);
		if (ret)
			return ret;
		if (uv < MP2762A_VIN_WEAK) {
			dev_info(m->dev, "source is weak, %d mV at %u mA\n",
				 uv / 1000, m->iin_ua / 1000);
			m->source_ua = max(last, MP2762A_IIN_USB);
			m->weak = jiffies;
			return mp2762a_set_iin(m, m->source_ua);
		}
	}

	return 0;
}

static int mp2762a_set_ichg(struct mp2762a *m, u32 ua)
{
	int ret;

	ua = min(ua, m->ichg_max_ua);
	if (ua < MP2762A_CURRENT_STEP) {
		ret = mp2762a_set(m, MP2762A_CFG0, MP2762A_CFG0_CHG_EN, 0);
		if (!ret)
			m->ichg_ua = 0;
		return ret;
	}

	ret = mp2762a_set(m, MP2762A_VBATT, MP2762A_VBATT_REG,
			  FIELD_PREP(MP2762A_VBATT_REG,
				     (m->vbatt_uv - MP2762A_VBATT_OFFSET) /
				     MP2762A_VBATT_STEP));
	if (!ret)
		ret = mp2762a_set(m, MP2762A_ICHG, MP2762A_LIM_MASK,
				  ua / MP2762A_CURRENT_STEP);
	if (!ret)
		ret = mp2762a_set(m, MP2762A_CFG0, MP2762A_CFG0_CHG_EN,
				  MP2762A_CFG0_CHG_EN);
	if (!ret)
		m->ichg_ua = ua;

	return ret;
}

static int mp2762a_set_watchdog(struct mp2762a *m, bool on)
{
	int ret;

	/* 40 s. The end of charge and the safety timer always stay on. */
	ret = mp2762a_set(m, MP2762A_CFG1,
			  MP2762A_CFG1_EN_TERM | MP2762A_CFG1_WTD |
			  MP2762A_CFG1_EN_TMR | MP2762A_CFG1_TMR2X_EN,
			  MP2762A_CFG1_EN_TERM | MP2762A_CFG1_EN_TMR |
			  MP2762A_CFG1_TMR2X_EN |
			  FIELD_PREP(MP2762A_CFG1_WTD, on));
	if (!ret && on)
		ret = regmap_set_bits(m->regmap, MP2762A_CFG0,
				      MP2762A_CFG0_WTD_RST);

	return ret;
}

/* Settings that are safe for as long as it takes, without anybody looking */
static int mp2762a_rest(struct mp2762a *m, u32 iin_ua)
{
	int ret;

	ret = mp2762a_set_ichg(m, MP2762A_ICHG_REST);
	if (!ret)
		ret = mp2762a_set_iin(m, iin_ua);
	if (!ret)
		ret = mp2762a_set_watchdog(m, false);

	return ret;
}

static int mp2762a_gauge(struct mp2762a *m, enum power_supply_property psp, int *v)
{
	union power_supply_propval val;
	struct power_supply *gauge;
	int ret;

	if (!m->gauge) {
		gauge = power_supply_get_by_reference(dev_fwnode(m->dev),
						      "mps,fuel-gauge");
		if (IS_ERR_OR_NULL(gauge))
			return -ENODEV;
		m->gauge = gauge;
	}

	ret = power_supply_get_property(m->gauge, psp, &val);
	if (!ret)
		*v = val.intval;

	return ret;
}

static u32 mp2762a_temp_to_ua(int temp)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(mp2762a_temp_steps); i++)
		if (temp < mp2762a_temp_steps[i].below)
			return mp2762a_temp_steps[i].ua;

	return 0;
}

static u32 mp2762a_charge_ua(struct mp2762a *m)
{
	int health = POWER_SUPPLY_HEALTH_GOOD;
	int temp, uv, percent, margin;
	u32 ua;

	if (mp2762a_gauge(m, POWER_SUPPLY_PROP_TEMP, &temp) ||
	    mp2762a_gauge(m, POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv) ||
	    temp < -400 || temp > 1000 || uv < 4000000 || uv > 10000000) {
		/* Once is no reason to stop. Several times in a row is. */
		if (m->gauge_errors < MP2762A_GAUGE_RETRIES) {
			m->gauge_errors++;
			return min(m->ichg_ua, MP2762A_ICHG_REST);
		}
		if (m->temp_ua)
			dev_err(m->dev, "no answer from the fuel gauge, charging stopped\n");
		m->temp_ua = 0;
		m->health = POWER_SUPPLY_HEALTH_UNKNOWN;
		return 0;
	}
	m->gauge_errors = 0;

	ua = mp2762a_temp_to_ua(temp);
	if (ua > m->temp_ua) {
		/* More current only when the temperature is clearly inside the step */
		margin = m->temp_ua ? 10 : 20;
		ua = min(mp2762a_temp_to_ua(temp - margin),
			 mp2762a_temp_to_ua(temp + margin));
		ua = max(ua, m->temp_ua);
	}
	if (!ua)
		health = temp > 250 ? POWER_SUPPLY_HEALTH_OVERHEAT :
				      POWER_SUPPLY_HEALTH_COLD;
	if (!ua != !m->temp_ua)
		dev_info(m->dev, "battery at %d.%d degrees, charging %s\n",
			 temp / 10, abs(temp % 10), ua ? "allowed" : "stopped");
	m->temp_ua = ua;

	if (uv > MP2762A_VBATT_STOP)
		m->overvolt = true;
	else if (uv < MP2762A_VBATT_RESUME)
		m->overvolt = false;
	if (m->overvolt) {
		health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		ua = 0;
	}
	m->health = health;

	if (uv < MP2762A_VBATT_WATCHDOG_ON)
		m->watchdog = true;
	else if (uv > MP2762A_VBATT_WATCHDOG_OFF)
		m->watchdog = false;

	if (m->end_percent < 100 &&
	    !mp2762a_gauge(m, POWER_SUPPLY_PROP_CAPACITY, &percent)) {
		if (percent >= m->end_percent)
			m->enough = true;
		else if (percent <= m->start_percent)
			m->enough = false;
	} else {
		m->enough = false;
	}

	if (m->inhibit || m->enough)
		return 0;

	return min3(ua, mp2762a_cooling_ua[m->cooling], m->limit_ua);
}

static int mp2762a_from_port(struct mp2762a *m, enum power_supply_property psp)
{
	union power_supply_propval val;

	return power_supply_get_property_from_supplier(m->psy, psp, &val) ? 0 : val.intval;
}

static u32 mp2762a_input_ua(struct mp2762a *m)
{
	int port_ua, temp;
	u32 ua;

	/* 1.5 or 3 A on the CC pins, or a contract. USB-A cables give nothing. */
	port_ua = mp2762a_from_port(m, POWER_SUPPLY_PROP_CURRENT_MAX);
	if (port_ua > 0)
		ua = max(port_ua, MP2762A_IIN_USB);
	else if (m->host_ua)
		ua = clamp(m->host_ua, MP2762A_IIN_USB, 900000);
	else if (time_before(jiffies, m->plugged + MP2762A_ENUM_TIME))
		ua = MP2762A_IIN_USB;
	else
		ua = MP2762A_IIN_WALL;

	if (m->port_temp && iio_read_channel_processed(m->port_temp, &temp) >= 0) {
		temp /= MILLIDEGREE_PER_DEGREE;
		if (temp >= MP2762A_PORT_HOT && temp < 125)
			ua = 100000;
		else if (temp >= MP2762A_PORT_WARM && temp < 125)
			ua = min(ua, MP2762A_IIN_USB);
	}

	return min3(ua, m->source_ua, m->iin_max_ua);
}

static void mp2762a_check_faults(struct mp2762a *m)
{
	static const char * const reason[] = {
		"no charge fault", "input voltage too high", "chip too hot", "safety timer",
	};
	unsigned int fault;

	if (regmap_read(m->regmap, MP2762A_FAULT, &fault))
		return;

	/* Without the watchdog the chip always says that it has run out */
	if (!m->watchdog)
		fault &= ~MP2762A_FAULT_WATCHDOG;
	if (fault == m->fault)
		return;
	m->fault = fault;
	if (!fault)
		return;

	dev_warn(m->dev, "fault %02x: %s%s%s\n", fault,
		 reason[FIELD_GET(MP2762A_FAULT_CHG, fault)],
		 fault & MP2762A_FAULT_BATT ? ", battery voltage too high" : "",
		 fault & MP2762A_FAULT_WATCHDOG ? ", watchdog has reset the settings" : "");
}

static int mp2762a_update(struct mp2762a *m)
{
	u32 ichg = mp2762a_charge_ua(m), iin = mp2762a_input_ua(m);
	int ret;

	/*
	 * The input floor, and as little of the second input limit as possible:
	 * the vendor found damaged chips with the default.
	 */
	ret = mp2762a_set(m, MP2762A_VIN_MIN, 0xff, MP2762A_VIN_MIN_4500MV);
	if (!ret)
		ret = mp2762a_set(m, MP2762A_LIM2_TIME, GENMASK(7, 1), 0);
	if (!ret)
		ret = mp2762a_set(m, MP2762A_LIM_PERIOD, GENMASK(7, 1), GENMASK(7, 1));
	/* Less current first, then less or more input, then more current */
	if (!ret && ichg <= m->ichg_ua)
		ret = mp2762a_set_ichg(m, ichg);
	if (!ret)
		ret = mp2762a_raise_iin(m, iin);
	if (!ret)
		ret = mp2762a_set_ichg(m, ichg);
	if (!ret)
		ret = mp2762a_set_watchdog(m, m->watchdog);

	return ret;
}

static void mp2762a_work(struct work_struct *work)
{
	struct mp2762a *m = container_of(to_delayed_work(work), struct mp2762a, work);
	bool changed = false;
	unsigned int status;
	u32 iin, ichg;
	int ret;

	mutex_lock(&m->lock);
	if (!m->ready)
		goto unlock;
	iin = m->iin_ua;
	ichg = m->ichg_ua;

	ret = regmap_read(m->regmap, MP2762A_STATUS, &status);
	if (ret)
		goto again;

	if (m->online != !!(status & MP2762A_STATUS_ACOK)) {
		m->online = !m->online;
		/* While Android starts, a PC takes longer to set up USB */
		m->plugged = time_before(jiffies, INITIAL_JIFFIES + MP2762A_BOOT_TIME) ?
			     INITIAL_JIFFIES + MP2762A_BOOT_TIME : jiffies;
		m->source_ua = MP2762A_IIN_MAX;
		changed = true;
		if (m->online) {
			/* The temperature of the battery has to be watched */
			pm_stay_awake(m->dev);
		} else {
			m->host_ua = 0;
			pm_relax(m->dev);
		}
	}

	if (!m->online) {
		/* mp2762a_external_power_changed() starts this again */
		ret = mp2762a_rest(m, MP2762A_IIN_USB);
		if (ret)
			goto again;
		goto unlock;
	}

	/* One dip must not slow down the whole charge: look again */
	if (m->source_ua < MP2762A_IIN_MAX &&
	    time_after(jiffies, m->weak + MP2762A_WEAK_TIME))
		m->source_ua = MP2762A_IIN_MAX;

	mp2762a_check_faults(m);
	ret = mp2762a_update(m);
	changed |= m->iin_ua != iin || m->ichg_ua != ichg;

again:
	/* The watchdog of the chip takes over if this goes on */
	if (ret)
		dev_err_ratelimited(m->dev, "charger doesn't do what it should: %d\n", ret);
	queue_delayed_work(system_freezable_wq, &m->work, MP2762A_PERIOD);
unlock:
	mutex_unlock(&m->lock);

	if (changed) {
		dev_dbg(m->dev, "%s, input %u mA, charge %u mA\n",
			m->online ? "online" : "offline", m->iin_ua / 1000,
			m->ichg_ua / 1000);
		power_supply_changed(m->psy);
	}
}

static void mp2762a_kick(struct mp2762a *m)
{
	if (READ_ONCE(m->ready))
		mod_delayed_work(system_freezable_wq, &m->work, 0);
}

static void mp2762a_external_power_changed(struct power_supply *psy)
{
	mp2762a_kick(power_supply_get_drvdata(psy));
}

static int mp2762a_get_status(struct mp2762a *m, int *val)
{
	unsigned int status;
	int ret;

	ret = regmap_read(m->regmap, MP2762A_STATUS, &status);
	if (ret)
		return ret;

	if (!(status & MP2762A_STATUS_ACOK)) {
		*val = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;
	}

	switch (FIELD_GET(MP2762A_STATUS_CHG, status)) {
	case 0:
		*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case 3:
		*val = POWER_SUPPLY_STATUS_FULL;
		break;
	default:
		*val = POWER_SUPPLY_STATUS_CHARGING;
	}

	return 0;
}

static const enum power_supply_property mp2762a_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

static int mp2762a_get_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct mp2762a *m = power_supply_get_drvdata(psy);
	unsigned int reg;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		return mp2762a_get_status(m, &val->intval);
	case POWER_SUPPLY_PROP_ONLINE:
		ret = regmap_read(m->regmap, MP2762A_STATUS, &reg);
		if (ret)
			return ret;
		val->intval = !!(reg & MP2762A_STATUS_ACOK);
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = m->health;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		ret = regmap_read(m->regmap, MP2762A_IIN_LIM1, &reg);
		if (ret)
			return ret;
		val->intval = (reg & MP2762A_LIM_MASK) * MP2762A_CURRENT_STEP;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = 5000000;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return mp2762a_adc_scaled(m, MP2762A_ADC_IIN, 6250, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return mp2762a_get_vin(m, &val->intval);
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		return mp2762a_adc_scaled(m, MP2762A_ADC_ICHG, 12500, &val->intval);
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		val->intval = m->ichg_ua;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = m->vbatt_uv;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
		val->intval = m->limit_ua;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		val->intval = m->start_percent;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		val->intval = m->end_percent;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		val->intval = m->inhibit ? POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE :
					   POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		ret = mp2762a_adc(m, MP2762A_ADC_TJ, &reg);
		if (ret)
			return ret;
		/* 2.578 steps per degree, 903 at 0 degrees */
		val->intval = (903 - (int)reg) * 10000 / 2578;
		return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "MPS";
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "MP2762A";
		return 0;
	default:
		return -EINVAL;
	}
}

static int mp2762a_set_property(struct power_supply *psy,
				enum power_supply_property psp,
				const union power_supply_propval *val)
{
	struct mp2762a *m = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		/* Comes from the USB controller: what the PC allows, 0 without one */
		if (val->intval < 0)
			return -EINVAL;
		WRITE_ONCE(m->host_ua, val->intval);
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
		if (val->intval < 0)
			return -EINVAL;
		WRITE_ONCE(m->limit_ua, val->intval);
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		if (val->intval < 0 || val->intval > 100)
			return -EINVAL;
		WRITE_ONCE(m->start_percent, val->intval);
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		if (val->intval < 1 || val->intval > 100)
			return -EINVAL;
		WRITE_ONCE(m->end_percent, val->intval);
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		if (val->intval != POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO &&
		    val->intval != POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE)
			return -EINVAL;
		WRITE_ONCE(m->inhibit,
			   val->intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE);
		break;
	default:
		return -EINVAL;
	}
	mp2762a_kick(m);

	return 0;
}

static int mp2762a_property_is_writeable(struct power_supply *psy,
					 enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		return 1;
	default:
		return 0;
	}
}

static const struct power_supply_desc mp2762a_desc = {
	.name = "mp2762a-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.charge_behaviours = BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE),
	.properties = mp2762a_props,
	.num_properties = ARRAY_SIZE(mp2762a_props),
	.get_property = mp2762a_get_property,
	.set_property = mp2762a_set_property,
	.property_is_writeable = mp2762a_property_is_writeable,
	.external_power_changed = mp2762a_external_power_changed,
	/* The temperature is the one of the chip, not of the battery */
	.no_thermal = true,
};

static int mp2762a_get_max_state(struct thermal_cooling_device *cdev, unsigned long *state)
{
	*state = ARRAY_SIZE(mp2762a_cooling_ua) - 1;

	return 0;
}

static int mp2762a_get_cur_state(struct thermal_cooling_device *cdev, unsigned long *state)
{
	struct mp2762a *m = cdev->devdata;

	*state = READ_ONCE(m->cooling);

	return 0;
}

static int mp2762a_set_cur_state(struct thermal_cooling_device *cdev, unsigned long state)
{
	struct mp2762a *m = cdev->devdata;

	if (state >= ARRAY_SIZE(mp2762a_cooling_ua))
		return -EINVAL;
	if (READ_ONCE(m->cooling) != state) {
		WRITE_ONCE(m->cooling, state);
		mp2762a_kick(m);
	}

	return 0;
}

static const struct thermal_cooling_device_ops mp2762a_cooling_ops = {
	.get_max_state = mp2762a_get_max_state,
	.get_cur_state = mp2762a_get_cur_state,
	.set_cur_state = mp2762a_set_cur_state,
};

static void mp2762a_stop(void *data)
{
	struct mp2762a *m = data;

	mutex_lock(&m->lock);
	if (!m->ready) {
		mutex_unlock(&m->lock);
		return;
	}
	WRITE_ONCE(m->ready, false);
	mutex_unlock(&m->lock);
	cancel_delayed_work_sync(&m->work);

	/* As the boot loader leaves it. An empty battery needs the input to start. */
	if (mp2762a_rest(m, MP2762A_IIN_DEFAULT))
		dev_err(m->dev, "can't set the charger back\n");
	if (m->online)
		pm_relax(m->dev);
	if (m->gauge)
		power_supply_put(m->gauge);
	m->gauge = NULL;
}

static int mp2762a_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config cfg = {};
	struct power_supply_battery_info *info;
	struct thermal_cooling_device *cdev;
	unsigned int iin, ichg, vbatt, cfg0, cfg1, status;
	struct mp2762a *m;
	int ret;

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	m->dev = dev;
	m->health = POWER_SUPPLY_HEALTH_UNKNOWN;
	m->start_percent = 95;
	m->end_percent = 100;
	m->limit_ua = MP2762A_ICHG_MAX;
	m->source_ua = MP2762A_IIN_MAX;
	m->plugged = jiffies;
	i2c_set_clientdata(client, m);

	ret = devm_mutex_init(dev, &m->lock);
	if (ret)
		return ret;
	ret = devm_delayed_work_autocancel(dev, &m->work, mp2762a_work);
	if (ret)
		return ret;

	m->regmap = devm_regmap_init_i2c(client, &mp2762a_regmap_config);
	if (IS_ERR(m->regmap))
		return dev_err_probe(dev, PTR_ERR(m->regmap), "no regmap\n");

	m->port_temp = devm_iio_channel_get(dev, "port-temp");
	if (IS_ERR(m->port_temp)) {
		if (PTR_ERR(m->port_temp) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(m->port_temp), "no port sensor\n");
		m->port_temp = NULL;
	}

	m->iin_max_ua = MP2762A_IIN_DEFAULT;
	device_property_read_u32(dev, "input-current-limit-microamp", &m->iin_max_ua);
	m->iin_max_ua = clamp(m->iin_max_ua, MP2762A_IIN_USB, MP2762A_IIN_MAX);

	ret = regmap_read(m->regmap, MP2762A_IIN_LIM1, &iin);
	if (!ret)
		ret = regmap_read(m->regmap, MP2762A_ICHG, &ichg);
	if (!ret)
		ret = regmap_read(m->regmap, MP2762A_VBATT, &vbatt);
	if (!ret)
		ret = regmap_read(m->regmap, MP2762A_CFG0, &cfg0);
	if (!ret)
		ret = regmap_read(m->regmap, MP2762A_CFG1, &cfg1);
	if (!ret)
		ret = regmap_read(m->regmap, MP2762A_STATUS, &status);
	if (ret)
		return dev_err_probe(dev, ret, "no answer\n");
	m->iin_ua = (iin & MP2762A_LIM_MASK) * MP2762A_CURRENT_STEP;
	m->ichg_ua = (ichg & MP2762A_LIM_MASK) * MP2762A_CURRENT_STEP;

	cfg.fwnode = dev_fwnode(dev);
	cfg.drv_data = m;
	m->psy = devm_power_supply_register(dev, &mp2762a_desc, &cfg);
	if (IS_ERR(m->psy))
		return dev_err_probe(dev, PTR_ERR(m->psy), "no power supply\n");
	dev_info(dev, "found input %u mA, charge %u mA, %lu mV, %02x %02x, status %02x\n",
		 m->iin_ua / 1000, m->ichg_ua / 1000,
		 (MP2762A_VBATT_OFFSET + FIELD_GET(MP2762A_VBATT_REG, vbatt) *
		  MP2762A_VBATT_STEP) / 1000, cfg0, cfg1, status);

	/* Without the limits of the battery the chip is better left alone */
	ret = power_supply_get_battery_info(m->psy, &info);
	if (ret)
		return dev_err_probe(dev, ret, "no battery\n");
	if (info->constant_charge_voltage_max_uv < MP2762A_VBATT_OFFSET ||
	    info->constant_charge_current_max_ua < MP2762A_ICHG_REST) {
		power_supply_put_battery_info(m->psy, info);
		return dev_err_probe(dev, -EINVAL, "no limits for the battery\n");
	}
	m->vbatt_uv = min(info->constant_charge_voltage_max_uv, MP2762A_VBATT_MAX);
	m->ichg_max_ua = min(info->constant_charge_current_max_ua, MP2762A_ICHG_MAX);
	power_supply_put_battery_info(m->psy, info);

	cdev = devm_thermal_of_cooling_device_register(dev, 0, "charger", m,
						       &mp2762a_cooling_ops);
	if (IS_ERR(cdev))
		return dev_err_probe(dev, PTR_ERR(cdev), "no cooling device\n");

	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;

	WRITE_ONCE(m->ready, true);
	ret = devm_add_action_or_reset(dev, mp2762a_stop, m);
	if (ret)
		return ret;

	/* The fuel gauge and the port need a moment */
	queue_delayed_work(system_freezable_wq, &m->work, 2 * HZ);

	return 0;
}

static void mp2762a_shutdown(struct i2c_client *client)
{
	mp2762a_stop(i2c_get_clientdata(client));
}

static const struct of_device_id mp2762a_of_match[] = {
	{ .compatible = "mps,mp2762a" },
	{ }
};
MODULE_DEVICE_TABLE(of, mp2762a_of_match);

static const struct i2c_device_id mp2762a_id[] = {
	{ "mp2762a" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mp2762a_id);

static struct i2c_driver mp2762a_driver = {
	.driver = {
		.name = "mp2762a-charger",
		.of_match_table = mp2762a_of_match,
	},
	.probe = mp2762a_probe,
	.shutdown = mp2762a_shutdown,
	.id_table = mp2762a_id,
};
module_i2c_driver(mp2762a_driver);

MODULE_DESCRIPTION("MPS MP2762A charger");
MODULE_LICENSE("GPL");
