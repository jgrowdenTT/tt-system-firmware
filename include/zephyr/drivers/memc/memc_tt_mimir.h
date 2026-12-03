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

#endif /* ZEPHYR_INCLUDE_DRIVERS_MEMC_MEMC_TT_MIMIR_H_ */
