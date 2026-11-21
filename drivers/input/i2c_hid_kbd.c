// SPDX-License-Identifier: GPL-2.0+
/*
 * Keyboards behind the HID over I2C protocol
 *
 * The device describes itself with a HID descriptor at the register given by
 * hid-descr-addr, which points to the report descriptor and to the registers
 * for input reports and commands. The report descriptor is walked once at
 * probe time to find the fields on the keyboard and consumer usage pages;
 * other devices (touchpads, sensors) on the same binding are left alone.
 *
 * Input reports are fetched while the interrupt line, taken as a GPIO, is
 * asserted. Without one the input register is polled and reports that do not
 * make sense are dropped.
 */

#define LOG_CATEGORY UCLASS_KEYBOARD

#include <dm.h>
#include <i2c.h>
#include <input.h>
#include <keyboard.h>
#include <log.h>
#include <malloc.h>
#include <stdio_dev.h>
#include <asm/gpio.h>
#include <asm/unaligned.h>
#include <dm/ofnode.h>
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/input.h>

#define HID_DESC_LEN		30

/* Opcodes of the command register */
#define HID_OPCODE_RESET	0x01
#define HID_OPCODE_SET_POWER	0x08
#define HID_PWR_ON		0x00

/* Usage pages */
#define HID_UP_GENDESK		0x01
#define HID_UP_KEYBOARD		0x07
#define HID_UP_CONSUMER		0x0c

#define HID_MAX_FIELDS		16
#define HID_MAX_USAGES		16
#define HID_MAX_REPORTS		8
#define HID_MAX_PRESSED		16
/* All the key codes below come before KEY_MACRO */
#define HID_NKEYCODES		256

struct i2c_hid_desc {
	__le16 desc_len;
	__le16 bcd_version;
	__le16 report_desc_len;
	__le16 report_desc_reg;
	__le16 input_reg;
	__le16 max_input_len;
	__le16 output_reg;
	__le16 max_output_len;
	__le16 command_reg;
	__le16 data_reg;
	__le16 vendor_id;
	__le16 product_id;
	__le16 version_id;
	__le32 reserved;
} __packed;

/**
 * struct hid_field - an input item of interest in the report descriptor
 *
 * @report_id: report the field belongs to (0: the device has no report IDs)
 * @offset: bit offset in the report, after the report ID
 * @size: size of one value, in bits
 * @count: number of values
 * @page: usage page
 * @array: values are usage indexes (pressed keys), not one bit per usage
 * @usage_min: first usage (ranges and arrays)
 * @nusages: number of entries in @usages; 0 for a range
 * @usages: explicit usages, one per value
 * @logical_min: logical minimum of array values
 */
struct hid_field {
	u8 report_id;
	u16 offset;
	u8 size;
	u8 count;
	u16 page;
	bool array;
	u16 usage_min;
	u8 nusages;
	u16 usages[HID_MAX_USAGES];
	s32 logical_min;
};

struct i2c_hid_kbd_priv {
	struct gpio_desc irq;
	u16 command_reg;
	u16 max_input_len;
	u8 *buf;
	bool has_report_ids;
	int nfields;
	struct hid_field fields[HID_MAX_FIELDS];
	/* bits of each report, after the report ID, for the length check */
	u16 report_bits[HID_MAX_REPORTS];
	u8 report_ids[HID_MAX_REPORTS];
	int nreports;
	/* keys held down, oldest first, as input_send_keycodes() wants them */
	int pressed[HID_MAX_PRESSED];
	u8 pressed_by[HID_MAX_PRESSED];	/* report ID of each key */
	int npressed;
};

/* HID usages of the keyboard page, 0x00 to 0x67, to Linux key codes */
static const u8 hid_kbd_keymap[] = {
	KEY_RESERVED, 0, 0, 0,
	KEY_A, KEY_B, KEY_C, KEY_D,
	KEY_E, KEY_F, KEY_G, KEY_H,
	KEY_I, KEY_J, KEY_K, KEY_L,
	KEY_M, KEY_N, KEY_O, KEY_P,
	KEY_Q, KEY_R, KEY_S, KEY_T,
	KEY_U, KEY_V, KEY_W, KEY_X,
	KEY_Y, KEY_Z, KEY_1, KEY_2,
	KEY_3, KEY_4, KEY_5, KEY_6,
	KEY_7, KEY_8, KEY_9, KEY_0,
	KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB,
	KEY_SPACE, KEY_MINUS, KEY_EQUAL, KEY_LEFTBRACE,
	KEY_RIGHTBRACE, KEY_BACKSLASH, KEY_BACKSLASH, KEY_SEMICOLON,
	KEY_APOSTROPHE, KEY_GRAVE, KEY_COMMA, KEY_DOT,
	KEY_SLASH, KEY_CAPSLOCK, KEY_F1, KEY_F2,
	KEY_F3, KEY_F4, KEY_F5, KEY_F6,
	KEY_F7, KEY_F8, KEY_F9, KEY_F10,
	KEY_F11, KEY_F12, KEY_SYSRQ, KEY_SCROLLLOCK,
	KEY_PAUSE, KEY_INSERT, KEY_HOME, KEY_PAGEUP,
	KEY_DELETE, KEY_END, KEY_PAGEDOWN, KEY_RIGHT,
	KEY_LEFT, KEY_DOWN, KEY_UP, KEY_NUMLOCK,
	KEY_KPSLASH, KEY_KPASTERISK, KEY_KPMINUS, KEY_KPPLUS,
	KEY_KPENTER, KEY_KP1, KEY_KP2, KEY_KP3,
	KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7,
	KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT,
	KEY_102ND, KEY_COMPOSE, KEY_POWER, KEY_KPEQUAL,
};

/* Modifiers, 0xe0 to 0xe7 */
static const u8 hid_kbd_modmap[] = {
	KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA,
	KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA,
};

static int hid_usage_to_keycode(u16 page, u16 usage)
{
	if (page == HID_UP_KEYBOARD) {
		if (usage < ARRAY_SIZE(hid_kbd_keymap))
			return hid_kbd_keymap[usage];
		if (usage >= 0xe0 && usage <= 0xe7)
			return hid_kbd_modmap[usage - 0xe0];
		return 0;
	}

	/*
	 * A few consumer keys are useful to move around a menu, as the
	 * buttons uclass maps the volume and power keys of a phone
	 */
	switch (usage) {
	case 0xe9:	/* Volume Increment */
		return KEY_UP;
	case 0xea:	/* Volume Decrement */
		return KEY_DOWN;
	case 0x224:	/* AC Back */
		return KEY_ESC;
	default:
		return 0;
	}
}

static int i2c_hid_xfer(struct udevice *dev, u16 reg, const u8 *out,
			int out_len, u8 *in, int in_len)
{
	struct dm_i2c_chip *chip = dev_get_parent_plat(dev);
	u8 wbuf[8];
	struct i2c_msg msg[2];
	int n = 0;

	if (out_len > sizeof(wbuf) - 2)
		return -E2BIG;

	wbuf[0] = reg & 0xff;
	wbuf[1] = reg >> 8;
	if (out_len)
		memcpy(wbuf + 2, out, out_len);

	msg[n].addr = chip->chip_addr;
	msg[n].flags = 0;
	msg[n].len = 2 + out_len;
	msg[n].buf = wbuf;
	n++;
	if (in_len) {
		msg[n].addr = chip->chip_addr;
		msg[n].flags = I2C_M_RD;
		msg[n].len = in_len;
		msg[n].buf = in;
		n++;
	}

	return dm_i2c_xfer(dev, msg, n);
}

static int i2c_hid_command(struct udevice *dev, u8 opcode, u8 arg)
{
	struct i2c_hid_kbd_priv *priv = dev_get_priv(dev);
	u8 cmd[2] = { arg, opcode };

	return i2c_hid_xfer(dev, priv->command_reg, cmd, sizeof(cmd), NULL, 0);
}

static int i2c_hid_add_report(struct i2c_hid_kbd_priv *priv, u8 id)
{
	int i;

	for (i = 0; i < priv->nreports; i++)
		if (priv->report_ids[i] == id)
			return i;
	if (priv->nreports == HID_MAX_REPORTS)
		return -ENOSPC;
	priv->report_ids[i] = id;
	priv->report_bits[i] = 0;
	priv->nreports++;

	return i;
}

/*
 * Walk the report descriptor: keep the global and local state that matters
 * for input items (usage page, report ID, size and count, usages) and record
 * the input fields on the keyboard and consumer pages
 */
static int i2c_hid_parse(struct udevice *dev, const u8 *desc, int len)
{
	struct i2c_hid_kbd_priv *priv = dev_get_priv(dev);
	u16 page = 0, usage_min = 0, usages[HID_MAX_USAGES];
	u8 report_id = 0, size = 0, count = 0;
	s32 logical_min = 0;
	int nusages = 0, report, keys = 0;
	const u8 *p = desc, *end = desc + len;

	report = i2c_hid_add_report(priv, 0);
	while (p < end) {
		u8 item = *p++;
		int dlen = (item & 3) == 3 ? 4 : item & 3;
		u32 data = 0;
		s32 sdata;
		int i;

		if (item == 0xfe) {	/* long item: skip it */
			if (p + 2 > end)
				return -EINVAL;
			p += 2 + p[0];
			continue;
		}
		if (p + dlen > end)
			return -EINVAL;
		for (i = 0; i < dlen; i++)
			data |= p[i] << (8 * i);
		p += dlen;
		sdata = dlen == 1 ? (s8)data : dlen == 2 ? (s16)data : data;

		switch (item & 0xfc) {
		case 0x04:	/* Usage Page */
			page = data;
			break;
		case 0x14:	/* Logical Minimum */
			logical_min = sdata;
			break;
		case 0x74:	/* Report Size */
			size = data;
			break;
		case 0x84:	/* Report ID */
			report_id = data;
			priv->has_report_ids = true;
			report = i2c_hid_add_report(priv, report_id);
			if (report < 0)
				return report;
			break;
		case 0x94:	/* Report Count */
			count = data;
			break;
		case 0x08:	/* Usage */
			if (nusages < HID_MAX_USAGES)
				usages[nusages++] = data;
			break;
		case 0x18:	/* Usage Minimum */
			usage_min = data;
			break;
		case 0x80: {	/* Input */
			bool constant = data & BIT(0);
			bool array = !(data & BIT(1));
			struct hid_field *f;

			if (!constant &&
			    (page == HID_UP_KEYBOARD || page == HID_UP_CONSUMER) &&
			    priv->nfields < HID_MAX_FIELDS) {
				f = &priv->fields[priv->nfields++];
				f->report_id = report_id;
				f->offset = priv->report_bits[report];
				f->size = size;
				f->count = count;
				f->page = page;
				f->array = array;
				f->usage_min = usage_min;
				f->nusages = array ? 0 : nusages;
				memcpy(f->usages, usages,
				       nusages * sizeof(usages[0]));
				f->logical_min = logical_min;
				if (page == HID_UP_KEYBOARD)
					keys++;
			}
			priv->report_bits[report] += size * count;
		}
			fallthrough;
		case 0x90:	/* Output */
		case 0xb0:	/* Feature */
		case 0xa0:	/* Collection */
		case 0xc0:	/* End Collection */
			/* Main items clear the local state */
			nusages = 0;
			usage_min = 0;
			break;
		}
	}

	return keys ? 0 : -ENODEV;
}

static u32 hid_get_bits(const u8 *data, int offset, int size)
{
	u32 val = 0;
	int i;

	for (i = 0; i < size; i++, offset++)
		if (data[offset / 8] & BIT(offset % 8))
			val |= BIT(i);

	return val;
}

static void i2c_hid_press(struct i2c_hid_kbd_priv *priv, int code, u8 id)
{
	int i;

	for (i = 0; i < priv->npressed; i++)
		if (priv->pressed[i] == code)
			return;
	if (i == HID_MAX_PRESSED)
		return;
	priv->pressed[i] = code;
	priv->pressed_by[i] = id;
	priv->npressed++;
}

static void i2c_hid_release(struct i2c_hid_kbd_priv *priv, int i)
{
	priv->npressed--;
	memmove(&priv->pressed[i], &priv->pressed[i + 1],
		(priv->npressed - i) * sizeof(priv->pressed[0]));
	memmove(&priv->pressed_by[i], &priv->pressed_by[i + 1],
		(priv->npressed - i) * sizeof(priv->pressed_by[0]));
}

/* Update the keys held down with every field of one report */
static void i2c_hid_report(struct i2c_hid_kbd_priv *priv, u8 id,
			   const u8 *data, int bits)
{
	DECLARE_BITMAP(down, HID_NKEYCODES);
	int i, j, code;

	bitmap_zero(down, HID_NKEYCODES);

	for (i = 0; i < priv->nfields; i++) {
		struct hid_field *f = &priv->fields[i];

		if (f->report_id != id ||
		    f->offset + f->size * f->count > bits)
			continue;

		for (j = 0; j < f->count; j++) {
			u32 val = hid_get_bits(data, f->offset + j * f->size,
					       f->size);

			if (f->array) {
				/* Every key of the page may be in an array */
				if (!val)
					continue;
				code = hid_usage_to_keycode(f->page,
							   val - f->logical_min +
							   f->usage_min);
				if (code)
					__set_bit(code, down);
				continue;
			}

			code = hid_usage_to_keycode(f->page,
						   f->nusages ?
						   f->usages[min(j, f->nusages - 1)] :
						   f->usage_min + j);
			if (code && val)
				__set_bit(code, down);
		}
	}

	/*
	 * A report carries the state of all its keys: release those that
	 * it pressed before and are now up, then add the new ones
	 */
	for (i = priv->npressed - 1; i >= 0; i--)
		if (priv->pressed_by[i] == id &&
		    !test_bit(priv->pressed[i], down))
			i2c_hid_release(priv, i);
	for_each_set_bit(code, down, HID_NKEYCODES)
		i2c_hid_press(priv, code, id);
}

static int i2c_hid_read_report(struct udevice *dev)
{
	struct i2c_hid_kbd_priv *priv = dev_get_priv(dev);
	struct dm_i2c_chip *chip = dev_get_parent_plat(dev);
	u8 *buf = priv->buf, id = 0;
	struct i2c_msg msg = {
		.addr = chip->chip_addr,
		.flags = I2C_M_RD,
		.len = priv->max_input_len,
		.buf = buf,
	};
	int len, ret, i;

	/* Reports come from a plain read, without a register */
	ret = dm_i2c_xfer(dev, &msg, 1);
	if (ret)
		return ret;

	/* The length includes its own two bytes; 0 is a reset response */
	len = get_unaligned_le16(buf);
	if (len <= 2 || len > priv->max_input_len)
		return 0;
	buf += 2;
	len -= 2;

	if (priv->has_report_ids) {
		id = *buf++;
		len--;
	}
	for (i = 0; i < priv->nreports; i++)
		if (priv->report_ids[i] == id)
			break;
	if (i == priv->nreports || len * 8 < priv->report_bits[i])
		return 0;

	i2c_hid_report(priv, id, buf, len * 8);

	return 1;
}

static int i2c_hid_kbd_read_keys(struct input_config *input)
{
	struct udevice *dev = input->dev;
	struct i2c_hid_kbd_priv *priv = dev_get_priv(dev);

	if (!dm_gpio_is_valid(&priv->irq) || dm_gpio_get_value(&priv->irq) > 0)
		i2c_hid_read_report(dev);

	/* Every call, for the auto-repeat of a key held down */
	return input_send_keycodes(input, priv->pressed, priv->npressed) > 0;
}

/* The interrupt as a GPIO, when its parent is a GPIO controller too */
static void i2c_hid_get_irq(struct udevice *dev)
{
	struct i2c_hid_kbd_priv *priv = dev_get_priv(dev);
	struct ofnode_phandle_args args;
	struct udevice *gpio;

	if (dev_read_phandle_with_args(dev, "interrupts-extended",
				       "#interrupt-cells", 0, 0, &args) ||
	    args.args_count < 1 ||
	    uclass_get_device_by_ofnode(UCLASS_GPIO, args.node, &gpio))
		return;

	priv->irq.dev = gpio;
	priv->irq.offset = args.args[0];
	/* Interrupts are active low or high, level or edge */
	if (dm_gpio_request(&priv->irq, "i2c-hid-irq") ||
	    dm_gpio_set_dir_flags(&priv->irq, GPIOD_IS_IN |
				  (args.args_count > 1 && (args.args[1] & 0xa) ?
				   GPIOD_ACTIVE_LOW : 0))) {
		priv->irq.dev = NULL;
		return;
	}
}

static int i2c_hid_kbd_probe(struct udevice *dev)
{
	struct i2c_hid_kbd_priv *priv = dev_get_priv(dev);
	struct keyboard_priv *uc_priv = dev_get_uclass_priv(dev);
	struct stdio_dev *sdev = &uc_priv->sdev;
	struct input_config *input = &uc_priv->input;
	struct i2c_hid_desc desc;
	u16 desc_reg, report_len;
	u8 *report;
	int ret, i;

	desc_reg = dev_read_u32_default(dev, "hid-descr-addr", 1);
	ret = i2c_hid_xfer(dev, desc_reg, NULL, 0, (u8 *)&desc, sizeof(desc));
	if (ret)
		return ret;
	if (le16_to_cpu(desc.desc_len) != HID_DESC_LEN ||
	    le16_to_cpu(desc.bcd_version) != 0x0100)
		return -ENODEV;

	priv->command_reg = le16_to_cpu(desc.command_reg);
	priv->max_input_len = le16_to_cpu(desc.max_input_len);
	report_len = le16_to_cpu(desc.report_desc_len);
	if (priv->max_input_len < 3 || !report_len)
		return -ENODEV;

	report = malloc(report_len);
	priv->buf = malloc(priv->max_input_len);
	if (!report || !priv->buf) {
		ret = -ENOMEM;
		goto err;
	}
	ret = i2c_hid_xfer(dev, le16_to_cpu(desc.report_desc_reg), NULL, 0,
			   report, report_len);
	if (!ret)
		ret = i2c_hid_parse(dev, report, report_len);
	free(report);
	report = NULL;
	if (ret)
		goto err;

	for (i = 0; i < priv->nreports; i++)
		priv->report_bits[i] = DIV_ROUND_UP(priv->report_bits[i], 8) * 8;

	/* The OS may have put the device to sleep before rebooting */
	ret = i2c_hid_command(dev, HID_OPCODE_SET_POWER, HID_PWR_ON);
	if (ret)
		goto err;

	i2c_hid_get_irq(dev);

	/* Drop whatever was pending, as the interrupt is level triggered */
	for (i = 0; i < 8 && dm_gpio_is_valid(&priv->irq) &&
	     dm_gpio_get_value(&priv->irq) > 0; i++)
		i2c_hid_read_report(dev);
	priv->npressed = 0;

	input->dev = dev;
	input->read_keys = i2c_hid_kbd_read_keys;
	input_add_tables(input, false);
	input_set_delays(input, 500, 60);
	/* i2ckbd, then i2ckbd1 and on if there are more of them */
	strcpy(sdev->name, "i2ckbd");
	for (i = 1; stdio_get_by_name(sdev->name); i++)
		snprintf(sdev->name, sizeof(sdev->name), "i2ckbd%d", i);
	log_debug("%s: %04x:%04x, %d fields\n", dev->name,
		  le16_to_cpu(desc.vendor_id), le16_to_cpu(desc.product_id),
		  priv->nfields);

	return input_stdio_register(sdev);

err:
	free(report);
	free(priv->buf);
	priv->buf = NULL;
	return ret;
}

static int i2c_hid_kbd_remove(struct udevice *dev)
{
	struct i2c_hid_kbd_priv *priv = dev_get_priv(dev);

	if (dm_gpio_is_valid(&priv->irq))
		dm_gpio_free(dev, &priv->irq);
	free(priv->buf);

	return 0;
}

static const struct keyboard_ops i2c_hid_kbd_ops = {
};

static const struct udevice_id i2c_hid_kbd_ids[] = {
	{ .compatible = "hid-over-i2c" },
	{ }
};

U_BOOT_DRIVER(i2c_hid_kbd) = {
	.name		= "i2c_hid_kbd",
	.id		= UCLASS_KEYBOARD,
	.of_match	= i2c_hid_kbd_ids,
	.probe		= i2c_hid_kbd_probe,
	.remove		= i2c_hid_kbd_remove,
	.priv_auto	= sizeof(struct i2c_hid_kbd_priv),
	.ops		= &i2c_hid_kbd_ops,
};
