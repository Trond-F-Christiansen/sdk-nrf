/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/ztest.h>

#include <dfu/dfu_target.h>
#include <dfu/dfu_target_vpr.h>

#if defined(CONFIG_VPR_TEST_MODEM)
#include <zephyr/drivers/flash.h>
#include <nrf_modem_at.h>
#endif

#define FW_MAGIC 0x56504646U /* "VPFF", see fw/src/main.c */

/* Written to the storage partition before a reboot, tells the next boot which test continues. */
#define PHASE_AFTER_INTERRUPTED 0x52455355U /* "RESU" */
#define PHASE_AFTER_SCHEDULED   0x53434844U /* "SCHD" */

#define PPR  DFU_TARGET_VPR_PPR
#define FLPR DFU_TARGET_VPR_FLPR

struct fw_status {
	uint32_t magic;
	uint32_t version;
	uint32_t xip;
	uint32_t counter;
};

static const uint8_t ppr_v1[] = {
#include "ppr_v1.inc"
};
static const uint8_t ppr_v2[] = {
#include "ppr_v2.inc"
};
static const uint8_t ppr_v2_bad[] = {
#include "ppr_v2_bad.inc"
};
static const uint8_t flpr_v1[] = {
#include "flpr_v1.inc"
};
static const uint8_t flpr_v2[] = {
#include "flpr_v2.inc"
};

static volatile struct fw_status *const shm[] = {
	[PPR] = (volatile struct fw_status *)DT_REG_ADDR(DT_NODELABEL(cpuppr_cpuapp_ipc_shm)),
	[FLPR] = (volatile struct fw_status *)DT_REG_ADDR(DT_NODELABEL(cpuflpr_cpuapp_ipc_shm)),
};

/* 0 for a normal run, otherwise the PHASE_ value that was found in the storage partition. */
static uint32_t phase;

static void shm_clear(int core)
{
	memset((void *)shm[core], 0, sizeof(struct fw_status));
}

static struct fw_status shm_read(int core)
{
	struct fw_status copy;

#if defined(CONFIG_DCACHE)
	sys_cache_data_invd_range((void *)shm[core], sizeof(struct fw_status));
#endif
	copy.magic = shm[core]->magic;
	copy.version = shm[core]->version;
	copy.xip = shm[core]->xip;
	copy.counter = shm[core]->counter;

	return copy;
}

/* Wait until the coprocessor reports the expected version and its counter advances. */
static void expect_running(int core, uint32_t version)
{
	struct fw_status first = {0};
	struct fw_status later;
	int64_t end = k_uptime_get() + 3000;

	while (k_uptime_get() < end) {
		first = shm_read(core);
		if (first.magic == FW_MAGIC && first.version == version) {
			break;
		}

		k_msleep(20);
	}

	zassert_equal(first.magic, FW_MAGIC, "core %d did not start (magic 0x%08x)", core,
		      first.magic);
	zassert_equal(first.version, version, "core %d runs version %u, expected %u", core,
		      first.version, version);

	k_msleep(300);
	later = shm_read(core);
	zassert_true(later.counter != first.counter, "core %d counter does not advance (%u)", core,
		     later.counter);
	TC_PRINT("core %d: version %u, xip %u, counter %u -> %u\n", core, later.version, later.xip,
		 first.counter, later.counter);
}

static void expect_state(int core, enum dfu_target_vpr_state expected)
{
	enum dfu_target_vpr_state state;

	zassert_ok(dfu_target_vpr_state_get(core, &state));
	zassert_equal(state, expected, "core %d state %d, expected %d", core, state, expected);
}

/* Download an image through the dfu_target API. Returns the result of dfu_target_done(), or of
 * dfu_target_schedule_update() if the image is accepted and @p schedule is set.
 */
static int download(int core, const uint8_t *image, size_t len, bool schedule)
{
	int err = dfu_target_init(DFU_TARGET_IMAGE_TYPE_VPR, core, len, NULL);

	for (size_t off = 0; err == 0 && off < len; off += 512) {
		err = dfu_target_write(&image[off], MIN(512, len - off));
	}

	if (err) {
		(void)dfu_target_done(false);
		(void)dfu_target_reset();
		return err;
	}

	err = dfu_target_done(true);
	if (err == 0 && schedule) {
		err = dfu_target_schedule_update(core);
	}

	/* Forget the current target so that the next download initializes it again. */
	(void)dfu_target_reset();

	return err;
}

static void install_and_check(int core, const uint8_t *image, size_t len, uint32_t version)
{
	zassert_ok(download(core, image, len, false), "download failed");
	expect_state(core, DFU_TARGET_VPR_STATE_STAGED);

	shm_clear(core);
	zassert_ok(dfu_target_vpr_install(core), "install failed");
	expect_state(core, DFU_TARGET_VPR_STATE_EMPTY);

	expect_running(core, version);
}

static void phase_write(uint32_t value)
{
	const struct flash_area *fa;
	/* The MRAM driver writes whole 16 byte blocks. */
	uint32_t block[4] = {value, 0, 0, 0};

	zassert_ok(flash_area_open(PARTITION_ID(storage_partition), &fa));
	zassert_ok(flash_area_erase(fa, 0, fa->fa_size));
	zassert_ok(flash_area_write(fa, 0, block, sizeof(block)));
	flash_area_close(fa);
}

static void *suite_setup(void)
{
	const struct flash_area *fa;
	uint32_t block[4] = {0};

	zassert_ok(flash_area_open(PARTITION_ID(storage_partition), &fa));
	zassert_ok(flash_area_read(fa, 0, block, sizeof(block)));
	phase = (block[0] == PHASE_AFTER_INTERRUPTED || block[0] == PHASE_AFTER_SCHEDULED)
			? block[0]
			: 0;

	if (phase != 0) {
		/* Clear the flag so that the next boot runs the normal tests again. */
		zassert_ok(flash_area_erase(fa, 0, fa->fa_size));
	}

	flash_area_close(fa);

	return NULL;
}

ZTEST_SUITE(vpr_dfu, NULL, suite_setup, NULL, NULL, NULL);

#define ONLY_IN_PHASE(p)                                                                           \
	do {                                                                                       \
		if (phase != (p)) {                                                                \
			ztest_test_skip();                                                         \
		}                                                                                  \
	} while (0)

ZTEST(vpr_dfu, test_01_ppr_install_v1)
{
	ONLY_IN_PHASE(0);
	install_and_check(PPR, ppr_v1, sizeof(ppr_v1), 1);
}

ZTEST(vpr_dfu, test_02_ppr_update_v2)
{
	ONLY_IN_PHASE(0);
	install_and_check(PPR, ppr_v2, sizeof(ppr_v2), 2);
}

ZTEST(vpr_dfu, test_03_flpr_install_v1)
{
	ONLY_IN_PHASE(0);
	install_and_check(FLPR, flpr_v1, sizeof(flpr_v1), 1);
}

ZTEST(vpr_dfu, test_04_flpr_update_v2)
{
	ONLY_IN_PHASE(0);
	install_and_check(FLPR, flpr_v2, sizeof(flpr_v2), 2);
	/* The PPR must be unaffected by the FLPR update. */
	expect_running(PPR, 2);
}

ZTEST(vpr_dfu, test_05_corrupted_image_rejected)
{
	ONLY_IN_PHASE(0);

	zassert_equal(download(PPR, ppr_v2_bad, sizeof(ppr_v2_bad), false), -EKEYREJECTED);
	expect_state(PPR, DFU_TARGET_VPR_STATE_EMPTY);
	zassert_equal(dfu_target_vpr_install(PPR), -ENOENT);

	/* The running image is untouched. */
	expect_running(PPR, 2);
}

ZTEST(vpr_dfu, test_06_truncated_image_rejected)
{
	ONLY_IN_PHASE(0);

	zassert_true(download(PPR, ppr_v1, sizeof(ppr_v1) - 64, false) != 0);
	expect_state(PPR, DFU_TARGET_VPR_STATE_EMPTY);
	expect_running(PPR, 2);
}

ZTEST(vpr_dfu, test_06a_image_is_identified_and_core_read_from_header)
{
	uint8_t junk[32] = {0};

	ONLY_IN_PHASE(0);

	/* This is what fota_download does with the first fragment of a download. */
	zassert_equal(dfu_target_img_type(ppr_v1, 32), DFU_TARGET_IMAGE_TYPE_VPR);
	zassert_equal(dfu_target_img_type(flpr_v2, 32), DFU_TARGET_IMAGE_TYPE_VPR);
	zassert_equal(dfu_target_vpr_img_num_get(ppr_v1, sizeof(ppr_v1)), PPR);
	zassert_equal(dfu_target_vpr_img_num_get(flpr_v2, sizeof(flpr_v2)), FLPR);

	zassert_equal(dfu_target_img_type(junk, sizeof(junk)), DFU_TARGET_IMAGE_TYPE_NONE);
	zassert_equal(dfu_target_vpr_img_num_get(junk, sizeof(junk)), -EINVAL);
	zassert_equal(dfu_target_vpr_img_num_get(ppr_v1, 16), -EINVAL);
}

ZTEST(vpr_dfu, test_06b_image_for_the_other_core_rejected)
{
	ONLY_IN_PHASE(0);

	/* A correctly signed PPR image must not be accepted for the FLPR, or the other way round.
	 */
	zassert_equal(download(FLPR, ppr_v1, sizeof(ppr_v1), false), -ENOEXEC);
	zassert_equal(download(PPR, flpr_v1, sizeof(flpr_v1), false), -ENOEXEC);
	expect_state(FLPR, DFU_TARGET_VPR_STATE_EMPTY);
	expect_state(PPR, DFU_TARGET_VPR_STATE_EMPTY);
	expect_running(FLPR, 2);
	expect_running(PPR, 2);
}

#if defined(CONFIG_VPR_TEST_MODEM)
ZTEST(vpr_dfu, test_07_install_with_modem_running)
{
	char resp[64];

	ONLY_IN_PHASE(0);

	/* The modem library is initialized during boot and again by the target after each install.
	 */
	zassert_ok(nrf_modem_at_cmd(resp, sizeof(resp), "AT+CGMR"), "AT before install failed");
	TC_PRINT("modem before: %s", resp);

	install_and_check(PPR, ppr_v1, sizeof(ppr_v1), 1);

	zassert_ok(nrf_modem_at_cmd(resp, sizeof(resp), "AT+CGMR"), "AT after install failed");
	TC_PRINT("modem after: %s", resp);
}

/* Experiment, not a pass/fail check: write to MRAM10 while the modem is active and report. */
#define MRAM10_SCRATCH_OFFSET 0x3f0000
#define MRAM10_SCRATCH_BLOCKS 64
#define MRAM10_BLOCK          4096

ZTEST(vpr_dfu, test_07b_mram10_write_with_modem_active)
{
	const struct device *flash = DEVICE_DT_GET(DT_NODELABEL(mram1x_controller));
	static uint8_t block[MRAM10_BLOCK];
	static uint8_t check[MRAM10_BLOCK];
	char resp[64];
	int write_errors = 0;
	int verify_errors = 0;
	int err;

	ONLY_IN_PHASE(0);

	zassert_true(device_is_ready(flash));

	/* Make the modem busy: power up the radio and search for a network. */
	err = nrf_modem_at_cmd(resp, sizeof(resp), "AT+CFUN=1");
	TC_PRINT("AT+CFUN=1 -> %d\n", err);
	k_msleep(3000);

	for (int i = 0; i < MRAM10_SCRATCH_BLOCKS; i++) {
		memset(block, i, sizeof(block));
		err = flash_write(flash, MRAM10_SCRATCH_OFFSET + i * MRAM10_BLOCK, block,
				  sizeof(block));
		if (err) {
			write_errors++;
			continue;
		}

		err = flash_read(flash, MRAM10_SCRATCH_OFFSET + i * MRAM10_BLOCK, check,
				 sizeof(check));
		if (err || memcmp(block, check, sizeof(block)) != 0) {
			verify_errors++;
		}
	}

	(void)nrf_modem_at_cmd(resp, sizeof(resp), "AT+CFUN=0");

	TC_PRINT("MRAM10 writes with the modem active: %d blocks, %d write errors, %d verify "
		 "errors\n",
		 MRAM10_SCRATCH_BLOCKS, write_errors, verify_errors);
}
#endif

ZTEST(vpr_dfu, test_08_interrupted_install_resumes_after_reboot)
{
	ONLY_IN_PHASE(0);

	zassert_ok(download(PPR, ppr_v1, sizeof(ppr_v1), false));

	dfu_target_vpr_test_abort_after(4096);
	zassert_equal(dfu_target_vpr_install(PPR), -ECANCELED);
	dfu_target_vpr_test_abort_after(0);
	expect_state(PPR, DFU_TARGET_VPR_STATE_INSTALLING);

	phase_write(PHASE_AFTER_INTERRUPTED);

	TC_PRINT("Rebooting with an interrupted install\n");
	k_msleep(100);
	sys_reboot(SYS_REBOOT_COLD);
}

ZTEST(vpr_dfu, test_09_resume_completed_after_reboot)
{
	ONLY_IN_PHASE(PHASE_AFTER_INTERRUPTED);

	/* The install was completed during application initialization, before this test. */
	expect_state(PPR, DFU_TARGET_VPR_STATE_EMPTY);
	expect_running(PPR, 1);
}

ZTEST(vpr_dfu, test_10_scheduled_update_installs_at_boot)
{
	ONLY_IN_PHASE(PHASE_AFTER_INTERRUPTED);

	/* Schedule an update of the FLPR, which still runs version 2, and reboot without
	 * installing. */
	zassert_ok(download(FLPR, flpr_v1, sizeof(flpr_v1), true));
	expect_state(FLPR, DFU_TARGET_VPR_STATE_INSTALLING);
	expect_running(FLPR, 2);

	phase_write(PHASE_AFTER_SCHEDULED);

	TC_PRINT("Rebooting with a scheduled update\n");
	k_msleep(100);
	sys_reboot(SYS_REBOOT_COLD);
}

ZTEST(vpr_dfu, test_11_scheduled_update_installed_after_reboot)
{
	ONLY_IN_PHASE(PHASE_AFTER_SCHEDULED);

	expect_state(FLPR, DFU_TARGET_VPR_STATE_EMPTY);
	expect_running(FLPR, 1);
	/* The PPR keeps the version that the first reboot installed. */
	expect_running(PPR, 1);
}
