/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 *
 * Mimir BL1 chip-wide init: release the SMN/ITN fabric from reset. Runs before
 * any driver that touches SoC space (e.g. the memc GDDR bring-up). The SMC
 * outbound filter, GDDR/CCE tile resets and firewalls are left to the memc
 * driver.
 *
 * Also the GDDR bring-up itself, mimir_memc_bringup(). The memc device is
 * deferred, so that runs later, from main(), once the params are known.
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/memc/memc_tt_mimir.h>
#include <zephyr/drivers/misc/tt_bundle_loader.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>

#include <basic_init.h>

#include "bl1_phase.h"
#include "chip_init_m.h"

LOG_MODULE_REGISTER(chip_init_m, CONFIG_LOG_DEFAULT_LEVEL);

#define RESET_UNIT_SS_RESET_COMPLETE_ADDR 0xC0002060u

/* On-chip fabric shared by every SoC-space consumer (memc, D2D, ...) */
#define FABRIC_RESET_N_MASK ((uint32_t)(MIMIR_RST_SMN | MIMIR_RST_ITN))

/*
 * Bounded poll budget for reset-release completion; on non-convergence fall
 * back to a fixed NOP settle so bring-up still paces (matches the reference SMC
 * bring-up).
 */
#define RESET_COMPLETE_POLL_MAX 500u
#define RESET_SETTLE_SPIN_ITERS 0x40u

/* Wait until the SMC reset unit reports the released domains as complete */
static void wait_reset_release_complete(uint32_t mask)
{
	for (uint32_t i = 0; i < RESET_COMPLETE_POLL_MAX; i++) {
		if ((sys_read32(RESET_UNIT_SS_RESET_COMPLETE_ADDR) & mask) == mask) {
			return;
		}
	}

	LOG_WRN("reset-complete did not converge (mask=0x%08x status=0x%08x); "
		"using fixed settle",
		mask, sys_read32(RESET_UNIT_SS_RESET_COMPLETE_ADDR));

	for (volatile uint32_t i = 0; i < RESET_SETTLE_SPIN_ITERS; i++) {
		__asm__ volatile("nop");
	}
}

static int mimir_chip_init(void)
{
	BL1_PHASE(0x01); /* chip init entered */

	/* Release cold+warm reset for the SMN/ITN fabric. */
	smc_release_reset(FABRIC_RESET_N_MASK);
	wait_reset_release_complete(FABRIC_RESET_N_MASK);

	LOG_INF("Mimir chip init: SMN/ITN reset released");
	BL1_PHASE(0x02); /* SMN/ITN reset released */

	return 0;
}

SYS_INIT(mimir_chip_init, POST_KERNEL, 0);

/* Install the GDDR params Keraunos staged in local RAM, if it sent any */
static int install_staged_params(const struct device *memc)
{
	uint32_t len = sys_le32_to_cpu(sys_read32(TT_GDDR_PARAMS_STAGE_ADDR));

	/*
	 * TODO: the params belong in BUN2, so their absence should become an error
	 * once the bundle tooling ships them. Until then no bundle has them.
	 */
	if (len == 0) {
		LOG_INF("No GDDR params from Keraunos, using the devicetree params");
		return 0;
	}

	if (len != sizeof(fw_params_t)) {
		LOG_ERR("Staged GDDR params are %u bytes, expected %zu", len, sizeof(fw_params_t));
		return -EINVAL;
	}

	return memc_tt_mimir_set_params(
		memc, (const fw_params_t *)(TT_GDDR_PARAMS_STAGE_ADDR + TT_GDDR_PARAMS_HEADER_SIZE));
}

int mimir_memc_bringup(bool use_staged_params)
{
	const struct device *memc = DEVICE_DT_GET(DT_NODELABEL(memc));
	int ret = 0;

	BL1_PHASE(0x03); /* about to start memc init */

	if (use_staged_params) {
		ret = install_staged_params(memc);
	}

	/* Rejected params: leave GDDR down rather than bring it up misconfigured */
	if (ret == 0) {
		ret = device_init(memc);
	}

	if (ret != 0 || !device_is_ready(memc)) {
		LOG_ERR("memc init failed: %d", ret);
		BL1_PHASE(BL1_PHASE_FAILED | 0x04); /* memc init failed */
		return (ret != 0) ? ret : -EIO;
	}

	BL1_PHASE(0x04); /* memc init returned */

	return 0;
}
