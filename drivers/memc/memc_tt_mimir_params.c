/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Mimir GDDR bring-up params (fw_params_t) from the memc devicetree node, as one constant.
 *
 * Not linked into the firmware: the build extracts it from this file's object as
 * gddr_params.bin and packs it into gddr_image.bin, the image the host stages in BUN2 for
 * Keraunos to send to each Mimir, so it has the layout of the firmware that reads it. It must give the same values as the memc
 * driver's own devicetree fallback, memc_build_dt_config().
 */

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/memc/memc_tt_mimir.h>

#define DT_DRV_COMPAT tenstorrent_mimir_memc

/* Devicetree string enum -> GDDR library constant, e.g. "avery-sim" -> GDDR_VENDOR_AVERY_SIM */
#define MEMC_DT_ENUM(prefix, prop) UTIL_CAT(prefix, DT_INST_STRING_UPPER_TOKEN(0, prop))

#define MEMC_NUM_FSP ARRAY_SIZE(((gddr_fw_params_t *)0)->gddr_fsp)

BUILD_ASSERT(DT_INST_CHILD_NUM(0) >= 1 && DT_INST_CHILD_NUM(0) <= MEMC_NUM_FSP,
	     "memc node must have between 1 and the library's max FSP child nodes");

/* gddr_tile_mask = OR of BIT(tile-index) over this controller's status-okay mem-tiles */
#define MEMC_TILE_BIT(node_id, prop, idx)                                                          \
	(DT_NODE_HAS_STATUS(DT_PHANDLE_BY_IDX(node_id, prop, idx), okay)                           \
		 ? BIT(DT_PROP_BY_PHANDLE_IDX(node_id, prop, idx, tile_index))                     \
		 : 0)

/* Every FSP field not set from devicetree is left to the library default */
#define MEMC_FSP_INHERIT                                                                           \
	.gddr_ca_lvl_train = GDDR_OVERRIDE_INHERIT, .gddr_ca_vref_train = GDDR_OVERRIDE_INHERIT,   \
	.gddr_err_lvl_train = GDDR_OVERRIDE_INHERIT, .gddr_rd_lvl_mode = GDDR_LVL_MODE_INHERIT,    \
	.gddr_rd_coarse_vref_train = GDDR_OVERRIDE_INHERIT,                                        \
	.gddr_rd_fine_vref_train = GDDR_OVERRIDE_INHERIT,                                          \
	.gddr_rd_dfe_train = GDDR_OVERRIDE_INHERIT, .gddr_rd_ctle_train = GDDR_OVERRIDE_INHERIT,   \
	.gddr_wr_lvl_mode = GDDR_LVL_MODE_INHERIT, .gddr_wr_vref_train = GDDR_OVERRIDE_INHERIT,    \
	.gddr_wr_dfe_train = GDDR_OVERRIDE_INHERIT,                                                \
	.gddr_ovr_rl = (uint32_t)GDDR_OVERRIDE_INHERIT,                                            \
	.gddr_ovr_wl = (uint32_t)GDDR_OVERRIDE_INHERIT,                                            \
	.gddr_ovr_crcrl = (uint32_t)GDDR_OVERRIDE_INHERIT,                                         \
	.gddr_ovr_crcwl = (uint32_t)GDDR_OVERRIDE_INHERIT,                                         \
	.gddr_ovr_capar_err_latency = (uint32_t)GDDR_OVERRIDE_INHERIT,                             \
	.gddr_ovr_rck_mode = (uint32_t)GDDR_OVERRIDE_INHERIT,                                      \
	.gddr_ovr_rddata_en_ctrl_delta = (uint32_t)GDDR_OVERRIDE_INHERIT

/* One FSP child node; FSP order is the child order */
#define MEMC_FSP(node_id)                                                                          \
	[DT_NODE_CHILD_IDX(node_id)] = {                                                           \
		MEMC_FSP_INHERIT,                                                                  \
		.gddr_freq = DT_PROP(node_id, freq),                                               \
		.gddr_phy_train_en = DT_PROP(node_id, phy_train_en) ? GDDR_ENABLE : GDDR_DISABLE,  \
	},

/* The FSPs past the listed ones are not loaded (gddr_num_fsp_en), but are kept at INHERIT too */
#define MEMC_FSP_UNLISTED(i, _) [i] = {MEMC_FSP_INHERIT},

BUILD_ASSERT(MEMC_NUM_FSP == 3, "MEMC_FSP_UNLISTED below assumes 3 FSPs");

/* Unlisted entries first; the devicetree's entries then override them */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverride-init"
const fw_params_t memc_tt_mimir_dt_params = {
	.magic = FW_PARAMS_MAGIC,
	.version = FW_PARAMS_VERSION,
	.platform = FW_PARAMS_PLATFORM_MIMIR_SMC,
	.chiplet_id = 0,
	.exec_mode = MEMC_DT_ENUM(FW_PARAMS_EXEC_MODE_, exec_mode),
	.chiplet.mimir_smc = {
		.common = {
			.channel_capacity = MEMC_DT_ENUM(GDDR_CHANNEL_DENSITY_, channel_density),
		},
		.gddr = {
			.gddr_phy_type = MEMC_DT_ENUM(GDDR_PHY_TYPE_, phy_type),
			.gddr_vendor = MEMC_DT_ENUM(GDDR_VENDOR_, vendor),
			.gddr_ctrl_config_method =
				MEMC_DT_ENUM(GDDR_CTRL_CONFIG_METHOD_, ctrl_config_method),
			.gddr_num_fsp_en = DT_INST_CHILD_NUM(0),
			.gddr_fsp = {
				LISTIFY(3, MEMC_FSP_UNLISTED, ())
				DT_INST_FOREACH_CHILD(0, MEMC_FSP)
			},
			.gddr_ovr_crc_en = GDDR_OVERRIDE_INHERIT,
			.gddr_ovr_cabi_en = GDDR_OVERRIDE_INHERIT,
			.gddr_ovr_capar_en = GDDR_OVERRIDE_INHERIT,
			.gddr_ovr_bg_interleave = GDDR_OVERRIDE_INHERIT,
			.gddr_ovr_reorder_en = GDDR_OVERRIDE_INHERIT,
			.gddr_ovr_clamshell = GDDR_OVERRIDE_INHERIT,
			.gddr_ovr_phy_wrlat_ctrl_delta = (uint32_t)GDDR_OVERRIDE_INHERIT,
			.gddr_tile_mask =
				DT_INST_FOREACH_PROP_ELEM_SEP(0, mem_tiles, MEMC_TILE_BIT, (|)),
		},
	},
};
#pragma GCC diagnostic pop
