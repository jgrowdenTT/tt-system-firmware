/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/drivers/misc/tt_grendel_filter.h>

#ifdef CONFIG_LOG
#include <zephyr/logging/log.h>
#else
#define LOG_ERR(...)
#define LOG_INF(...)
#define LOG_DBG(...)
#define LOG_MODULE_REGISTER(...)
#endif

#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <err.h>
#include <firewall.h>
#include <spa_remap.h>

#ifndef CONFIG_TT_GRENDEL_FILTER_LOG_LEVEL
#define CONFIG_TT_GRENDEL_FILTER_LOG_LEVEL 0
#endif

LOG_MODULE_REGISTER(tt_grendel_filter, CONFIG_TT_GRENDEL_FILTER_LOG_LEVEL);

#define FILTER_ADDRESS_MASK FIREWALL_ADDR_MASK
#define FILTER_MAX_ENTRIES  16U

/* Peer-chiplet and host traffic reaches the SMC at its chiplet-local address, not at the
 * core-local alias, and that is what the inbound filter compares.
 */
static int smc_inbound_addr(uint64_t addr, uint64_t *filter_addr)
{
	uint64_t local_base;

	if (addr < SMC_CORE_LOCAL_ALIAS_BASE || addr > SMC_CORE_LOCAL_ALIAS_END) {
		LOG_ERR("Address 0x%llx is not an SMC core-local alias", (unsigned long long)addr);
		return -EINVAL;
	}

#if defined(PLATFORM_CHIP_MIMIR)
	/* Mimir's peripheral wrapper hands the SMC its chiplet-local address unchanged */
	local_base = MIMIR_SMC_LOCAL_BASE;
#elif defined(PLATFORM_CHIP_KER)
	local_base = KER_SMC_LOCAL_BASE;
#else
	/* Quasar's master fabric passes [GLOBAL_BASE, +SMC_ADDRESS_MAP_SIZE] to the SMC, and
	 * the SiVal address map has no fixed Quasar SMC base, so the window is wherever
	 * GLOBAL_BASE puts it.
	 */
	local_base = sys_read32(SMC_CPU_SMC_CPU_CTRL_GLOBAL_BASE_REG_ADDR);
#endif

	*filter_addr = (addr - SMC_CORE_LOCAL_ALIAS_BASE) + local_base;
	return 0;
}

#if defined(PLATFORM_CHIP_QUASAR)
/* SiVal's filter_arm() is Mimir/Keraunos only. Quasar's SMC filters are the same tt_smc block. */
static int quasar_smc_filter_write(uint32_t bank, uint32_t entry, uint64_t start, uint64_t end,
				   uint64_t config)
{
	uintptr_t base;

	if (bank == SMC_INBOUND) {
		base = SMC_CPU_SMC_INBOUND_FILTER_CTRL_0_REG_MAP_BASE_ADDR;
	} else if (bank == SMC_OUTBOUND) {
		base = SMC_CPU_SMC_OUTBOUND_FILTER_CTRL_0_REG_MAP_BASE_ADDR;
	} else {
		return -EINVAL;
	}
	base += entry * FIREWALL_FILTER_SIZE;

	/* Range first, then CONFIG, as SiVal filter_config() does */
	sys_write64(start, base + FIREWALL_START_ADDR_OFFSET);
	sys_write64(end, base + FIREWALL_END_ADDR_OFFSET);
	sys_write64(config, base + FIREWALL_FILTER_CONFIG_OFFSET);
	return 0;
}
#endif

int tt_grendel_filter_enable(uint32_t bank, uint32_t entry, uint32_t hsio_tile, uint64_t start,
			     uint64_t end, struct tt_grendel_filter_flags flags)
{
#if !defined(PLATFORM_CHIP_QUASAR)
	filter_fields_t fields = {0};
	grendel_err_t err;
#endif

	if (bank >= LAST_FILTER_TYPE || entry >= FILTER_MAX_ENTRIES || start > end ||
	    (start & ~FILTER_ADDRESS_MASK) != 0 || (end & ~FILTER_ADDRESS_MASK) != 0 ||
	    (flags.read == 0 && flags.write == 0)) {
		return -EINVAL;
	}

#if defined(PLATFORM_CHIP_QUASAR)
	QuasarSmu_FilterConfig_reg_u cfg = {0};

	cfg.f.read_en = flags.read;
	cfg.f.write_en = flags.write;
	cfg.f.addr_mode = 1;
	cfg.f.allow_ns = flags.nonsecure;
	cfg.f.allow_burst = flags.burst;

	ARG_UNUSED(hsio_tile);
	return quasar_smc_filter_write(bank, entry, start, end, cfg.val);
#else
	fields.read_en = flags.read;
	fields.write_en = flags.write;
	fields.addr_mode = 1;
	fields.allow_ns = flags.nonsecure;
	fields.allow_burst = flags.burst;

	err = filter_arm((filter_t)bank, entry, hsio_tile, start, end, fields);
	switch (err) {
	case GRENDEL_ERR_OK:
		return 0;
	case GRENDEL_ERR_FIREWALL_INVALID_PARAM:
		return -EINVAL;
	default:
		LOG_ERR("unmapped grendel err %d", (int)err);
		return -EIO;
	}
#endif
}

int tt_grendel_filter_disable(uint32_t bank, uint32_t entry, uint32_t hsio_tile)
{
#if !defined(PLATFORM_CHIP_QUASAR)
	grendel_err_t err;
#endif

	if (bank >= LAST_FILTER_TYPE || entry >= FILTER_MAX_ENTRIES) {
		return -EINVAL;
	}

#if defined(PLATFORM_CHIP_QUASAR)
	ARG_UNUSED(hsio_tile);
	return quasar_smc_filter_write(bank, entry, 0, 0, 0);
#else
	err = filter_disable((filter_t)bank, entry, hsio_tile);
	switch (err) {
	case GRENDEL_ERR_OK:
		return 0;
	case GRENDEL_ERR_FIREWALL_INVALID_PARAM:
		return -EINVAL;
	default:
		LOG_ERR("unmapped grendel err %d", (int)err);
		return -EIO;
	}
#endif
}

int tt_grendel_filter_enable_smc_inbound(uint32_t entry, uint64_t start, uint64_t end,
					 struct tt_grendel_filter_flags flags)
{
	uint64_t filter_start;
	uint64_t filter_end;
	int ret;

	ret = smc_inbound_addr(start, &filter_start);
	if (ret < 0) {
		return ret;
	}

	ret = smc_inbound_addr(end, &filter_end);
	if (ret < 0) {
		return ret;
	}

	ret = tt_grendel_filter_enable(SMC_INBOUND, entry, 0, filter_start, filter_end, flags);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("SMC inbound entry %u: [0x%llx, 0x%llx]", entry, (unsigned long long)filter_start,
		(unsigned long long)filter_end);
	return 0;
}
