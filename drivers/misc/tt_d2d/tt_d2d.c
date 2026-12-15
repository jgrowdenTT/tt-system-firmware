/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(tt_d2d, CONFIG_TT_D2D_LOG_LEVEL);

#include <d2d_api_driver.h>
#include <d2d_api_fw_progress_codes.h>
#include <d2d_api_general_definitions.h>
#include <platform.h>

#ifdef CONFIG_SIVAL_SDK
#include "tt_grendel_shim.h"
#endif

#include <zephyr/drivers/misc/tt_bundle_loader.h>
#include <zephyr/drivers/misc/tt_d2d.h>

#ifdef CONFIG_TT_GR_SMC
#include <tenstorrent/gr_smc.h>
#endif

/*
 * Quasar's D2D tiles are not in the SMU's address map. The SMU reaches each one
 * over SMN, at the tile's physical (x, y) and its own tile-local addresses, which
 * use the same layout as a Mimir or Keraunos tile. Elsewhere a tile is MMIO at
 * its reg base.
 */
#ifdef CONFIG_SOC_TT_QUASAR_SMC
#define TT_D2D_SMN 1
#include <quasar_smn_api.h>
/* SMN_SLV_TILE_RESET is listed in the SMU view; an SMN address is its tile-local offset. */
#define TT_D2D_SMN_LOCAL_ADDR(addr) ((addr) & 0x0FFFFFFFULL)
#define TT_D2D_TILE_RESET_OFFSET                                                                   \
	TT_D2D_SMN_LOCAL_ADDR(SMN_SMN_SLV_BLOCK_SMN_SLV_TILE_RESET_REG_ADDR)
#else
#define TT_D2D_SMN 0
#endif

#define DT_DRV_COMPAT tenstorrent_grendel_d2d

#ifdef CONFIG_DMA
BUILD_ASSERT(CONFIG_TT_D2D_INIT_PRIO > CONFIG_DMA_INIT_PRIORITY,
	     "TT_D2D_INIT_PRIO must be higher than DMA_INIT_PRIORITY so the DMA "
	     "controller is ready when a tile checks for it");
#endif

/*
 * Offsets within a D2D tile's register map. The D2D_0_ / D2D_1_ names are the
 * Mimir ones; Keraunos and Quasar are aliased onto them in tt_grendel_shim.h.
 */
#define TT_D2D_OFFSET(addr) ((addr) - D2D_0_REG_MAP_BASE_ADDR)

#define TT_D2D_CPU_CTRL_OFFSET    TT_D2D_OFFSET(D2D_0_D2D_D2D_SS_ASYNC_CPU_CTRL_REG_ADDR)
#define TT_D2D_SRAM_OFFSET        TT_D2D_OFFSET(D2D_0_D2D_D2D_ROCKET_REG_MAP_BASE_ADDR)

BUILD_ASSERT(D2D_1_D2D_D2D_SS_ASYNC_CPU_CTRL_REG_ADDR - D2D_1_REG_MAP_BASE_ADDR ==
			     TT_D2D_CPU_CTRL_OFFSET &&
		     D2D_1_D2D_D2D_ROCKET_REG_MAP_BASE_ADDR - D2D_1_REG_MAP_BASE_ADDR ==
			     TT_D2D_SRAM_OFFSET,
	     "every D2D tile must share one register layout for base-relative offsets to hold");

#if !TT_D2D_SMN
/* Mimir and Keraunos stage their subsystem resets in a strap block inside the tile. */
#define TT_D2D_STRAP_RESET_OFFSET TT_D2D_OFFSET(D2D_0_STRAP_RESET_REG_ADDR)
BUILD_ASSERT(D2D_1_STRAP_RESET_REG_ADDR - D2D_1_REG_MAP_BASE_ADDR == TT_D2D_STRAP_RESET_OFFSET,
	     "every D2D tile must share one strap block offset");
#endif

/*
 * The firmware's side of the same window, from the drop's D2D API headers: the
 * addresses there are tile-relative and start at the SRAM, so the two views
 * have to agree on where that is before any of them can be used as offsets.
 */
BUILD_ASSERT(D2D_MEMORY_BASE == TT_D2D_SRAM_OFFSET,
	     "the D2D API memory map and the register map disagree on the SRAM window");

/*
 * The config space is an SRAM region for firmware to read once at statup.
 */
#define TT_D2D_CFG_OFFSET ((uint32_t)(HOST_CONFIGURATION_AVAILABLE_REG - D2D_MEMORY_BASE))
#define TT_D2D_CFG_PARM_OFFSET(parm)                                                               \
	((uint32_t)((HOST_CONFIGURATION_START - D2D_MEMORY_BASE) + ((parm) * sizeof(uint32_t))))

/*
 * The firmware reads the whole parameter table, up to and including
 * RECOVERY_MODE, so the window has to be big enough to hold all of it.
 */
#define TT_D2D_CFG_END TT_D2D_CFG_PARM_OFFSET(RECOVERY_MODE + 1)

/* Anything at or past the configuration block would be overwritten by it. */
#define TT_D2D_IMAGE_MAX TT_D2D_CFG_OFFSET

/*
 * The D2D firmware reports its stage in gTestProgressCodeRegister at SRAM
 * +0xFF60 (chippy a25a51c3e onwards); DMEM_PROGRESS_CODE_REG (+0xFFD0) is
 * now its message data port. Drops cut before that change lack the name.
 */
#ifndef TEST_PROGRESS_CODE_REG
#define TEST_PROGRESS_CODE_REG (D2D_MEMORY_BASE + 0x0000FF60)
#endif

#define TT_D2D_PROGRESS_CODE_OFFSET ((uint32_t)(TEST_PROGRESS_CODE_REG - D2D_MEMORY_BASE))

#define TT_D2D_SRAM_USED_END (TT_D2D_PROGRESS_CODE_OFFSET + sizeof(uint32_t))

BUILD_ASSERT(TT_D2D_SRAM_USED_END > TT_D2D_CFG_END,
	     "the progress code is assumed to be the highest SRAM word the driver touches");

#define TT_D2D_LINK_POLL_INTERVAL_US 100U

/*
 * Loopback-2 stays disabled, but its parameters are still filled in to match
 * the drop's default configuration table, so the block the firmware reads is
 * the reference one wherever devicetree does not override it. These two have
 * no named constant in the drop; everything else here does.
 */
#define TT_D2D_LPBK2_RX_SLICE    4U
#define TT_D2D_LPBK2_MEM_PATTERN 0xABCDU

/*
 * Reset default asserts all three of the CPU control resets,
 * D2D_SS_ASYNC_CPU_CTRL_REG_DEFAULT.
 *
 * Releasing uncore is what makes the Rocket's SRAM reachable from here, so it
 * has to come out before a load while the core stays in reset.
 *
 * debug_reset is left asserted throughout, the reference bring-up keeps it that
 * way and clearing it is not needed to run firmware.
 */
static inline uint32_t tt_d2d_cpu_ctrl(bool run_core)
{
	D2D_SS_ASYNC_CPU_CTRL_reg_u ctrl = {.f = {
						    .core_reset = run_core ? 0U : 1U,
						    .uncore_reset = 0U,
						    .debug_reset = 1U,
					    }};

	return ctrl.val;
}

/*
 * Written to the first SRAM word and read back before a load, to tell an
 * unreachable tile apart from a genuine load failure. Any value works; this
 * one is just recognisable in a bus trace.
 */
#define TT_D2D_PROBE_PATTERN 0xD2D0F00DU

/*
 * Block size for the DMA zero-fill. The engine has no fill mode, so zeroing is
 * a copy from a page of zeroes whose source address never advances; this is
 * both that page's size and the transfer block size.
 */
#define TT_D2D_ZERO_BLOCK 4096U

/*
 * Re-read once per block by the DMA, so one page covers a window of any size.
 * In .bss, which the kernel has already zeroed by the time any of this runs,
 * and 4 KB aligned to match the block size the engine is given.
 */
static uint64_t tt_d2d_zero_page[TT_D2D_ZERO_BLOCK / sizeof(uint64_t)] __aligned(TT_D2D_ZERO_BLOCK);

struct tt_d2d_config {
	uintptr_t base;   /* MMIO tiles */
	uint8_t smn_x;    /* SMN tiles: physical coordinates */
	uint8_t smn_y;
	const struct device *dma_dev; /* NULL when no dmas property: CPU stores */
	uint32_t dma_channel;
	uint32_t sram_size;
	uint32_t bits_per_channel;
	uint32_t refclk_period_ns;
	uint32_t apb_clk_period_ps;
	uint32_t pll_freq_ghz;
	uint32_t package_type_this_die;
	uint32_t package_type_other_die;
	bool bypass_phy;
	bool bypass_vreg;
	bool disable_sideband;
	bool load_staged_fw;
	bool upstream;
	const uint32_t *upstream_instances; /* NULL: upstream follows the upstream property */
	size_t num_upstream_instances;
	const uint32_t *instances; /* NULL: every instance uses this tile */
	size_t num_instances;
	uint8_t ss_cold_reset_bit; /* SS_COLD_RESET_N bit holding the tile in cold reset */
};

struct tt_d2d_data {
	bool used;    /* load-staged-fw: this instance has a die on the far side */
	bool upstream; /* load-staged-fw: on this instance, faces the next die toward Keraunos */
	bool started; /* load-staged-fw: this end was loaded and released */
	bool link_up; /* load-staged-fw: trained, or no die on the far side here */
};

/* 32-bit access to a tile-relative offset, over SMN or MMIO. */
static inline void tt_d2d_wr32(const struct tt_d2d_config *config, uint32_t off, uint32_t value)
{
#if TT_D2D_SMN
	smn_write32_unicast(config->smn_x, config->smn_y, off, value);
#else
	sys_write32(value, config->base + off);
#endif
}

static inline uint32_t tt_d2d_rd32(const struct tt_d2d_config *config, uint32_t off)
{
#if TT_D2D_SMN
	return smn_read32_blocking(config->smn_x, config->smn_y, off);
#else
	return sys_read32(config->base + off);
#endif
}

static inline void tt_d2d_cfg_write(const struct tt_d2d_config *config, tCONFIG_PARM parm,
				    uint32_t value)
{
	tt_d2d_wr32(config, TT_D2D_SRAM_OFFSET + TT_D2D_CFG_PARM_OFFSET(parm), value);
}

/*
 * SMC reset unit SS_COLD_RESET_N (tt_smc tt_reset_unit_master): one cold reset_n
 * per subsystem, all asserted at power-on, and left asserted by the boot ROM. A
 * tile does not answer, its strap block included, until its bit is set; on Quasar
 * the bit is the SMN that reaches the tile. Read-modify-write, as the Sival SDK's
 * smc_release_reset() does, since other subsystems share the register.
 */
#define TT_D2D_SS_COLD_RESET_N_ADDR 0xC0002040UL

static void tt_d2d_release_cold_reset(const struct tt_d2d_config *config)
{
	unsigned int key = irq_lock();

	sys_write32(sys_read32(TT_D2D_SS_COLD_RESET_N_ADDR) | BIT(config->ss_cold_reset_bit),
		    TT_D2D_SS_COLD_RESET_N_ADDR);
	irq_unlock(key);
}

#if TT_D2D_SMN
/*
 * A Quasar tile has no strap block: its SMN node's SMN_SLV_TILE_RESET drives
 * the D2D subsystem resets as one 8-bit d2d_reset_n field, released together
 * as the reference sequences do (smn_reset_sequences.py, smc_to_tensix_l1_fw_boot).
 * The other fields, the tile's NOC among them, are left as they are.
 */
int tt_d2d_reset_release(const struct device *dev)
{
	const struct tt_d2d_config *config = dev->config;
	SMN_SMN_SLV_BLOCK_SMN_SLV_TILE_RESET_reg_u reset;

	tt_d2d_release_cold_reset(config);
	reset.val = smn_read64_blocking(config->smn_x, config->smn_y, TT_D2D_TILE_RESET_OFFSET);
	reset.f.d2d_reset_n = 0xFF;
	smn_write64_unicast(config->smn_x, config->smn_y, TT_D2D_TILE_RESET_OFFSET, reset.val);

	LOG_DBG("%s: subsystem resets released (tile reset 0x%llx)", dev->name,
		(unsigned long long)reset.val);

	return 0;
}
#else
int tt_d2d_reset_release(const struct device *dev)
{
	const struct tt_d2d_config *config = dev->config;
	uintptr_t strap = config->base + TT_D2D_STRAP_RESET_OFFSET;
	TT_D2D_STRAP_RESET_reg_u reset = {.val = 0};

	tt_d2d_release_cold_reset(config);

	/*
	 * One reset per write, in the order the hardware requires, so each is
	 * added to the ones already deasserted rather than replacing them.
	 *
	 * 64-bit accesses: the strap block is only reachable that way, unlike
	 * the rest of the tile which is written 32 bits at a time.
	 */
	reset.f.d2d_noc_reset_n = 1;
	sys_write64(reset.val, strap);

	reset.f.d2d_i_apb_resetn = 1;
	sys_write64(reset.val, strap);

	reset.f.d2d_sys_rst_ni = 1;
	sys_write64(reset.val, strap);

	reset.f.d2d_ll_aresetn = 1;
	sys_write64(reset.val, strap);

	reset.f.d2d_i_axi4l_aresetn = 1;
	sys_write64(reset.val, strap);

	reset.f.d2d_qnp_aresetn = 1;
	sys_write64(reset.val, strap);

	reset.f.noc2axi_reset_n = 1;
	sys_write64(reset.val, strap);

	LOG_DBG("%s: subsystem resets released (straps 0x%02x)", dev->name, reset.val);

	return 0;
}
#endif

/*
 * One synchronous memory-to-memory transfer.
 *
 * The Zephyr DMA block fields do not map onto this engine's registers by name,
 * so the correspondence is worth stating: source_gather_interval and
 * dest_scatter_interval are the source and destination strides, and
 * source_gather_count is the repetition count. A stride of zero means the
 * address does not advance between repetitions, which is what turns a copy
 * into a fill.
 *
 * The Grendel DMA driver polls the transfer to completion inside dma_start(),
 * so there is nothing to wait for afterwards.
 */
static int tt_d2d_dma_run(const struct device *dev, uintptr_t src, uintptr_t dst, uint32_t len,
			  uint32_t src_stride, uint32_t dst_stride, uint32_t repetitions)
{
	const struct tt_d2d_config *config = dev->config;
	struct dma_block_config block = {
		.source_address = src,
		.dest_address = dst,
		.block_size = len,
		.source_gather_interval = src_stride,
		.dest_scatter_interval = dst_stride,
		.source_gather_count = repetitions,
		.source_gather_en = (src_stride == 0) ? 1 : 0,
		.dest_scatter_en = (dst_stride != 0) ? 1 : 0,
	};
	struct dma_config dma_cfg = {
		.channel_direction = MEMORY_TO_MEMORY,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.block_count = 1,
		.head_block = &block,
	};
	int ret;

	ret = dma_config(config->dma_dev, config->dma_channel, &dma_cfg);
	if (ret != 0) {
		LOG_ERR("%s: dma_config failed: %d", dev->name, ret);
		return ret;
	}

	ret = dma_start(config->dma_dev, config->dma_channel);
	if (ret != 0) {
		LOG_ERR("%s: dma_start failed: %d", dev->name, ret);
		return ret;
	}

	return 0;
}

static int tt_d2d_clear_sram(const struct device *dev)
{
	const struct tt_d2d_config *config = dev->config;

	/* The zero-fill works in whole pages, so a window that is not a
	 * multiple of one falls back rather than leaving a tail unwritten.
	 * The DMA engine only reaches MMIO tiles.
	 */
	if (!TT_D2D_SMN && config->dma_dev != NULL &&
	    (config->sram_size % TT_D2D_ZERO_BLOCK) == 0) {
		return tt_d2d_dma_run(dev, (uintptr_t)tt_d2d_zero_page,
				      config->base + TT_D2D_SRAM_OFFSET, TT_D2D_ZERO_BLOCK, 0,
				      TT_D2D_ZERO_BLOCK, config->sram_size / TT_D2D_ZERO_BLOCK);
	}

	for (uint32_t off = 0; off < config->sram_size; off += sizeof(uint32_t)) {
		tt_d2d_wr32(config, TT_D2D_SRAM_OFFSET + off, 0);
	}

	return 0;
}

static int tt_d2d_copy_image(const struct device *dev, const uint8_t *img, size_t img_size)
{
	const struct tt_d2d_config *config = dev->config;

	if (!TT_D2D_SMN && config->dma_dev != NULL) {
		return tt_d2d_dma_run(dev, (uintptr_t)img, config->base + TT_D2D_SRAM_OFFSET,
				      img_size, 0, 0, 1);
	}

	for (size_t off = 0; off < img_size; off += sizeof(uint32_t)) {
		tt_d2d_wr32(config, TT_D2D_SRAM_OFFSET + off, sys_get_le32(&img[off]));
	}

	return 0;
}

static void tt_d2d_write_config(const struct device *dev)
{
	const struct tt_d2d_config *config = dev->config;

	tt_d2d_cfg_write(config, BITS_PER_CHANNEL, config->bits_per_channel);
	tt_d2d_cfg_write(config, REFERENCE_CLOCK_PERIOD_NS, config->refclk_period_ns);
	tt_d2d_cfg_write(config, APB_CLOCK_PERIOD_IN_PS, config->apb_clk_period_ps);
	tt_d2d_cfg_write(config, PLL_FREQUENCY_IN_GHZ, config->pll_freq_ghz);
	tt_d2d_cfg_write(config, TX_WILD_CLOCK_0_FAST_1_SLOW, TX_WILD_CLOCK_FAST);
	tt_d2d_cfg_write(config, RX_WILD_CLOCK_0_FAST_1_SLOW, RX_WILD_CLOCK_SLOW);
	tt_d2d_cfg_write(config, BYPASS_VREG_0_FALSE_1_TRUE,
			 config->bypass_vreg ? VREG_INIT_BYPASS : VREG_INIT_EXEC);
	tt_d2d_cfg_write(config, PACKAGE_TYPE_THIS_DIE, config->package_type_this_die);
	tt_d2d_cfg_write(config, PACKAGE_TYPE_OTHER_DIE, config->package_type_other_die);
	tt_d2d_cfg_write(config, SLICE_COUNT_4_USED, SLICE_COUNT_6_STD_OR_8_ADV);
	tt_d2d_cfg_write(config, LPBK_2_ENABLE, INTERNAL_LPBK_DISABLED);
	tt_d2d_cfg_write(config, LPBK_2_PATTERN_TYPE, MEM_PATTERN);
	tt_d2d_cfg_write(config, LPBK_2_TX_SLICE, 0U);
	tt_d2d_cfg_write(config, LPBK_2_RX_SLICE, TT_D2D_LPBK2_RX_SLICE);
	tt_d2d_cfg_write(config, LPBK_2_MEM_PATTERN_INFO, TT_D2D_LPBK2_MEM_PATTERN);
	tt_d2d_cfg_write(config, LPBK_2_PRBS_PATTERN_SIZE, PRBS_31_BIT);
	tt_d2d_cfg_write(config, PHY_BYPASS,
			 config->bypass_phy ? PHY_BYPASS_ENABLED : PHY_BYPASS_DISABLED);
	tt_d2d_cfg_write(config, DISABLE_SIDEBAND, config->disable_sideband ? 1U : 0U);

	/*
	 * LL_TRAINING_COMPLETE is transient; with the diag loop on, the firmware
	 * parks at DIAG_CMD_WAITING_FOR_COMMAND, which tt_d2d_wait_link() can poll.
	 */
	tt_d2d_cfg_write(config, DIAG_COMMAND_LOOP_ENABLE, 1U);

	/*
	 * Magic last, and in its own register rather than the parameter table:
	 * it is what tells the firmware the rest of the block is populated, so
	 * writing it first would expose a half-filled config.
	 */
	tt_d2d_wr32(config, TT_D2D_SRAM_OFFSET + TT_D2D_CFG_OFFSET, CFG_AVAILABLE_SPECIAL_CODE);
}

int tt_d2d_load_fw(const struct device *dev, const uint8_t *img, size_t img_size)
{
	const struct tt_d2d_config *config = dev->config;
	D2D_SS_ASYNC_CPU_CTRL_reg_u ctrl;
	uint32_t probe;
	int ret;

	if (img == NULL || img_size == 0 || (img_size % sizeof(uint32_t)) != 0) {
		return -EINVAL;
	}

	if (img_size > TT_D2D_IMAGE_MAX) {
		LOG_ERR("%s: image of %zu bytes would overwrite the config block at 0x%x",
			dev->name, img_size, TT_D2D_CFG_OFFSET);
		return -ENOSPC;
	}

	/*
	 * Hold the Rocket in reset for the whole load; release its uncore,
	 * which is what maps its SRAM into this address space at all. Read the
	 * register back before using that mapping: the write is posted, and
	 * the reference bring-up likewise confirms the bit cleared rather than
	 * assuming it.
	 */
	tt_d2d_wr32(config, TT_D2D_CPU_CTRL_OFFSET, tt_d2d_cpu_ctrl(false));
	ctrl.val = tt_d2d_rd32(config, TT_D2D_CPU_CTRL_OFFSET);
	if (ctrl.f.uncore_reset != 0) {
		LOG_ERR("%s: uncore still in reset (cpu_ctrl 0x%08x); SRAM is not mapped",
			dev->name, ctrl.val);
		return -ENODEV;
	}

	/*
	 * One word before committing to the full image. Without this a tile
	 * that is not responding at all fails identically to a corrupted load,
	 * except 64 KB later and with a message that points at the image.
	 */
	tt_d2d_wr32(config, TT_D2D_SRAM_OFFSET, TT_D2D_PROBE_PATTERN);
	probe = tt_d2d_rd32(config, TT_D2D_SRAM_OFFSET);
	if (probe != TT_D2D_PROBE_PATTERN) {
		LOG_ERR("%s: SRAM not responding (wrote 0x%08x read 0x%08x); "
			"tile unreachable -- check cold reset and SMC firewalls",
			dev->name, TT_D2D_PROBE_PATTERN, probe);
		return -ENODEV;
	}

	/*
	 * Clear the whole window, not just the image: the firmware's .bss lives
	 * here and nothing else zeroes it, and it also drops any stale config
	 * block from a previous load.
	 */
	ret = tt_d2d_clear_sram(dev);
	if (ret != 0) {
		LOG_ERR("%s: clearing SRAM failed: %d", dev->name, ret);
		return ret;
	}

	ret = tt_d2d_copy_image(dev, img, img_size);
	if (ret != 0) {
		LOG_ERR("%s: copying the image failed: %d", dev->name, ret);
		return ret;
	}

	if (IS_ENABLED(CONFIG_TT_D2D_VERIFY_LOAD)) {
		for (size_t off = 0; off < img_size; off += sizeof(uint32_t)) {
			uint32_t want = sys_get_le32(&img[off]);
			uint32_t got = tt_d2d_rd32(config, TT_D2D_SRAM_OFFSET + off);

			if (got != want) {
				LOG_ERR("%s: image mismatch at +0x%zx: wrote 0x%08x read 0x%08x",
					dev->name, off, want, got);
				return -EIO;
			}
		}
	}

	tt_d2d_write_config(dev);

	LOG_DBG("%s: loaded %zu bytes, Rocket held in reset", dev->name, img_size);

	return 0;
}

int tt_d2d_start(const struct device *dev)
{
	const struct tt_d2d_config *config = dev->config;

	tt_d2d_wr32(config, TT_D2D_CPU_CTRL_OFFSET, tt_d2d_cpu_ctrl(true));

	LOG_DBG("%s: Rocket released", dev->name);

	return 0;
}

uint32_t tt_d2d_progress_code(const struct device *dev)
{
	const struct tt_d2d_config *config = dev->config;

	/* The firmware reports its stage in the low half of the word only. */
	return tt_d2d_rd32(config, TT_D2D_SRAM_OFFSET + TT_D2D_PROGRESS_CODE_OFFSET) & 0xFFFFU;
}

int tt_d2d_wait_link(const struct device *dev, k_timeout_t timeout)
{
	k_timepoint_t deadline = sys_timepoint_calc(timeout);
	uint32_t code;

	do {
		code = tt_d2d_progress_code(dev);

		if (code == LL_TRAINING_COMPLETE || code == DIAG_CMD_WAITING_FOR_COMMAND) {
			LOG_DBG("%s: link trained", dev->name);
			return 0;
		}

		if (code >= PLL_FAILED_TO_LOCK && code <= INTERSLICE_DESKEW_ERROR) {
			LOG_ERR("%s: firmware gave up training, progress code 0x%04x", dev->name,
				code);
			return -EIO;
		}

		k_busy_wait(TT_D2D_LINK_POLL_INTERVAL_US);
	} while (!sys_timepoint_expired(deadline));

	LOG_ERR("%s: link did not train, firmware progress code 0x%04x", dev->name, code);

	return -ETIMEDOUT;
}

/* Whether this chiplet instance has a die on the far side of the tile. */
/* Whether this chiplet instance (CHIP_ID straps) is in a devicetree instance list. */
static bool tt_d2d_instance_listed(const uint32_t *list, size_t len)
{
#ifdef CONFIG_TT_GR_SMC
	uint8_t instance = gr_smc_get_chipid().instance;

	for (size_t i = 0; i < len; i++) {
		if (list[i] == instance) {
			return true;
		}
	}
#else
	ARG_UNUSED(list);
	ARG_UNUSED(len);
#endif

	return false;
}

static bool tt_d2d_used_here(const struct tt_d2d_config *config)
{
	if (config->instances == NULL) {
		return true;
	}

	return tt_d2d_instance_listed(config->instances, config->num_instances);
}

/* upstream-instances, when given, says on which instances the tile is upstream. */
static bool tt_d2d_upstream_here(const struct tt_d2d_config *config)
{
	if (config->upstream_instances == NULL) {
		return config->upstream;
	}

	return tt_d2d_instance_listed(config->upstream_instances, config->num_upstream_instances);
}

/*
 * Remote-die end of a link (load-staged-fw): the primary die has already
 * OCCP-written the image, behind a little-endian length header, to
 * TT_D2D_OCCP_STAGE_ADDR and started its own end. Load it and release the
 * Rocket.
 */
static int tt_d2d_bring_up_staged(const struct device *dev)
{
	struct tt_d2d_data *data = dev->data;
	uint32_t img_size = sys_le32_to_cpu(sys_read32(TT_D2D_OCCP_STAGE_ADDR));
	int ret;

	LOG_INF("%s: loading staged D2D FW (%u bytes)", dev->name, img_size);

	ret = tt_d2d_reset_release(dev);
	if (ret != 0) {
		return ret;
	}

	ret = tt_d2d_load_fw(dev, (const uint8_t *)(TT_D2D_OCCP_STAGE_ADDR + TT_D2D_FW_HEADER_SIZE),
			     img_size);
	if (ret != 0) {
		LOG_ERR("%s: loading the staged D2D FW failed: %d", dev->name, ret);
		return ret;
	}

	ret = tt_d2d_start(dev);
	if (ret != 0) {
		return ret;
	}

	data->started = true;

	return 0;
}

bool tt_d2d_link_up(const struct device *dev)
{
	const struct tt_d2d_data *data = dev->data;

	return data->link_up;
}

bool tt_d2d_is_upstream(const struct device *dev)
{
	const struct tt_d2d_data *data = dev->data;

	return data->used && data->upstream;
}

static int tt_d2d_init(const struct device *dev)
{
	const struct tt_d2d_config *config = dev->config;

	/*
	 * Without load-staged-fw no hardware is touched here: reset release has
	 * to be ordered against the CCE clock switch, which this driver knows
	 * nothing about, so it is left to the caller.
	 */
	if (config->sram_size < TT_D2D_SRAM_USED_END) {
		LOG_ERR("%s: sram-size 0x%x is too small for the config block and progress code, "
			"which reach 0x%x",
			dev->name, config->sram_size, (uint32_t)TT_D2D_SRAM_USED_END);
		return -EINVAL;
	}

	if ((config->sram_size % sizeof(uint32_t)) != 0U) {
		LOG_ERR("%s: sram-size 0x%x is not a multiple of 4 bytes", dev->name,
			config->sram_size);
		return -EINVAL;
	}

	if (config->dma_dev != NULL && !device_is_ready(config->dma_dev)) {
		LOG_ERR("%s: DMA controller %s is not ready", dev->name, config->dma_dev->name);
		return -ENODEV;
	}

	if (config->load_staged_fw) {
		struct tt_d2d_data *data = dev->data;

		/* Brought up by tt_d2d_bring_up_staged_links(), once every tile has initialised */
		data->used = tt_d2d_used_here(config);
		data->upstream = tt_d2d_upstream_here(config);
		if (!data->used) {
			LOG_INF("%s: no die on the far side on this instance, not brought up",
				dev->name);
			data->link_up = true;
		}
	}

	return 0;
}

/*
 * dmas is optional, so the phandle can only be dereferenced when it is there.
 */
#define TT_D2D_DMA_DEV(inst)                                                                       \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, dmas),                                             \
		    (DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_IDX(inst, 0))), (NULL))

#define TT_D2D_DMA_CHANNEL(inst)                                                                   \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, dmas),                                             \
		    (DT_INST_DMAS_CELL_BY_IDX(inst, 0, channel)), (0))

#define TT_D2D_SMN_COORD(inst, idx)                                                                \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, smn_coord),                                        \
		    (DT_INST_PROP_BY_IDX(inst, smn_coord, idx)), (0))

#define TT_D2D_INSTANCES(inst)                                                                     \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, instances), (tt_d2d_instances_##inst), (NULL))

#define TT_D2D_UPSTREAM_INSTANCES(inst)                                                            \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, upstream_instances),                               \
		    (tt_d2d_upstream_instances_##inst), (NULL))

#define TT_D2D_INIT(inst)                                                                          \
	BUILD_ASSERT(IS_ENABLED(CONFIG_TT_GR_SMC) || !DT_INST_NODE_HAS_PROP(inst, instances),      \
		     "instances needs CONFIG_TT_GR_SMC to read the chiplet instance");             \
	BUILD_ASSERT(IS_ENABLED(CONFIG_TT_GR_SMC) ||                                               \
			     !DT_INST_NODE_HAS_PROP(inst, upstream_instances),                     \
		     "upstream-instances needs CONFIG_TT_GR_SMC to read the chiplet instance");    \
	BUILD_ASSERT(!(DT_INST_PROP(inst, upstream) &&                                             \
		       DT_INST_NODE_HAS_PROP(inst, upstream_instances)),                           \
		     "set either upstream or upstream-instances, not both");                       \
	BUILD_ASSERT(TT_D2D_SMN ? DT_INST_NODE_HAS_PROP(inst, smn_coord)                          \
				: DT_INST_REG_HAS_IDX(inst, 0),                                    \
		     "a Quasar D2D tile needs smn-coord, any other needs reg");                    \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, instances),                                         \
		   (static const uint32_t tt_d2d_instances_##inst[] =                              \
			    DT_INST_PROP(inst, instances);))                                       \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, upstream_instances),                                \
		   (static const uint32_t tt_d2d_upstream_instances_##inst[] =                     \
			    DT_INST_PROP(inst, upstream_instances);))                              \
	static struct tt_d2d_data tt_d2d_data_##inst;                                              \
	static const struct tt_d2d_config tt_d2d_config_##inst = {                                 \
		.base = COND_CODE_1(DT_INST_REG_HAS_IDX(inst, 0), (DT_INST_REG_ADDR(inst)), (0)),   \
		.smn_x = TT_D2D_SMN_COORD(inst, 0),                                                \
		.smn_y = TT_D2D_SMN_COORD(inst, 1),                                                \
		.dma_dev = TT_D2D_DMA_DEV(inst),                                                   \
		.dma_channel = TT_D2D_DMA_CHANNEL(inst),                                           \
		.sram_size = DT_INST_PROP(inst, sram_size),                                        \
		.ss_cold_reset_bit = DT_INST_PROP(inst, ss_cold_reset_bit),                        \
		.bits_per_channel = DT_INST_PROP(inst, bits_per_channel),                          \
		.refclk_period_ns = DT_INST_PROP(inst, refclk_period_ns),                          \
		.apb_clk_period_ps = DT_INST_PROP(inst, apb_clk_period_ps),                        \
		.pll_freq_ghz = DT_INST_PROP(inst, pll_freq_ghz),                                  \
		.package_type_this_die = DT_INST_PROP(inst, package_type_this_die),                \
		.package_type_other_die = DT_INST_PROP(inst, package_type_other_die),              \
		.bypass_phy = DT_INST_PROP(inst, bypass_phy),                                      \
		.bypass_vreg = DT_INST_PROP(inst, bypass_vreg),                                    \
		.disable_sideband = DT_INST_PROP(inst, disable_sideband),                          \
		.load_staged_fw = DT_INST_PROP(inst, load_staged_fw),                              \
		.upstream = DT_INST_PROP(inst, upstream),                                          \
		.upstream_instances = TT_D2D_UPSTREAM_INSTANCES(inst),                             \
		.num_upstream_instances = DT_INST_PROP_LEN_OR(inst, upstream_instances, 0),        \
		.instances = TT_D2D_INSTANCES(inst),                                               \
		.num_instances = DT_INST_PROP_LEN_OR(inst, instances, 0),                          \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, tt_d2d_init, NULL, &tt_d2d_data_##inst, &tt_d2d_config_##inst, \
			      POST_KERNEL, CONFIG_TT_D2D_INIT_PRIO, NULL);

DT_INST_FOREACH_STATUS_OKAY(TT_D2D_INIT)

#define TT_D2D_STAGED_DEV(inst)                                                                    \
	COND_CODE_1(DT_INST_PROP(inst, load_staged_fw), (DEVICE_DT_INST_GET(inst),), ())

BUILD_ASSERT(CONFIG_TT_D2D_LINK_WAIT_PRIO > CONFIG_TT_D2D_INIT_PRIO,
	     "TT_D2D_LINK_WAIT_PRIO must be higher than TT_D2D_INIT_PRIO");

static const struct device *const tt_d2d_staged[] = {
	DT_INST_FOREACH_STATUS_OKAY(TT_D2D_STAGED_DEV) NULL};

/*
 * Start every used load-staged-fw tile whose direction on this instance matches. For the
 * upstream phase, then wait for all of their links against one deadline:
 * starting them all before waiting keeps one tile from holding up another.
 * Downstream links are not waited for; the die on their far side waits for
 * them as its own upstream links, whenever Keraunos gets round to booting it.
 */
static int tt_d2d_staged_phase(bool upstream)
{
	int result = 0;

	for (size_t i = 0; tt_d2d_staged[i] != NULL; i++) {
		const struct device *dev = tt_d2d_staged[i];
		struct tt_d2d_data *data = dev->data;

		if (data->used && (data->upstream == upstream)) {
			int ret = tt_d2d_bring_up_staged(dev);

			if (ret != 0) {
				result = ret;
			}
		}
	}

	if (!upstream) {
		return result;
	}

	k_timepoint_t deadline = sys_timepoint_calc(K_MSEC(CONFIG_TT_D2D_LINK_TIMEOUT_MS));

	for (size_t i = 0; tt_d2d_staged[i] != NULL; i++) {
		const struct device *dev = tt_d2d_staged[i];
		struct tt_d2d_data *data = dev->data;

		if (!data->started || (data->upstream != upstream)) {
			continue;
		}

		int ret = tt_d2d_wait_link(dev, sys_timepoint_timeout(deadline));

		if (ret == 0) {
			data->link_up = true;
			LOG_INF("%s: link trained", dev->name);
		} else {
			result = ret;
		}
	}

	return result;
}

/*
 * Bring-up of a remote die's load-staged-fw tiles, once all of them have
 * initialised. Upstream tiles (toward Keraunos) train before any other tile
 * starts, so a downstream die's link can only train once this die's path to
 * Keraunos is up. A die whose upstream links have trained can therefore reach
 * Keraunos without asking any other die (MMK: m1.d2d1 <-> Keraunos trains
 * before m1.d2d0 starts, so m0's upstream link training means m0 -> m1 ->
 * Keraunos is up). The downstream tiles are then started and left to train
 * once the die beyond them boots, so this die is not held up waiting for it.
 * An upstream tile that does not train stays !tt_d2d_link_up().
 */
static int tt_d2d_bring_up_staged_links(void)
{
#if TT_D2D_SMN
	/*
	 * The SMN master comes out of reset in debug mode, where every read also
	 * queues a response descriptor that nothing here drains; once that queue
	 * fills, the master stops taking frames. Leave debug mode first, as the
	 * Sival SDK's quasar_smu_init() does.
	 */
	smn_disable_debug_mode();
#endif
	int ret = tt_d2d_staged_phase(true);

	if (ret != 0) {
		LOG_ERR("an upstream D2D link did not come up; other tiles left in reset");
		return ret;
	}

	return tt_d2d_staged_phase(false);
}

SYS_INIT(tt_d2d_bring_up_staged_links, POST_KERNEL, CONFIG_TT_D2D_LINK_WAIT_PRIO);
