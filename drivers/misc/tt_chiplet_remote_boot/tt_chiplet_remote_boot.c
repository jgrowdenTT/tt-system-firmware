/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define DT_DRV_COMPAT tenstorrent_chiplet_remote_boot

#include <errno.h>
#include <inttypes.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/drivers/misc/tt_bundle_loader.h>
#include <zephyr/drivers/misc/tt_d2d.h>
#include <zephyr/drivers/misc/tt_chiplet_remote_boot.h>
#include <zephyr/drivers/misc/tt_smc_remoteproc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(tt_chiplet_remote_boot, CONFIG_TT_CHIPLET_REMOTE_BOOT_LOG_LEVEL);

BUILD_ASSERT(CONFIG_TT_CHIPLET_REMOTE_BOOT_INIT_PRIO > CONFIG_TT_SMC_REMOTEPROC_INIT_PRIO,
	     "TT_CHIPLET_REMOTE_BOOT_INIT_PRIO must be higher than TT_SMC_REMOTEPROC_INIT_PRIO");
BUILD_ASSERT(CONFIG_TT_CHIPLET_REMOTE_BOOT_INIT_PRIO > CONFIG_TT_D2D_INIT_PRIO,
	     "TT_CHIPLET_REMOTE_BOOT_INIT_PRIO must be higher than TT_D2D_INIT_PRIO");

/*
 * A single command on the remote die, once its target is answering. D2D_INIT
 * copies the whole D2D image, which takes seconds under emulation, so this is
 * sized for that rather than for silicon.
 */
#define TT_CHIPLET_REMOTE_CMD_TIMEOUT_MS 30000

/* Writing the mis-mbox outbound channel 0 prompts a chiplet to jump to its MIS image */
#define TT_CHIPLET_MIS_MBOX_CHANNEL 0

/* Base of the core-local address window that image load addresses are relative to */
#define TT_CHIPLET_SMC_LOCAL_BASE 0xC0000000ULL

/* Order must match the chiplet-type enum in the binding */
enum tt_chiplet_type {
	TT_CHIPLET_TYPE_MIMIR,
	TT_CHIPLET_TYPE_QUASAR,
	TT_CHIPLET_TYPE_KERAUNOS,
};

static const char *const tt_chiplet_type_names[] = {
	[TT_CHIPLET_TYPE_MIMIR] = "mimir",
	[TT_CHIPLET_TYPE_QUASAR] = "quasar",
	[TT_CHIPLET_TYPE_KERAUNOS] = "keraunos",
};

/* One remote chiplet, from its child node */
struct tt_chiplet_remote {
	const struct device *remoteproc;
	const struct device *mis_mbox;
	/* SPA base of the chiplet's core-local window */
	uint64_t mis_spa_base;
	/* BUN2 entry holding this chiplet's BL1 */
	uint32_t bl1_toc_index;
	/* BUN3 entry holding this chiplet's MIS */
	uint32_t mis_toc_index;
	/* Mailbox channel pair this remote pings on, see TT_CHIPLET_READY_IN() */
	uint32_t ready_pair;
	enum tt_chiplet_type chiplet_type;
};

/* A remote's messages on its ready channel: ready, then (Mimir) GDDR done with its result */
struct tt_chiplet_ready {
	struct k_sem sem;
	/* Payload of the latest message */
	uint64_t data;
};

struct tt_chiplet_remote_boot_config {
	const struct tt_chiplet_remote *remotes;
	size_t num_remotes;
	/* Keraunos mbox0, which receives the remotes' ready pings */
	const struct device *ready_mbox;
	/* One per remote, given by its ready ping and GDDR done. Sized by the generated config. */
	struct tt_chiplet_ready *ready;
	/* This die's ends of the D2D links to the remotes */
	const struct device *const *d2ds;
	size_t num_d2ds;
	/* Shared by all remotes */
	uint32_t d2d_fw_toc_index;
	uint32_t gddr_image_toc_index;
	/* SMC DMA channel that copies the GDDR image to the remotes over SPA */
	const struct device *dma_dev;
	uint32_t dma_channel;
};

struct tt_chiplet_remote_boot_data {
};

static void remote_ready_cb(const struct device *dev, mbox_channel_id_t channel_id, void *user_data,
			    struct mbox_msg *msg)
{
	struct tt_chiplet_ready *ready = user_data;

	ARG_UNUSED(dev);
	ARG_UNUSED(channel_id);
	ready->data = 0;
	if (msg != NULL && msg->data != NULL && msg->size >= sizeof(ready->data)) {
		memcpy(&ready->data, msg->data, sizeof(ready->data));
	}
	k_sem_give(&ready->sem);
}

/*
 * DMA len bytes from this die's SRAM to a remote's SPA window. The Grendel DMA driver polls the
 * transfer to completion inside dma_start(), so the data has landed when this returns.
 */
static int tt_chiplet_dma_to_remote(const struct tt_chiplet_remote_boot_config *cfg, uint64_t dst,
				    const void *src, size_t len)
{
	struct dma_block_config block = {
		.source_address = (uintptr_t)src,
		.dest_address = dst,
		.block_size = len,
		.source_gather_count = 1,
	};
	struct dma_config dma_cfg = {
		.channel_direction = MEMORY_TO_MEMORY,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.block_count = 1,
		.head_block = &block,
	};
	int ret = dma_config(cfg->dma_dev, cfg->dma_channel, &dma_cfg);

	if (ret != 0) {
		return ret;
	}
	return dma_start(cfg->dma_dev, cfg->dma_channel);
}

/*
 * Copy the GDDR image from BUN2 into every Mimir's local RAM, then signal each one that it is in
 * place. Call only once the remotes have pinged ready: the copy goes over D2D, and the ping is
 * what says the link is trained.
 *
 * A bundle without a GDDR image is not an error. The Mimirs still get the signal, with a zero
 * length, and fall back to their built-in params.
 */
static int tt_chiplet_remote_boot_send_gddr_image(const struct tt_chiplet_remote_boot_config *cfg,
						  const struct fw_bundle_toc *toc,
						  uintptr_t payload_base)
{
	const uint8_t *image = NULL;
	uint32_t image_len = 0;
	uint64_t payload = 0;
	struct mbox_msg msg = {
		.data = &payload,
		.size = sizeof(payload),
	};
	int ret = 0;

	if (!device_is_ready(cfg->dma_dev)) {
		LOG_ERR("DMA controller %s is not ready", cfg->dma_dev->name);
		return -ENODEV;
	}

	if (cfg->gddr_image_toc_index < toc->image_count &&
	    toc->entries[cfg->gddr_image_toc_index].length > 0) {
		const struct fw_bundle_toc_entry *entry = &toc->entries[cfg->gddr_image_toc_index];

		if (entry->length > TT_GDDR_IMAGE_MAX_SIZE) {
			LOG_ERR("GDDR image at TOC[%u] is %" PRIu64 " bytes, limit is %lu",
				cfg->gddr_image_toc_index, entry->length,
				(unsigned long)TT_GDDR_IMAGE_MAX_SIZE);
			return -EFBIG;
		}
		image = (const uint8_t *)(payload_base + entry->offset);
		image_len = (uint32_t)entry->length;
	} else {
		LOG_WRN("No GDDR image at TOC[%u] (bundle has %" PRIu64
			" entries), remotes keep their built-in params",
			cfg->gddr_image_toc_index, toc->image_count);
	}

	const uint32_t hdr_le[TT_GDDR_IMAGE_HEADER_SIZE / sizeof(uint32_t)] = {
		sys_cpu_to_le32(image_len)};

	for (size_t i = 0; i < cfg->num_remotes; i++) {
		const struct tt_chiplet_remote *r = &cfg->remotes[i];

		/* Only Mimirs have GDDR */
		if (r->chiplet_type != TT_CHIPLET_TYPE_MIMIR) {
			continue;
		}

		uint64_t dst = r->mis_spa_base + (TT_GDDR_IMAGE_STAGE_ADDR - TT_CHIPLET_SMC_LOCAL_BASE);

		/* Length header first, so the remote knows how much of the area is real */
		int err = tt_chiplet_dma_to_remote(cfg, dst, hdr_le, sizeof(hdr_le));

		if (err == 0 && image_len > 0) {
			err = tt_chiplet_dma_to_remote(cfg, dst + TT_GDDR_IMAGE_HEADER_SIZE, image,
						       image_len);
		}
		if (err != 0) {
			LOG_ERR("Failed to copy the GDDR image to remote[%zu]: %d", i, err);
			return err;
		}

		LOG_INF("Remote[%zu] GDDR image: %u bytes", i, image_len);

		/* The remote's first signal on this channel is "image in place", the second is MIS go */
		err = mbox_send(r->mis_mbox, TT_CHIPLET_MIS_MBOX_CHANNEL, &msg);

		if (err != 0) {
			LOG_ERR("Failed to signal the GDDR image to remote[%zu]: %d", i, err);
			ret = err;
		}
	}

	return ret;
}

static int tt_chiplet_remote_boot_init(const struct device *dev)
{
	const struct tt_chiplet_remote_boot_config *cfg = dev->config;

	int ret;

	/*
	 * Listen for ready pings before any remote is started, so a remote that
	 * pings early is latched rather than lost.
	 */
	for (size_t i = 0; i < cfg->num_remotes; i++) {
		const struct tt_chiplet_remote *r = &cfg->remotes[i];
		uint32_t in = TT_CHIPLET_READY_IN(r->ready_pair);

		k_sem_init(&cfg->ready[i].sem, 0, 1);

		ret = mbox_register_callback(cfg->ready_mbox, in, remote_ready_cb, &cfg->ready[i]);
		if (ret != 0) {
			LOG_ERR("Failed to register ready callback for remote[%zu]: %d", i, ret);
			return ret;
		}

		ret = mbox_set_enabled(cfg->ready_mbox, in, true);
		if (ret != 0) {
			LOG_ERR("Failed to enable ready channel %u for remote[%zu]: %d", in, i,
				ret);
			return ret;
		}
	}

	/* A) Locate the chiplet images in the BUN2 staging area */
	const struct fw_bundle_manifest *manifest =
		(const struct fw_bundle_manifest *)TT_BUN2_STAGING_AREA_ADDR;
	const struct fw_bundle_toc *toc = (const struct fw_bundle_toc *)(TT_BUN2_STAGING_AREA_ADDR +
									 manifest->payload_offset);
	const uintptr_t payload_base = TT_BUN2_STAGING_AREA_ADDR + manifest->payload_offset;

	if (cfg->d2d_fw_toc_index >= toc->image_count) {
		LOG_ERR("D2D FW TOC index %u out of range (bundle has %" PRIu64 " entries)",
			cfg->d2d_fw_toc_index, toc->image_count);
		return -ENOENT;
	}

	const struct fw_bundle_toc_entry *d2d_entry = &toc->entries[cfg->d2d_fw_toc_index];

	for (size_t i = 0; i < cfg->num_remotes; i++) {
		const struct tt_chiplet_remote *r = &cfg->remotes[i];

		if (r->bl1_toc_index >= toc->image_count) {
			LOG_ERR("remote[%zu] BL1 TOC index %u out of range (bundle has %" PRIu64
				" entries)",
				i, r->bl1_toc_index, toc->image_count);
			return -ENOENT;
		}
		if (toc->entries[r->bl1_toc_index].type != FW_BUNDLE_IMG_TYPE_SMC_BL1) {
			LOG_ERR("remote[%zu] TOC[%u] is not an SMC BL1 image", i, r->bl1_toc_index);
			return -EINVAL;
		}
		if (!device_is_ready(r->remoteproc)) {
			LOG_ERR("remoteproc[%zu] is not ready", i);
			return -ENODEV;
		}
		LOG_INF("Remote[%zu] %s: BL1 from TOC[%u]", i,
			tt_chiplet_type_names[r->chiplet_type], r->bl1_toc_index);
	}

	/*
	 * B) Start this die's end of every link now, so each one trains as soon
	 * as the remote's BL1 has brought up the far end (load-staged-fw).
	 */
	for (size_t i = 0; i < cfg->num_d2ds; i++) {
		const struct device *d2d = cfg->d2ds[i];

		if (!device_is_ready(d2d)) {
			LOG_ERR("%s is not ready", d2d->name);
			return -ENODEV;
		}

		LOG_INF("Loading D2D FW (%" PRIu64 " bytes) onto %s", d2d_entry->length, d2d->name);
		ret = tt_d2d_reset_release(d2d);
		if (ret == 0) {
			ret = tt_d2d_load_fw(d2d, (const uint8_t *)(payload_base + d2d_entry->offset),
					     (size_t)d2d_entry->length);
		}
		if (ret == 0) {
			ret = tt_d2d_start(d2d);
		}
		if (ret != 0) {
			LOG_ERR("Failed to bring up %s: %d", d2d->name, ret);
			return ret;
		}
	}

	/*
	 * C) OCCP-load each remote's shared D2D FW and BL1 and start it straight away, in
	 * child order, nearest die first. Each brings up its links in BL1 driver init while
	 * the next one loads: a die trains toward Keraunos first, then starts the tiles a die
	 * further out trains against.
	 */
	for (size_t i = 0; i < cfg->num_remotes; i++) {
		const struct tt_chiplet_remote *r = &cfg->remotes[i];
		const struct fw_bundle_toc_entry *bl1 = &toc->entries[r->bl1_toc_index];

		/* D2D FW length header, so the chiplet knows how much of the staged image is real
		 */
		uint32_t d2d_fw_len_le = sys_cpu_to_le32((uint32_t)d2d_entry->length);

		LOG_INF("OCCP load - D2D FW for remote [%zu]", i);
		ret = tt_smc_remoteproc_load(r->remoteproc, TT_D2D_OCCP_STAGE_ADDR,
					     (uint8_t *)&d2d_fw_len_le, sizeof(d2d_fw_len_le));
		if (ret != 0) {
			LOG_ERR("Failed to OCCP-load D2D FW length header on remoteproc[%zu]: %d",
				i, ret);
			return ret;
		}

		ret = tt_smc_remoteproc_load(
			r->remoteproc, TT_D2D_OCCP_STAGE_ADDR + TT_D2D_FW_HEADER_SIZE,
			(uint8_t *)(payload_base + d2d_entry->offset), (size_t)d2d_entry->length);
		if (ret != 0) {
			LOG_ERR("Failed to OCCP-load D2D FW on remoteproc[%zu]: %d", i, ret);
			return ret;
		}

		LOG_INF("OCCP load - BL1 for remote [%zu]", i);
		ret = tt_smc_remoteproc_load(r->remoteproc, bl1->load_addr,
					     (uint8_t *)(payload_base + bl1->offset),
					     (size_t)bl1->length);
		if (ret != 0) {
			LOG_ERR("Failed to OCCP-load BL1 on remoteproc[%zu]: %d", i, ret);
			return ret;
		}

		LOG_INF("OCCP boot - remote [%zu]", i);
		ret = tt_smc_remoteproc_boot(r->remoteproc, bl1->load_addr);
		if (ret != 0) {
			LOG_ERR("Failed to OCCP-boot BL1 on remoteproc[%zu]: %d", i, ret);
			return ret;
		}
	}

	/*
	 * D) Each remote brings up its end of the link in BL1 driver init. Nothing may
	 * cross D2D until every link has trained, the remotes' ready pings included.
	 */
	for (size_t i = 0; i < cfg->num_d2ds; i++) {
		ret = tt_d2d_wait_link(cfg->d2ds[i], K_MSEC(CONFIG_TT_D2D_LINK_TIMEOUT_MS));
		if (ret != 0) {
			LOG_ERR("%s did not train: %d", cfg->d2ds[i]->name, ret);
			return ret;
		}
		LOG_INF("%s: link trained", cfg->d2ds[i]->name);
	}

	/*
	 * E) Wait for every remote to ping that it is up in MIS boot, then hand it the GDDR
	 * image
	 */
	for (size_t i = 0; i < cfg->num_remotes; i++) {
		LOG_INF("Waiting for remote[%zu] ready ping on channel %u", i,
			TT_CHIPLET_READY_IN(cfg->remotes[i].ready_pair));
		ret = k_sem_take(&cfg->ready[i].sem, K_MSEC(TT_CHIPLET_REMOTE_CMD_TIMEOUT_MS));
		if (ret != 0) {
			LOG_ERR("Timed out waiting for remote[%zu] ready ping: %d", i, ret);
			return -ETIMEDOUT;
		}
		LOG_INF("Remote[%zu] ready", i);
	}

	/* D) Every remote is waiting with D2D trained: send the GDDR image */
	return tt_chiplet_remote_boot_send_gddr_image(cfg, toc, payload_base);
}

int tt_chiplet_remote_boot_launch_mis(const struct device *dev)
{
	const struct tt_chiplet_remote_boot_config *cfg = dev->config;

	/* Zephyr still enters main() if this device's init failed */
	if (!device_is_ready(dev)) {
		LOG_ERR("chiplet remote boot device is not ready");
		return -ENODEV;
	}

	/* The MIS bundle is staged in the BUN3 area, which shares the BUN2 address */
	const struct fw_bundle_manifest *manifest =
		(const struct fw_bundle_manifest *)TT_BUN3_STAGING_AREA_ADDR;
	const struct fw_bundle_toc *toc = (const struct fw_bundle_toc *)(TT_BUN3_STAGING_AREA_ADDR +
									 manifest->payload_offset);
	const uintptr_t payload_base = TT_BUN3_STAGING_AREA_ADDR + manifest->payload_offset;

	uint64_t payload = 0;
	struct mbox_msg msg = {
		.data = &payload,
		.size = sizeof(payload),
	};
	int ret = 0;

	for (size_t i = 0; i < cfg->num_remotes; i++) {
		const struct tt_chiplet_remote *r = &cfg->remotes[i];

		if (r->mis_toc_index >= toc->image_count) {
			LOG_ERR("remote[%zu] MIS TOC index %u out of range (bundle has %" PRIu64
				" entries)",
				i, r->mis_toc_index, toc->image_count);
			ret = -ENOENT;
			continue;
		}

		const struct fw_bundle_toc_entry *mis = &toc->entries[r->mis_toc_index];

		if (mis->type != FW_BUNDLE_IMG_TYPE_SMC_MIS) {
			LOG_ERR("remote[%zu] TOC[%u] is not a MIS image", i, r->mis_toc_index);
			ret = -EINVAL;
			continue;
		}

		/* MIS goes over the Mimir's GDDR image: wait until it is done with it */
		if (r->chiplet_type == TT_CHIPLET_TYPE_MIMIR) {
			LOG_INF("Waiting for remote[%zu] GDDR done on channel %u", i,
				TT_CHIPLET_READY_IN(r->ready_pair));
			int wait = k_sem_take(&cfg->ready[i].sem,
					      K_MSEC(TT_CHIPLET_REMOTE_CMD_TIMEOUT_MS));

			if (wait != 0) {
				LOG_ERR("Timed out waiting for remote[%zu] GDDR done: %d", i, wait);
				ret = -ETIMEDOUT;
				continue;
			}

			int gddr = (int)(int64_t)cfg->ready[i].data;

			if (gddr == 0) {
				LOG_INF("Remote[%zu] GDDR up", i);
			} else {
				/* MIS still boots, without GDDR */
				LOG_ERR("Remote[%zu] GDDR bring-up failed: %d", i, gddr);
			}
		}

		uint64_t dst = r->mis_spa_base + (mis->load_addr - TT_CHIPLET_SMC_LOCAL_BASE);

		/* TODO - Use a DMA engine for this copy instead of the CPU */
		memcpy((void *)(uintptr_t)dst, (const void *)(payload_base + mis->offset),
		       mis->length);

		int err = mbox_send(r->mis_mbox, TT_CHIPLET_MIS_MBOX_CHANNEL, &msg);

		if (err != 0) {
			LOG_ERR("Failed to launch MIS on remote[%zu]: %d", i, err);
			ret = err;
		}
	}

	return ret;
}

/*
 * A child's own TOC index wins. Otherwise the parent's default for the child's chiplet type
 * applies: m-*-toc-idx for "mimir", q-*-toc-idx for "quasar", k-*-toc-idx for "keraunos".
 * TT_CHIPLET_REMOTE_ASSERT rejects a child that has neither.
 */
#define TT_PASTE_(a, b) a##b
#define TT_PASTE(a, b)  TT_PASTE_(a, b)

#define TT_CHIPLET_DEFAULT_BL1_MIMIR(node_id)  DT_PROP_OR(DT_PARENT(node_id), m_bl1_toc_idx, 0)
#define TT_CHIPLET_DEFAULT_BL1_QUASAR(node_id) DT_PROP_OR(DT_PARENT(node_id), q_bl1_toc_idx, 0)
#define TT_CHIPLET_DEFAULT_MIS_MIMIR(node_id)  DT_PROP_OR(DT_PARENT(node_id), m_mis_toc_idx, 0)
#define TT_CHIPLET_DEFAULT_MIS_QUASAR(node_id) DT_PROP_OR(DT_PARENT(node_id), q_mis_toc_idx, 0)
#define TT_CHIPLET_DEFAULT_BL1_KERAUNOS(node_id) DT_PROP_OR(DT_PARENT(node_id), k_bl1_toc_idx, 0)
#define TT_CHIPLET_DEFAULT_MIS_KERAUNOS(node_id) DT_PROP_OR(DT_PARENT(node_id), k_mis_toc_idx, 0)

#define TT_CHIPLET_HAS_DEFAULT_BL1_MIMIR(node_id)                                                  \
	DT_NODE_HAS_PROP(DT_PARENT(node_id), m_bl1_toc_idx)
#define TT_CHIPLET_HAS_DEFAULT_BL1_QUASAR(node_id)                                                 \
	DT_NODE_HAS_PROP(DT_PARENT(node_id), q_bl1_toc_idx)
#define TT_CHIPLET_HAS_DEFAULT_MIS_MIMIR(node_id)                                                  \
	DT_NODE_HAS_PROP(DT_PARENT(node_id), m_mis_toc_idx)
#define TT_CHIPLET_HAS_DEFAULT_MIS_QUASAR(node_id)                                                 \
	DT_NODE_HAS_PROP(DT_PARENT(node_id), q_mis_toc_idx)
#define TT_CHIPLET_HAS_DEFAULT_BL1_KERAUNOS(node_id)                                               \
	DT_NODE_HAS_PROP(DT_PARENT(node_id), k_bl1_toc_idx)
#define TT_CHIPLET_HAS_DEFAULT_MIS_KERAUNOS(node_id)                                               \
	DT_NODE_HAS_PROP(DT_PARENT(node_id), k_mis_toc_idx)

#define TT_CHIPLET_BL1_TOC_INDEX(node_id)                                                          \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, bl1_toc_index),                                      \
		    (DT_PROP(node_id, bl1_toc_index)),                                             \
		    (TT_PASTE(TT_CHIPLET_DEFAULT_BL1_,                                             \
			      DT_STRING_UPPER_TOKEN(node_id, chiplet_type))(node_id)))

#define TT_CHIPLET_MIS_TOC_INDEX(node_id)                                                          \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, mis_toc_index),                                      \
		    (DT_PROP(node_id, mis_toc_index)),                                             \
		    (TT_PASTE(TT_CHIPLET_DEFAULT_MIS_,                                             \
			      DT_STRING_UPPER_TOKEN(node_id, chiplet_type))(node_id)))

#define TT_CHIPLET_REMOTE_ASSERT(node_id)                                                          \
	BUILD_ASSERT(DT_NODE_HAS_PROP(node_id, bl1_toc_index) ||                                   \
			     TT_PASTE(TT_CHIPLET_HAS_DEFAULT_BL1_,                                 \
				      DT_STRING_UPPER_TOKEN(node_id, chiplet_type))(node_id),      \
		     "bl1-toc-index: set it on the node, or the parent's default for its type");   \
	BUILD_ASSERT(DT_NODE_HAS_PROP(node_id, mis_toc_index) ||                                   \
			     TT_PASTE(TT_CHIPLET_HAS_DEFAULT_MIS_,                                 \
				      DT_STRING_UPPER_TOKEN(node_id, chiplet_type))(node_id),      \
		     "mis-toc-index: set it on the node, or the parent's default for its type");

#define TT_CHIPLET_REMOTE_GET(node_id)                                                             \
	{                                                                                          \
		.remoteproc = DEVICE_DT_GET(DT_PHANDLE(node_id, smc_remoteproc)),                  \
		.mis_mbox = DEVICE_DT_GET(DT_PHANDLE(node_id, mis_mbox)),                          \
		.mis_spa_base = ((uint64_t)DT_PROP_BY_IDX(node_id, mis_spa_base, 0) << 32) |       \
				DT_PROP_BY_IDX(node_id, mis_spa_base, 1),                          \
		.bl1_toc_index = TT_CHIPLET_BL1_TOC_INDEX(node_id),                                \
		.mis_toc_index = TT_CHIPLET_MIS_TOC_INDEX(node_id),                                \
		.ready_pair = DT_PROP(node_id, ready_pair),                                        \
		.chiplet_type = DT_ENUM_IDX(node_id, chiplet_type),                                \
	},

#define TT_CHIPLET_D2D_GET(node_id, prop, idx) DEVICE_DT_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx)),

#define TT_CHIPLET_REMOTE_BOOT_DEFINE(inst)                                                        \
	DT_FOREACH_CHILD_STATUS_OKAY(DT_DRV_INST(inst), TT_CHIPLET_REMOTE_ASSERT)                  \
	/* The copies target remote SPA addresses above 4 GiB */                                  \
	BUILD_ASSERT(IS_ENABLED(CONFIG_DMA_64BIT),                                                 \
		     "chiplet-remote-boot DMAs to remote SPA addresses: needs CONFIG_DMA_64BIT");  \
	static const struct device *const tt_chiplet_remote_d2ds_##inst[] = {                      \
		DT_INST_FOREACH_PROP_ELEM(inst, d2ds, TT_CHIPLET_D2D_GET)};                        \
	static const struct tt_chiplet_remote tt_chiplet_remote_remotes_##inst[] = {               \
		DT_FOREACH_CHILD_STATUS_OKAY(DT_DRV_INST(inst), TT_CHIPLET_REMOTE_GET)};           \
	static struct tt_chiplet_ready                                                             \
		tt_chiplet_remote_ready_##inst[ARRAY_SIZE(tt_chiplet_remote_remotes_##inst)];      \
	static const struct tt_chiplet_remote_boot_config tt_chiplet_remote_boot_config_##inst = { \
		.remotes = tt_chiplet_remote_remotes_##inst,                                       \
		.num_remotes = ARRAY_SIZE(tt_chiplet_remote_remotes_##inst),                       \
		.ready_mbox = DEVICE_DT_GET(DT_INST_PHANDLE(inst, ready_mbox)),                    \
		.ready = tt_chiplet_remote_ready_##inst,                                           \
		.d2ds = tt_chiplet_remote_d2ds_##inst,                                             \
		.num_d2ds = ARRAY_SIZE(tt_chiplet_remote_d2ds_##inst),                             \
		.d2d_fw_toc_index = DT_INST_PROP(inst, d2d_fw_toc_index),                          \
		.gddr_image_toc_index = DT_INST_PROP(inst, gddr_image_toc_index),                        \
		.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_IDX(inst, 0)),                       \
		.dma_channel = DT_INST_DMAS_CELL_BY_IDX(inst, 0, channel),                         \
	};                                                                                         \
	static struct tt_chiplet_remote_boot_data tt_chiplet_remote_boot_data_##inst;              \
	DEVICE_DT_INST_DEFINE(inst, tt_chiplet_remote_boot_init, NULL,                             \
			      &tt_chiplet_remote_boot_data_##inst,                                 \
			      &tt_chiplet_remote_boot_config_##inst, POST_KERNEL,                  \
			      CONFIG_TT_CHIPLET_REMOTE_BOOT_INIT_PRIO, NULL);

DT_INST_FOREACH_STATUS_OKAY(TT_CHIPLET_REMOTE_BOOT_DEFINE)
