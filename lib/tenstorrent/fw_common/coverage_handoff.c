/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Out-of-band gcov dump. Stock Zephyr gcov (COVERAGE_GCOV + COVERAGE_DUMP) is left untouched:
 * the link step redirects gcov_coverage_dump() and gcov_coverage_dump_tagged() here (see the
 * --wrap options in CMakeLists.txt), so every existing caller (kernel exit, reboot, per-test
 * ztest rule, oops handlers) lands in this file. See tenstorrent/coverage_handoff.h.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/posix/fnmatch.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <coverage.h> /* zephyr/subsys/testsuite/coverage, private to Zephyr */
#include <tenstorrent/coverage_handoff.h>

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(coverage_handoff)),
	     "coverage_handoff node must be enabled");

#define HANDOFF_REG DT_REG_ADDR(DT_NODELABEL(coverage_handoff))
#define REC_HDR_SZ  (2U * sizeof(uint32_t))

static uint8_t region[CONFIG_TT_COVERAGE_REGION_SIZE] __aligned(8);

struct batch {
	size_t off;
	uint32_t seq;
	uint32_t nrecords;
	const char *tag;
};

static bool handoff_wait_clear(void)
{
	int64_t deadline = k_uptime_get() + CONFIG_TT_COVERAGE_HANDOFF_TIMEOUT_MS;

	while (sys_read32(HANDOFF_REG) != 0) {
		if (k_uptime_get() > deadline) {
			return false;
		}
	}
	return true;
}

static void batch_begin(struct batch *b)
{
	b->off = sizeof(struct tt_cov_batch_hdr);
	b->nrecords = 0;
}

/* Fill in the header, publish the batch and wait for the host to consume it. */
static int batch_flush(struct batch *b, bool last)
{
	struct tt_cov_batch_hdr *hdr = (struct tt_cov_batch_hdr *)region;

	memset(hdr, 0, sizeof(*hdr));
	hdr->magic = TT_COV_MAGIC;
	hdr->version = TT_COV_VERSION;
	hdr->total_size = (uint32_t)b->off;
	hdr->flags = (last ? TT_COV_FLAG_LAST : 0) | (b->tag ? TT_COV_FLAG_HAS_TAG : 0);
	hdr->seq = b->seq++;
	hdr->nrecords = b->nrecords;
	if (b->tag != NULL) {
		strncpy(hdr->tag, b->tag, TT_COV_TAG_MAX - 1);
	}

	/* The previous batch (if any) must be released before the region is rewritten. */
	barrier_dmem_fence_full();
	sys_write32((uint32_t)(uintptr_t)region, HANDOFF_REG);

	return handoff_wait_clear() ? 0 : -ETIMEDOUT;
}

/* Same predicate as Zephyr's static gcov_info_has_data(): skip untouched objects in tagged dumps. */
static bool info_has_data(const struct gcov_info *info)
{
	for (uint32_t fn = 0U; fn < info->n_functions; fn++) {
		const struct gcov_ctr_info *ctrs = info->functions[fn]->ctrs;

		for (uint32_t vi = 0U; vi < ctrs->num; vi++) {
			if (ctrs->values[vi] != 0) {
				return true;
			}
		}
	}
	return false;
}

static int dump_tagged(const char *tag)
{
	struct batch b = {.tag = tag};
	struct gcov_info *info = gcov_get_list_head();
	int rc;

	if (!handoff_wait_clear()) {
		return -ETIMEDOUT; /* a stale batch is still pending: no host is draining */
	}
	batch_begin(&b);

	for (; info != NULL; info = info->next) {
		size_t nlen = strlen(info->filename) + 1U;
		size_t dsz = gcov_calculate_buff_size(info);
		size_t need = REC_HDR_SZ + ROUND_UP(nlen, 4U) + ROUND_UP(dsz, 4U);
		uint8_t *rec;

		if (tag != NULL && !info_has_data(info)) {
			continue;
		}
		if (CONFIG_COVERAGE_DUMP_PATH_EXCLUDE[0] != '\0' &&
		    fnmatch(CONFIG_COVERAGE_DUMP_PATH_EXCLUDE, info->filename, 0) == 0) {
			continue;
		}
		if (sizeof(struct tt_cov_batch_hdr) + need > sizeof(region)) {
			printk("gcov: %s needs %zu bytes, raise TT_COVERAGE_REGION_SIZE\n",
			       info->filename, need);
			return -ENOMEM;
		}
		if (b.off + need > sizeof(region)) {
			rc = batch_flush(&b, false);
			if (rc != 0) {
				return rc;
			}
			batch_begin(&b);
		}

		rec = &region[b.off];
		memcpy(rec, &(uint32_t){nlen}, sizeof(uint32_t));
		memcpy(rec + 4, &(uint32_t){dsz}, sizeof(uint32_t));
		memcpy(rec + REC_HDR_SZ, info->filename, nlen);
		if (gcov_populate_buffer(rec + REC_HDR_SZ + ROUND_UP(nlen, 4U), info) != dsz) {
			printk("gcov: write error on %s\n", info->filename);
			return -EIO;
		}
		b.off += need;
		b.nrecords++;
	}

	return batch_flush(&b, true);
}

void __wrap_gcov_coverage_dump_tagged(const char *tag)
{
	int rc;

	if (!k_is_in_isr()) {
		k_sched_lock();
	}
	rc = dump_tagged(tag);
	if (rc != 0) {
		printk("gcov: dump failed (%d)\n", rc);
	}
	if (!k_is_in_isr()) {
		k_sched_unlock();
	}
}

void __wrap_gcov_coverage_dump(void)
{
	__wrap_gcov_coverage_dump_tagged(NULL);
}
