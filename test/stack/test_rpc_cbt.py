# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""The contract of the cbt RPCs."""

import errno
import time
import unittest

from contract import ContractTest
from nvmf_tcp import Host, Volume, export
from stack import BLOCK, KIB, MIB, bdev, free_port

SIZE = 16 * MIB
CHUNK = 64 * KIB
CHUNK_BLOCKS = CHUNK // BLOCK
UNKNOWN = (errno.ENODEV, {"name": "nobody"})
NO_EPOCH = (errno.ENOENT, {"epoch_id": "nothing"})
LONG = "x" * 300


class Cbt(ContractTest):
    def setUp(self):
        super().setUp()
        self.tgt = self.target()
        self.rpc = self.tgt.rpc
        self.base, self.copy, self.small = (
            self.disk("base", SIZE), self.disk("copy", SIZE), self.disk("small", 2 * MIB))
        for d in (self.base, self.copy, self.small):
            d.plug(self.tgt)

    def ask(self, method, required=None, optional=None, refused=()):
        return self.contract(self.tgt, method, required, optional, refused)

    def export(self):
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:c", "c")
        self.vol = Volume(SIZE, self.rng)
        self.vol.host = Host(port, "nqn.2026-12.io.evariops:c")

    def write(self, *chunks):
        for c in chunks:
            self.vol.write(c * CHUNK_BLOCKS + self.rng.randrange(CHUNK_BLOCKS), 1)

    def chunks(self, answer):
        return [c for r in answer["ranges"] for c in range(
            r["offset_blocks"] // CHUNK_BLOCKS,
            (r["offset_blocks"] + r["length_blocks"]) // CHUNK_BLOCKS)]

    def epoch(self, name="e1"):
        found = [e for e in self.rpc("bdev_cbt_epoch_list", name="c")["epochs"]
                 if e["epoch_id"] == name]
        return found[0] if found else None

    def ended(self, rebuild):
        s = self.rpc("bdev_cbt_get_rebuild_status", rebuild_id=rebuild)
        return s if s["state"] != "running" else None

    def same_as_the_volume(self, chunks):
        for c in chunks:
            self.assertEqual(self.copy.read(c * CHUNK, CHUNK),
                             self.vol.host.read(c * CHUNK, CHUNK), f"chunk {c}")

    def test_contract(self):
        self.ask("bdev_cbt_create", {"base_bdev_name": "base", "name": "c"}, {"chunk_size_kb": 64},
                 [(errno.EINVAL, {"chunk_size_kb": 1}),
                          (errno.EINVAL, {"chunk_size_kb": 1 << 30})])
        self.assertEqual(bdev(self.tgt, "c")["num_blocks"], SIZE // BLOCK)
        self.refused(errno.EEXIST, self.tgt, "bdev_cbt_create", base_bdev_name="copy", name="c")
        # over a bdev that is not there, it waits for it
        late = self.disk("late", MIB)
        self.rpc("bdev_cbt_create", base_bdev_name="late", name="c.late")
        self.assertIsNone(bdev(self.tgt, "c.late"))
        late.plug(self.tgt)
        self.assertIsNotNone(bdev(self.tgt, "c.late"))
        self.export()

        # ── Without an epoch: one that is opened covers what was written since the last reset
        # or the last rotation ──
        self.write(3)
        self.ask("bdev_cbt_reset", {"name": "c"}, refused=[UNKNOWN])
        self.write(9)
        self.refused(errno.EAGAIN, self.tgt, "bdev_cbt_rotate", name="c")
        time.sleep(10)
        self.ask("bdev_cbt_rotate", {"name": "c"}, refused=[UNKNOWN])
        self.write(12)

        # ── The life of an epoch ──
        opening = {"name": "c", "epoch_id": "e1", "stale_backend_id": "copy", "generation": 4}
        self.ask("bdev_cbt_epoch_open", opening, {"nonce": "round-1"},
                 [UNKNOWN, (errno.ENAMETOOLONG, {"epoch_id": LONG}),
                          (errno.ENAMETOOLONG, {"stale_backend_id": LONG}),
                          (errno.ENAMETOOLONG, {"nonce": "x" * 32})])
        self.assertEqual({k: self.epoch()[k] for k in
                          ("state", "generation", "nonce", "stale_backend_id", "truncated")},
                         {"state": "open", "generation": 4, "nonce": "round-1",
                          "stale_backend_id": "copy", "truncated": False})
        # an epoch is taken over by a higher generation, never by a lower one
        self.refused(errno.EEXIST, self.tgt, "bdev_cbt_epoch_open", **{**opening, "generation": 3})
        self.assertEqual(self.epoch()["generation"], 4)
        self.refused(errno.EBUSY, self.tgt, "bdev_cbt_reset", name="c")
        self.refused(errno.EBUSY, self.tgt, "bdev_cbt_rotate", name="c")
        self.write(5, 6, 40)
        # nothing to read or to copy before it is frozen
        self.refused(errno.EINVAL, self.tgt, "bdev_cbt_epoch_get_dirty_ranges", name="c",
                     epoch_id="e1")
        self.refused(errno.EINVAL, self.tgt, "bdev_cbt_start_rebuild", name="c", epoch_id="e1",
                     target_bdev_name="copy")
        epoch = {"name": "c", "epoch_id": "e1"}
        self.ask("bdev_cbt_epoch_freeze", epoch, refused=[UNKNOWN, NO_EPOCH])
        self.assertEqual(self.epoch()["state"], "frozen")
        self.write(50)
        dirty = self.ask("bdev_cbt_epoch_get_dirty_ranges", epoch, {"max_ranges": 9},
                         [UNKNOWN, NO_EPOCH])
        self.assertEqual((self.chunks(dirty), dirty["truncated"]), ([5, 6, 12, 40], False))
        some = self.rpc("bdev_cbt_epoch_get_dirty_ranges", max_ranges=1, **epoch)
        self.assertEqual((self.chunks(some), some["truncated"]), ([5, 6], True))
        listed = self.ask("bdev_cbt_epoch_list", {"name": "c"}, refused=[UNKNOWN])
        self.assertEqual([e["epoch_id"] for e in listed["epochs"]], ["e1"])

        # ── The copies ──
        options = {"source_bdev_name": "c", "max_bandwidth_mb_sec": 8, "queue_depth": 2}
        wrong = [UNKNOWN, NO_EPOCH, (errno.ENODEV, {"target_bdev_name": "nobody"}),
                 (errno.ENODEV, {"source_bdev_name": "nobody"}),
                 (errno.EPERM, {"target_bdev_name": "c"})]
        copy = {**epoch, "target_bdev_name": "copy"}
        done = self.ask("bdev_cbt_partial_rebuild", copy, options, wrong)
        self.assertEqual((done["completed"], done["chunks_copied"]), (True, 4))
        self.same_as_the_volume([5, 6, 12, 40])
        # a target that ends before the last dirty chunk
        self.refused(errno.EINVAL, self.tgt, "bdev_cbt_partial_rebuild", **epoch,
                     target_bdev_name="small")
        self.rpc("bdev_cbt_epoch_freeze", **epoch)
        # every chunk, at 1 MB/s: far from done when it is cancelled, however slow the machine
        for offset in range(0, SIZE, MIB):
            self.vol.host.write(offset, bytes(MIB))
        self.rpc("bdev_cbt_epoch_freeze", **epoch)
        started = self.ask("bdev_cbt_start_rebuild", copy,
                           {**options, "max_bandwidth_mb_sec": 1}, wrong)
        rebuild = {"rebuild_id": started["rebuild_id"]}
        nothing = (errno.ENOENT, {"rebuild_id": "nothing"})
        status = self.ask("bdev_cbt_get_rebuild_status", rebuild, refused=[nothing])
        self.assertEqual(status["state"], "running")
        # nothing touches the epoch it copies from
        for method, params in (
                ("bdev_cbt_start_rebuild", copy), ("bdev_cbt_partial_rebuild", copy),
                ("bdev_cbt_epoch_freeze", epoch), ("bdev_cbt_epoch_close", epoch),
                ("bdev_cbt_epoch_invalidate", epoch),
                ("bdev_cbt_epoch_open", {**opening, "generation": 5})):
            self.refused(errno.EBUSY, self.tgt, method, **params)
        self.ask("bdev_cbt_update_rebuild_options", rebuild,
                 {"max_bandwidth_mb_sec": 2, "queue_depth": 4}, [nothing])
        self.assertEqual(self.rpc("bdev_cbt_get_rebuild_status", **rebuild)["state"], "running")
        self.ask("bdev_cbt_cancel_rebuild", rebuild, refused=[nothing])
        status = self.until("the rebuild is cancelled", lambda: self.ended(rebuild["rebuild_id"]))
        self.assertEqual(status["state"], "cancelled")
        self.assertLess(status["chunks_copied"], status["total_chunks"])
        for method in ("bdev_cbt_cancel_rebuild", "bdev_cbt_update_rebuild_options"):
            self.refused(errno.EINVAL, self.tgt, method, **rebuild)
        # what it did not copy is not lost: the next freeze finds it again
        self.rpc("bdev_cbt_epoch_freeze", **epoch)
        started = self.rpc("bdev_cbt_start_rebuild", **copy)
        status = self.until("the end of the copy", lambda: self.ended(started["rebuild_id"]))
        self.assertEqual((status["state"], status["chunks_copied"]),
                         ("completed", status["total_chunks"]))
        self.assertEqual(status["total_chunks"], SIZE // CHUNK)
        self.same_as_the_volume(range(SIZE // CHUNK))

        # ── The end of an epoch ──
        self.ask("bdev_cbt_epoch_close", epoch, {"mode": "preserve", "rebuild_token": "t"},
                 [UNKNOWN, NO_EPOCH, (errno.EINVAL, {"mode": "whatever"}),
                  # a token proves nothing by itself
                  (errno.EPERM, {"mode": "consumed"}),
                  (errno.EPERM, {"mode": "consumed", "rebuild_token": "unheard-of"})])
        self.assertIsNone(self.epoch())
        self.rpc("bdev_cbt_epoch_open", **{**opening, "generation": 1})
        self.ask("bdev_cbt_epoch_invalidate", epoch, refused=[UNKNOWN, NO_EPOCH])
        self.assertEqual(self.epoch()["state"], "invalid")
        self.refused(errno.EINVAL, self.tgt, "bdev_cbt_epoch_freeze", **epoch)

        self.vol.host.close()
        self.ask("bdev_cbt_delete", {"name": "c"}, refused=[UNKNOWN])
        self.assertIsNone(bdev(self.tgt, "c"))
        self.assertIsNotNone(bdev(self.tgt, "base"))

    def test_tracking_aliases(self):
        """The three methods from before the epochs: one epoch, whose name they do not say."""
        self.rpc("bdev_cbt_create", base_bdev_name="base", name="c", chunk_size_kb=64)
        self.export()
        self.refused(errno.ENOENT, self.tgt, "bdev_cbt_get_dirty_ranges", name="c")
        self.refused(errno.ENOENT, self.tgt, "bdev_cbt_stop_tracking", name="c")
        self.ask("bdev_cbt_start_tracking", {"name": "c"}, refused=[UNKNOWN])
        self.write(3, 9)
        self.refused(errno.EINVAL, self.tgt, "bdev_cbt_get_dirty_ranges", name="c")
        self.ask("bdev_cbt_stop_tracking", {"name": "c"}, refused=[UNKNOWN])
        dirty = self.ask("bdev_cbt_get_dirty_ranges", {"name": "c"}, {"max_ranges": 9}, [UNKNOWN])
        self.assertEqual(self.chunks(dirty), [3, 9])


if __name__ == "__main__":
    unittest.main()
