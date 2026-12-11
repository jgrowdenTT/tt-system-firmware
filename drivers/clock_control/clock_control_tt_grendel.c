/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT tenstorrent_grendel_clock_control

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <platform.h>
#ifdef CONFIG_SIVAL_SDK
#include "tt_grendel_shim.h"
#endif

LOG_MODULE_REGISTER(clock_control_tt_grendel, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

/* The CGM registers are 16 bits wide. */
#define CGM_REG(reg)        (cfg->base + SMC_CPU_SMC_WRAP_PLL_CNTL_CGM_0_##reg##_REG_OFFSET)
#define CGM_READ(reg)       sys_read16(CGM_REG(reg))
#define CGM_WRITE(reg, val) sys_write16((val), CGM_REG(reg))

#define CGM_REG_U(reg) SMC_CPU_SMC_WRAP_PLL_CNTL_CGM_0_##reg##_reg_u

#define POSTDIV_CONFIG_BYPASS_THEN_SWITCH 0x0
#define POSTDIV_CONFIG_ALWAYS_POSTDIV     0x1
#define POSTDIV_CONFIG_FORCE_BYPASS       0x2
#define POSTDIV_CONFIG_FORCE_GATE         0x3

#define FCW_INT_MIN   16
#define FCW_INT_MAX   255
#define FCW_FRAC_BITS 14

#define POSTDIV_MIN 1
#define POSTDIV_MAX 4

/* DCO range: output = refclk * fcw / 2^postdiv, with refclk * fcw kept inside it. */
#define VCO_MIN_HZ 3200000000ULL
#define VCO_MAX_HZ 6400000000ULL

#define CGM_NUM_OUTPUTS 4
#define CGM_STRIDE      0x100

/*
 * Each CGM output reaches its consumer through two muxes in the PLL cntl block whose selects
 * reset to 0 (refclk). Bit (cgm * 4 + output) of each select picks the CGM output. To keep the
 * output glitch-free, the AG mux is the last to move onto the CGM and the first to leave it.
 */
#if defined(PLATFORM_QUASAR_SMC)
#define MUX_SEL_ADDR SMC_CPU_SMC_WRAP_PLL_CNTL_SMC_PLL_CNTL_AG_MUX_SELECT_REG_ADDR
typedef SMC_CPU_SMC_WRAP_PLL_CNTL_SMC_PLL_CNTL_AG_MUX_SELECT_reg_u mux_sel_reg_u;
#else
#define REFCLK_MUX_SEL_ADDR                                                                        \
	SMC_CPU_SMC_WRAP_PLL_CNTL_SMC_PERIPH_PLL_CNTL_CGM_REFCLK_MUX_SELECT_REG_ADDR
#define AG_MUX_SEL_ADDR SMC_CPU_SMC_WRAP_PLL_CNTL_SMC_PERIPH_PLL_CNTL_CGM_AG_MUX_SELECT_REG_ADDR
typedef SMC_CPU_SMC_WRAP_PLL_CNTL_SMC_PERIPH_PLL_CNTL_CGM_REFCLK_MUX_SELECT_reg_u
	refclk_mux_sel_reg_u;
typedef SMC_CPU_SMC_WRAP_PLL_CNTL_SMC_PERIPH_PLL_CNTL_CGM_AG_MUX_SELECT_reg_u ag_mux_sel_reg_u;
#endif

struct clock_control_tt_grendel_config {
	uintptr_t base;
	uint32_t ref_clk;
	uint32_t init_rate;
	uint8_t index;
};

struct clock_control_tt_grendel_data {
	struct k_spinlock lock;
};

static inline uint32_t mux_bit(const struct clock_control_tt_grendel_config *cfg, uint8_t output)
{
	return BIT(cfg->index * CGM_NUM_OUTPUTS + output);
}

static bool mux_is_cgm(const struct clock_control_tt_grendel_config *cfg, uint8_t output)
{
	uint32_t bit = mux_bit(cfg, output);
#if defined(PLATFORM_QUASAR_SMC)
	mux_sel_reg_u sel = {.val = sys_read32(MUX_SEL_ADDR)};

	return (sel.f.cgm_ag_mux_sel & bit) != 0;
#else
	ag_mux_sel_reg_u ag = {.val = sys_read32(AG_MUX_SEL_ADDR)};

	return (ag.f.cgm_ag_mux_sel & bit) != 0;
#endif
}

static void mux_select(const struct clock_control_tt_grendel_config *cfg, uint8_t output, bool cgm)
{
	uint32_t bit = mux_bit(cfg, output);
#if defined(PLATFORM_QUASAR_SMC)
	mux_sel_reg_u sel = {.val = sys_read32(MUX_SEL_ADDR)};

	if (cgm) {
		sel.f.cgm_clkmux_sel |= bit;
		sys_write32(sel.val, MUX_SEL_ADDR);
		sel.f.cgm_ag_mux_sel |= bit;
		sys_write32(sel.val, MUX_SEL_ADDR);
	} else {
		sel.f.cgm_ag_mux_sel &= ~bit;
		sys_write32(sel.val, MUX_SEL_ADDR);
		sel.f.cgm_clkmux_sel &= ~bit;
		sys_write32(sel.val, MUX_SEL_ADDR);
	}
#else
	refclk_mux_sel_reg_u refclk = {.val = sys_read32(REFCLK_MUX_SEL_ADDR)};
	ag_mux_sel_reg_u ag = {.val = sys_read32(AG_MUX_SEL_ADDR)};

	if (cgm) {
		refclk.f.refclk_cgm_clkmux_sel |= bit;
		sys_write32(refclk.val, REFCLK_MUX_SEL_ADDR);
		ag.f.cgm_ag_mux_sel |= bit;
		sys_write32(ag.val, AG_MUX_SEL_ADDR);
	} else {
		ag.f.cgm_ag_mux_sel &= ~bit;
		sys_write32(ag.val, AG_MUX_SEL_ADDR);
		refclk.f.refclk_cgm_clkmux_sel &= ~bit;
		sys_write32(refclk.val, REFCLK_MUX_SEL_ADDR);
	}
#endif
}

static inline void cgm_strobe_reg_update(const struct clock_control_tt_grendel_config *cfg)
{
	CGM_REG_U(REG_UPDATE) upd = {.val = 0};

	upd.f.reg_update = 1;
	CGM_WRITE(REG_UPDATE, upd.val);
}

/* Polls with k_busy_wait() so that it also works at PRE_KERNEL_1, before the system timer. */
static int cgm_wait_for_lock(const struct clock_control_tt_grendel_config *cfg)
{
	for (uint32_t us = 0; us < CONFIG_CLOCK_CONTROL_TT_GRENDEL_LOCK_TIMEOUT * 1000U; us++) {
		CGM_REG_U(CGM_STATUS) status = {.val = CGM_READ(CGM_STATUS)};

		if (status.f.lock_detect) {
			return 0;
		}
		k_busy_wait(1);
	}

	return -ETIMEDOUT;
}

static uint8_t cgm_get_postdiv(const struct clock_control_tt_grendel_config *cfg, uint8_t output)
{
	CGM_REG_U(POSTDIV_ARRAY_0) reg = {.val = CGM_READ(POSTDIV_ARRAY_0)};

	switch (output) {
	case 0:
		return reg.f.postdiv0;
	case 1:
		return reg.f.postdiv1;
	case 2:
		return reg.f.postdiv2;
	default:
		return reg.f.postdiv3;
	}
}

static void cgm_set_postdiv(const struct clock_control_tt_grendel_config *cfg, uint8_t output,
			    uint8_t postdiv)
{
	CGM_REG_U(POSTDIV_ARRAY_0) reg = {.val = CGM_READ(POSTDIV_ARRAY_0)};

	switch (output) {
	case 0:
		reg.f.postdiv0 = postdiv;
		break;
	case 1:
		reg.f.postdiv1 = postdiv;
		break;
	case 2:
		reg.f.postdiv2 = postdiv;
		break;
	default:
		reg.f.postdiv3 = postdiv;
		break;
	}

	CGM_WRITE(POSTDIV_ARRAY_0, reg.val);
}

static void cgm_set_postdiv_config(const struct clock_control_tt_grendel_config *cfg,
				   uint8_t output, uint8_t config_val)
{
	CGM_REG_U(POSTDIV_CONFIG) reg = {.val = CGM_READ(POSTDIV_CONFIG)};

	switch (output) {
	case 0:
		reg.f.postdiv0_config = config_val;
		break;
	case 1:
		reg.f.postdiv1_config = config_val;
		break;
	case 2:
		reg.f.postdiv2_config = config_val;
		break;
	default:
		reg.f.postdiv3_config = config_val;
		break;
	}

	CGM_WRITE(POSTDIV_CONFIG, reg.val);
}

static uint8_t cgm_get_postdiv_config(const struct clock_control_tt_grendel_config *cfg,
				      uint8_t output)
{
	CGM_REG_U(POSTDIV_CONFIG) reg = {.val = CGM_READ(POSTDIV_CONFIG)};

	switch (output) {
	case 0:
		return reg.f.postdiv0_config;
	case 1:
		return reg.f.postdiv1_config;
	case 2:
		return reg.f.postdiv2_config;
	default:
		return reg.f.postdiv3_config;
	}
}

static int clock_control_tt_grendel_on(const struct device *dev, clock_control_subsys_t sys)
{
	const struct clock_control_tt_grendel_config *cfg = dev->config;
	struct clock_control_tt_grendel_data *data = dev->data;
	uint8_t output = (uint8_t)(uintptr_t)sys;
	k_spinlock_key_t key;
	SMC_CPU_SMC_WRAP_PLL_CNTL_CGM_0_ENABLES_reg_u enables;
	int ret;

	if (output >= CGM_NUM_OUTPUTS) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	enables.val = CGM_READ(ENABLES);
	if (!enables.f.cgm_enable) {
		enables.f.cgm_enable = 1;
		enables.f.freq_acq_enable = 1;
		enables.f.dropout_enable = 1;
		CGM_WRITE(ENABLES, enables.val);
	}

	cgm_set_postdiv_config(cfg, output, POSTDIV_CONFIG_BYPASS_THEN_SWITCH);

	cgm_strobe_reg_update(cfg);

	ret = cgm_wait_for_lock(cfg);
	if (ret == 0) {
		mux_select(cfg, output, true);
	}

	k_spin_unlock(&data->lock, key);
	return ret;
}

static int clock_control_tt_grendel_off(const struct device *dev, clock_control_subsys_t sys)
{
	const struct clock_control_tt_grendel_config *cfg = dev->config;
	struct clock_control_tt_grendel_data *data = dev->data;
	uint8_t output = (uint8_t)(uintptr_t)sys;
	k_spinlock_key_t key;

	if (output >= CGM_NUM_OUTPUTS) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	/* Hand the consumer back to refclk before gating the output it runs from. */
	mux_select(cfg, output, false);
	cgm_set_postdiv_config(cfg, output, POSTDIV_CONFIG_FORCE_GATE);
	cgm_strobe_reg_update(cfg);

	k_spin_unlock(&data->lock, key);
	return 0;
}

static int clock_control_tt_grendel_set_rate(const struct device *dev, clock_control_subsys_t sys,
					     clock_control_subsys_rate_t rate)
{
	const struct clock_control_tt_grendel_config *cfg = dev->config;
	struct clock_control_tt_grendel_data *data = dev->data;
	uint8_t output = (uint8_t)(uintptr_t)sys;
	uint32_t tgt_rate = (uint32_t)(uintptr_t)rate;
	k_spinlock_key_t key;
	uint8_t postdiv;
	uint8_t fcw_int = 0;
	uint16_t fcw_frac = 0;
	SMC_CPU_SMC_WRAP_PLL_CNTL_CGM_0_ENABLES_reg_u enables;
	bool found = false;
	bool on_cgm;
	int ret;

	if (output >= CGM_NUM_OUTPUTS) {
		return -EINVAL;
	}

	if (tgt_rate == 0 || cfg->ref_clk == 0) {
		return -EINVAL;
	}

	/* Prefer the largest postdiv, i.e. the highest DCO frequency that is in range. */
	for (postdiv = POSTDIV_MAX; postdiv >= POSTDIV_MIN; postdiv--) {
		uint64_t fcw_fixed =
			((uint64_t)tgt_rate << (postdiv + FCW_FRAC_BITS)) / cfg->ref_clk;
		uint64_t vco = ((uint64_t)cfg->ref_clk * fcw_fixed) >> FCW_FRAC_BITS;

		fcw_int = (uint8_t)MIN(fcw_fixed >> FCW_FRAC_BITS, UINT8_MAX);
		fcw_frac = (uint16_t)(fcw_fixed & GENMASK(FCW_FRAC_BITS - 1, 0));

		if ((fcw_fixed >> FCW_FRAC_BITS) >= FCW_INT_MIN &&
		    (fcw_fixed >> FCW_FRAC_BITS) <= FCW_INT_MAX && vco >= VCO_MIN_HZ &&
		    vco <= VCO_MAX_HZ) {
			found = true;
			break;
		}
	}

	if (!found) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	/* The consumer must not run from the CGM while it relocks. */
	on_cgm = mux_is_cgm(cfg, output);
	if (on_cgm) {
		mux_select(cfg, output, false);
	}

	enables.val = CGM_READ(ENABLES);
	enables.f.freq_acq_enable = 0;
	CGM_WRITE(ENABLES, enables.val);

	CGM_WRITE(FCW_INT, fcw_int);
	CGM_WRITE(FCW_FRAC, fcw_frac);
	cgm_set_postdiv(cfg, output, postdiv);

	/* As the ROM does: enable the CGM with frequency acquisition, or it never locks. */
	enables.f.cgm_enable = 1;
	enables.f.freq_acq_enable = 1;
	CGM_WRITE(ENABLES, enables.val);

	cgm_strobe_reg_update(cfg);

	ret = cgm_wait_for_lock(cfg);
	if (ret == 0 && on_cgm) {
		mux_select(cfg, output, true);
	}

	k_spin_unlock(&data->lock, key);
	return ret;
}

static int clock_control_tt_grendel_get_rate(const struct device *dev, clock_control_subsys_t sys,
					     uint32_t *rate)
{
	const struct clock_control_tt_grendel_config *cfg = dev->config;
	struct clock_control_tt_grendel_data *data = dev->data;
	uint8_t output = (uint8_t)(uintptr_t)sys;
	k_spinlock_key_t key;
	uint8_t postdiv_config;
	int ret = 0;

	if (output >= CGM_NUM_OUTPUTS) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	postdiv_config = cgm_get_postdiv_config(cfg, output);

	if (!mux_is_cgm(cfg, output)) {
		/* The consumer still runs from refclk, whatever the CGM is doing. */
		*rate = cfg->ref_clk;
	} else if (postdiv_config == POSTDIV_CONFIG_FORCE_GATE) {
		ret = -EAGAIN;
	} else if (postdiv_config == POSTDIV_CONFIG_FORCE_BYPASS) {
		*rate = cfg->ref_clk;
	} else {
		CGM_REG_U(FCW_INT) fcw_int = {.val = CGM_READ(FCW_INT)};
		CGM_REG_U(FCW_FRAC) fcw_frac = {.val = CGM_READ(FCW_FRAC)};
		uint64_t fcw = ((uint64_t)fcw_int.f.fcw_int << FCW_FRAC_BITS) | fcw_frac.f.fcw_frac;

		*rate = (uint32_t)(((uint64_t)cfg->ref_clk * fcw) >>
				   (FCW_FRAC_BITS + cgm_get_postdiv(cfg, output)));
	}

	k_spin_unlock(&data->lock, key);
	return ret;
}

/*
 * With clock-frequency set, bring output 0 to that rate and move its consumer onto it before the
 * system timer starts: on the SMC CGM, mtime counts SMC clocks. An earlier boot stage may already
 * have done so, in which case the clock is left untouched.
 */
static int clock_control_tt_grendel_init(const struct device *dev)
{
	const struct clock_control_tt_grendel_config *cfg = dev->config;
	clock_control_subsys_t out0 = (clock_control_subsys_t)0;
	uint32_t rate;
	int ret;

	if (cfg->init_rate == 0) {
		return 0;
	}

	if (clock_control_tt_grendel_get_rate(dev, out0, &rate) == 0 && rate == cfg->init_rate &&
	    mux_is_cgm(cfg, 0)) {
		return 0;
	}

	ret = clock_control_tt_grendel_set_rate(
		dev, out0, (clock_control_subsys_rate_t)(uintptr_t)cfg->init_rate);
	if (ret == 0) {
		ret = clock_control_tt_grendel_on(dev, out0);
	}
	if (ret != 0) {
		LOG_ERR("CGM%u: cannot bring output 0 to %u Hz (%d)", cfg->index, cfg->init_rate,
			ret);
	}

	return ret;
}

static DEVICE_API(clock_control, clock_control_tt_grendel_api) = {
	.on = clock_control_tt_grendel_on,
	.off = clock_control_tt_grendel_off,
	.get_rate = clock_control_tt_grendel_get_rate,
	.set_rate = clock_control_tt_grendel_set_rate,
};

#define CGM_INDEX(_inst)                                                                           \
	((DT_INST_REG_ADDR(_inst) - SMC_CPU_SMC_WRAP_PLL_CNTL_CGM_0_REG_MAP_BASE_ADDR) / CGM_STRIDE)

#define CLOCK_CONTROL_TT_GRENDEL_INIT(_inst)                                                       \
	BUILD_ASSERT(DT_INST_REG_ADDR(_inst) >=                                                    \
				     SMC_CPU_SMC_WRAP_PLL_CNTL_CGM_0_REG_MAP_BASE_ADDR &&          \
			     (DT_INST_REG_ADDR(_inst) -                                            \
			      SMC_CPU_SMC_WRAP_PLL_CNTL_CGM_0_REG_MAP_BASE_ADDR) %                 \
					     CGM_STRIDE ==                                         \
				     0 &&                                                          \
			     CGM_INDEX(_inst) * CGM_NUM_OUTPUTS < 32,                              \
		     "CGM node must sit on a CGM register block");                                 \
                                                                                                   \
	static struct clock_control_tt_grendel_data clock_control_tt_grendel_data_##_inst;         \
                                                                                                   \
	static const struct clock_control_tt_grendel_config                                        \
		clock_control_tt_grendel_config_##_inst = {                                        \
			.base = DT_INST_REG_ADDR(_inst),                                           \
			.ref_clk = DT_PROP(DT_INST_CLOCKS_CTLR(_inst), clock_frequency),           \
			.init_rate = DT_INST_PROP_OR(_inst, clock_frequency, 0),                   \
			.index = CGM_INDEX(_inst),                                                 \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(_inst, clock_control_tt_grendel_init, NULL,                          \
			      &clock_control_tt_grendel_data_##_inst,                              \
			      &clock_control_tt_grendel_config_##_inst, PRE_KERNEL_1,              \
			      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &clock_control_tt_grendel_api);

DT_INST_FOREACH_STATUS_OKAY(CLOCK_CONTROL_TT_GRENDEL_INIT)
