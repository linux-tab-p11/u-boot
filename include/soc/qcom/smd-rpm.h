/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Requests to the Qualcomm RPM over the "rpm_requests" channel
 */

#ifndef __SOC_QCOM_SMD_RPM_H__
#define __SOC_QCOM_SMD_RPM_H__

#include <linux/types.h>

struct udevice;

#define QCOM_SMD_RPM_ACTIVE_STATE	0
#define QCOM_SMD_RPM_SLEEP_STATE	1

#define QCOM_SMD_RPM_LDOA	0x616f646c	/* "ldoa" */
#define QCOM_SMD_RPM_SMPA	0x61706d73	/* "smpa" */

/**
 * qcom_rpm_smd_write() - send a request to the RPM and wait for its answer
 *
 * @dev:	the "qcom,glink-smd-rpm" device
 * @state:	QCOM_SMD_RPM_ACTIVE_STATE or QCOM_SMD_RPM_SLEEP_STATE
 * @type:	resource type, for example QCOM_SMD_RPM_LDOA
 * @id:		resource id
 * @buf:	key/value pairs of the request
 * @count:	size of @buf in bytes
 *
 * Return: 0, -ENXIO when the resource does not exist, another error otherwise
 */
int qcom_rpm_smd_write(struct udevice *dev, int state, u32 type, u32 id,
		       const void *buf, size_t count);

#endif
