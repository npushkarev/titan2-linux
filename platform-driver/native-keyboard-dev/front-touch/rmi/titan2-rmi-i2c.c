// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011-2016 Synaptics Incorporated
 * Copyright (c) 2011 Unixphere
 *
 * Titan 2 front touchscreen: RMI4 I2C transport, from drivers/input/rmi4/rmi_i2c.c with the
 * native-front-touch patches. Development binding on the stock device tree node, created
 * explicitly through new_device on the I2C0 controller. It differs from upstream in this:
 *
 * - Transfers have the shape of the stock driver: the register offset in one message, then
 *   reads of up to 8 bytes that continue from the controller's register pointer, each with
 *   its own STOP. The adapter is FIFO only and refuses anything over 16 bytes.
 * - No regulator calls: the PMIC is read-only on this kernel, and the stock driver also
 *   talks to the controller before it touches mt6369_vtp. It relies on that rail being on.
 * - GPIO6, the touch reset, is never requested. The panel's power sequence owns it.
 * - The attention line is the stock node's GPIO7 through the EINT controller.
 * - Sysfs `sleep` attribute (0/1) invokes RMI4 F01 Sensor Sleep via rmi_driver_suspend/resume.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/irq.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/rmi.h>
#include <linux/sysfs.h>
#include "rmi_driver.h"

#define T2_TOUCH_ADDR 0x67
#define T2_TOUCH_ADAPTER_NODE "/soc/i2c@11c20000"
#define T2_TOUCH_NODE "/soc/i2c@11c20000/cap_touch@67"

#define RMI_PAGE_SELECT_REGISTER 0xff
#define RMI_I2C_PAGE(addr) (((addr) >> 8) & 0xff)
#define RMI_DEVICE_RESET_CMD 0x01

#define T2_READ_CHUNK 8U
#define T2_FIFO_BYTES 16U
/* The stock driver tries 5 times, 20 ms apart. The controller can NACK as it leaves doze. */
#define T2_NACK_TRIES 5
#define T2_NACK_WAIT_MS 20
#define T2_RESET_WAIT_MS 200

static bool t2_soft_reset;
module_param_named(soft_reset, t2_soft_reset, bool, 0444);
MODULE_PARM_DESC(soft_reset, "Send the F01 software reset at probe, as the stock driver does");

static bool t2_irq_falling;
module_param_named(irq_falling, t2_irq_falling, bool, 0444);
MODULE_PARM_DESC(irq_falling, "Use the stock falling edge instead of the RMI low level");

struct t2_touch {
	struct rmi_transport_dev xport;
	struct i2c_client *client;
	/* Serializes sysfs sleep/wake transitions and teardown against rmi_dev. */
	struct mutex sleep_mutex;
	/* Locks the current page and the register pointer across a block read. */
	struct mutex page_mutex;
	int page;
	bool sleeping;
	bool unregistered;
};

/* One message, closed by a STOP. */
static int t2_xfer(struct i2c_client *client, u8 *buf, u16 len, u16 flags)
{
	int tries = T2_NACK_TRIES;
	int ret;

	for (;;) {
		ret = i2c_transfer_buffer_flags(client, buf, len, flags);
		if (ret == len)
			return 0;
		if (ret >= 0)
			return -EIO;
		if (ret != -ENXIO || !--tries)
			return ret;
		msleep(T2_NACK_WAIT_MS);
	}
}

static int t2_set_page(struct t2_touch *touch, u8 page)
{
	u8 select[2] = { RMI_PAGE_SELECT_REGISTER, page };
	int ret = t2_xfer(touch->client, select, sizeof(select), 0);

	/* A failed transfer may already have changed the selected page. */
	touch->page = ret ? -1 : page;
	return ret;
}

static int t2_write_block(struct rmi_transport_dev *xport, u16 addr,
			  const void *buf, size_t len)
{
	struct t2_touch *touch = container_of(xport, struct t2_touch, xport);
	struct i2c_client *client = touch->client;
	u8 message[T2_FIFO_BYTES];
	int ret = 0;

	if (len > sizeof(message) - 1)
		return -EMSGSIZE;
	message[0] = addr & 0xff;
	memcpy(message + 1, buf, len);

	mutex_lock(&touch->page_mutex);
	if (RMI_I2C_PAGE(addr) != touch->page)
		ret = t2_set_page(touch, RMI_I2C_PAGE(addr));
	if (!ret)
		ret = t2_xfer(client, message, len + 1, 0);
	rmi_dbg(RMI_DEBUG_XPORT, &client->dev, "write %zd bytes at %#06x: %d (%*ph)\n",
		len, addr, ret, (int)len, buf);
	mutex_unlock(&touch->page_mutex);
	return ret;
}

static int t2_read_block(struct rmi_transport_dev *xport, u16 addr,
			 void *buf, size_t len)
{
	struct t2_touch *touch = container_of(xport, struct t2_touch, xport);
	struct i2c_client *client = touch->client;
	u8 offset = addr & 0xff;
	size_t done;
	int ret = 0;

	mutex_lock(&touch->page_mutex);
	if (RMI_I2C_PAGE(addr) != touch->page)
		ret = t2_set_page(touch, RMI_I2C_PAGE(addr));
	if (!ret)
		ret = t2_xfer(client, &offset, sizeof(offset), 0);
	for (done = 0; !ret && done < len; done += T2_READ_CHUNK)
		ret = t2_xfer(client, (u8 *)buf + done,
			      min_t(size_t, len - done, T2_READ_CHUNK), I2C_M_RD);
	rmi_dbg(RMI_DEBUG_XPORT, &client->dev, "read %zd bytes at %#06x: %d (%*ph)\n",
		len, addr, ret, (int)len, buf);
	mutex_unlock(&touch->page_mutex);
	return ret;
}

/* The RMI core calls this instead of sending its own reset; by default nothing is reset. */
static int t2_reset(struct rmi_transport_dev *xport, u16 reset_addr)
{
	static const u8 command = RMI_DEVICE_RESET_CMD;
	int ret;

	if (!t2_soft_reset)
		return 0;
	ret = t2_write_block(xport, reset_addr, &command, sizeof(command));
	if (!ret)
		msleep(T2_RESET_WAIT_MS);
	return ret;
}

static const struct rmi_transport_ops t2_ops = {
	.write_block = t2_write_block,
	.read_block = t2_read_block,
	.reset = t2_reset,
};

static int t2_set_sleep(struct t2_touch *touch, bool sleep)
{
	int ret;

	mutex_lock(&touch->sleep_mutex);
	if (touch->unregistered || !touch->xport.rmi_dev) {
		mutex_unlock(&touch->sleep_mutex);
		return -ENODEV;
	}
	if (sleep == touch->sleeping) {
		mutex_unlock(&touch->sleep_mutex);
		return 0;
	}
	if (sleep) {
		ret = rmi_driver_suspend(touch->xport.rmi_dev, false);
		if (ret) {
			/* rmi_driver_suspend disables the IRQ even when F01 suspend fails. */
			mutex_lock(&touch->page_mutex);
			touch->page = -1;
			mutex_unlock(&touch->page_mutex);
			rmi_driver_resume(touch->xport.rmi_dev, false);
		} else {
			touch->sleeping = true;
		}
	} else {
		mutex_lock(&touch->page_mutex);
		touch->page = -1;
		mutex_unlock(&touch->page_mutex);
		ret = rmi_driver_resume(touch->xport.rmi_dev, false);
		if (!ret)
			touch->sleeping = false;
	}
	mutex_unlock(&touch->sleep_mutex);
	return ret;
}

static ssize_t sleep_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct t2_touch *touch = dev_get_drvdata(dev);
	bool sleeping;

	mutex_lock(&touch->sleep_mutex);
	sleeping = touch->sleeping;
	mutex_unlock(&touch->sleep_mutex);
	return sysfs_emit(buf, "%u\n", sleeping ? 1 : 0);
}

static ssize_t sleep_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct t2_touch *touch = dev_get_drvdata(dev);
	bool sleep;
	int ret;

	ret = kstrtobool(buf, &sleep);
	if (ret)
		return ret;
	ret = t2_set_sleep(touch, sleep);
	return ret ?: count;
}
static DEVICE_ATTR_RW(sleep);

static struct attribute *t2_touch_attrs[] = {
	&dev_attr_sleep.attr,
	NULL,
};
ATTRIBUTE_GROUPS(t2_touch);

static void t2_unregister_transport(void *data)
{
	struct t2_touch *touch = data;

	mutex_lock(&touch->sleep_mutex);
	touch->unregistered = true;
	if (touch->sleeping && touch->xport.rmi_dev) {
		mutex_lock(&touch->page_mutex);
		touch->page = -1;
		mutex_unlock(&touch->page_mutex);
		rmi_driver_resume(touch->xport.rmi_dev, false);
		touch->sleeping = false;
	}
	mutex_unlock(&touch->sleep_mutex);
	rmi_unregister_transport_device(&touch->xport);
}

/* The client has no OF node of its own. Check the position and take the stock node's GPIO. */
static int t2_board(struct i2c_client *client)
{
	struct device *controller = client->adapter->dev.parent;
	struct device_node *expected = of_find_node_by_path(T2_TOUCH_ADAPTER_NODE);
	struct device_node *node;
	bool here = expected && controller && controller->of_node == expected;

	of_node_put(expected);
	if (client->addr != T2_TOUCH_ADDR || !here)
		return -ENODEV;
	node = of_find_node_by_path(T2_TOUCH_NODE);
	if (!node)
		return -ENODEV;
	device_set_node(&client->dev, of_fwnode_handle(node));
	of_node_put(node);
	return 0;
}

static int t2_touch_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct rmi_device_platform_data *pdata;
	struct gpio_desc *attention;
	struct t2_touch *touch;
	int irq;
	int ret;

	ret = t2_board(client);
	if (ret)
		return dev_err_probe(dev, ret, "not the Titan 2 front touch position\n");
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;
	touch = devm_kzalloc(dev, sizeof(*touch), GFP_KERNEL);
	if (!touch)
		return -ENOMEM;

	/* The stock property is touch,irq-gpio. It is an input and stays one. */
	attention = devm_gpiod_get(dev, "touch,irq", GPIOD_IN);
	if (IS_ERR(attention))
		return dev_err_probe(dev, PTR_ERR(attention), "attention GPIO\n");
	irq = gpiod_to_irq(attention);
	if (irq < 0)
		return dev_err_probe(dev, irq, "attention IRQ\n");
	if (t2_irq_falling) {
		ret = irq_set_irq_type(irq, IRQ_TYPE_EDGE_FALLING);
		if (ret)
			return ret;
	}

	pdata = &touch->xport.pdata;
	pdata->irq = irq;
	pdata->sensor_pdata.sensor_type = rmi_sensor_touchscreen;

	touch->client = client;
	mutex_init(&touch->sleep_mutex);
	mutex_init(&touch->page_mutex);
	touch->xport.dev = dev;
	touch->xport.proto_name = "i2c";
	touch->xport.ops = &t2_ops;
	i2c_set_clientdata(client, touch);

	/* Puts the page latch in a known state and shows the controller answers. */
	ret = t2_set_page(touch, 0);
	if (ret)
		return dev_err_probe(dev, ret, "no answer at %#x\n", client->addr);

	ret = rmi_register_transport_device(&touch->xport);
	if (ret)
		return dev_err_probe(dev, ret, "RMI registration\n");
	return devm_add_action_or_reset(dev, t2_unregister_transport, touch);
}

static const struct i2c_device_id t2_touch_id[] = {
	{ "titan2-touch" },
	{ }
};

static struct i2c_driver t2_touch_driver = {
	.driver = {
		.name = "titan2-touch",
		.dev_groups = t2_touch_groups,
	},
	.id_table = t2_touch_id,
	.probe = t2_touch_probe,
};
module_i2c_driver(t2_touch_driver);

MODULE_DESCRIPTION("Titan 2 front touchscreen RMI4 transport, development binding");
MODULE_LICENSE("GPL");
