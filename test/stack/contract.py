# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""What docs/RPC-CONTRACT.md says of each method, asked of a real target: what it refuses, with
which errno, and that a refusal changes nothing; then what it does."""

import errno
import os

from stack import RpcError, StackTest

MALFORMED = (-32700, -32602, -32603)
# run.py reads it: every method of the fork must have been here
SEEN = os.environ.get("STACK_CONTRACT")


class ContractTest(StackTest):
    def state(self, tgt):
        """What a refusal must leave alone. The counters and the clocks move by themselves."""
        def still(v):
            if isinstance(v, dict):
                return {k: still(x) for k, x in v.items() if k not in ("since", "ticks")}
            if isinstance(v, list):
                return [still(x) for x in v]
            return v

        return still({m: tgt.rpc(m, **p) for m, p in (
            ("bdev_get_bdevs", {}),
            ("bdev_raid_get_bdevs", {"category": "all"}),
            ("bdev_lvol_get_lvstores", {}),
            ("bdev_raid_get_envelopes", {}),
            ("nvmf_get_subsystems", {}))})

    def refuses(self, tgt, method, params, codes):
        with self.assertRaises(RpcError, msg=f"{method} {params}") as caught:
            tgt.rpc.wait(tgt.rpc.send(method, params))
        e = caught.exception
        if isinstance(codes, int):
            self.assertTrue(e.says(codes), f"{e} for {params}, instead of "
                                           f"{errno.errorcode[codes]}")
        else:
            self.assertIn(e.code, codes, f"{e} for {params}")

    def contract(self, tgt, method, required=None, optional=None, refused=()):
        """Every way to ask wrong, then the right one, whose result is returned. As the good
        request passes in the end, each refusal is due to what was changed in it.

        refused: (errno, what is changed in the request), None for a parameter to leave out."""
        good = {**(required or {}), **(optional or {})}
        malformed = [{**good, "not_a_parameter": 1}] if good else [[1]]
        malformed += [{k: v for k, v in good.items() if k != out} for out in required or ()]
        malformed += [{**good, k: 7 if isinstance(v, str) else "seven"} for k, v in good.items()]
        before = self.state(tgt)
        for p in malformed:
            self.refuses(tgt, method, p, MALFORMED)
        for err, change in refused:
            self.refuses(tgt, method,
                         {k: v for k, v in {**good, **change}.items() if v is not None}, err)
        self.assertEqual(self.state(tgt), before, f"a refusal of {method} changed something")
        if SEEN:
            with open(SEEN, "a", encoding="utf-8") as f:
                f.write(method + "\n")
        return tgt.rpc.wait(tgt.rpc.send(method, good or None))
