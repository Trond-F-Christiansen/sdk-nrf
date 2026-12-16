/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/**
 * @file dfu_target_vpr.h
 * @defgroup dfu_target_vpr DFU target for the VPR coprocessors (PPR and FLPR)
 * @{
 * @brief DFU target that stages, validates and installs PPR and FLPR firmware on nRF92.
 *
 * The image number given to @ref dfu_target_init selects the core: 0 for the PPR, 1 for the FLPR.
 * The image is a VPR image: a 32-byte header with the magic "VPRI" and the core it is built for,
 * the binary, and a TLV block with a SHA-256 hash and, optionally, an ECDSA P-256 signature. Create
 * it with `vpr_image.py`. The type is detected from the magic by @ref dfu_target_img_type, and
 * dfu_target_vpr_img_num_get() returns the image number from the header. An image for one core
 * is rejected by the other.
 *
 * The image is written to the staging partition of the core, and @ref dfu_target_done validates it.
 * @ref dfu_target_schedule_update marks it for installation at the next boot, and
 * dfu_target_vpr_install() installs it immediately. The install stops the Cellular modem when the
 * code partition is in MRAM10, stops the coprocessor, copies the payload, relaunches the
 * coprocessor (copying it to its TCM first unless it runs in place) and restarts the modem.
 *
 * @ref dfu_target_reset drops an image that is still being downloaded and keeps a completed one.
 */

#ifndef DFU_TARGET_VPR_H__
#define DFU_TARGET_VPR_H__

#include <stddef.h>
#include <stdint.h>

#include <dfu/dfu_target.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Coprocessor that an image number refers to. */
enum dfu_target_vpr_core {
	/** Peripheral processor, image number 0. */
	DFU_TARGET_VPR_PPR = 0,
	/** Fast lightweight peripheral processor, image number 1. */
	DFU_TARGET_VPR_FLPR = 1,
};

/** @brief State of a staging partition. */
enum dfu_target_vpr_state {
	/** Nothing is staged. */
	DFU_TARGET_VPR_STATE_EMPTY,
	/** A validated image is staged. */
	DFU_TARGET_VPR_STATE_STAGED,
	/** An install is scheduled, or was started and did not finish. */
	DFU_TARGET_VPR_STATE_INSTALLING,
};

/**
 * @brief Get the image number (core) from the header of a VPR image.
 *
 * @param buf Start of the image, at least 32 bytes.
 * @param len Length of @p buf.
 *
 * @return The image number, see @ref dfu_target_vpr_core, or a negative errno if @p buf does not
 *         start with a VPR image header.
 */
int dfu_target_vpr_img_num_get(const void *buf, size_t len);

/** @cond INTERNAL_HIDDEN */
bool dfu_target_vpr_identify(const void *const buf);
int dfu_target_vpr_init(size_t file_size, int img_num, dfu_target_callback_t cb);
int dfu_target_vpr_offset_get(size_t *offset);
int dfu_target_vpr_write(const void *const buf, size_t len);
int dfu_target_vpr_done(bool successful);
int dfu_target_vpr_schedule_update(int img_num);
int dfu_target_vpr_reset(void);
/** @endcond */

/**
 * @brief Install the staged image of a core now and relaunch it.
 *
 * Validates the image again before it is installed. If the install is interrupted, it is
 * completed on the next boot when @kconfig{CONFIG_DFU_TARGET_VPR_RESUME_ON_BOOT} is enabled.
 *
 * @param img_num Image number of the core, see @ref dfu_target_vpr_core.
 *
 * @retval 0 on success.
 * @retval -ENOTSUP if the core is not enabled in the configuration.
 * @retval -ENOENT if nothing is staged.
 * @retval -ENOEXEC if the image was built for the other core.
 * @retval -EKEYREJECTED if the hash or the signature does not match.
 * @retval -errno on other failures. A failed validation leaves the running image untouched.
 */
int dfu_target_vpr_install(int img_num);

/**
 * @brief Get the state of the staging partition of a core.
 *
 * @param img_num Image number of the core, see @ref dfu_target_vpr_core.
 * @param[out] state Receives the state.
 *
 * @retval 0 on success.
 * @retval -ENOTSUP if the core is not enabled in the configuration.
 * @retval -errno on flash errors.
 */
int dfu_target_vpr_state_get(int img_num, enum dfu_target_vpr_state *state);

#ifdef CONFIG_DFU_TARGET_VPR_TEST_HOOKS
/**
 * @brief Make the next install stop after copying a given number of bytes.
 *
 * Test only. The install leaves the staging partition in the installing state and returns
 * -ECANCELED, without relaunching the coprocessor. The setting is not persistent.
 *
 * @param bytes Bytes of the payload to copy, or 0 to disable.
 */
void dfu_target_vpr_test_abort_after(size_t bytes);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DFU_TARGET_VPR_H__ */
/**@} */
