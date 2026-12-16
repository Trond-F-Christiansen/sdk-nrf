/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include <zephyr/kernel.h>

#define FW_MAGIC 0x56504646U /* "VPFF" */

struct fw_status {
	uint32_t magic;
	uint32_t version;
	uint32_t xip;
	uint32_t counter;
};

int main(void)
{
	volatile struct fw_status *status = (volatile struct fw_status *)CONFIG_TEST_FW_SHM_ADDR;

	status->version = CONFIG_TEST_FW_VERSION;
	status->xip = IS_ENABLED(CONFIG_XIP);
	status->counter = 0;
	status->magic = FW_MAGIC;

	while (true) {
		status->counter = status->counter + 1;
		k_msleep(50);
	}

	return 0;
}
