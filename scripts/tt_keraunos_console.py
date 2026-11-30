#!/usr/bin/env python3
# Copyright (c) 2026 Tenstorrent AI ULC
#
# SPDX-License-Identifier: Apache-2.0

"""Console wrapper for twister's serial_pty: runs keraunos_vuart_console, retrying while the
firmware has not yet published its VUART descriptor (the tool exits immediately in that case).

Usage: tt_keraunos_console.py <k|m0|m1|m2|m3|q0> <device_id> [--also TARGET]... [--tools-dir DIR]
                              [--timeout SEC] [--start-delay SEC]
"""

import argparse
import os
import re
import select
import signal
import subprocess
import sys
import termios
import threading
import time

PASS_TOKEN = 0xACAFACA1  # test_pass() in soc/tenstorrent/tt_grendel/tt_grendel_smc/soc.h


def wait_for_pty_open(max_wait):
    """Wait until twister has opened the pty slave; output written before then is flushed.

    stdout is the pty master, and tcgetattr() on it reports the slave's termios. pyserial's
    open() switches the slave to raw mode (clears ICANON) and then flushes its input, so wait
    for raw mode plus a short margin for that flush.
    """
    deadline = time.monotonic() + max_wait
    try:
        while termios.tcgetattr(sys.stdout.fileno())[3] & termios.ICANON:
            if time.monotonic() > deadline:
                return
            time.sleep(0.002)
    except termios.error:
        # Not a pty (e.g. run by hand into a pipe), so nothing to wait for.
        return
    time.sleep(0.02)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("target")
    ap.add_argument("device_id")
    ap.add_argument(
        "--tools-dir",
        default=os.environ.get("TT_KMD_TOOLS", os.path.expanduser("~/tt-kmd/tools")),
    )
    ap.add_argument("--timeout", type=float, default=30.0, help="max seconds to wait for VUART")
    ap.add_argument(
        "--start-delay",
        type=float,
        default=1.0,
        help="max seconds to wait for twister to open the pty before attaching (else output is lost)",
    )
    ap.add_argument(
        "--also",
        action="append",
        default=[],
        metavar="TARGET",
        help="also show this chiplet's console, merged line-by-line into the output (repeatable; "
        "e.g. m1 so a remote-booted Mimir's ztest output reaches twister). Retried until the "
        "chiplet publishes its VUART.",
    )
    ap.add_argument(
        "--no-coverage",
        action="store_true",
        help="do not run keraunos_cov_dump. By default it runs for every chiplet shown and merges "
        "the out-of-band gcov dump (published through the coverage-handoff scratch register, not "
        "the VUART) into the output as Zephyr console-format gcov text.",
    )
    ap.add_argument(
        "--pass-scratch",
        metavar="TARGET",
        help="poll TARGET's SCRATCH_0 for the test_pass() token (0xacafaca1) and, once seen, print "
        "'PROJECT EXECUTION SUCCESSFUL' so twister's ztest harness can pass. For tests (e.g. "
        "tt_smc_remoteproc) whose verdict is that register rather than console output.",
    )
    args = ap.parse_args()

    tool = os.path.join(args.tools_dir, "keraunos_vuart_console")
    deadline = time.monotonic() + args.timeout
    stop = threading.Event()
    out_lock = threading.Lock()
    procs = []

    stdout_fd = sys.stdout.fileno()

    def emit(line):
        # stdout is a non-blocking pty master: when twister's reader falls behind (large gcov dumps)
        # a plain write raises BlockingIOError and kills this script mid-dump. Wait for the fd to
        # become writable and retry instead, so no output is lost or interleaved with a traceback.
        view = memoryview(line)
        with out_lock:
            while view:
                try:
                    n = os.write(stdout_fd, view)
                except BlockingIOError:
                    select.select([], [stdout_fd], [], 0.5)
                    continue
                view = view[n:]

    def pump(proc, raw=None):
        for line in iter(proc.stdout.readline, b""):
            if raw is not None:
                # Raw copy of the tool's own output, before any emit/pty handling.
                raw.write(line)
                raw.flush()
                os.fsync(raw.fileno())
            emit(line)

    def secondary(target):
        while not stop.is_set():
            p = subprocess.Popen(
                [tool, target, args.device_id], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL
            )
            procs.append(p)
            pump(p)
            p.wait()
            p.stdout.close()  # procs keeps the Popen alive, so close the pipe or the fds leak on every retry
            stop.wait(0.1)

    cov_tool = os.path.join(args.tools_dir, "keraunos_cov_dump")

    def coverage(target):
        # The reader exits on a bad or stale batch (it releases the register first), so restart it.
        while not stop.is_set():
            p = subprocess.Popen(
                [cov_tool, target, args.device_id], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL
            )
            procs.append(p)
            pump(p)
            p.wait()
            p.stdout.close()
            stop.wait(0.1)

    def watch_pass_token(target):
        while not stop.is_set():
            res = subprocess.run(
                [tool, target, "--helper", args.device_id], capture_output=True, text=True
            )
            m = re.search(r"SCRATCH_0 .*= 0x([0-9a-fA-F]+)", res.stdout)
            if m and int(m.group(1), 16) == PASS_TOKEN:
                emit(f"[tt_keraunos_console] {target} SCRATCH_0 = 0x{PASS_TOKEN:x} (test_pass)\n".encode())
                emit(b"PROJECT EXECUTION SUCCESSFUL\n")
                return
            stop.wait(0.1)

    def shutdown(sig, _frame):
        stop.set()
        for p in procs:
            if p.poll() is None:
                p.send_signal(signal.SIGINT)

    signal.signal(signal.SIGTERM, shutdown)
    signal.signal(signal.SIGINT, shutdown)

    wait_for_pty_open(args.start_delay)
    for tgt in args.also:
        threading.Thread(target=secondary, args=(tgt,), daemon=True).start()
    if not args.no_coverage and os.access(cov_tool, os.X_OK):
        for tgt in [args.target, *args.also]:
            threading.Thread(target=coverage, args=(tgt,), daemon=True).start()
    if args.pass_scratch:
        threading.Thread(target=watch_pass_token, args=(args.pass_scratch,), daemon=True).start()

    # GR_CONSOLE_RAW=<file> keeps a byte-exact copy of the primary tool's output for debugging
    # missing bytes (compare it with what twister records).
    raw_path = os.environ.get("GR_CONSOLE_RAW")
    raw = open(raw_path, "ab") if raw_path else None

    rc = 0
    while not stop.is_set():
        start = time.monotonic()
        proc = subprocess.Popen([tool, args.target, args.device_id], stdout=subprocess.PIPE)
        procs.append(proc)
        pump(proc, raw)
        rc = proc.wait()
        # A run that lasted a while was a real session; only retry quick start-up failures.
        if rc == 0 or time.monotonic() - start > 2 or time.monotonic() > deadline:
            break
        time.sleep(0.05)

    shutdown(signal.SIGINT, None)
    return rc


if __name__ == "__main__":
    sys.exit(main())
