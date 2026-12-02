/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>

#include <tenstorrent/uart_tt_virt.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/misc/tt_bundle_loader.h>
#include <zephyr/drivers/misc/tt_grendel_filter.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <firewall.h>
#include <platform.h>
#include <soc.h>
#include <spa_remap.h>

LOG_MODULE_DECLARE(tt_grendel_filter, CONFIG_TT_GRENDEL_FILTER_LOG_LEVEL);

#define SEP_SAFE_OFF_NODE  DT_NODELABEL(sep_safe_off)
#define SEP_SAFE_SIZE_NODE DT_NODELABEL(sep_safe_size)
#define RAM0_NODE          DT_CHOSEN(zephyr_sram)
#ifdef CONFIG_UART_TT_VIRT
#define VUART_NODE DT_CHOSEN(zephyr_console)
#endif

#define BUN2_FILTER_ENTRY     0
#define SEP_SAFE_FILTER_ENTRY 1
#define SCRATCH_FILTER_ENTRY  2
#define VUART_FILTER_ENTRY    3
#define MBOX_FILTER_ENTRY     4

#define MBOX0_NODE DT_NODELABEL(mbox0)

#define SMC_SCRATCH_COUNT 16
#define SMC_SCRATCH_END   (SCRATCH_REG_BASE + SMC_SCRATCH_COUNT * sizeof(uint64_t) - 1)

#ifdef CONFIG_UART_TT_VIRT
#define VUART_SIZE                                                                                 \
	ROUND_UP(sizeof(struct tt_vuart) + DT_PROP(VUART_NODE, tx_cap) +                           \
			 DT_PROP(VUART_NODE, rx_cap),                                              \
		 sizeof(uint32_t))

BUILD_ASSERT(DT_NODE_HAS_COMPAT(VUART_NODE, tenstorrent_vuart),
	     "zephyr,console must be a Tenstorrent VUART");
#endif

static const struct tt_grendel_filter_flags smc_filter_host_flags = {
	.read = 1,
	.write = 1,
	.nonsecure = 1,
	.burst = 1,
};

/* The remote SMCs' D2D accesses are single-beat AXI-Lite. mbox_send() reads STATUS before it
 * writes, so the window needs both.
 */
static const struct tt_grendel_filter_flags smc_filter_peer_flags = {
	.read = 1,
	.write = 1,
	.nonsecure = 1,
};

static int enable_window(uint32_t entry, uint64_t start, uint64_t end,
			 struct tt_grendel_filter_flags flags, const char *name)
{
	int ret = tt_grendel_filter_enable_smc_inbound(entry, start, end, flags);

	if (ret < 0) {
		LOG_ERR("Failed to enable %s filter: %d", name, ret);
		return ret;
	}

	LOG_INF("%s window [0x%" PRIx64 ", 0x%" PRIx64 "] (core-local)", name, start, end);
	return 0;
}

static int enable_host_window(uint32_t entry, uint64_t start, uint64_t end, const char *name)
{
	return enable_window(entry, start, end, smc_filter_host_flags, name);
}

static int tt_grendel_smc_filter_pre_pcie_init(void)
{
	uint32_t sep_off;
	uint32_t sep_size;
	int ret;

	ret = enable_host_window(SCRATCH_FILTER_ENTRY, SCRATCH_REG_BASE, SMC_SCRATCH_END,
				 "scratch");
	if (ret < 0) {
		return ret;
	}

	/* The remote chiplets' BL1s ping their ready over D2D into this mbox0 */
	ret = enable_window(MBOX_FILTER_ENTRY, DT_REG_ADDR(MBOX0_NODE),
			    DT_REG_ADDR(MBOX0_NODE) + DT_REG_SIZE(MBOX0_NODE) - 1,
			    smc_filter_peer_flags, "D2D mbox0");
	if (ret < 0) {
		return ret;
	}

#ifdef CONFIG_UART_TT_VIRT
	const struct device *vuart = DEVICE_DT_GET(VUART_NODE);
	uintptr_t vuart_start;

	if (!device_is_ready(vuart)) {
		LOG_ERR("VUART is not ready");
		return -ENODEV;
	}

	vuart_start = (uintptr_t)uart_tt_virt_get(vuart);
	ret = enable_host_window(VUART_FILTER_ENTRY, vuart_start, vuart_start + VUART_SIZE - 1,
				 "VUART");
	if (ret < 0) {
		return ret;
	}
#endif

	sep_off = sys_read32(DT_REG_ADDR(SEP_SAFE_OFF_NODE)) & GENMASK(13, 0);
	sep_size = sys_read32(DT_REG_ADDR(SEP_SAFE_SIZE_NODE));
	if (sep_size == 0 || sep_off > SMC_CPU_SPM_MEMORY_MEM_SIZE ||
	    sep_size > SMC_CPU_SPM_MEMORY_MEM_SIZE - sep_off) {
		LOG_ERR("Invalid SEP-safe SRAM range: offset 0x%x size 0x%x", sep_off, sep_size);
		return -EINVAL;
	}

	return enable_host_window(SEP_SAFE_FILTER_ENTRY, SMC_CPU_SPM_MEMORY_MEM_BASE_ADDR + sep_off,
				  SMC_CPU_SPM_MEMORY_MEM_BASE_ADDR + sep_off + sep_size - 1,
				  "SEP-safe SRAM");
}

static int tt_grendel_smc_filter_post_pcie_init(void)
{
	uint64_t bun2_end = DT_REG_ADDR_U64(RAM0_NODE) - 1;

	/* Images using the full ram0 region do not reserve BUN2 staging below themselves. */
	if (bun2_end < TT_BUN2_STAGING_AREA_ADDR) {
		return 0;
	}

	/* Staging runs from the BUN2 base up to (not into) BL0P5's ram0 reservation. */
	return enable_host_window(BUN2_FILTER_ENTRY, TT_BUN2_STAGING_AREA_ADDR, bun2_end,
				  "BUN2 staging");
}

SYS_INIT(tt_grendel_smc_filter_pre_pcie_init, POST_KERNEL, 10);

SYS_INIT(tt_grendel_smc_filter_post_pcie_init, POST_KERNEL, 30);
