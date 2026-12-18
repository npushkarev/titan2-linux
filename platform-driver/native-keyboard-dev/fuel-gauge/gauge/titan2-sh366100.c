// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 SH366100 battery monitor, read-only. Development binding of
 * ../../../native-owned-power-supply on the stock device tree node, created explicitly
 * through new_device on the I2C11 controller. It shows the battery as
 * /sys/class/power_supply/battery. It never writes a gauge register and does not replace
 * the charger, its limits or any protection.
 */
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "board-node-path.h"
#include "gauge-core.h"

#define TITAN2_GAUGE_BUS "/soc/i2c@11d71000"
#define TITAN2_GAUGE_NODE "/soc/i2c@11d71000/sh366100@55"
#define TITAN2_GAUGE_COMPATIBLE "sh,sh366100"
#define TITAN2_GAUGE_IDLE_UA 20000

struct titan2_gauge {
	struct i2c_client *client;
	struct mutex lock; /* serializes SMBus reads and cached gauge state */
	struct sh366100_core core;
};

static bool forbidden_resource(const char *name)
{
	size_t size = strlen(name);

	return !strncmp(name, "pinctrl-", 8) || !strcmp(name, "clocks") ||
		!strcmp(name, "clock-names") || !strcmp(name, "interrupts") ||
		!strcmp(name, "interrupts-extended") ||
		!strcmp(name, "interrupt-parent") || !strcmp(name, "wakeup-source") ||
		(size >= 6 && !strcmp(name + size - 6, "-gpios")) ||
		(size >= 5 && !strcmp(name + size - 5, "-gpio")) ||
		(size >= 7 && !strcmp(name + size - 7, "-supply"));
}

/*
 * The client comes from new_device on a controller with no OF children, so it has no node
 * of its own. Check the position, then attach the stock node. The node owns no electrical
 * resource; a stock tree that lists one is a different board and is refused. The
 * development controller promises only plain I2C. i2c_smbus_read_word_data() emulates
 * read-word on it with the same two-message transfer the stock module sends.
 */
static int titan2_gauge_check_board(struct i2c_client *client)
{
	struct device *controller = client->adapter->dev.parent;
	struct device_node *node;
	struct property *property;
	u32 address;

	if (client->addr != 0x55 || client->flags || !controller ||
	    !titan2_node_is_at_path(controller->of_node, TITAN2_GAUGE_BUS))
		return -ENODEV;
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	node = of_find_node_by_path(TITAN2_GAUGE_NODE);
	if (!node)
		return -ENODEV;
	if (of_property_count_strings(node, "compatible") != 1 ||
	    !of_device_is_compatible(node, TITAN2_GAUGE_COMPATIBLE) ||
	    !of_device_is_available(node) ||
	    of_property_count_u32_elems(node, "reg") != 1 ||
	    of_property_read_u32(node, "reg", &address) || address != 0x55) {
		of_node_put(node);
		return -ENODEV;
	}
	for_each_property_of_node(node, property)
		if (forbidden_resource(property->name)) {
			of_node_put(node);
			return -EINVAL;
		}
	/* i2c_unregister_device() drops this reference. */
	device_set_node(&client->dev, of_fwnode_handle(node));
	return 0;
}

static int titan2_gauge_read_word(void *context, unsigned char command)
{
	struct titan2_gauge *gauge = context;

	/* Called only by the locked ACTIVE core, using one of its four constants.
	 * SMBus read-word sends the command byte then reads a little-endian word.
	 * This is not a register-data write or a manufacturer access transaction.
	 */
	return i2c_smbus_read_word_data(gauge->client, command);
}

/*
 * There is no charger driver, so the current is the only view of charging. Its sign is inferred:
 * it falls as the load rises, so positive means into the battery. Small values mean USB and the
 * load are about equal.
 */
static int titan2_gauge_status(int current_ua)
{
	if (current_ua > TITAN2_GAUGE_IDLE_UA)
		return POWER_SUPPLY_STATUS_CHARGING;
	if (current_ua < -TITAN2_GAUGE_IDLE_UA)
		return POWER_SUPPLY_STATUS_DISCHARGING;
	return POWER_SUPPLY_STATUS_NOT_CHARGING;
}

static int titan2_gauge_get_property(struct power_supply *supply,
				     enum power_supply_property property,
				     union power_supply_propval *value)
{
	struct titan2_gauge *gauge = power_supply_get_drvdata(supply);
	enum sh366100_metric metric;
	unsigned long long now_ms;
	int ret, result;

	switch (property) {
	case POWER_SUPPLY_PROP_PRESENT:
		value->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		value->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		metric = SH366100_CURRENT;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		metric = SH366100_VOLTAGE;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		metric = SH366100_TEMPERATURE;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		metric = SH366100_CAPACITY;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		metric = SH366100_CHARGE_NOW;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		metric = SH366100_CHARGE_FULL;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		metric = SH366100_CHARGE_FULL_DESIGN;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		metric = SH366100_CYCLE_COUNT;
		break;
	default:
		return -EINVAL;
	}
	mutex_lock(&gauge->lock);
	now_ms = ktime_to_ms(ktime_get_boottime());
	ret = sh366100_get(&gauge->core, metric, now_ms, &result);
	if (!ret) {
		if (property == POWER_SUPPLY_PROP_STATUS) {
			int status = titan2_gauge_status(result);

			if (status == POWER_SUPPLY_STATUS_NOT_CHARGING) {
				int soc = 0;

				if (!sh366100_get(&gauge->core, SH366100_CAPACITY,
						  now_ms, &soc) && soc >= 100)
					status = POWER_SUPPLY_STATUS_FULL;
			}
			value->intval = status;
		} else {
			value->intval = result;
		}
	}
	mutex_unlock(&gauge->lock);
	return ret;
}

static const enum power_supply_property titan2_gauge_properties[] = {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW, POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CAPACITY, POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL, POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CYCLE_COUNT
};

static const struct power_supply_desc titan2_gauge_description = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = titan2_gauge_properties,
	.num_properties = ARRAY_SIZE(titan2_gauge_properties),
	.get_property = titan2_gauge_get_property,
	.no_thermal = true
};

static void titan2_gauge_stop(void *context)
{
	struct titan2_gauge *gauge = context;

	/* Serializes and drains an already executing SMBus read. After this flag,
	 * callbacks return ENODEV without dereferencing client or touching I2C.
	 * No IRQ, work, clock, regulator or reset resource needs balancing.
	 */
	mutex_lock(&gauge->lock);
	sh366100_stop(&gauge->core);
	mutex_unlock(&gauge->lock);
}

static int titan2_gauge_probe(struct i2c_client *client)
{
	struct power_supply_config configuration = {0};
	struct power_supply *supply;
	struct titan2_gauge *gauge;
	int voltage;
	int ret = titan2_gauge_check_board(client);

	if (ret)
		return dev_err_probe(&client->dev, ret, "not the Titan 2 gauge position\n");
	gauge = devm_kzalloc(&client->dev, sizeof(*gauge), GFP_KERNEL);
	if (!gauge)
		return -ENOMEM;
	gauge->client = client;
	ret = devm_mutex_init(&client->dev, &gauge->lock);
	if (ret)
		return ret;
	ret = sh366100_init(&gauge->core, titan2_gauge_read_word, gauge);
	if (ret)
		return ret;
	i2c_set_clientdata(client, gauge);
	/* Registered before the power_supply devres entry: devres unregisters the
	 * supply before freeing this context; remove stops it before unregister.
	 */
	ret = devm_add_action_or_reset(&client->dev, titan2_gauge_stop, gauge);
	if (ret)
		return ret;
	/* A gauge that does not answer must not appear as a battery. */
	mutex_lock(&gauge->lock);
	ret = sh366100_get(&gauge->core, SH366100_VOLTAGE,
			   (unsigned long long)ktime_to_ms(ktime_get_boottime()), &voltage);
	mutex_unlock(&gauge->lock);
	if (ret)
		return dev_err_probe(&client->dev, ret, "first voltage read\n");
	dev_info(&client->dev, "battery voltage %d uV\n", voltage);
	configuration.drv_data = gauge;
	configuration.fwnode = dev_fwnode(&client->dev);
	configuration.no_wakeup_source = true;
	supply = devm_power_supply_register(&client->dev,
					    &titan2_gauge_description, &configuration);
	return PTR_ERR_OR_ZERO(supply);
}

static void titan2_gauge_remove(struct i2c_client *client)
{
	titan2_gauge_stop(i2c_get_clientdata(client));
}

static const struct i2c_device_id titan2_gauge_id[] = {
	{"titan2-sh366100"},
	{}
};

static struct i2c_driver titan2_gauge_driver = {
	.driver = { .name = "titan2-gauge-dev", .suppress_bind_attrs = true },
	.probe = titan2_gauge_probe,
	.remove = titan2_gauge_remove,
	.shutdown = titan2_gauge_remove,
	.id_table = titan2_gauge_id,
};
module_i2c_driver(titan2_gauge_driver);

MODULE_DESCRIPTION("Titan 2 SH366100 read-only battery monitor, development binding on the stock device tree node");
MODULE_LICENSE("GPL");
