/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MEMC_MEMC_TT_MIMIR_H_
#define ZEPHYR_INCLUDE_DRIVERS_MEMC_MEMC_TT_MIMIR_H_

#include <zephyr/device.h>

#include "err.h"
#include "fw_params.h"
#include "gddr_common_types.h"
#include "gddr_backend.h"
#include "gddr_types.h"

/**
 * @brief GDDR address-map configuration, applied to the ITN at memc init.
 *
 * Platform-supplied (e.g. FW-handshake scratch registers), like fw_params.
 */
struct memc_tt_mimir_addr_cfg {
	/** First byte of the GDDR window the MEM-tile firewalls allow */
	uint64_t mem_start;
	/** Last byte (inclusive) of the GDDR window the MEM-tile firewalls allow */
	uint64_t mem_end;
	/** ITN interleave mode (noc_interleave_mode_t) */
	uint32_t interleave_mode;
	/** Total GDDR capacity in GB (noc_gddr7_realign_t) */
	uint32_t capacity_gb;
};

/**
 * @brief Override the devicetree GDDR configuration for the controller.
 *
 * Optional. By default the device builds its backend, fw_params and address map
 * from its devicetree node at init. A platform whose configuration is only known
 * at runtime (host-written params, environment-selected backend) calls this
 * once, before the memc device initializes, to use its own instead.
 *
 * Stores the backend and fw_params in the device's data and copies @p addr_cfg;
 * the device applies them at its own init (tile resets, ITN firewalls and
 * address map, then gddr_init()). @p params is non-const because this
 * call fills in gddr_tile_mask from the controller's own DT topology (the
 * mem-tiles).
 *
 * @param dev      The memc controller device.
 * @param backend  Caller-owned backend (non-NULL, with a non-NULL get_blob).
 * @param params   fw_params minus gddr_tile_mask
 * @param addr_cfg GDDR address-map configuration (copied; non-NULL)
 * @return 0 on success, -EINVAL if @p dev, @p backend, @p backend->get_blob, @p params or
 *         @p addr_cfg is NULL.
 */
int memc_tt_mimir_set_config(const struct device *dev, const gddr_backend_t *backend,
			     fw_params_t *params, const struct memc_tt_mimir_addr_cfg *addr_cfg);

/**
 * @brief Replace only the devicetree fw_params, keeping the devicetree backend and
 * address map.
 *
 * For a platform that receives its fw_params at runtime (e.g. sent by another
 * chiplet) but has nothing else to override. Call it before the memc device
 * initializes, which means the device must use zephyr,deferred-init.
 *
 * @p params is copied, so the caller's buffer need not outlive the call or be
 * aligned. gddr_tile_mask is overwritten from the controller's own DT topology.
 *
 * @param dev    The memc controller device.
 * @param params fw_params to use in place of the devicetree ones.
 * @return 0 on success, -EINVAL if @p dev or @p params is NULL or the params'
 *         magic, version or platform is wrong (the devicetree params stay in
 *         place), -EALREADY if the device has already initialized.
 */
int memc_tt_mimir_set_params(const struct device *dev, const fw_params_t *params);

/** @brief Magic of a GDDR image ('GIM0') */
#define MEMC_TT_MIMIR_GDDR_IMAGE_MAGIC   0x304d4947u
/** @brief Layout version of a GDDR image */
#define MEMC_TT_MIMIR_GDDR_IMAGE_VERSION 1u
/** @brief Entry id of the GDDR params (fw_params_t); the other entries are gddr_blob_id_e */
#define MEMC_TT_MIMIR_GDDR_IMAGE_PARAMS  0x100u

/** @brief One entry of an image: [offset, offset + stored_len) of the image, zero-extended to image_len */
struct memc_tt_mimir_gddr_image_entry {
	/** MEMC_TT_MIMIR_GDDR_IMAGE_PARAMS or a gddr_blob_id_e */
	uint32_t id;
	/** Byte offset of the stored data from the start of the image, 8-byte aligned */
	uint32_t offset;
	/** Bytes stored; the entry's all-zero tail past this is not */
	uint32_t stored_len;
	/** Bytes of the entry, tail included: what the GDDR library is served */
	uint32_t image_len;
};

/**
 * @brief GDDR image: everything a Mimir's GDDR bring-up takes from the boot bundle.
 *
 * The GDDR params (fw_params_t), always, and for silicon GDDR the controller and PHY regconfigs
 * and PHY uController images. Built by scripts/gddr_image_pack.py as gddr_image.bin, staged by
 * the host in BUN2 and copied by Keraunos to each Mimir.
 */
struct memc_tt_mimir_gddr_image {
	uint32_t magic;
	uint16_t version;
	uint16_t count;
	/** Whole image, header included */
	uint32_t total_len;
	uint32_t reserved;
	struct memc_tt_mimir_gddr_image_entry entries[];
};

/**
 * @brief Install a GDDR image (e.g. the one Keraunos staged): its params and blobs.
 *
 * Installs the image's params as memc_tt_mimir_set_params() does, then serves the GDDR library's
 * blobs from it. The device uses the image in place, so it must stay valid while the device is
 * in use. Call before the device initializes.
 *
 * @param dev   The memc controller device.
 * @param image The image.
 * @param len   Its length in bytes, which must match the image's own total_len.
 * @return 0 on success, -EINVAL for a NULL argument, a malformed image or rejected params,
 *         -EALREADY once the device has initialized.
 */
int memc_tt_mimir_set_image(const struct device *dev, const void *image, size_t len);

#endif /* ZEPHYR_INCLUDE_DRIVERS_MEMC_MEMC_TT_MIMIR_H_ */
