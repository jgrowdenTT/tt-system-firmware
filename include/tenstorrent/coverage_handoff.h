/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TENSTORRENT_COVERAGE_HANDOFF_H_
#define TENSTORRENT_COVERAGE_HANDOFF_H_

#include <stdint.h>

#include <zephyr/sys/util_macro.h>

/*
 * Coverage hand-off protocol, shared by the firmware (lib/tenstorrent/fw_common/coverage_handoff.c)
 * and the host reader (tt-kmd tools/keraunos_cov_dump.c, which mirrors these values).
 *
 * The VUART is not involved. The firmware serializes gcov data into a batch in local SRAM and
 * publishes the batch address in the coverage-handoff scratch register. The host polls that
 * register over PCIe, reads the batch, and writes 0 to the register to release the SRAM.
 *
 * A dump is one or more batches (a batch is as many files as fit in the region). All batches of a
 * dump carry the same tag; the last one has TT_COV_FLAG_LAST set. A batch is:
 *
 *   struct tt_cov_batch_hdr
 *   nrecords x { u32 name_len; u32 data_len; name[name_len] (padded to 4); data[data_len] (padded to 4) }
 *
 * name_len includes the terminating NUL. All integers are little-endian.
 */

/* Scratch register index used for the local address handshake (SCRATCH[15], 0xC0010178). */
#define TT_COV_HANDOFF_SCRATCH_INDEX 15U

#define TT_COV_MAGIC         0x56434f47U /* "GCOV" */
#define TT_COV_VERSION       1U
#define TT_COV_TAG_MAX       32U

#define TT_COV_FLAG_LAST     BIT(0) /* final batch of this dump */
#define TT_COV_FLAG_HAS_TAG  BIT(1) /* tag[] is meaningful (tagged dump) */

struct tt_cov_batch_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t total_size; /* header + records, in bytes */
	uint32_t flags;
	uint32_t seq;        /* 0 for the first batch of a dump */
	uint32_t nrecords;
	char tag[TT_COV_TAG_MAX];
};

#endif /* TENSTORRENT_COVERAGE_HANDOFF_H_ */
