#!/usr/bin/env python3
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
"""Pack a Mimir GDDR image (struct memc_tt_mimir_gddr_image, memc_tt_mimir.h).

Each entry is NAME=PATH: "params" for the GDDR params (fw_params_t, required), or a
gddr_blob_id_e name below. NAME=PATH:trim stores the entry without its all-zero tail; the memc
driver serves that tail as zeros, so the GDDR library still gets every byte of the blob.
"""

import argparse
import struct
import sys

MAGIC = 0x304D4947  # 'GIM0'
VERSION = 1
ALIGN = 8

# MEMC_TT_MIMIR_GDDR_IMAGE_PARAMS, then gddr_blob_id_e (gddr_common_types.h)
BLOB_IDS = {
    "params": 0x100,
    "ctrl_reg": 0,
    "ctrl_override": 1,
    "phy_fsp0": 2,
    "phy_fsp1": 3,
    "phy_fsp2": 4,
    "phy_iram": 5,
    "phy_dram": 6,
}

HDR = struct.Struct("<IHHII")
ENTRY = struct.Struct("<IIII")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-o", "--output", required=True)
    parser.add_argument("blobs", nargs="+", metavar="NAME=PATH[:trim]")
    args = parser.parse_args()

    blobs = []
    for spec in args.blobs:
        name, _, path = spec.partition("=")
        trim = path.endswith(":trim")
        if trim:
            path = path[: -len(":trim")]
        if name not in BLOB_IDS or not path:
            sys.exit(f"gddr_image_pack: bad blob '{spec}' (names: {', '.join(BLOB_IDS)})")
        with open(path, "rb") as f:
            image = f.read()
        if len(image) % 4:
            sys.exit(f"gddr_image_pack: {path} is not a whole number of words")
        stored = image
        if trim:
            stored = image.rstrip(b"\0")
            stored += b"\0" * (-len(stored) % 4)
        if name == "params" and trim:
            sys.exit("gddr_image_pack: the params are used in place, so cannot be trimmed")
        blobs.append((BLOB_IDS[name], stored, len(image)))

    if [b[0] for b in blobs].count(BLOB_IDS["params"]) != 1:
        sys.exit("gddr_image_pack: needs exactly one params entry")

    offset = HDR.size + ENTRY.size * len(blobs)
    entries, data = [], b""
    for blob_id, stored, image_len in blobs:
        pad = -(offset + len(data)) % ALIGN
        data += b"\0" * pad
        entries.append(ENTRY.pack(blob_id, offset + len(data), len(stored), image_len))
        data += stored
    total = offset + len(data)
    out = HDR.pack(MAGIC, VERSION, len(blobs), total, 0) + b"".join(entries) + data
    with open(args.output, "wb") as f:
        f.write(out)


if __name__ == "__main__":
    main()
