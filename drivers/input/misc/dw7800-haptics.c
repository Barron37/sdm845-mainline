// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for the Dongwoon DW7800 I2C haptics controller.
 *
 * The DW7800 has a 10 register map and a sample FIFO.  Waveforms are not
 * generated on-chip: the host pushes signed 8-bit samples at the configured
 * sample rate (8 kHz) and the IC plays them out to the actuator, which is how
 * the vendor stack (Immersion's tspdrv) drives it as well.
 *
 * Register map:
 *   0x00 IC_INFO      0x01 VERSION     0x02 STATUS     0x03 FIFO_FULLNESS
 *   0x04 HAPTIC_DATA  0x05 SW_RESET    0x06 TIMING     0x07 LDO_LEVEL
 *   0x08 HW_RESET     0x09 PACKET_SIZE
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#define DW7800_REG_INFO		0x00
#define DW7800_REG_VERSION	0x01
#define DW7800_REG_STATUS	0x02
#define DW7800_REG_FIFOFULL	0x03
#define DW7800_REG_DATA		0x04
#define DW7800_REG_SWRESET	0x05
#define DW7800_REG_TIMING	0x06
#define DW7800_REG_LDO		0x07
#define DW7800_REG_HWRESET	0x08
#define DW7800_REG_PKTSIZE	0x09

#define DW7800_VERSION_7800	0x02

#define DW7800_SAMPLE_RATE	8000
#define DW7800_CHUNK		31	/* samples per i2c write */
#define DW7800_MAX_AMPLITUDE	127

/* One period of a sine wave, 256 steps, scaled to s8. */
static const s8 dw7800_sine[256] = {
	0, 3, 6, 9, 12, 16, 19, 22, 25, 28, 31, 34,
	37, 40, 43, 46, 49, 51, 54, 57, 60, 63, 65, 68,
	71, 73, 76, 78, 81, 83, 85, 88, 90, 92, 94, 96,
	98, 100, 102, 104, 106, 107, 109, 111, 112, 114, 115, 116,
	118, 119, 120, 121, 122, 123, 124, 124, 125, 126, 126, 127,
	127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 126,
	126, 125, 124, 124, 123, 122, 121, 120, 119, 118, 116, 115,
	114, 112, 111, 109, 107, 106, 104, 102, 100, 98, 96, 94,
	92, 90, 88, 85, 83, 81, 78, 76, 73, 71, 68, 65,
	63, 60, 57, 54, 51, 49, 46, 43, 40, 37, 34, 31,
	28, 25, 22, 19, 16, 12, 9, 6, 3, 0, -3, -6,
	-9, -12, -16, -19, -22, -25, -28, -31, -34, -37, -40, -43,
	-46, -49, -51, -54, -57, -60, -63, -65, -68, -71, -73, -76,
	-78, -81, -83, -85, -88, -90, -92, -94, -96, -98, -100, -102,
	-104, -106, -107, -109, -111, -112, -114, -115, -116, -118, -119, -120,
	-121, -122, -123, -124, -124, -125, -126, -126, -127, -127, -127, -127,
	-127, -127, -127, -127, -127, -127, -127, -127, -126, -126, -125, -124,
	-124, -123, -122, -121, -120, -119, -118, -116, -115, -114, -112, -111,
	-109, -107, -106, -104, -102, -100, -98, -96, -94, -92, -90, -88,
	-85, -83, -81, -78, -76, -73, -71, -68, -65, -63, -60, -57,
	-54, -51, -49, -46, -43, -40, -37, -34, -31, -28, -25, -22,
	-19, -16, -12, -9,
};

struct dw7800 {
	struct i2c_client *client;
	struct input_dev *input;
	struct task_struct *thread;
	wait_queue_head_t wait;
	spinlock_t lock;	/* protects amplitude and playing */
	u32 amplitude;		/* 0 .. DW7800_MAX_AMPLITUDE */
	u32 phase;
	u32 step;
	u32 ldo_level;
	bool playing;
};

static int dw7800_write(struct dw7800 *dw, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	int ret = i2c_master_send(dw->client, buf, sizeof(buf));

	return ret < 0 ? ret : 0;
}

static int dw7800_hw_init(struct dw7800 *dw)
{
	int ret;

	/* Software reset. */
	ret = dw7800_write(dw, DW7800_REG_SWRESET, 0x01);
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	/* htime = 2 (10 ms idle timeout), freq = 0 (8 kHz sample rate). */
	ret = dw7800_write(dw, DW7800_REG_TIMING, 2 << 4);
	if (ret)
		return ret;
	usleep_range(1000, 2000);

	ret = dw7800_write(dw, DW7800_REG_LDO, dw->ldo_level);
	if (ret)
		return ret;
	usleep_range(1000, 2000);

	return dw7800_write(dw, DW7800_REG_HWRESET, 0x00);
}

static int dw7800_stream(void *arg)
{
	struct dw7800 *dw = arg;
	u8 buf[DW7800_CHUNK + 1];
	unsigned long flags;
	u32 amp;
	int i;

	while (!kthread_should_stop()) {
		spin_lock_irqsave(&dw->lock, flags);
		if (!dw->playing || !dw->amplitude) {
			dw->playing = false;
			spin_unlock_irqrestore(&dw->lock, flags);
			wait_event_interruptible(dw->wait,
						 dw->playing ||
						 kthread_should_stop());
			continue;
		}
		amp = dw->amplitude;
		spin_unlock_irqrestore(&dw->lock, flags);

		buf[0] = DW7800_REG_DATA;
		for (i = 0; i < DW7800_CHUNK; i++) {
			s8 s = dw7800_sine[(dw->phase >> 8) & 0xff];

			buf[1 + i] = (u8)((s32)s * (s32)amp /
					  DW7800_MAX_AMPLITUDE);
			dw->phase += dw->step;
		}

		if (i2c_master_send(dw->client, buf, sizeof(buf)) < 0) {
			dev_err_ratelimited(&dw->client->dev,
					    "failed to stream samples\n");
			dw7800_hw_init(dw);
		}

		/* 31 samples at 8 kHz is 3.875 ms; keep slightly ahead. */
		usleep_range(3600, 3900);
	}

	return 0;
}

static int dw7800_play_effect(struct input_dev *dev, void *data,
			      struct ff_effect *effect)
{
	struct dw7800 *dw = input_get_drvdata(dev);
	unsigned long flags;
	u16 magnitude;
	u32 amp;

	if (effect->type != FF_RUMBLE)
		return 0;

	magnitude = effect->u.rumble.strong_magnitude;
	if (!magnitude)
		magnitude = effect->u.rumble.weak_magnitude;

	amp = (u32)magnitude * DW7800_MAX_AMPLITUDE / U16_MAX;

	spin_lock_irqsave(&dw->lock, flags);
	dw->amplitude = amp;
	dw->playing = amp > 0;
	spin_unlock_irqrestore(&dw->lock, flags);

	if (amp)
		wake_up_interruptible(&dw->wait);

	return 0;
}

static int dw7800_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct dw7800 *dw;
	struct input_dev *input;
	u32 freq_hz = 170;
	int ret;

	dw = devm_kzalloc(dev, sizeof(*dw), GFP_KERNEL);
	if (!dw)
		return -ENOMEM;

	dw->client = client;
	dw->ldo_level = 8;

	device_property_read_u32(dev, "dongwoon,frequency-hz", &freq_hz);
	device_property_read_u32(dev, "dongwoon,ldo-level", &dw->ldo_level);
	dw->step = (u32)(((u64)freq_hz << 16) / DW7800_SAMPLE_RATE);

	spin_lock_init(&dw->lock);
	init_waitqueue_head(&dw->wait);

	ret = i2c_smbus_read_byte_data(client, DW7800_REG_VERSION);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read version register\n");
	if (ret != DW7800_VERSION_7800)
		return dev_err_probe(dev, -ENODEV, "unexpected version 0x%02x\n",
				     ret);

	ret = dw7800_hw_init(dw);
	if (ret)
		return dev_err_probe(dev, ret, "hardware init failed\n");

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	dw->input = input;
	input->name = "dw7800-haptics";
	input->phys = "dw7800/input0";
	input_set_drvdata(input, dw);

	input_set_capability(input, EV_FF, FF_RUMBLE);
	ret = input_ff_create_memless(input, NULL, dw7800_play_effect);
	if (ret)
		return ret;

	ret = input_register_device(input);
	if (ret)
		return ret;

	dw->thread = kthread_run(dw7800_stream, dw, "dw7800-haptics");
	if (IS_ERR(dw->thread))
		return PTR_ERR(dw->thread);

	i2c_set_clientdata(client, dw);
	dev_info(dev, "DW7800 haptics ready (%u Hz, LDO level %u)\n",
		 freq_hz, dw->ldo_level);

	return 0;
}

static void dw7800_remove(struct i2c_client *client)
{
	struct dw7800 *dw = i2c_get_clientdata(client);

	kthread_stop(dw->thread);
	dw7800_write(dw, DW7800_REG_SWRESET, 0x01);
}

static int dw7800_suspend(struct device *dev)
{
	struct dw7800 *dw = dev_get_drvdata(dev);

	dw7800_write(dw, DW7800_REG_SWRESET, 0x01);

	return 0;
}

static int dw7800_resume(struct device *dev)
{
	struct dw7800 *dw = dev_get_drvdata(dev);

	return dw7800_hw_init(dw);
}

static DEFINE_SIMPLE_DEV_PM_OPS(dw7800_pm_ops, dw7800_suspend, dw7800_resume);

static const struct i2c_device_id dw7800_id[] = {
	{ "dw7800", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, dw7800_id);

static const struct of_device_id dw7800_of_match[] = {
	{ .compatible = "dongwoon,dw7800" },
	{ }
};
MODULE_DEVICE_TABLE(of, dw7800_of_match);

static struct i2c_driver dw7800_driver = {
	.driver = {
		.name = "dw7800-haptics",
		.of_match_table = dw7800_of_match,
		.pm = &dw7800_pm_ops,
	},
	.probe = dw7800_probe,
	.remove = dw7800_remove,
	.id_table = dw7800_id,
};
module_i2c_driver(dw7800_driver);

MODULE_AUTHOR("Misakiotoha <1841738040@qq.com>");
MODULE_DESCRIPTION("Dongwoon DW7800 I2C haptics driver");
MODULE_LICENSE("GPL");
