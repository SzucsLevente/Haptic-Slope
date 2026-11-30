// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * bcm5974_haptic - MacBookPro12,1 (Early 2015) Force Touch trackpad driver
 * with configurable click strength / haptic feedback.
 *
 * Based on drivers/input/mouse/bcm5974.c:
 *   Copyright (C) 2008	Henrik Rydberg (rydberg@euromail.se)
 *   Copyright (C) 2015	John Horan (knasher@gmail.com)
 *   and the appletouch / touchd authors listed there.
 *
 * Haptic protocol (reverse engineered on the Magic Trackpad 2, same Force
 * Touch generation; see nexustar/linux-hid-magicmouse and
 * Eriskii/LinuxMagicForce):
 *   - Feature report 0x21 [0x21, on] switches between firmware clicking
 *     (firmware detects the click and fires the actuator itself) and host
 *     clicking (firmware stays silent, the host decides).
 *   - Output report 0x53 (14 bytes) fires one actuator pulse.
 *
 * haptic_mode:
 *   0 = firmware  : factory behaviour, identical to bcm5974
 *   1 = custom    : host click, our own click threshold and pulse strength
 *   2 = off       : host click, no actuator pulses at all
 *
 * This module only binds the MacBookPro12,1 trackpad; blacklist bcm5974.
 */

#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/usb/input.h>
#include <linux/hid.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/input/mt.h>

#define USB_VENDOR_ID_APPLE			0x05ac
#define USB_DEVICE_ID_APPLE_WELLSPRING9_ANSI	0x0272
#define USB_DEVICE_ID_APPLE_WELLSPRING9_ISO	0x0273
#define USB_DEVICE_ID_APPLE_WELLSPRING9_JIS	0x0274

#define BCM5974_DEVICE(prod) {					\
	.match_flags = (USB_DEVICE_ID_MATCH_DEVICE |		\
			USB_DEVICE_ID_MATCH_INT_CLASS |		\
			USB_DEVICE_ID_MATCH_INT_PROTOCOL),	\
	.idVendor = USB_VENDOR_ID_APPLE,			\
	.idProduct = (prod),					\
	.bInterfaceClass = USB_INTERFACE_CLASS_HID,		\
	.bInterfaceProtocol = USB_INTERFACE_PROTOCOL_MOUSE	\
}

static const struct usb_device_id bcm5974_table[] = {
	BCM5974_DEVICE(USB_DEVICE_ID_APPLE_WELLSPRING9_ANSI),
	BCM5974_DEVICE(USB_DEVICE_ID_APPLE_WELLSPRING9_ISO),
	BCM5974_DEVICE(USB_DEVICE_ID_APPLE_WELLSPRING9_JIS),
	{}
};
MODULE_DEVICE_TABLE(usb, bcm5974_table);

MODULE_DESCRIPTION("Apple MacBookPro12,1 Force Touch trackpad driver with haptic control");
MODULE_LICENSE("GPL");

/* ------------------------------------------------------------------ */
/* module parameters                                                   */
/* ------------------------------------------------------------------ */

static int debug = 1;
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "Debug level (1: errors, 2: mode switches, 3: clicks)");

#define dprintk(level, format, a...)\
	{ if (debug >= level) printk(KERN_DEBUG format, ##a); }

enum haptic_modes {
	HAPTIC_FIRMWARE = 0,
	HAPTIC_CUSTOM = 1,
	HAPTIC_OFF = 2,
};

static int haptic_mode = HAPTIC_FIRMWARE;
static int haptic_mode_set(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops haptic_mode_ops = {
	.set = haptic_mode_set,
	.get = param_get_int,
};
module_param_cb(haptic_mode, &haptic_mode_ops, &haptic_mode, 0644);
MODULE_PARM_DESC(haptic_mode,
	"0 = firmware (factory), 1 = custom strength/threshold, 2 = haptics off");

static unsigned int click_pressure;
module_param(click_pressure, uint, 0644);
MODULE_PARM_DESC(click_pressure,
	"Host-click press threshold in raw pressure units; 0 = use the firmware button bit");

static unsigned int release_pressure;
module_param(release_pressure, uint, 0644);
MODULE_PARM_DESC(release_pressure,
	"Host-click release threshold; 0 = 3/4 of click_pressure");

static unsigned int down_param = 0x170606;
module_param(down_param, uint, 0644);
MODULE_PARM_DESC(down_param,
	"Press pulse 0xSSAADD: SS = strength, AA = sharp component, DD = deep component (default 0x170606)");

static unsigned int up_param = 0x140000;
module_param(up_param, uint, 0644);
MODULE_PARM_DESC(up_param,
	"Release pulse 0xSSAADD, same layout as down_param; 0 = no release pulse (default 0x140000)");

static int haptic_xfer;
module_param(haptic_xfer, int, 0644);
MODULE_PARM_DESC(haptic_xfer,
	"How to send pulses: 0 = auto, 1 = interrupt OUT endpoint, 2 = SET_REPORT(Output)");

/* ------------------------------------------------------------------ */
/* device layout (wellspring9 / TYPE4)                                 */
/* ------------------------------------------------------------------ */

#define MAX_FINGERS		16
#define MAX_FINGER_ORIENTATION	16384

#define TP_EP			0x83
#define TP_HEADER		(23 * sizeof(__le16))
#define TP_BUTTON		31
#define TP_FSIZE		(15 * sizeof(__le16))
#define TP_DELTA		(1 * sizeof(__le16))
#define TP_DATALEN		(TP_HEADER + MAX_FINGERS * TP_FSIZE)

/* wellspring mode switch: feature report 0x02, byte 1 */
#define UM_SIZE			2
#define UM_REQ_VAL		0x302
#define UM_SWITCH_IDX		1
#define UM_SWITCH_ON		0x01
#define UM_SWITCH_OFF		0x00

#define HID_REQ_GET_REPORT_ID	1
#define HID_REQ_SET_REPORT_ID	9

#define HOST_CLICK_REPORT	0x21
#define HAPTIC_REPORT		0x53
#define HAPTIC_LEN		14

#define SN_PRESSURE	45
#define SN_WIDTH	25
#define SN_COORD	250
#define SN_ORIENT	10

struct bcm5974_param {
	int snratio;
	int min;
	int max;
};

static const struct bcm5974_param p_pressure = { SN_PRESSURE, 0, 300 };
static const struct bcm5974_param p_width = { SN_WIDTH, 0, 2048 };
static const struct bcm5974_param p_x = { SN_COORD, -4828, 5345 };
static const struct bcm5974_param p_y = { SN_COORD, -203, 6803 };
static const struct bcm5974_param p_orient = {
	SN_ORIENT, -MAX_FINGER_ORIENTATION, MAX_FINGER_ORIENTATION
};

struct tp_finger {
	__le16 origin;
	__le16 abs_x;
	__le16 abs_y;
	__le16 rel_x;
	__le16 rel_y;
	__le16 tool_major;
	__le16 tool_minor;
	__le16 orientation;
	__le16 touch_major;
	__le16 touch_minor;
	__le16 unused[2];
	__le16 pressure;	/* force touch pressure */
	__le16 multi;
} __attribute__((packed, aligned(2)));

/* pulse templates, bytes 2 / 5 / 10 are replaced by the *_param values */
static const u8 vib_down_tmpl[HAPTIC_LEN] = {
	0x53, 0x01, 0x17, 0x78, 0x02, 0x06, 0x24, 0x30, 0x06, 0x01,
	0x06, 0x18, 0x48, 0x12
};
static const u8 vib_up_tmpl[HAPTIC_LEN] = {
	0x53, 0x01, 0x14, 0x78, 0x02, 0x00, 0x24, 0x30, 0x06, 0x01,
	0x00, 0x18, 0x48, 0x12
};

#define PULSE_DOWN	BIT(0)
#define PULSE_UP	BIT(1)

struct bcm5974 {
	char phys[64];
	struct usb_device *udev;
	struct usb_interface *intf;
	struct input_dev *input;
	struct mutex pm_mutex;
	int opened;
	struct urb *tp_urb;
	u8 *tp_data;
	const struct tp_finger *index[MAX_FINGERS];
	struct input_mt_pos pos[MAX_FINGERS];
	int slots[MAX_FINGERS];
	struct work_struct mode_reset_work;
	unsigned long last_mode_reset;

	/* haptics */
	struct list_head node;
	int ifnum;
	int out_ep;			/* interrupt OUT endpoint number, 0 = none */
	bool host_click;		/* device is in host-click mode */
	bool clicked;			/* logical button state in host-click mode */
	unsigned long pulse_pending;	/* PULSE_* bits */
	u8 *haptic_buf;			/* DMA-able buffer for pulses */
	u8 *ctrl_buf;			/* DMA-able buffer for host-click */
	struct work_struct haptic_work;
	struct work_struct apply_work;
};

static LIST_HEAD(bcm5974_devices);
static DEFINE_MUTEX(bcm5974_devices_lock);

static int haptic_mode_set(const char *val, const struct kernel_param *kp)
{
	struct bcm5974 *dev;
	int mode, error;

	error = kstrtoint(val, 0, &mode);
	if (error)
		return error;
	if (mode < HAPTIC_FIRMWARE || mode > HAPTIC_OFF)
		return -EINVAL;

	*(int *)kp->arg = mode;

	mutex_lock(&bcm5974_devices_lock);
	list_for_each_entry(dev, &bcm5974_devices, node)
		schedule_work(&dev->apply_work);
	mutex_unlock(&bcm5974_devices_lock);

	return 0;
}

static inline int raw2int(__le16 x)
{
	return (signed short)le16_to_cpu(x);
}

static const struct tp_finger *get_tp_finger(const struct bcm5974 *dev, int i)
{
	u8 *f_base = dev->tp_data + TP_HEADER + TP_DELTA;

	return (const struct tp_finger *)(f_base + i * TP_FSIZE);
}

static void set_abs(struct input_dev *input, unsigned int code,
		    const struct bcm5974_param *p)
{
	int fuzz = p->snratio ? (p->max - p->min) / p->snratio : 0;

	input_set_abs_params(input, code, p->min, p->max, fuzz, 0);
}

static void setup_events_to_report(struct input_dev *input_dev)
{
	__set_bit(EV_ABS, input_dev->evbit);

	input_set_abs_params(input_dev, ABS_PRESSURE, 0, 256, 5, 0);
	input_set_abs_params(input_dev, ABS_TOOL_WIDTH, 0, 16, 0, 0);

	set_abs(input_dev, ABS_MT_TOUCH_MAJOR, &p_width);
	set_abs(input_dev, ABS_MT_TOUCH_MINOR, &p_width);
	set_abs(input_dev, ABS_MT_WIDTH_MAJOR, &p_width);
	set_abs(input_dev, ABS_MT_WIDTH_MINOR, &p_width);
	set_abs(input_dev, ABS_MT_ORIENTATION, &p_orient);
	set_abs(input_dev, ABS_MT_POSITION_X, &p_x);
	set_abs(input_dev, ABS_MT_POSITION_Y, &p_y);

	__set_bit(EV_KEY, input_dev->evbit);
	__set_bit(BTN_LEFT, input_dev->keybit);
	__set_bit(INPUT_PROP_BUTTONPAD, input_dev->propbit);

	input_mt_init_slots(input_dev, MAX_FINGERS,
		INPUT_MT_POINTER | INPUT_MT_DROP_UNUSED | INPUT_MT_TRACK);
}

/* ------------------------------------------------------------------ */
/* haptics                                                             */
/* ------------------------------------------------------------------ */

static int bcm5974_set_host_click(struct bcm5974 *dev, bool on)
{
	int ret;

	dev->ctrl_buf[0] = HOST_CLICK_REPORT;
	dev->ctrl_buf[1] = on ? 0x01 : 0x00;

	ret = usb_control_msg(dev->udev, usb_sndctrlpipe(dev->udev, 0),
			HID_REQ_SET_REPORT_ID,
			USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
			(HID_FEATURE_REPORT + 1) << 8 | HOST_CLICK_REPORT,
			dev->ifnum, dev->ctrl_buf, 2, 5000);
	if (ret != 2) {
		dev_warn(&dev->intf->dev, "host-click %s failed: %d\n",
			 on ? "on" : "off", ret);
		return ret < 0 ? ret : -EIO;
	}

	dev->host_click = on;
	dprintk(2, "bcm5974_haptic: host-click %s\n", on ? "on" : "off");
	return 0;
}

static void bcm5974_send_pulse(struct bcm5974 *dev, bool down)
{
	unsigned int param = down ? READ_ONCE(down_param) : READ_ONCE(up_param);
	int xfer = READ_ONCE(haptic_xfer);
	u8 *buf = dev->haptic_buf;
	int ret, actual;

	if (!down && !param)
		return;

	memcpy(buf, down ? vib_down_tmpl : vib_up_tmpl, HAPTIC_LEN);
	buf[2] = (param >> 16) & 0xff;
	buf[5] = (param >> 8) & 0xff;
	buf[10] = param & 0xff;

	if (xfer == 0)
		xfer = dev->out_ep ? 1 : 2;

	if (xfer == 1 && dev->out_ep) {
		ret = usb_interrupt_msg(dev->udev,
				usb_sndintpipe(dev->udev, dev->out_ep),
				buf, HAPTIC_LEN, &actual, 100);
	} else {
		ret = usb_control_msg(dev->udev, usb_sndctrlpipe(dev->udev, 0),
				HID_REQ_SET_REPORT_ID,
				USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
				(HID_OUTPUT_REPORT + 1) << 8 | HAPTIC_REPORT,
				dev->ifnum, buf, HAPTIC_LEN, 100);
	}

	if (ret < 0)
		dev_warn_ratelimited(&dev->intf->dev,
				     "haptic pulse failed: %d\n", ret);
}

static void bcm5974_haptic_work(struct work_struct *work)
{
	struct bcm5974 *dev = container_of(work, struct bcm5974, haptic_work);

	if (test_and_clear_bit(0, &dev->pulse_pending))
		bcm5974_send_pulse(dev, true);
	if (test_and_clear_bit(1, &dev->pulse_pending))
		bcm5974_send_pulse(dev, false);
}

static void bcm5974_queue_pulse(struct bcm5974 *dev, bool down)
{
	if (READ_ONCE(haptic_mode) != HAPTIC_CUSTOM)
		return;

	set_bit(down ? 0 : 1, &dev->pulse_pending);
	queue_work(system_highpri_wq, &dev->haptic_work);
}

/* bring the device into the state haptic_mode asks for; pm_mutex held */
static void bcm5974_apply_haptic_mode(struct bcm5974 *dev)
{
	bool want = READ_ONCE(haptic_mode) != HAPTIC_FIRMWARE;

	if (want != dev->host_click && bcm5974_set_host_click(dev, want) && want)
		dev_warn(&dev->intf->dev,
			 "trackpad refused host-click, staying in firmware mode\n");

	if (!dev->host_click && dev->clicked) {
		dev->clicked = false;
		input_report_key(dev->input, BTN_LEFT, 0);
		input_sync(dev->input);
	}
}

static void bcm5974_apply_work(struct work_struct *work)
{
	struct bcm5974 *dev = container_of(work, struct bcm5974, apply_work);

	mutex_lock(&dev->pm_mutex);
	if (dev->opened)
		bcm5974_apply_haptic_mode(dev);
	mutex_unlock(&dev->pm_mutex);
}

/* ------------------------------------------------------------------ */
/* input reporting                                                     */
/* ------------------------------------------------------------------ */

static void report_finger_data(struct input_dev *input, int slot,
			       const struct input_mt_pos *pos,
			       const struct tp_finger *f)
{
	input_mt_slot(input, slot);
	input_mt_report_slot_state(input, MT_TOOL_FINGER, true);

	input_report_abs(input, ABS_MT_TOUCH_MAJOR,
			 raw2int(f->touch_major) << 1);
	input_report_abs(input, ABS_MT_TOUCH_MINOR,
			 raw2int(f->touch_minor) << 1);
	input_report_abs(input, ABS_MT_WIDTH_MAJOR,
			 raw2int(f->tool_major) << 1);
	input_report_abs(input, ABS_MT_WIDTH_MINOR,
			 raw2int(f->tool_minor) << 1);
	input_report_abs(input, ABS_MT_ORIENTATION,
			 MAX_FINGER_ORIENTATION - raw2int(f->orientation));
	input_report_abs(input, ABS_MT_POSITION_X, pos->x);
	input_report_abs(input, ABS_MT_POSITION_Y, pos->y);
}

static void report_synaptics_data(struct input_dev *input,
				  const struct tp_finger *f, int raw_n)
{
	int abs_p = 0, abs_w = 0;

	if (raw_n) {
		int p = raw2int(f->touch_major);
		int w = raw2int(f->tool_major);

		if (p > 0 && raw2int(f->origin)) {
			abs_p = clamp_val(256 * p / p_pressure.max, 0, 255);
			abs_w = clamp_val(16 * w / p_width.max, 0, 15);
		}
	}

	input_report_abs(input, ABS_PRESSURE, abs_p);
	input_report_abs(input, ABS_TOOL_WIDTH, abs_w);
}

/* decide the logical button state while in host-click mode */
static bool host_click_state(struct bcm5974 *dev, int fw_button, int max_p)
{
	unsigned int cp = READ_ONCE(click_pressure);
	unsigned int rp = READ_ONCE(release_pressure);

	if (!cp)
		return fw_button;

	if (!rp || rp > cp)
		rp = cp * 3 / 4;

	return dev->clicked ? max_p >= (int)rp : max_p >= (int)cp;
}

static int report_tp_state(struct bcm5974 *dev, int size)
{
	const struct tp_finger *f;
	struct input_dev *input = dev->input;
	int raw_n, i, n = 0, max_p = 0, fw_button;

	if (size < TP_HEADER || (size - TP_HEADER) % TP_FSIZE != 0)
		return -EIO;

	raw_n = (size - TP_HEADER) / TP_FSIZE;

	for (i = 0; i < raw_n; i++) {
		f = get_tp_finger(dev, i);
		if (raw2int(f->touch_major) == 0)
			continue;
		dev->pos[n].x = raw2int(f->abs_x);
		dev->pos[n].y = p_y.min + p_y.max - raw2int(f->abs_y);
		max_p = max(max_p, raw2int(f->pressure));
		dev->index[n++] = f;
	}

	input_mt_assign_slots(input, dev->slots, dev->pos, n, 0);

	for (i = 0; i < n; i++)
		report_finger_data(input, dev->slots[i],
				   &dev->pos[i], dev->index[i]);

	input_mt_sync_frame(input);

	report_synaptics_data(input, get_tp_finger(dev, 0), raw_n);

	fw_button = dev->tp_data[TP_BUTTON];

	if (dev->host_click) {
		bool down = host_click_state(dev, fw_button, max_p);

		if (down != dev->clicked) {
			dev->clicked = down;
			dprintk(3, "bcm5974_haptic: %s at pressure %d\n",
				down ? "click" : "release", max_p);
			bcm5974_queue_pulse(dev, down);
		}
		input_report_key(input, BTN_LEFT, dev->clicked);
	} else {
		input_report_key(input, BTN_LEFT, fw_button);
	}

	input_sync(input);

	return 0;
}

/* ------------------------------------------------------------------ */
/* mode switching / traffic                                            */
/* ------------------------------------------------------------------ */

static int bcm5974_wellspring_mode(struct bcm5974 *dev, bool on)
{
	int retval = 0, size;
	char *data;

	data = kmalloc(UM_SIZE, GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	size = usb_control_msg(dev->udev, usb_rcvctrlpipe(dev->udev, 0),
			HID_REQ_GET_REPORT_ID,
			USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
			UM_REQ_VAL, dev->ifnum, data, UM_SIZE, 5000);
	if (size != UM_SIZE) {
		dev_err(&dev->intf->dev, "could not read from device\n");
		retval = -EIO;
		goto out;
	}

	data[UM_SWITCH_IDX] = on ? UM_SWITCH_ON : UM_SWITCH_OFF;

	size = usb_control_msg(dev->udev, usb_sndctrlpipe(dev->udev, 0),
			HID_REQ_SET_REPORT_ID,
			USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
			UM_REQ_VAL, dev->ifnum, data, UM_SIZE, 5000);
	if (size != UM_SIZE) {
		dev_err(&dev->intf->dev, "could not write to device\n");
		retval = -EIO;
		goto out;
	}

	dprintk(2, "bcm5974_haptic: switched to %s mode.\n",
		on ? "wellspring" : "normal");
out:
	kfree(data);
	return retval;
}

static void bcm5974_mode_reset_work(struct work_struct *work)
{
	struct bcm5974 *dev = container_of(work, struct bcm5974, mode_reset_work);
	int error;

	mutex_lock(&dev->pm_mutex);
	dev->last_mode_reset = jiffies;

	error = bcm5974_wellspring_mode(dev, false);
	if (error) {
		dev_err(&dev->intf->dev, "reset to normal mode failed\n");
		goto out;
	}

	usleep_range(1000, 2000);

	error = bcm5974_wellspring_mode(dev, true);
	if (error) {
		dev_err(&dev->intf->dev, "mode switch after reset failed\n");
		goto out;
	}

	/* the reset may have dropped host-click; re-apply */
	dev->host_click = false;
	if (dev->opened)
		bcm5974_apply_haptic_mode(dev);
out:
	mutex_unlock(&dev->pm_mutex);
}

static void bcm5974_irq_trackpad(struct urb *urb)
{
	struct bcm5974 *dev = urb->context;
	struct usb_interface *intf = dev->intf;
	int error;

	switch (urb->status) {
	case 0:
		break;
	case -EOVERFLOW:
	case -ECONNRESET:
	case -ENOENT:
	case -ESHUTDOWN:
		dev_dbg(&intf->dev, "trackpad urb shutting down: %d\n",
			urb->status);
		return;
	default:
		dev_dbg(&intf->dev, "trackpad urb status: %d\n", urb->status);
		goto exit;
	}

	/* control response ignored */
	if (dev->tp_urb->actual_length == 2)
		goto exit;

	if (report_tp_state(dev, dev->tp_urb->actual_length)) {
		dprintk(1, "bcm5974_haptic: bad trackpad package, length: %d\n",
			dev->tp_urb->actual_length);

		if (dev->tp_urb->actual_length == 8 &&
		    time_after(jiffies, dev->last_mode_reset + msecs_to_jiffies(1000)))
			schedule_work(&dev->mode_reset_work);
	}

exit:
	error = usb_submit_urb(dev->tp_urb, GFP_ATOMIC);
	if (error)
		dev_err(&intf->dev, "trackpad urb failed: %d\n", error);
}

/* pm_mutex held */
static int bcm5974_start_traffic(struct bcm5974 *dev)
{
	int error;

	error = bcm5974_wellspring_mode(dev, true);
	if (error) {
		dprintk(1, "bcm5974_haptic: mode switch failed\n");
		return error;
	}

	error = usb_submit_urb(dev->tp_urb, GFP_KERNEL);
	if (error) {
		bcm5974_wellspring_mode(dev, false);
		return error;
	}

	dev->host_click = false;
	dev->clicked = false;
	bcm5974_apply_haptic_mode(dev);

	return 0;
}

/* pm_mutex held */
static void bcm5974_pause_traffic(struct bcm5974 *dev)
{
	usb_kill_urb(dev->tp_urb);
	cancel_work_sync(&dev->haptic_work);
	if (dev->host_click)
		bcm5974_set_host_click(dev, false);
	dev->clicked = false;
	bcm5974_wellspring_mode(dev, false);
}

static int bcm5974_open(struct input_dev *input)
{
	struct bcm5974 *dev = input_get_drvdata(input);
	int error;

	error = usb_autopm_get_interface(dev->intf);
	if (error)
		return error;

	mutex_lock(&dev->pm_mutex);
	error = bcm5974_start_traffic(dev);
	if (!error)
		dev->opened = 1;
	mutex_unlock(&dev->pm_mutex);

	if (error)
		usb_autopm_put_interface(dev->intf);

	return error;
}

static void bcm5974_close(struct input_dev *input)
{
	struct bcm5974 *dev = input_get_drvdata(input);

	mutex_lock(&dev->pm_mutex);
	bcm5974_pause_traffic(dev);
	dev->opened = 0;
	mutex_unlock(&dev->pm_mutex);

	usb_autopm_put_interface(dev->intf);
}

static int bcm5974_suspend(struct usb_interface *iface, pm_message_t message)
{
	struct bcm5974 *dev = usb_get_intfdata(iface);

	mutex_lock(&dev->pm_mutex);
	if (dev->opened)
		bcm5974_pause_traffic(dev);
	mutex_unlock(&dev->pm_mutex);

	return 0;
}

static int bcm5974_resume(struct usb_interface *iface)
{
	struct bcm5974 *dev = usb_get_intfdata(iface);
	int error = 0;

	mutex_lock(&dev->pm_mutex);
	if (dev->opened)
		error = bcm5974_start_traffic(dev);
	mutex_unlock(&dev->pm_mutex);

	return error;
}

static int bcm5974_probe(struct usb_interface *iface,
			 const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(iface);
	struct usb_endpoint_descriptor *ep_out;
	struct bcm5974 *dev;
	struct input_dev *input_dev;
	int error = -ENOMEM;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	input_dev = input_allocate_device();
	if (!dev || !input_dev)
		goto err_free_devs;

	dev->udev = udev;
	dev->intf = iface;
	dev->input = input_dev;
	dev->ifnum = iface->cur_altsetting->desc.bInterfaceNumber;
	INIT_WORK(&dev->mode_reset_work, bcm5974_mode_reset_work);
	INIT_WORK(&dev->haptic_work, bcm5974_haptic_work);
	INIT_WORK(&dev->apply_work, bcm5974_apply_work);
	INIT_LIST_HEAD(&dev->node);
	mutex_init(&dev->pm_mutex);

	if (!usb_find_int_out_endpoint(iface->cur_altsetting, &ep_out))
		dev->out_ep = usb_endpoint_num(ep_out);

	dev->haptic_buf = kmalloc(HAPTIC_LEN, GFP_KERNEL);
	dev->ctrl_buf = kmalloc(2, GFP_KERNEL);
	if (!dev->haptic_buf || !dev->ctrl_buf)
		goto err_free_devs;

	dev->tp_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!dev->tp_urb)
		goto err_free_devs;

	dev->tp_data = usb_alloc_coherent(dev->udev, TP_DATALEN, GFP_KERNEL,
					  &dev->tp_urb->transfer_dma);
	if (!dev->tp_data)
		goto err_free_urb;

	usb_fill_int_urb(dev->tp_urb, udev, usb_rcvintpipe(udev, TP_EP),
			 dev->tp_data, TP_DATALEN, bcm5974_irq_trackpad, dev, 1);
	dev->tp_urb->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;

	usb_make_path(udev, dev->phys, sizeof(dev->phys));
	strlcat(dev->phys, "/input0", sizeof(dev->phys));

	/* keep the bcm5974 name so libinput/udev quirks still match */
	input_dev->name = "bcm5974";
	input_dev->phys = dev->phys;
	usb_to_input_id(dev->udev, &input_dev->id);
	input_dev->id.version = 1;	/* HAS_INTEGRATED_BUTTON, as bcm5974 */
	input_dev->dev.parent = &iface->dev;

	input_set_drvdata(input_dev, dev);
	input_dev->open = bcm5974_open;
	input_dev->close = bcm5974_close;

	setup_events_to_report(input_dev);

	usb_set_intfdata(iface, dev);

	error = input_register_device(dev->input);
	if (error)
		goto err_free_buffer;

	mutex_lock(&bcm5974_devices_lock);
	list_add(&dev->node, &bcm5974_devices);
	mutex_unlock(&bcm5974_devices_lock);

	dev_info(&iface->dev,
		 "Force Touch trackpad, haptic pulses via %s, haptic_mode=%d\n",
		 dev->out_ep ? "interrupt OUT" : "SET_REPORT", haptic_mode);

	return 0;

err_free_buffer:
	usb_free_coherent(dev->udev, TP_DATALEN, dev->tp_data,
			  dev->tp_urb->transfer_dma);
err_free_urb:
	usb_free_urb(dev->tp_urb);
err_free_devs:
	usb_set_intfdata(iface, NULL);
	input_free_device(input_dev);
	if (dev) {
		kfree(dev->haptic_buf);
		kfree(dev->ctrl_buf);
	}
	kfree(dev);
	return error;
}

static void bcm5974_disconnect(struct usb_interface *iface)
{
	struct bcm5974 *dev = usb_get_intfdata(iface);

	mutex_lock(&bcm5974_devices_lock);
	list_del(&dev->node);
	mutex_unlock(&bcm5974_devices_lock);

	cancel_work_sync(&dev->apply_work);
	cancel_work_sync(&dev->mode_reset_work);

	usb_set_intfdata(iface, NULL);
	input_unregister_device(dev->input);	/* closes -> host-click off */

	cancel_work_sync(&dev->apply_work);
	cancel_work_sync(&dev->mode_reset_work);
	cancel_work_sync(&dev->haptic_work);

	usb_free_coherent(dev->udev, TP_DATALEN, dev->tp_data,
			  dev->tp_urb->transfer_dma);
	usb_free_urb(dev->tp_urb);
	kfree(dev->haptic_buf);
	kfree(dev->ctrl_buf);
	kfree(dev);
}

static struct usb_driver bcm5974_driver = {
	.name			= "bcm5974_haptic",
	.probe			= bcm5974_probe,
	.disconnect		= bcm5974_disconnect,
	.suspend		= bcm5974_suspend,
	.resume			= bcm5974_resume,
	.id_table		= bcm5974_table,
	.supports_autosuspend	= 1,
};

module_usb_driver(bcm5974_driver);
