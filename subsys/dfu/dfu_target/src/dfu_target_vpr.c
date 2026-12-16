/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <hal/nrf_vpr.h>

#include <dfu/dfu_target.h>
#include <dfu/dfu_target_vpr.h>

#if defined(CONFIG_DFU_TARGET_VPR_STOP_MODEM)
#include <modem/nrf_modem_lib.h>
#endif

#include <psa/crypto.h>

#if defined(CONFIG_DFU_TARGET_VPR_VERIFY_SIGNATURE)
#include <dfu_target_vpr_pubkey.h>
#endif

LOG_MODULE_DECLARE(dfu_target, CONFIG_DFU_TARGET_LOG_LEVEL);

/*
 * VPR image format, see vpr_image.py. The layout follows the MCUboot image container
 * (header, payload, TLV block) but has its own magic and carries the target core in the header.
 */
#define VPR_IMAGE_MAGIC      0x56505249U /* "VPRI" */
#define VPR_TLV_INFO_MAGIC   0x6907U
#define VPR_TLV_SHA256       0x10U
#define VPR_TLV_ECDSA_SIG    0x22U

#define SHA256_LEN     32
#define ECDSA_P256_LEN 64
#define HASH_CHUNK     256

/* MRAM10 is the first 4 MB of the MRAM, which starts at 0x0e000000. */
#define MRAM10_END_ADDR 0x0e400000U

/* The last MRAM word of a staging partition holds the state record. */
#define RECORD_MAGIC      0x56504446U /* "VPDF" */
#define RECORD_STAGED     0x53544147U
#define RECORD_INSTALLING 0x494e5354U
#define RECORD_SIZE       16

struct image_header {
	uint32_t ih_magic;
	uint16_t ih_hdr_size;
	uint8_t ih_core;
	uint8_t ih_reserved;
	uint32_t ih_img_size;
	uint32_t ih_version;
	uint8_t ih_pad[16];
};

BUILD_ASSERT(sizeof(struct image_header) == 32, "Unexpected VPR image header size");

struct image_tlv_info {
	uint16_t it_magic;
	uint16_t it_tlv_tot;
};

struct image_tlv {
	uint8_t it_type;
	uint8_t _pad;
	uint16_t it_len;
};

struct stage_record {
	uint32_t magic;
	uint32_t state;
	uint32_t size;
	uint32_t reserved;
};

BUILD_ASSERT(sizeof(struct image_header) == 32);
BUILD_ASSERT(sizeof(struct stage_record) == RECORD_SIZE);

struct core_cfg {
	const char *name;
	NRF_VPR_Type *vpr;
	int staging_id;
	int code_id;
	uintptr_t code_addr;
	size_t code_size;
	uintptr_t exec_addr;
	size_t exec_size;
	bool ram_loaded;
};

/* The MRAM driver only accepts writes that are a multiple of the write block size. */
#define WRITE_BLOCK 16

struct core_state {
	size_t offset;
	size_t fill;
	uint8_t tail[WRITE_BLOCK];
	bool staging;
};

/* Where the executable image is stored: the source partition when it is copied to the TCM,
 * otherwise the execution memory itself.
 */
#define CODE_NODE(n)                                                                               \
	COND_CODE_1(DT_NODE_HAS_PROP(n, source_memory), (DT_PHANDLE(n, source_memory)),            \
		    (DT_PHANDLE(n, execution_memory)))

#define CORE_CFG(_name, n, staging)                                                                \
	{                                                                                          \
		.name = _name,                                                                     \
		.vpr = (NRF_VPR_Type *)DT_REG_ADDR(n),                                             \
		.staging_id = DT_FIXED_PARTITION_ID(staging),                                      \
		.code_id = DT_FIXED_PARTITION_ID(CODE_NODE(n)),                                    \
		.code_addr = DT_REG_ADDR(CODE_NODE(n)),                                            \
		.code_size = DT_REG_SIZE(CODE_NODE(n)),                                            \
		.exec_addr = DT_REG_ADDR(DT_PHANDLE(n, execution_memory)),                         \
		.exec_size = DT_REG_SIZE(DT_PHANDLE(n, execution_memory)),                         \
		.ram_loaded = DT_NODE_HAS_PROP(n, source_memory),                                  \
	}

static const struct core_cfg cores[] = {
#if defined(CONFIG_DFU_TARGET_VPR_PPR)
	[DFU_TARGET_VPR_PPR] =
		CORE_CFG("ppr", DT_NODELABEL(cpuppr_vpr), DT_NODELABEL(cpuppr_staging_partition)),
#endif
#if defined(CONFIG_DFU_TARGET_VPR_FLPR)
	[DFU_TARGET_VPR_FLPR] = CORE_CFG("flpr", DT_NODELABEL(cpuflpr_vpr),
					 DT_NODELABEL(cpuflpr_staging_partition)),
#endif
};

static struct core_state states[ARRAY_SIZE(cores)];

static K_MUTEX_DEFINE(lock);

#if defined(CONFIG_DFU_TARGET_VPR_TEST_HOOKS)
static size_t test_abort_bytes;

void dfu_target_vpr_test_abort_after(size_t bytes)
{
	test_abort_bytes = bytes;
}
#endif

static const struct core_cfg *core_get(enum dfu_target_vpr_core core)
{
	if ((size_t)core >= ARRAY_SIZE(cores) || cores[core].vpr == NULL) {
		return NULL;
	}

	return &cores[core];
}

static int record_read(const struct flash_area *fa, struct stage_record *rec)
{
	return flash_area_read(fa, fa->fa_size - RECORD_SIZE, rec, sizeof(*rec));
}

static int record_write(const struct flash_area *fa, uint32_t state, uint32_t size)
{
	const struct stage_record rec = {
		.magic = RECORD_MAGIC,
		.state = state,
		.size = size,
	};

	return flash_area_write(fa, fa->fa_size - RECORD_SIZE, &rec, sizeof(rec));
}

static enum dfu_target_vpr_state record_state(const struct stage_record *rec)
{
	if (rec->magic != RECORD_MAGIC) {
		return DFU_TARGET_VPR_STATE_EMPTY;
	}

	switch (rec->state) {
	case RECORD_STAGED:
		return DFU_TARGET_VPR_STATE_STAGED;
	case RECORD_INSTALLING:
		return DFU_TARGET_VPR_STATE_INSTALLING;
	default:
		return DFU_TARGET_VPR_STATE_EMPTY;
	}
}

int dfu_target_vpr_state_get(int img_num, enum dfu_target_vpr_state *state)
{
	const struct core_cfg *cfg = core_get(img_num);
	const struct flash_area *fa;
	struct stage_record rec;
	int err;

	if (cfg == NULL) {
		return -ENOTSUP;
	}

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	err = record_read(fa, &rec);
	flash_area_close(fa);
	if (err) {
		return err;
	}

	*state = record_state(&rec);

	return 0;
}

static int stage_begin(enum dfu_target_vpr_core core)
{
	const struct core_cfg *cfg = core_get(core);
	const struct flash_area *fa;
	int err;

	if (cfg == NULL) {
		return -ENOTSUP;
	}

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	k_mutex_lock(&lock, K_FOREVER);
	err = flash_area_erase(fa, 0, fa->fa_size);
	if (err == 0) {
		states[core].offset = 0;
		states[core].fill = 0;
		states[core].staging = true;
	}
	k_mutex_unlock(&lock);
	flash_area_close(fa);

	return err;
}

static int stage_append(const struct flash_area *fa, struct core_state *st, const uint8_t *data,
			size_t len)
{
	int err;

	if (st->fill > 0) {
		size_t take = MIN(WRITE_BLOCK - st->fill, len);

		memcpy(&st->tail[st->fill], data, take);
		st->fill += take;
		data += take;
		len -= take;

		if (st->fill < WRITE_BLOCK) {
			return 0;
		}

		err = flash_area_write(fa, st->offset, st->tail, WRITE_BLOCK);
		if (err) {
			return err;
		}

		st->offset += WRITE_BLOCK;
		st->fill = 0;
	}

	if (len >= WRITE_BLOCK) {
		size_t whole = ROUND_DOWN(len, WRITE_BLOCK);

		err = flash_area_write(fa, st->offset, data, whole);
		if (err) {
			return err;
		}

		st->offset += whole;
		data += whole;
		len -= whole;
	}

	memcpy(st->tail, data, len);
	st->fill = len;

	return 0;
}

static int stage_write(enum dfu_target_vpr_core core, const void *data, size_t len)
{
	const struct core_cfg *cfg = core_get(core);
	const struct flash_area *fa;
	int err;

	if (cfg == NULL) {
		return -ENOTSUP;
	}

	if (!states[core].staging) {
		return -EACCES;
	}

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	if (states[core].offset + states[core].fill + len > fa->fa_size - RECORD_SIZE) {
		flash_area_close(fa);
		return -EFBIG;
	}

	k_mutex_lock(&lock, K_FOREVER);
	err = stage_append(fa, &states[core], data, len);
	k_mutex_unlock(&lock);
	flash_area_close(fa);

	return err;
}

static int stage_end(enum dfu_target_vpr_core core)
{
	const struct core_cfg *cfg = core_get(core);
	const struct flash_area *fa;
	int err;

	if (cfg == NULL) {
		return -ENOTSUP;
	}

	if (!states[core].staging) {
		return -EACCES;
	}

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	k_mutex_lock(&lock, K_FOREVER);
	err = 0;
	if (states[core].fill > 0) {
		memset(&states[core].tail[states[core].fill], 0xff,
		       WRITE_BLOCK - states[core].fill);
		err = flash_area_write(fa, states[core].offset, states[core].tail, WRITE_BLOCK);
	}

	if (err == 0) {
		err = record_write(fa, RECORD_STAGED, states[core].offset + states[core].fill);
	}

	states[core].staging = false;
	k_mutex_unlock(&lock);
	flash_area_close(fa);

	return err;
}

#if defined(CONFIG_DFU_TARGET_VPR_VERIFY_SIGNATURE)
/* Convert a DER encoded ECDSA signature to the r || s form that PSA expects. */
static int der_to_raw(const uint8_t *der, size_t len, uint8_t raw[ECDSA_P256_LEN])
{
	size_t pos = 0;

	if (len < 8 || der[pos++] != 0x30) {
		return -EBADMSG;
	}

	/* Skip the sequence length: short form or one length byte. */
	if (der[pos] & 0x80) {
		pos += 1 + (der[pos] & 0x7f);
	} else {
		pos++;
	}

	memset(raw, 0, ECDSA_P256_LEN);

	for (size_t i = 0; i < 2; i++) {
		size_t int_len;
		const uint8_t *val;

		if (pos + 2 > len || der[pos++] != 0x02) {
			return -EBADMSG;
		}

		int_len = der[pos++];
		if (pos + int_len > len) {
			return -EBADMSG;
		}

		val = &der[pos];
		pos += int_len;

		while (int_len > 0 && *val == 0x00) {
			val++;
			int_len--;
		}

		if (int_len > SHA256_LEN) {
			return -EBADMSG;
		}

		memcpy(&raw[i * SHA256_LEN + SHA256_LEN - int_len], val, int_len);
	}

	return 0;
}

static int signature_verify(const uint8_t *hash, const uint8_t *der, size_t der_len)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key;
	uint8_t raw[ECDSA_P256_LEN];
	psa_status_t status;
	int err;

	err = der_to_raw(der, der_len, raw);
	if (err) {
		return err;
	}

	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));

	status = psa_import_key(&attr, dfu_target_vpr_pubkey, sizeof(dfu_target_vpr_pubkey), &key);
	if (status != PSA_SUCCESS) {
		LOG_ERR("Importing the public key failed (%d)", status);
		return -EIO;
	}

	status = psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, SHA256_LEN, raw,
				 sizeof(raw));
	(void)psa_destroy_key(key);

	return (status == PSA_SUCCESS) ? 0 : -EKEYREJECTED;
}
#endif /* CONFIG_DFU_TARGET_VPR_VERIFY_SIGNATURE */

static int hash_area(const struct flash_area *fa, size_t len, uint8_t out[SHA256_LEN])
{
	psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
	uint8_t buf[HASH_CHUNK];
	size_t hash_len;
	size_t offset = 0;
	psa_status_t status;
	int err = 0;

	status = psa_crypto_init();
	if (status != PSA_SUCCESS) {
		return -EIO;
	}

	status = psa_hash_setup(&op, PSA_ALG_SHA_256);
	if (status != PSA_SUCCESS) {
		return -EIO;
	}

	while (offset < len) {
		size_t chunk = MIN(sizeof(buf), len - offset);

		err = flash_area_read(fa, offset, buf, chunk);
		if (err) {
			break;
		}

		status = psa_hash_update(&op, buf, chunk);
		if (status != PSA_SUCCESS) {
			err = -EIO;
			break;
		}

		offset += chunk;
	}

	if (err) {
		psa_hash_abort(&op);
		return err;
	}

	status = psa_hash_finish(&op, out, SHA256_LEN, &hash_len);

	return (status == PSA_SUCCESS && hash_len == SHA256_LEN) ? 0 : -EIO;
}

/* Validate the staged image and return the header offset and size of its payload. */
static int validate(const struct core_cfg *cfg, const struct flash_area *fa,
		    const struct stage_record *rec, size_t *payload_off, size_t *payload_len)
{
	struct image_header hdr;
	struct image_tlv_info info;
	struct image_tlv tlv;
	uint8_t hash[SHA256_LEN];
	uint8_t tlv_hash[SHA256_LEN];
	size_t hashed_len;
	size_t max_image;
	size_t tlv_off;
	size_t tlv_end;
	bool have_hash = false;
	bool signed_ok = !IS_ENABLED(CONFIG_DFU_TARGET_VPR_VERIFY_SIGNATURE);
	int err;

	if (record_state(rec) == DFU_TARGET_VPR_STATE_EMPTY) {
		return -ENOENT;
	}

	if (rec->size < sizeof(hdr) + sizeof(info) || rec->size > fa->fa_size - RECORD_SIZE) {
		return -EBADMSG;
	}

	err = flash_area_read(fa, 0, &hdr, sizeof(hdr));
	if (err) {
		return err;
	}

	if (hdr.ih_magic != VPR_IMAGE_MAGIC || hdr.ih_hdr_size < sizeof(hdr)) {
		return -EBADMSG;
	}

	if ((size_t)hdr.ih_hdr_size + hdr.ih_img_size + sizeof(info) > rec->size) {
		return -EBADMSG;
	}

	if (hdr.ih_core != (uint8_t)(cfg - cores)) {
		LOG_ERR("%s: image is built for core %u", cfg->name, hdr.ih_core);
		return -ENOEXEC;
	}

	/* A RAM-loaded image is copied to the TCM, which can be smaller than the code partition. */
	max_image = cfg->ram_loaded ? MIN(cfg->code_size, cfg->exec_size) : cfg->code_size;
	if (hdr.ih_img_size > max_image) {
		LOG_ERR("%s: image of %u bytes does not fit in %zu bytes", cfg->name,
			hdr.ih_img_size, max_image);
		return -EFBIG;
	}

	hashed_len = hdr.ih_hdr_size + hdr.ih_img_size;

	tlv_off = hashed_len;
	err = flash_area_read(fa, tlv_off, &info, sizeof(info));
	if (err) {
		return err;
	}

	if (info.it_magic != VPR_TLV_INFO_MAGIC || tlv_off + info.it_tlv_tot > rec->size) {
		return -EBADMSG;
	}

	err = hash_area(fa, hashed_len, hash);
	if (err) {
		return err;
	}

	tlv_end = tlv_off + info.it_tlv_tot;
	tlv_off += sizeof(info);

	while (tlv_off + sizeof(tlv) <= tlv_end) {
		err = flash_area_read(fa, tlv_off, &tlv, sizeof(tlv));
		if (err) {
			return err;
		}

		tlv_off += sizeof(tlv);
		if (tlv_off + tlv.it_len > tlv_end) {
			return -EBADMSG;
		}

		if (tlv.it_type == VPR_TLV_SHA256 && tlv.it_len == SHA256_LEN) {
			err = flash_area_read(fa, tlv_off, tlv_hash, SHA256_LEN);
			if (err) {
				return err;
			}

			if (memcmp(tlv_hash, hash, SHA256_LEN) != 0) {
				LOG_ERR("%s: image hash mismatch", cfg->name);
				return -EKEYREJECTED;
			}

			have_hash = true;
		}
#if defined(CONFIG_DFU_TARGET_VPR_VERIFY_SIGNATURE)
		else if (tlv.it_type == VPR_TLV_ECDSA_SIG && tlv.it_len <= 80) {
			uint8_t der[80];

			err = flash_area_read(fa, tlv_off, der, tlv.it_len);
			if (err) {
				return err;
			}

			err = signature_verify(hash, der, tlv.it_len);
			if (err) {
				LOG_ERR("%s: signature check failed (%d)", cfg->name, err);
				return err;
			}

			signed_ok = true;
		}
#endif

		tlv_off += tlv.it_len;
	}

	if (!have_hash || !signed_ok) {
		LOG_ERR("%s: image has no %s", cfg->name, have_hash ? "signature" : "hash");
		return -EKEYREJECTED;
	}

	*payload_off = hdr.ih_hdr_size;
	*payload_len = hdr.ih_img_size;

	return 0;
}

static int validate_core(enum dfu_target_vpr_core core)
{
	const struct core_cfg *cfg = core_get(core);
	const struct flash_area *fa;
	struct stage_record rec;
	size_t off;
	size_t len;
	int err;

	if (cfg == NULL) {
		return -ENOTSUP;
	}

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	err = record_read(fa, &rec);
	if (err == 0) {
		k_mutex_lock(&lock, K_FOREVER);
		err = validate(cfg, fa, &rec, &off, &len);
		k_mutex_unlock(&lock);
	}

	flash_area_close(fa);

	return err;
}

static void vpr_stop(NRF_VPR_Type *vpr)
{
	nrf_vpr_cpurun_set(vpr, false);

	/* Reset the VPR the same way as the MCUboot cleanup does. */
	nrf_vpr_debugif_dmcontrol_mask_set(
		vpr,
		(VPR_DEBUGIF_DMCONTROL_NDMRESET_Active << VPR_DEBUGIF_DMCONTROL_NDMRESET_Pos |
		 VPR_DEBUGIF_DMCONTROL_DMACTIVE_Enabled << VPR_DEBUGIF_DMCONTROL_DMACTIVE_Pos));
	nrf_vpr_debugif_dmcontrol_mask_set(
		vpr,
		(VPR_DEBUGIF_DMCONTROL_NDMRESET_Inactive << VPR_DEBUGIF_DMCONTROL_NDMRESET_Pos |
		 VPR_DEBUGIF_DMCONTROL_DMACTIVE_Disabled << VPR_DEBUGIF_DMCONTROL_DMACTIVE_Pos));
}

static void vpr_start(const struct core_cfg *cfg)
{
	if (cfg->ram_loaded) {
		memcpy((void *)cfg->exec_addr, (const void *)cfg->code_addr, cfg->exec_size);
#if defined(CONFIG_DCACHE)
		sys_cache_data_flush_range((void *)cfg->exec_addr, cfg->exec_size);
#endif
	}

	nrf_vpr_initpc_set(cfg->vpr, cfg->exec_addr);
	nrf_vpr_cpurun_set(cfg->vpr, true);
}

static int payload_copy(const struct core_cfg *cfg, const struct flash_area *staging,
			size_t payload_off, size_t payload_len, enum dfu_target_vpr_core core)
{
	const struct flash_area *code;
	uint8_t buf[HASH_CHUNK];
	size_t offset = 0;
	int err;

	err = flash_area_open(cfg->code_id, &code);
	if (err) {
		return err;
	}

	err = flash_area_erase(code, 0, code->fa_size);

	while (err == 0 && offset < payload_len) {
		size_t chunk = MIN(sizeof(buf), payload_len - offset);

#if defined(CONFIG_DFU_TARGET_VPR_TEST_HOOKS)
		if (test_abort_bytes > 0 && offset >= test_abort_bytes) {
			LOG_WRN("%s: copy aborted by test hook at %zu", cfg->name, offset);
			err = -ECANCELED;
			break;
		}
#endif
		memset(buf, 0xff, sizeof(buf));
		err = flash_area_read(staging, payload_off + offset, buf, chunk);
		if (err == 0) {
			err = flash_area_write(code, offset, buf, ROUND_UP(chunk, WRITE_BLOCK));
		}

		offset += chunk;
	}

	/* Read back and compare. */
	offset = 0;
	while (err == 0 && offset < payload_len) {
		size_t chunk = MIN(sizeof(buf), payload_len - offset);
		uint8_t check[HASH_CHUNK];

		err = flash_area_read(staging, payload_off + offset, buf, chunk);
		if (err == 0) {
			err = flash_area_read(code, offset, check, chunk);
		}

		if (err == 0 && memcmp(buf, check, chunk) != 0) {
			LOG_ERR("%s: verify failed at %zu", cfg->name, offset);
			err = -EIO;
		}

		offset += chunk;
	}

	flash_area_close(code);

	ARG_UNUSED(core);

	return err;
}

static int install(enum dfu_target_vpr_core core)
{
	const struct core_cfg *cfg = core_get(core);
	const struct flash_area *fa;
	struct stage_record rec;
	size_t payload_off;
	size_t payload_len;
	bool modem_was_up = false;
	int err;

	ARG_UNUSED(modem_was_up);

	if (cfg == NULL) {
		return -ENOTSUP;
	}

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	k_mutex_lock(&lock, K_FOREVER);

	err = record_read(fa, &rec);
	if (err) {
		goto out;
	}

	err = validate(cfg, fa, &rec, &payload_off, &payload_len);
	if (err) {
		goto out;
	}

	err = record_write(fa, RECORD_INSTALLING, rec.size);
	if (err) {
		goto out;
	}

#if defined(CONFIG_DFU_TARGET_VPR_STOP_MODEM)
	if (cfg->code_addr < MRAM10_END_ADDR) {
		modem_was_up = (nrf_modem_lib_shutdown() == 0);
		LOG_INF("%s: modem %s", cfg->name, modem_was_up ? "stopped" : "was not running");
	}
#endif

	LOG_DBG("%s: stopping core", cfg->name);
	vpr_stop(cfg->vpr);
	LOG_DBG("%s: copying", cfg->name);

	err = payload_copy(cfg, fa, payload_off, payload_len, core);
	if (err == -ECANCELED) {
		/* Leave the installing state in place so that the next boot resumes. */
		goto out;
	}

	LOG_DBG("%s: copy done (%d)", cfg->name, err);
	if (err == 0) {
		vpr_start(cfg);
		err = record_write(fa, 0, 0);
		LOG_INF("%s: installed %zu bytes and relaunched", cfg->name, payload_len);
	} else {
		LOG_ERR("%s: install failed (%d), staged image kept", cfg->name, err);
	}

#if defined(CONFIG_DFU_TARGET_VPR_STOP_MODEM)
	LOG_DBG("%s: restarting modem (%d)", cfg->name, modem_was_up);
	if (modem_was_up) {
		int merr = nrf_modem_lib_init();

		if (merr) {
			LOG_ERR("Restarting the modem failed (%d)", merr);
		}
	}
#endif

out:
	k_mutex_unlock(&lock);
	flash_area_close(fa);

	return err;
}

int dfu_target_vpr_install(int img_num)
{
	return install(img_num);
}

/* dfu_target interface. The image number selects the core: 0 for the PPR, 1 for the FLPR. */

static enum dfu_target_vpr_core cur_core;

static int stage_discard(enum dfu_target_vpr_core core)
{
	const struct core_cfg *cfg = core_get(core);
	const struct flash_area *fa;
	int err;

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	k_mutex_lock(&lock, K_FOREVER);
	err = flash_area_erase(fa, 0, fa->fa_size);
	states[core].staging = false;
	states[core].offset = 0;
	states[core].fill = 0;
	k_mutex_unlock(&lock);
	flash_area_close(fa);

	return err;
}

bool dfu_target_vpr_identify(const void *const buf)
{
	const struct image_header *hdr = buf;

	return hdr->ih_magic == VPR_IMAGE_MAGIC;
}

int dfu_target_vpr_img_num_get(const void *buf, size_t len)
{
	const struct image_header *hdr = buf;

	if (buf == NULL || len < sizeof(*hdr) || !dfu_target_vpr_identify(buf) ||
	    hdr->ih_core >= ARRAY_SIZE(cores)) {
		return -EINVAL;
	}

	return hdr->ih_core;
}

int dfu_target_vpr_init(size_t file_size, int img_num, dfu_target_callback_t cb)
{
	const struct core_cfg *cfg = core_get(img_num);
	const struct flash_area *fa;
	size_t capacity;
	int err;

	ARG_UNUSED(cb);

	if (cfg == NULL) {
		return -ENOTSUP;
	}

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	capacity = fa->fa_size - RECORD_SIZE;
	flash_area_close(fa);

	if (file_size > capacity) {
		return -EFBIG;
	}

	cur_core = img_num;

	return stage_begin(cur_core);
}

int dfu_target_vpr_offset_get(size_t *offset)
{
	*offset = states[cur_core].offset + states[cur_core].fill;

	return 0;
}

int dfu_target_vpr_write(const void *const buf, size_t len)
{
	return stage_write(cur_core, buf, len);
}

int dfu_target_vpr_done(bool successful)
{
	int err;

	if (!successful) {
		return stage_discard(cur_core);
	}

	err = stage_end(cur_core);
	if (err == 0) {
		err = validate_core(cur_core);
	}

	if (err) {
		(void)stage_discard(cur_core);
	}

	return err;
}

int dfu_target_vpr_schedule_update(int img_num)
{
	const struct core_cfg *cfg = core_get(img_num);
	const struct flash_area *fa;
	struct stage_record rec;
	int err;

	if (cfg == NULL) {
		return -ENOTSUP;
	}

	err = validate_core(img_num);
	if (err) {
		return err;
	}

	err = flash_area_open(cfg->staging_id, &fa);
	if (err) {
		return err;
	}

	k_mutex_lock(&lock, K_FOREVER);
	err = record_read(fa, &rec);
	if (err == 0) {
		err = record_write(fa, RECORD_INSTALLING, rec.size);
	}
	k_mutex_unlock(&lock);
	flash_area_close(fa);

	return err;
}

int dfu_target_vpr_reset(void)
{
	/* Only an image that is still being downloaded is dropped. A completed one is kept. */
	if (states[cur_core].staging) {
		return stage_discard(cur_core);
	}

	return 0;
}

#if defined(CONFIG_DFU_TARGET_VPR_RESUME_ON_BOOT)
static int dfu_target_vpr_resume(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(cores); i++) {
		enum dfu_target_vpr_state state;

		if (cores[i].vpr == NULL || dfu_target_vpr_state_get(i, &state) != 0) {
			continue;
		}

		if (state == DFU_TARGET_VPR_STATE_INSTALLING) {
			LOG_WRN("%s: completing interrupted install", cores[i].name);
			(void)install(i);
		}
	}

	return 0;
}

SYS_INIT(dfu_target_vpr_resume, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
#endif
