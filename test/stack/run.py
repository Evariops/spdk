#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""Runs every test of the stack, side by side, against a built SPDK tree:

    STACK_TGT=<tree>/build/bin/spdk_tgt run.py <tree> [<upstream commit>]

Then holds the tests to the contract: a method that the fork registers and that no test has
taken through ContractTest.contract() is a failure, and so is one that was never done."""

import os
import queue
import re
import subprocess
import sys
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
# Methods of SPDK that take parameters of the fork.
EXTENDED = {"bdev_raid_create", "bdev_raid_add_base_bdev", "bdev_raid_remove_base_bdev",
            "bdev_raid_delete"}
DONE_ELSEWHERE = {
    "ublk_quiesce_disk": "takes a kernel with ublk: images/spdk/ublk-functional.sh",
}
TEST_TIMEOUT = 300


def tests():
    def ids(suite):
        for t in suite:
            if isinstance(t, unittest.TestSuite):
                yield from ids(t)
            else:
                yield t.id()

    sys.path.insert(0, HERE)
    return sorted(ids(unittest.defaultTestLoader.discover(HERE)))


def registered(tree, commit=None):
    """In the working tree, or in a commit."""
    out = subprocess.run(["git", "-C", tree, "grep", *([] if commit else ["--untracked"]), "-hoE",
                          "-e", r'SPDK_RPC_REGISTER\("\w+"', *([commit] if commit else []),
                          "--", "lib", "module"], capture_output=True, text=True, check=True)
    return set(re.findall(r'"(\w+)"', out.stdout))


def run(test, env, slots):
    slot = slots.get()
    try:
        return run_on(test, {**env, "STACK_SLOT": str(slot)})
    finally:
        slots.put(slot)


def run_on(test, env):
    began = time.monotonic()
    try:
        p = subprocess.run([sys.executable, "-W", "ignore", "-m", "unittest", test], cwd=HERE,
                           env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=TEST_TIMEOUT)
        rc, out = p.returncode, p.stdout
    except subprocess.TimeoutExpired as e:
        rc, out = 1, (e.stdout or b"") + b"\nnot over in time\n"
    print(f"{'ok  ' if rc == 0 else 'FAIL'} {time.monotonic() - began:5.1f} s  {test}", flush=True)
    return rc, test, out.decode(errors="replace")


def main():
    tree = os.path.abspath(sys.argv[1])
    upstream = sys.argv[2] if len(sys.argv) > 2 else "HEAD"
    fork = registered(tree) - registered(tree, upstream)
    if len(fork) < 40:
        sys.exit(f"{len(fork)} methods found that are not in {upstream}: not a tree of the fork")

    with tempfile.TemporaryDirectory(prefix="stack.") as d:
        env = {**os.environ, "STACK_CALLS": os.path.join(d, "calls"),
               "STACK_CONTRACT": os.path.join(d, "contract"), "PYTHONDONTWRITEBYTECODE": "1"}
        env.setdefault("STACK_TGT", os.path.join(tree, "build/bin/spdk_tgt"))
        # for a target built with ThreadSanitizer (tsan/build.sh)
        env.setdefault("TSAN_OPTIONS",
                       f"history_size=5 suppressions={os.path.join(HERE, 'tsan/suppressions')}")
        # each reactor of a target keeps a core busy
        reactors = int(os.environ.get("STACK_CORES", "0x1"), 16).bit_count()
        jobs = int(os.environ.get("STACK_JOBS", max(1, os.cpu_count() // reactors)))
        slots = queue.SimpleQueue()
        for slot in range(jobs):
            slots.put(slot)
        with ThreadPoolExecutor(jobs) as pool:
            results = list(pool.map(lambda t: run(t, env, slots), tests()))
        with open(env["STACK_CONTRACT"], encoding="utf-8") as f:
            held = set(f.read().split())
        with open(env["STACK_CALLS"], encoding="utf-8") as f:
            done = {line.split()[0] for line in f if line.split()[1] == "done"}

    failed = [r for r in results if r[0] != 0]
    for _, test, out in failed:
        print(f"\n════ {test}\n{out}")
    missing = sorted((fork | EXTENDED) - held)
    undone = sorted((fork | EXTENDED) - done - set(DONE_ELSEWHERE))
    stale = sorted(set(DONE_ELSEWHERE) & done)
    for what, methods in (("not held to their contract", missing), ("never done", undone),
                          ("done here, after all", stale)):
        if methods:
            print(f"{what}: {' '.join(methods)}")
    print(f"{len(results) - len(failed)} of {len(results)} tests passed, "
          f"{len(fork | EXTENDED) - len(missing)} of {len(fork | EXTENDED)} methods held to their "
          "contract")
    sys.exit(bool(failed or missing or undone or stale))


if __name__ == "__main__":
    main()
