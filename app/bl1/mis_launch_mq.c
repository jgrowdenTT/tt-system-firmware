/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#include "chip_init_m.h"
#include "mis_launch.h"
#include <tenstorrent/gr_smc.h>
#include <zephyr/drivers/misc/tt_bundle_loader.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/drivers/misc/tt_chiplet_remote_boot.h>
#include <zephyr/drivers/misc/tt_d2d.h>
#include <zephyr/drivers/misc/tt_grendel_filter.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>

LOG_MODULE_REGISTER(mis_launch_m, CONFIG_LOG_DEFAULT_LEVEL);

#ifdef CONFIG_SOC_TT_MIMIR_SMC
#define SOC_CHAR "M"
#endif
#ifdef CONFIG_SOC_TT_QUASAR_SMC
#define SOC_CHAR "Q"
#endif
/* A secondary Keraunos (e.g. QSR3.A2 k1) is booted by the primary like any other remote */
#ifdef CONFIG_SOC_TT_KERAUNOS_SMC
#define SOC_CHAR "K"
#endif
/* TODO: Better placement so we can re-place with one change instead of multiple. */
#define MIS_ENTRY_POINT (0xC0067000)

/* Keraunos signals on M's local mbox0, inbound channel 1: first to proceed, then for M-SMC-MIS */
#define MIS_MBOX_CHANNEL 1

/*
 * SMC inbound filter entries for Keraunos, which reaches this SMC only over D2D. The inbound
 * filter denies everything from reset. Entries 0-3 are the primary Keraunos' host windows.
 */
#define MBOX_FILTER_ENTRY 4
#define MIS_FILTER_ENTRY  5

#define MBOX0_NODE DT_NODELABEL(mbox0)
#define RAM0_NODE  DT_CHOSEN(zephyr_sram)

/* Keraunos copies MIS from its entry point up to, not into, this BL1's ram0 */
BUILD_ASSERT(MIS_ENTRY_POINT < DT_REG_ADDR(RAM0_NODE), "MIS must load below BL1");

/*
 * Lowest address Keraunos writes. A Mimir also gets its GDDR image, from TT_GDDR_IMAGE_STAGE_ADDR
 * (the D2D FW staging area, consumed by the time Keraunos sends it) up over where MIS loads.
 */
#if defined(CONFIG_SOC_TT_MIMIR_SMC)
#define K_WRITE_WINDOW_START TT_GDDR_IMAGE_STAGE_ADDR
BUILD_ASSERT(TT_GDDR_IMAGE_STAGE_ADDR <= MIS_ENTRY_POINT,
	     "the Keraunos write window runs from the GDDR image up through MIS");
#else
#define K_WRITE_WINDOW_START MIS_ENTRY_POINT
#endif

static void mis_mbox_rx_cb(const struct device *dev, mbox_channel_id_t channel_id, void *user_data,
			   struct mbox_msg *msg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel_id);
	ARG_UNUSED(msg);
	k_sem_give((struct k_sem *)user_data);
}

/*
 * This remote's ready-ping pair, from the schema in tt_chiplet_remote_boot.h. The instance
 * comes from the CHIP_ID straps: RESET_UNIT_CHIP_ID carries only the chiplet type, so it
 * cannot tell Mimirs (or Quasars) apart.
 */
static uint32_t ready_pair(void)
{
	struct gr_smc_chipid id = gr_smc_get_chipid();

#if defined(CONFIG_SOC_TT_QUASAR_SMC)
	return TT_CHIPLET_READY_PAIR_QUASAR(id.instance);
#elif defined(CONFIG_SOC_TT_KERAUNOS_SMC)
	return TT_CHIPLET_READY_PAIR_KERAUNOS(id.instance);
#else
	return TT_CHIPLET_READY_PAIR_MIMIR(id.instance);
#endif
}

#define D2D_DEV(node_id) DEVICE_DT_GET(node_id),

static const struct device *const d2d_devs[] = {
	DT_FOREACH_STATUS_OKAY(tenstorrent_grendel_d2d, D2D_DEV)};

/*
 * Every link toward Keraunos (upstream) trained in driver init. Downstream links are for the dies
 * further out and are not needed to reach Keraunos. Which tiles are upstream can depend on the
 * chiplet instance (upstream-instances), so it is asked of each tile rather than read from the
 * devicetree. A die with no upstream D2D tile has no way to reach Keraunos at all.
 */
static bool d2d_links_trained(void)
{
	size_t upstream = 0;

	for (size_t i = 0; i < ARRAY_SIZE(d2d_devs); i++) {
		const struct device *dev = d2d_devs[i];

		if (!device_is_ready(dev) || !tt_d2d_is_upstream(dev)) {
			continue;
		}
		upstream++;
		if (!tt_d2d_link_up(dev)) {
			LOG_ERR("%s: upstream link did not train", dev->name);
			return false;
		}
	}

	if (upstream == 0) {
		LOG_ERR("No upstream D2D tile is used on this die");
		return false;
	}
	return true;
}

/* Let Keraunos ring the go on mbox0 and copy MIS in */
static int open_keraunos_windows(void)
{
	/* mbox_send() reads STATUS before it writes */
	const struct tt_grendel_filter_flags mbox_flags = {
		.read = 1,
		.write = 1,
		.nonsecure = 1,
	};
	const struct tt_grendel_filter_flags mis_flags = {
		.write = 1,
		.nonsecure = 1,
	};
	int ret;

	ret = tt_grendel_filter_enable_smc_inbound(
		MBOX_FILTER_ENTRY, DT_REG_ADDR(MBOX0_NODE),
		DT_REG_ADDR(MBOX0_NODE) + DT_REG_SIZE(MBOX0_NODE) - 1, mbox_flags);
	if (ret != 0) {
		return ret;
	}

	return tt_grendel_filter_enable_smc_inbound(MIS_FILTER_ENTRY, K_WRITE_WINDOW_START,
						    DT_REG_ADDR(RAM0_NODE) - 1, mis_flags);
}

/*
 * Ping Keraunos on this chiplet's own outbound channel: that it is up in MIS boot (status 0), or
 * for a Mimir the second time, that its GDDR bring-up is over (GDDR done, with its result).
 */
static int ping_keraunos(uint32_t pair, int status)
{
	const struct device *k_mbox = DEVICE_DT_GET(DT_NODELABEL(k_mbox));
	uint64_t payload = (uint64_t)(int64_t)status;
	struct mbox_msg msg = {
		.data = &payload,
		.size = sizeof(payload),
	};

	return mbox_send(k_mbox, TT_CHIPLET_READY_OUT(pair), &msg);
}

void launch_mis(void)
{
	const struct device *mbox = DEVICE_DT_GET(DT_NODELABEL(mbox0));
	struct k_sem go_sem;
	uint32_t pair = ready_pair();
	int ret;

	if (!device_is_ready(mbox)) {
		LOG_ERR("mbox0 device not ready");
		return;
	}

	/*
	 * Listen for Keraunos' signals before pinging, so none can be missed. Up to
	 * two can be pending at once: GDDR params in place, then MIS go.
	 */
	k_sem_init(&go_sem, 0, 2);

	ret = mbox_register_callback(mbox, MIS_MBOX_CHANNEL, mis_mbox_rx_cb, &go_sem);
	if (ret != 0) {
		LOG_ERR("Failed to register mbox callback: %d", ret);
		return;
	}

	ret = mbox_set_enabled(mbox, MIS_MBOX_CHANNEL, true);
	if (ret != 0) {
		LOG_ERR("Failed to enable mbox channel %d: %d", MIS_MBOX_CHANNEL, ret);
		(void)mbox_set_enabled(mbox, MIS_MBOX_CHANNEL, false);
		return;
	}

	/*
	 * A) The ready ping reaches Keraunos over D2D. Each upstream tile loaded the staged D2D FW
	 * and waited for training during driver init.
	 */
	if (!d2d_links_trained()) {
		LOG_ERR("D2D links did not train; Keraunos is unreachable");
		return;
	}

	/* B) Open the inbound filter before Keraunos can answer the ping */
	ret = open_keraunos_windows();
	if (ret != 0) {
		LOG_ERR("Failed to open the SMC inbound filter for Keraunos: %d", ret);
		return;
	}

	/* C) Tell Keraunos we are in MIS boot and waiting for MIS FW */
	ret = ping_keraunos(pair, 0);
	if (ret != 0) {
		LOG_ERR("Failed to ping Keraunos ready on pair %u: %d", pair, ret);
		return;
	}
	LOG_INF(SOC_CHAR "-SMC waiting for MIS FW, pinged Keraunos on channel %u",
		TT_CHIPLET_READY_OUT(pair));

	/* D) Keraunos stages the GDDR image and signals every Mimir, even one without memc */
	if (IS_ENABLED(CONFIG_SOC_TT_MIMIR_SMC)) {
		LOG_INF("Waiting for Keraunos GDDR params on mbox channel %d", MIS_MBOX_CHANNEL);
		k_sem_take(&go_sem, K_FOREVER);

		int gddr = -ENODEV;

		if (IS_ENABLED(CONFIG_MEMC_TT_MIMIR)) {
			gddr = mimir_memc_bringup(true);
			if (gddr != 0) {
				/* Carry on: MIS still boots, just without GDDR */
				LOG_ERR("GDDR bring-up failed: %d", gddr);
			}
		}

		/* E) Done with the GDDR image: Keraunos may now copy MIS over them */
		ret = ping_keraunos(pair, gddr);
		if (ret != 0) {
			LOG_ERR("Failed to signal Keraunos GDDR done on pair %u: %d", pair, ret);
			return;
		}
		LOG_INF("Signalled Keraunos GDDR done (%d)", gddr);
	}

	/* Keraunos sends one go once it has copied MIS into place */
	LOG_INF("Waiting for Keraunos MIS go on mbox channel %d", MIS_MBOX_CHANNEL);
	k_sem_take(&go_sem, K_FOREVER);
	LOG_INF(SOC_CHAR "-SMC-MIS launch signalled");

	/* Jump to SMC-MIS. Does not return; SMC-MIS owns the core from here on. */
	gr_smc_jump_to(MIS_ENTRY_POINT);
}
