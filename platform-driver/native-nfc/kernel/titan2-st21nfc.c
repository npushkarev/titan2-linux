// SPDX-License-Identifier: GPL-2.0-only
/*
 * ST21NFC NCI 2.0 I2C kernel driver (/dev/st21nfc) with hardware GPIO IRQ for Titan 2.
 *
 * Binds 11c20000.i2c @ 0x08 (sharing the bus cleanly with front touch 13-0067 under
 * the kernel I2C adapter lock, respecting titan2-i2c-dev's 16-byte FIFO limit).
 * VEN (GPIO 11) is kept LOW at boot, on close(), on remove(), and on shutdown().
 * IRQ (GPIO 2) wakes poll() via a real rising-edge interrupt instead of user-space polling.
 */
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "st21nfc-core.h"

#define DRIVER_NAME	"titan2-st21nfc"
#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");

struct titan2_st21nfc {
	struct i2c_client *client;
	struct miscdevice miscdev;
	struct gpio_desc *ven_desc;
	struct gpio_desc *irq_desc;
	int irq;
	struct mutex io_lock; /* serializes I2C transfers and VEN reset pulses */
	wait_queue_head_t irq_wq;
	atomic_t opened;
	atomic_t irq_count;
	atomic_t irq_pending;
	bool ven_high;
};

static irqreturn_t st21nfc_irq_handler(int irq, void *dev_id)
{
	struct titan2_st21nfc *nfc = dev_id;

	atomic_inc(&nfc->irq_count);
	atomic_set(&nfc->irq_pending, 1);
	wake_up_interruptible(&nfc->irq_wq);
	return IRQ_HANDLED;
}

static void st21nfc_set_ven_locked(struct titan2_st21nfc *nfc, bool high)
{
	gpiod_set_value_cansleep(nfc->ven_desc, high ? 1 : 0);
	nfc->ven_high = high;
}

static void st21nfc_pulse_reset_locked(struct titan2_st21nfc *nfc)
{
	int i;

	atomic_set(&nfc->irq_pending, 0);
	for (i = 0; i < ST21NFC_RESET_STEPS; i++) {
		st21nfc_set_ven_locked(nfc, st21nfc_reset_seq[i].ven_level != 0);
		msleep(st21nfc_reset_seq[i].delay_ms);
	}
}

static int st21nfc_open(struct inode *inode, struct file *file)
{
	struct titan2_st21nfc *nfc = container_of(file->private_data,
						  struct titan2_st21nfc, miscdev);

	if (atomic_cmpxchg(&nfc->opened, 0, 1) != 0)
		return -EBUSY;
	atomic_set(&nfc->irq_pending, 0);
	return 0;
}

static int st21nfc_release(struct inode *inode, struct file *file)
{
	struct titan2_st21nfc *nfc = container_of(file->private_data,
						  struct titan2_st21nfc, miscdev);

	mutex_lock(&nfc->io_lock);
	st21nfc_set_ven_locked(nfc, false);
	mutex_unlock(&nfc->io_lock);
	atomic_set(&nfc->irq_pending, 0);
	atomic_set(&nfc->opened, 0);
	return 0;
}

static ssize_t st21nfc_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct titan2_st21nfc *nfc = container_of(file->private_data,
						  struct titan2_st21nfc, miscdev);
	u8 kbuf[ST21NFC_MAX_READ];
	size_t want, done = 0;
	int ret = 0;

	if (!count)
		return 0;
	want = st21nfc_clamp_read_len(count);

	mutex_lock(&nfc->io_lock);
	if (!nfc->ven_high) {
		mutex_unlock(&nfc->io_lock);
		return -EIO;
	}
	atomic_set(&nfc->irq_pending, 0);
	while (done < want) {
		size_t chunk = st21nfc_next_rx_chunk(want - done);

		ret = i2c_master_recv(nfc->client, kbuf + done, (int)chunk);
		if (ret < 0)
			break;
		done += (size_t)ret;
		if ((size_t)ret < chunk)
			break;
	}
	mutex_unlock(&nfc->io_lock);

	if (ret < 0 && !done)
		return ret;
	if (copy_to_user(buf, kbuf, done))
		return -EFAULT;
	return (ssize_t)done;
}

static ssize_t st21nfc_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct titan2_st21nfc *nfc = container_of(file->private_data,
						  struct titan2_st21nfc, miscdev);
	u8 kbuf[ST21NFC_MAX_CHUNK];
	int ret;

	if (!st21nfc_tx_len_valid(count))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;

	mutex_lock(&nfc->io_lock);
	if (!nfc->ven_high) {
		mutex_unlock(&nfc->io_lock);
		return -EIO;
	}
	ret = i2c_master_send(nfc->client, kbuf, (int)count);
	mutex_unlock(&nfc->io_lock);
	return ret;
}

static __poll_t st21nfc_poll(struct file *file, poll_table *wait)
{
	struct titan2_st21nfc *nfc = container_of(file->private_data,
						  struct titan2_st21nfc, miscdev);
	__poll_t mask = 0;

	poll_wait(file, &nfc->irq_wq, wait);
	if (atomic_read(&nfc->irq_pending) || gpiod_get_value_cansleep(nfc->irq_desc) > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static long st21nfc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct titan2_st21nfc *nfc = container_of(file->private_data,
						  struct titan2_st21nfc, miscdev);

	switch (cmd) {
	case ST21NFC_GET_WAKEUP:
		return gpiod_get_value_cansleep(nfc->irq_desc) > 0 ? 1 : 0;
	case ST21NFC_PULSE_RESET:
		mutex_lock(&nfc->io_lock);
		st21nfc_pulse_reset_locked(nfc);
		mutex_unlock(&nfc->io_lock);
		return 0;
	case ST21NFC_POWER_OFF:
		mutex_lock(&nfc->io_lock);
		st21nfc_set_ven_locked(nfc, false);
		mutex_unlock(&nfc->io_lock);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations st21nfc_fops = {
	.owner = THIS_MODULE,
	.open = st21nfc_open,
	.release = st21nfc_release,
	.read = st21nfc_read,
	.write = st21nfc_write,
	.poll = st21nfc_poll,
	.unlocked_ioctl = st21nfc_ioctl,
};

static ssize_t irq_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_st21nfc *nfc = i2c_get_clientdata(to_i2c_client(dev));

	return sysfs_emit(buf, "%d\n", atomic_read(&nfc->irq_count));
}
static DEVICE_ATTR_RO(irq_count);

static ssize_t ven_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_st21nfc *nfc = i2c_get_clientdata(to_i2c_client(dev));

	return sysfs_emit(buf, "%d\n", nfc->ven_high ? 1 : 0);
}
static DEVICE_ATTR_RO(ven_state);

static ssize_t irq_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_st21nfc *nfc = i2c_get_clientdata(to_i2c_client(dev));

	return sysfs_emit(buf, "%d\n", gpiod_get_value_cansleep(nfc->irq_desc) > 0 ? 1 : 0);
}
static DEVICE_ATTR_RO(irq_state);

static struct attribute *st21nfc_attrs[] = {
	&dev_attr_irq_count.attr,
	&dev_attr_ven_state.attr,
	&dev_attr_irq_state.attr,
	NULL,
};
ATTRIBUTE_GROUPS(st21nfc);

static bool right_device(void)
{
	struct device_node *root = of_find_node_by_path("/");
	const char *serial = NULL;
	bool ok;

	if (!root)
		return false;
	of_property_read_string(root, "unihertz,reviewed-device-serial", &serial);
	ok = serial && (expected_serial[0] ? !strcmp(serial, expected_serial) :
		!strncmp(serial, TITAN2_SERIAL_PREFIX, sizeof(TITAN2_SERIAL_PREFIX) - 1));
	of_node_put(root);
	return ok;
}

static int titan2_st21nfc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct device_node *dt_np;
	struct titan2_st21nfc *nfc;
	int ret;

	if (!right_device())
		return -ENODEV;
	if (client->addr != ST21NFC_I2C_ADDR)
		return -ENODEV;

	dt_np = of_find_node_by_path("/soc/i2c@11c20000/st_nfc@08");
	if (!dt_np)
		return -ENODEV;

	nfc = devm_kzalloc(dev, sizeof(*nfc), GFP_KERNEL);
	if (!nfc) {
		of_node_put(dt_np);
		return -ENOMEM;
	}
	nfc->client = client;
	ret = devm_mutex_init(dev, &nfc->io_lock);
	if (ret) {
		of_node_put(dt_np);
		return ret;
	}
	init_waitqueue_head(&nfc->irq_wq);
	i2c_set_clientdata(client, nfc);

	nfc->ven_desc = devm_fwnode_gpiod_get_index(dev, of_fwnode_handle(dt_np),
						    "reset", 0, GPIOD_OUT_LOW,
						    "titan2-nfc-ven");
	if (IS_ERR(nfc->ven_desc)) {
		ret = PTR_ERR(nfc->ven_desc);
		of_node_put(dt_np);
		return dev_err_probe(dev, ret, "cannot get ST21NFC reset GPIO\n");
	}
	nfc->irq_desc = devm_fwnode_gpiod_get_index(dev, of_fwnode_handle(dt_np),
						    "irq", 0, GPIOD_IN,
						    "titan2-nfc-irq");
	of_node_put(dt_np);
	if (IS_ERR(nfc->irq_desc))
		return dev_err_probe(dev, PTR_ERR(nfc->irq_desc), "cannot get ST21NFC irq GPIO\n");

	nfc->irq = gpiod_to_irq(nfc->irq_desc);
	if (nfc->irq > 0) {
		ret = devm_request_threaded_irq(dev, nfc->irq, NULL, st21nfc_irq_handler,
						IRQF_TRIGGER_RISING | IRQF_ONESHOT,
						DRIVER_NAME, nfc);
		if (ret) {
			dev_warn(dev, "IRQ %d request failed (%d); continuing level-checked\n",
				 nfc->irq, ret);
			nfc->irq = 0;
		}
	}

	nfc->miscdev.minor = MISC_DYNAMIC_MINOR;
	nfc->miscdev.name = "st21nfc";
	nfc->miscdev.fops = &st21nfc_fops;
	nfc->miscdev.mode = 0600;
	ret = misc_register(&nfc->miscdev);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register /dev/st21nfc\n");

	dev_info(dev, "ST21NFC ready on /dev/st21nfc (addr=%#x, irq=%d)\n",
		 client->addr, nfc->irq);
	return 0;
}

static void titan2_st21nfc_remove(struct i2c_client *client)
{
	struct titan2_st21nfc *nfc = i2c_get_clientdata(client);

	misc_deregister(&nfc->miscdev);
	mutex_lock(&nfc->io_lock);
	st21nfc_set_ven_locked(nfc, false);
	mutex_unlock(&nfc->io_lock);
}

static void titan2_st21nfc_shutdown(struct i2c_client *client)
{
	struct titan2_st21nfc *nfc = i2c_get_clientdata(client);

	mutex_lock(&nfc->io_lock);
	st21nfc_set_ven_locked(nfc, false);
	mutex_unlock(&nfc->io_lock);
}

static const struct i2c_device_id titan2_st21nfc_ids[] = {
	{ DRIVER_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, titan2_st21nfc_ids);

static struct i2c_driver titan2_st21nfc_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.dev_groups = st21nfc_groups,
	},
	.probe = titan2_st21nfc_probe,
	.remove = titan2_st21nfc_remove,
	.shutdown = titan2_st21nfc_shutdown,
	.id_table = titan2_st21nfc_ids,
};
module_i2c_driver(titan2_st21nfc_driver);

MODULE_DESCRIPTION("Titan 2 ST21NFC NCI 2.0 I2C kernel driver (/dev/st21nfc)");
MODULE_LICENSE("GPL");
