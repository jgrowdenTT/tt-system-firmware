/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CHIP_INIT_M_H
#define CHIP_INIT_M_H

#include <stdbool.h>

/**
 * @brief Bring up Mimir's GDDR: install the GDDR image, then initialize the memc device.
 *
 * The memc device is deferred (zephyr,deferred-init), so nothing brings GDDR up
 * until this runs.
 *
 * @param use_staged_params true to use the GDDR image (params and blobs) Keraunos
 *        staged at TT_GDDR_IMAGE_STAGE_ADDR, so call it only after Keraunos has
 *        signalled that it is in place. A staged length of 0 means Keraunos had none
 *        and the devicetree params are used. false to use the devicetree params
 *        without looking at the staging area.
 * @return 0 on success, -EINVAL if the staged image was rejected (memc is then
 *         left uninitialized), or the memc init error.
 */
int mimir_memc_bringup(bool use_staged_params);

#endif /* CHIP_INIT_M_H */
