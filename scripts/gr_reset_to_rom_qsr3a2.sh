#!/usr/bin/env bash
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
#
# Reset every SMC in the QSR3A2 topology to ROM/BL0. Like gr_reset_to_rom_qsr1a1.sh, for use as a
# twister pre_script, which cannot pass arguments.

exec python3 "$(dirname "${BASH_SOURCE[0]}")/gr_reset_to_rom.py" k0 k1 m0 m1 m2 m3 m4 m5 q0 q1 q2 "$@"
