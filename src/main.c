/*
 * Copyright (c) 2012-2014 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>

#if DT_NODE_HAS_STATUS(DT_CHOSEN(zephyr_console), okay)
static const struct device *const console_uart =
	DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
#endif

int main(void)
{
	printf("Hello World! %s\n", CONFIG_BOARD_TARGET);
	fflush(stdout);

	k_msleep(10);

#if DT_NODE_HAS_STATUS(DT_CHOSEN(zephyr_console), okay)
	if (device_is_ready(console_uart)) {
		(void)pm_device_action_run(console_uart, PM_DEVICE_ACTION_SUSPEND);
	}
#endif

	return 0;
}
