#!/usr/bin/env python3
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
"""Decide whether a change can affect Blackhole (BH) hardware tests.

Prototype of the "configure-only input set" approach:

  1. `configure`: run a CMake-only sysbuild for each BH board that the hardware
     jobs test, at the PR's merge base. This resolves Kconfig and devicetree,
     so board/driver selection is exactly what a real BH build would see, but
     nothing is compiled.
  2. `check`: collect every in-repo file that appears in those build graphs
     (compiled sources, CMake/Kconfig/dts/conf inputs, custom command inputs)
     plus the include directories, and intersect with the PR's changed files.

A Grendel-only driver is selected by Kconfig/devicetree, so its sources never
appear in a BH build graph and the PR is reported as not affecting BH.

Fails safe: anything not provably irrelevant is reported as affecting BH.
"""

import argparse
import concurrent.futures
import fnmatch
import json
import os
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path

# Boards whose hardware jobs are required checks (see .github/ci_boards.json).
DEFAULT_BOARDS = ["p100a", "p150a", "p300a"]

# Changes that can never affect a BH hardware run.
IGNORE = [
    "doc/*",
    "docs/*",
    "*.md",
    "*.rst",
    "*.dox",
]

# Files that influence a BH run without appearing in the build graph
# (test harness, tooling that wraps the build, CI definition, manifest).
ALWAYS = [
    "west.yml",
    "VERSION",
    "cmake/*",
    "scripts/*",
    "zephyr/blobs/*",
    "*/pytest/*",
    "pytest.ini",
    "conftest.py",
    ".github/workflows/hardware-smoke.yml",
    ".github/workflows/build-fw.yml",
    ".github/workflows/prepare-*",
    ".github/ci_boards.json",
    ".github/boards.json",
]

HEADER_SUFFIXES = {".h", ".hpp", ".inc", ".def"}


def match_any(path, patterns):
    base = os.path.basename(path)
    return any(fnmatch.fnmatch(path, p) or fnmatch.fnmatch(base, p) for p in patterns)


def rev2board(repo, board, cluster="smc"):
    return subprocess.check_output([str(repo / "scripts/rev2board.sh"), board, cluster], text=True).strip()


def board_commands(repo, out, board, skip_tests, jobs):
    alt = ["--alt-config-root", str(repo / "test-conf/samples"), "--alt-config-root", str(repo / "test-conf/tests")]
    cmds = [
        # The firmware bundle (what build-fw.yml and the e2e tests flash).
        ["west", "build", "-d", str(out / board), "--sysbuild", "--cmake-only", "-p",
         "-b", rev2board(repo, board, "smc"), str(repo / "app/smc")],
    ]
    if not skip_tests:
        # The tests scripts/ci/run-smoke.sh runs on hardware: twister selects
        # them (tags, platform filters, test-conf overrides) and, with
        # --cmake-only, configures each one without compiling.
        for cluster, tag, roots in (
            ("smc", "smoke", ["tests", "samples"]),
            ("dmc", "smoke", ["tests", "samples"]),
            ("dmc", "e2e", ["app"]),
        ):
            tw = ["west", "twister", "-p", rev2board(repo, board, cluster), "--tag", tag,
                  "--cmake-only", "-j", str(jobs),
                  "--outdir", str(out / f"{board}-twister-{cluster}-{tag}")] + alt
            for r in roots:
                tw += ["-T", str(repo / r)]
            cmds.append(tw)
    return cmds


def configure_board(repo, out, board, skip_tests, jobs):
    """Configure one board; returns (board, seconds, ok). Output goes to <out>/<board>.log."""
    start = time.monotonic()
    ok = True
    with open(out / f"{board}.log", "w") as log:
        for cmd in board_commands(repo, out, board, skip_tests, jobs):
            log.write("+ " + " ".join(cmd) + "\n")
            log.flush()
            rc = subprocess.call(cmd, cwd=repo, stdout=log, stderr=subprocess.STDOUT)
            # twister exits non-zero when it selects nothing; only the sysbuild must succeed.
            if rc and cmd[1] == "build":
                ok = False
                break
    return board, time.monotonic() - start, ok


def configure(args):
    repo = Path(args.repo).resolve()
    out = Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # Boards are independent, so configure them concurrently. Split the CPUs
    # between the twister runs so they do not oversubscribe the machine.
    jobs = max(2, (os.cpu_count() or 4) // len(args.boards))
    start = time.monotonic()
    failed = False
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(args.boards)) as ex:
        futs = [ex.submit(configure_board, repo, out, b, args.skip_tests, jobs) for b in args.boards]
        for f in concurrent.futures.as_completed(futs):
            board, secs, ok = f.result()
            print(f"configured {board}: {'ok' if ok else 'FAILED'} in {secs:.0f}s", file=sys.stderr)
            if not ok:
                failed = True
                tail = (out / f"{board}.log").read_text(errors="replace").splitlines()[-40:]
                print("\n".join(tail), file=sys.stderr)
    print(f"configure total: {time.monotonic() - start:.0f}s", file=sys.stderr)
    return 1 if failed else 0


def ninja_unescape(s):
    return s.replace("$ ", " ").replace("$:", ":").replace("$$", "$")


def collect_inputs(repo, build_root):
    """Return (files, sources, include_dirs), all as repo-relative strings."""
    repo = repo.resolve()
    prefix = str(repo) + "/"
    # Paths may be spelled through a symlink; match the literal and real prefix.
    pat = re.compile(r"(?:%s)/[^\s:|\"'$;]+" % "|".join({re.escape(str(repo)), re.escape(os.path.abspath(repo))}))
    files, sources, inc_dirs = set(), set(), set()

    def rel(p):
        p = os.path.normpath(p)
        rp = os.path.realpath(p)
        for cand in (p, rp):
            if cand.startswith(prefix):
                return cand[len(prefix) :]
        return None

    for ninja in Path(build_root).rglob("build.ninja"):
        text = ninja_unescape(ninja.read_text(errors="replace"))
        for m in pat.finditer(text):
            r = rel(m.group(0))
            if r and os.path.isfile(repo / r):
                files.add(r)

    for cc in Path(build_root).rglob("compile_commands.json"):
        for entry in json.loads(cc.read_text()):
            r = rel(entry["file"])
            if r:
                files.add(r)
                sources.add(r)
            toks = shlex.split(entry.get("command", "")) if "command" in entry else entry.get("arguments", [])
            it = iter(toks)
            for t in it:
                d = None
                if t in ("-I", "-isystem", "-iquote"):
                    d = next(it, None)
                elif t.startswith("-I"):
                    d = t[2:]
                elif t.startswith("-isystem"):
                    d = t[8:]
                if d:
                    r = rel(d if os.path.isabs(d) else os.path.join(entry["directory"], d))
                    if r is not None:
                        inc_dirs.add(r)
    return files, sources, inc_dirs


def collect_test_dirs(repo, build_root, zephyr_base):
    """Directories of every test twister selected, plus their test-conf overrides.

    Anything under these (testcase.yaml, sources, overlays, test-conf alt config)
    can change what runs on the BH hardware.
    """
    repo = repo.resolve()
    dirs = set()
    for tj in Path(build_root).rglob("twister.json"):
        for ts in json.loads(tj.read_text()).get("testsuites", []):
            abs_dir = os.path.normpath(os.path.join(zephyr_base, ts["path"]))
            if abs_dir.startswith(str(repo) + "/"):
                dirs.add(abs_dir[len(str(repo)) + 1 :])
            # test-conf mirrors the layout of the tests/ or samples/ root.
            m = re.search(r"/(tests|samples)/(.*)$", abs_dir)
            if m:
                dirs.add(f"test-conf/{m.group(1)}/{m.group(2)}")
    return dirs


INCLUDE_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.M)


def header_closure(repo, sources, inc_dirs):
    """Repo headers transitively #included by the compiled sources.

    A poor man's depfile: no preprocessing, so #ifdef'd includes are followed
    too (over-approximation, which is the safe direction).
    """
    seen, todo = set(), list(sources)
    done = set()
    while todo:
        cur = todo.pop()
        if cur in done:
            continue
        done.add(cur)
        try:
            text = (repo / cur).read_text(errors="replace")
        except OSError:
            continue
        for kind, name in INCLUDE_RE.findall(text):
            cands = ([os.path.dirname(cur)] if kind == '"' else []) + sorted(inc_dirs)
            for d in cands:
                r = os.path.normpath(os.path.join(d, name))
                if (repo / r).is_file():
                    seen.add(r)
                    todo.append(r)
                    break
    return seen


CONFIG_PATTERNS = [
    "Kconfig*",
    "*/Kconfig*",
    "CMakeLists.txt",
    "*.cmake",
    "*.dts",
    "*.dtsi",
    "*.overlay",
    "*.conf",
    "*_defconfig",
    "*.yaml",
    "*.yml",
]


# The BH boards differ only in revision identity (plus a few per-board overlays),
# so one board stands in for all of them -- except for changes that can depend
# on which board it is.
BOARDISH = re.compile(r"BOARD_REVISION|BOARD_TARGET|\bp1[05]0a\b|\bp300a\b", re.I)


def board_specific(repo, path):
    if BOARDISH.search(path):
        return True
    try:
        return bool(BOARDISH.search((repo / path).read_text(errors="replace")))
    except OSError:
        return True  # deleted or unreadable: cannot tell


def classify(path, files, headers, test_dirs=()):
    """Return (kind, reason) if `path` may affect BH, else None.

    kind "source": definitely part of a BH image (or its harness).
    kind "config": only feeds Kconfig/devicetree/CMake resolution; it matters
                   only if the resolved BH build actually changes.
    """
    if match_any(path, IGNORE):
        return None
    if match_any(path, ALWAYS):
        return "source", "always-run path"
    if path in headers:
        return "source", "header included by a BH source"
    for d in test_dirs:
        if path == d or path.startswith(d + "/"):
            return "source", f"part of a test the BH hardware jobs run ({d})"
    if path in files:
        if match_any(path, CONFIG_PATTERNS):
            return "config", "BH configure input"
        return "source", "in BH build graph"
    return None


# Values that change with every commit or checkout without changing the build:
# the git describe string embedded in version defines, and CMake's long
# content-hash target/object names. Short hex (register values in -D flags) is
# deliberately left alone.
NOISE = [
    (re.compile(r"(v\d+\.\d+\.\d+(?:\.\d+)?-)[0-9a-f]{7,12}"), r"\1<sha>"),
    (re.compile(r"<sha>-dirty"), "<sha>"),
    (re.compile(r"(?<![0-9A-Za-z])[0-9a-f]{32,64}(?![0-9A-Za-z])"), "<hash>"),
]


def drop_rerun_lines(text):
    """Drop CMake's re-run dependency lists from build.ninja.

    They list every input file, so they grow when a PR adds a Kconfig/CMake file
    even if the resolved build is unchanged; what they feed (.config, dts,
    compile commands, rules) is compared directly instead.
    """
    keep = []
    for line in text.splitlines():
        if line.startswith("build build.ninja:") or (len(line) > 2000 and line.startswith("build ") and ": phony" in line[-40:]):
            continue
        keep.append(line)
    return "\n".join(keep)


def normalized(text, mapping):
    for old, new in sorted(mapping, key=lambda m: -len(m[0])):
        text = text.replace(old, new)
    for rx, repl in NOISE:
        text = rx.sub(repl, text)
    return text


def explain_diff(ta, tb, limit=12):
    """Short description of how two normalized texts differ (token level for long lines)."""
    la, lb = ta.splitlines(), tb.splitlines()
    out = []
    if len(la) != len(lb):
        out.append(f"line count {len(la)} vs {len(lb)}")
    for x, y in zip(la, lb):
        if x == y:
            continue
        tx, ty = x.split(), y.split()
        if len(tx) == len(ty) and len(x) > 200:
            for p, q in zip(tx, ty):
                if p != q:
                    out.append(f"  {p[:160]}  ->  {q[:160]}")
        else:
            out.append(f"  - {x[:200]}")
            out.append(f"  + {y[:200]}")
        if len(out) >= limit:
            break
    return "\n".join(out[:limit])


def resolved_differs(base_repo, base_root, head_repo, head_root, verbose=False):
    """Compare resolved configuration of every BH image between base and head.

    Returns None if identical, else a description of the first difference.
    """
    # Paths must be absolute: a relative "." would match every dot in the text.
    base_repo, base_root, head_repo, head_root = (Path(x).resolve() for x in (base_repo, base_root, head_repo, head_root))
    # Longest paths first so the workspace root does not shadow the others.
    # Both workspace roots are mapped on both sides: shared checkouts (modules,
    # bootloader) can be referenced through either workspace.
    parents = [(str(Path(base_repo).parent), "<W>"), (str(Path(head_repo).parent), "<W>")]
    # Some generated files (twister devicetrees) spell the build dir relative to
    # the workspace, so map the bare directory names too.
    mapping_b = [(str(base_root), "<B>"), (str(base_repo), "<R>"), (base_root.name + "/", "<B>/")] + parents
    mapping_h = [(str(head_root), "<B>"), (str(head_repo), "<R>"), (head_root.name + "/", "<B>/")] + parents
    names = ["build.ninja", "zephyr/.config", "zephyr/zephyr.dts", "compile_commands.json"]
    for ninja in sorted(Path(base_root).rglob("build.ninja")):
        rel = ninja.parent.relative_to(base_root)
        if not (head_root / rel.parts[0]).exists():
            continue  # head was configured for fewer boards than base
        for n in names:
            a, b = ninja.parent / n, Path(head_root) / rel / n
            if not a.exists() and not b.exists():
                continue
            if not (a.exists() and b.exists()):
                return f"{rel}/{n} exists on only one side"
            ta, tb = a.read_text(errors="replace"), b.read_text(errors="replace")
            if n == "build.ninja":
                ta, tb = drop_rerun_lines(ta), drop_rerun_lines(tb)
            ta, tb = normalized(ta, mapping_b), normalized(tb, mapping_h)
            if ta != tb:
                return f"{rel}/{n} differs:\n{explain_diff(ta, tb)}"
    return None


def changed_files(args, repo):
    if args.changed_file:
        return Path(args.changed_file).read_text().split()
    return subprocess.check_output(
        ["git", "diff", "--name-only", "--no-renames", f"{args.base}...{args.head}"],
        cwd=repo,
        text=True,
    ).split()


def quick(args):
    """Decide from file names alone, without any build graph, when possible.

    decision=false: every changed file is ignorable (docs).
    decision=true:  some changed file always matters (west.yml, harness, CI).
    decision=unknown: needs the build-graph analysis.
    """
    changed = changed_files(args, Path(args.repo).resolve())
    if not changed:
        decision = "unknown"
    elif any(match_any(p, ALWAYS) and not match_any(p, IGNORE) for p in changed):
        decision = "true"
    elif all(match_any(p, IGNORE) for p in changed):
        decision = "false"
    else:
        decision = "unknown"
    print(f"{len(changed)} changed files -> {decision}", file=sys.stderr)
    print(f"decision={decision}")
    return 0


def check(args):
    repo = Path(args.repo).resolve()
    changed = changed_files(args, repo)
    files, sources, inc_dirs = collect_inputs(repo, args.build_root)
    headers = header_closure(repo, sources, inc_dirs)
    zephyr_base = args.zephyr_base or str(repo.parent / "zephyr")
    test_dirs = collect_test_dirs(repo, args.build_root, zephyr_base)
    hits = {}
    for p in changed:
        r = classify(p, files, headers, test_dirs)
        if r:
            hits[p] = r

    config_only = bool(hits) and all(k == "config" for k, _ in hits.values())
    note = None
    if config_only and args.head_build_root:
        why = resolved_differs(repo, args.build_root, args.head_repo, args.head_build_root)
        head_boards = {d.name for d in Path(args.head_build_root).iterdir() if d.is_dir() and "-twister-" not in d.name}
        base_boards = {d.name for d in Path(args.build_root).iterdir() if d.is_dir() and "-twister-" not in d.name}
        partial = head_boards < base_boards
        unverifiable = [p for p in hits if partial and board_specific(Path(args.head_repo or repo), p)]
        if why is None and unverifiable:
            note = (f"config-only change identical on {sorted(head_boards)}, but {unverifiable} may depend "
                    f"on the board, which was not configured for {sorted(base_boards - head_boards)}")
        elif why is None:
            note = "config-only change; resolved BH configuration is identical"
            hits = {}
        else:
            note = f"config change alters resolved BH build: {why}"
    elif config_only:
        note = "config-only change; pass --head-build-root to check resolved output"

    if args.verbose:
        print(f"{len(changed)} changed, build graph has {len(files)} repo files", file=sys.stderr)
        for p in changed:
            tag = "BH " if p in hits else "-- "
            extra = f"  ({hits[p][0]}: {hits[p][1]})" if p in hits else ""
            print(f"  {tag} {p}{extra}", file=sys.stderr)
        if note:
            print(f"  note: {note}", file=sys.stderr)
    print(f"affected={'true' if hits else 'false'}")
    print(f"config_only={'true' if config_only and hits else 'false'}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    c = sub.add_parser("configure", help="CMake-only sysbuild configure for each BH board")
    c.add_argument("--repo", default=".")
    c.add_argument("--out", required=True)
    c.add_argument("--boards", nargs="+", default=DEFAULT_BOARDS)
    c.add_argument("--skip-tests", action="store_true", help="only configure app/smc, not the hardware test set")
    c.set_defaults(fn=configure)

    k = sub.add_parser("check", help="intersect changed files with the configured build graphs")
    k.add_argument("--repo", default=".")
    k.add_argument("--build-root", required=True, help="the --out dir used with `configure`")
    k.add_argument("--base", default="origin/main")
    k.add_argument("--head", default="HEAD")
    k.add_argument("--head-repo", help="checkout of the PR head, if its configure output is supplied")
    k.add_argument("--head-build-root", help="`configure` output for the PR head (enables resolved-config diff)")
    k.add_argument("--zephyr-base", help="default: <repo>/../zephyr")
    k.add_argument("--changed-file", help="file with one changed path per line (overrides git diff)")
    k.add_argument("-v", "--verbose", action="store_true")
    k.set_defaults(fn=check)

    q = sub.add_parser("quick", help="decide from file names alone when possible")
    q.add_argument("--repo", default=".")
    q.add_argument("--base", default="origin/main")
    q.add_argument("--head", default="HEAD")
    q.add_argument("--changed-file")
    q.set_defaults(fn=quick)

    args = ap.parse_args()
    sys.exit(args.fn(args))


if __name__ == "__main__":
    main()
