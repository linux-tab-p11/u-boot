// SPDX-License-Identifier: GPL-2.0
/*
 * Regulators of Qualcomm PMICs controlled through the RPM
 *
 * Each regulator is a resource of the RPM ("smpa" or "ldoa" and its number,
 * from the name of its node): enabling it and setting its voltage are
 * requests with the keys "swen" and "uv", as in the Linux driver
 * qcom_smd-regulator.c. The RPM keeps no state readable back, so the driver
 * reports what it last requested.
 */

#include <dm.h>
#include <dm/device-internal.h>
#include <dm/device_compat.h>
#include <dm/lists.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <power/regulator.h>
#include <soc/qcom/smd-rpm.h>
#include <vsprintf.h>

#define RPM_KEY_SWEN	0x6e657773	/* "swen" */
#define RPM_KEY_UV	0x00007675	/* "uv" */
#define RPM_KEY_MA	0x0000616d	/* "ma" */

/*
 * Load of the regulators whose consumers may set one, when nobody did: enough
 * for the RPM to leave them in high power mode (an SD card needs much more
 * than the low power mode gives), as the Linux drivers of the consumers ask.
 */
#define RPM_DEFAULT_LOAD_UA	100000

struct rpm_regulator_req {
	__le32 key;
	__le32 nbytes;
	__le32 value;
};

/* Resource types of the switching and linear regulators of a PMIC */
struct rpm_pmic_data {
	u32 smps_type;
	u32 ldo_type;
};

struct rpm_reg_priv {
	struct udevice *rpm;
	u32 type;
	u32 id;
	int uV;
	int load_uA;
	bool enabled;
	bool uv_sent;
};

static int rpm_reg_write(struct udevice *dev, bool enable, bool send_uv)
{
	struct rpm_reg_priv *priv = dev_get_priv(dev);
	struct rpm_regulator_req req[3];
	int n = 0;
	int ret;

	req[n].key = cpu_to_le32(RPM_KEY_SWEN);
	req[n].nbytes = cpu_to_le32(sizeof(u32));
	req[n].value = cpu_to_le32(enable);
	n++;

	if (send_uv && enable && priv->uV > 0) {
		req[n].key = cpu_to_le32(RPM_KEY_UV);
		req[n].nbytes = cpu_to_le32(sizeof(u32));
		req[n].value = cpu_to_le32(priv->uV);
		n++;
	}

	if (enable && priv->load_uA > 0) {
		req[n].key = cpu_to_le32(RPM_KEY_MA);
		req[n].nbytes = cpu_to_le32(sizeof(u32));
		req[n].value = cpu_to_le32(priv->load_uA / 1000);
		n++;
	}

	ret = qcom_rpm_smd_write(priv->rpm, QCOM_SMD_RPM_ACTIVE_STATE,
				 priv->type, priv->id, req, sizeof(req[0]) * n);
	if (ret) {
		dev_err(dev, "RPM request failed: %d\n", ret);
		return ret;
	}

	priv->enabled = enable;
	if (send_uv && enable && priv->uV > 0)
		priv->uv_sent = true;

	return 0;
}

static int rpm_reg_get_value(struct udevice *dev)
{
	struct rpm_reg_priv *priv = dev_get_priv(dev);

	return priv->uV > 0 ? priv->uV : -ENODATA;
}

static int rpm_reg_set_value(struct udevice *dev, int uV)
{
	struct rpm_reg_priv *priv = dev_get_priv(dev);

	priv->uV = uV;
	priv->uv_sent = false;

	/* The voltage of a disabled regulator goes with its enable request */
	if (!priv->enabled)
		return 0;

	return rpm_reg_write(dev, true, true);
}

static int rpm_reg_get_current(struct udevice *dev)
{
	struct rpm_reg_priv *priv = dev_get_priv(dev);

	return priv->load_uA;
}

/* The current is the load the consumers expect, not a limit */
static int rpm_reg_set_current(struct udevice *dev, int uA)
{
	struct rpm_reg_priv *priv = dev_get_priv(dev);

	priv->load_uA = uA;
	if (!priv->enabled)
		return 0;

	return rpm_reg_write(dev, true, false);
}

static int rpm_reg_get_enable(struct udevice *dev)
{
	struct rpm_reg_priv *priv = dev_get_priv(dev);

	return priv->enabled;
}

static int rpm_reg_set_enable(struct udevice *dev, bool enable)
{
	struct rpm_reg_priv *priv = dev_get_priv(dev);

	return rpm_reg_write(dev, enable, !priv->uv_sent);
}

static const struct dm_regulator_ops rpm_reg_ops = {
	.get_value = rpm_reg_get_value,
	.set_value = rpm_reg_set_value,
	.get_current = rpm_reg_get_current,
	.set_current = rpm_reg_set_current,
	.get_enable = rpm_reg_get_enable,
	.set_enable = rpm_reg_set_enable,
};

static int rpm_reg_probe(struct udevice *dev)
{
	struct dm_regulator_uclass_plat *uc_pdata = dev_get_uclass_plat(dev);
	const struct rpm_pmic_data *data =
		(const struct rpm_pmic_data *)dev_get_driver_data(dev_get_parent(dev));
	struct rpm_reg_priv *priv = dev_get_priv(dev);
	const char *name = ofnode_get_name(dev_ofnode(dev));

	/* The bank of regulators sits on the "qcom,glink-smd-rpm" device */
	priv->rpm = dev_get_parent(dev_get_parent(dev));

	if (name[0] == 's') {
		priv->type = data->smps_type;
		uc_pdata->type = REGULATOR_TYPE_BUCK;
	} else {
		priv->type = data->ldo_type;
		uc_pdata->type = REGULATOR_TYPE_LDO;
	}
	priv->id = simple_strtoul(name + 1, NULL, 10);

	/* Until told otherwise, the lowest voltage the board allows */
	priv->uV = uc_pdata->min_uV > 0 ? uc_pdata->min_uV : 0;
	if (dev_read_bool(dev, "regulator-allow-set-load"))
		priv->load_uA = uc_pdata->max_uA > 0 ? uc_pdata->max_uA : RPM_DEFAULT_LOAD_UA;

	return 0;
}

U_BOOT_DRIVER(qcom_rpm_regulator) = {
	.name = "qcom_rpm_regulator",
	.id = UCLASS_REGULATOR,
	.probe = rpm_reg_probe,
	.ops = &rpm_reg_ops,
	.priv_auto = sizeof(struct rpm_reg_priv),
};

/* A regulator for each subnode named s<n> or l<n> */
static int rpm_regulators_bind(struct udevice *dev)
{
	struct driver *drv = lists_driver_lookup_name("qcom_rpm_regulator");
	ofnode node;
	int ret;

	dev_for_each_subnode(node, dev) {
		const char *name = ofnode_get_name(node);

		if ((name[0] != 's' && name[0] != 'l') || name[1] < '1' || name[1] > '9')
			continue;

		ret = device_bind_with_driver_data(dev, drv, name, 0, node, NULL);
		if (ret)
			dev_err(dev, "cannot bind %s: %d\n", name, ret);
	}

	return 0;
}

static const struct rpm_pmic_data rpm_pmic_a = {
	.smps_type = QCOM_SMD_RPM_SMPA,
	.ldo_type = QCOM_SMD_RPM_LDOA,
};

static const struct udevice_id rpm_regulators_ids[] = {
	{ .compatible = "qcom,rpm-pm6125-regulators", .data = (ulong)&rpm_pmic_a },
	{ }
};

U_BOOT_DRIVER(qcom_rpm_regulators) = {
	.name = "qcom_rpm_regulators",
	.id = UCLASS_NOP,
	.of_match = rpm_regulators_ids,
	.bind = rpm_regulators_bind,
};
