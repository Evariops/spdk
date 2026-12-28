# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""A raid5f over four disks: its verification, its reads without a member, its repairs, and
its return after a crash."""

import errno
import unittest

from nvmf_tcp import NvmeError, Host, Volume, export
from stack import BLOCK, KIB, MIB, StackTest, bdev, free_port, rebuilt

STRIP = 64 * KIB
MEMBERS = 4
STRIPE = STRIP * (MEMBERS - 1)
STRIPE_BLOCKS = STRIPE // BLOCK
STRIPES = 128


class Parity(StackTest):
    def setUp(self):
        super().setUp()
        self.disks = [self.disk(f"d{i}", 64 * MIB) for i in range(MEMBERS)]
        self.tgt = self.target()
        self.rpc = self.tgt.rpc
        for d in self.disks:
            d.plug(self.tgt)
        self.create()
        self.vol = Volume(STRIPES * STRIPE, self.rng)
        self.serve()
        for stripe in range(STRIPES):
            self.vol.write(stripe * STRIPE_BLOCKS, STRIPE_BLOCKS)

    def create(self):
        self.rpc("bdev_raid_create", name="r", raid_level="raid5f", strip_size_kb=STRIP // KIB,
                 base_bdevs=[d.name for d in self.disks], superblock=True, incarnation="i1")
        self.assertEqual(self.raid()["full_stripe_blocks"], STRIPE_BLOCKS)

    def serve(self):
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:r", "r")
        self.vol.host = Host(port, "nqn.2026-12.io.evariops:r")

    def raid(self):
        return bdev(self.tgt, "r")["driver_specific"]["raid"]

    def members(self):
        return sorted(m["name"] for m in self.raid()["base_bdevs_list"] if m["is_configured"])

    def verify(self, first=0, stripes=STRIPES):
        return self.rpc("bdev_raid_verify_ranges", name="r", ranges=[
            {"start_lba": first * STRIPE_BLOCKS, "num_blocks": stripes * STRIPE_BLOCKS}])

    def divergent(self):
        """The stripes that do not add up."""
        r = self.verify()
        self.assertEqual((r["mode"], r["verified_blocks"]), ("syndrome", STRIPES * STRIPE_BLOCKS))
        found = [s for d in r["divergent_ranges"]
                 for s in range(d["start_lba"] // STRIPE_BLOCKS,
                                (d["start_lba"] + d["num_blocks"]) // STRIPE_BLOCKS)]
        self.assertEqual(r["divergent_blocks"], len(found) * STRIPE_BLOCKS)
        return found

    def data_offset(self):
        return self.raid()["base_bdevs_list"][0]["data_offset"] * BLOCK

    def test_corruption_is_found_where_it_is(self):
        """One block turned over, on any member, whether it holds data or parity."""
        self.assertEqual(self.divergent(), [])
        for i, d in enumerate(self.disks):
            stripe = self.rng.randrange(STRIPES)
            at = self.data_offset() + stripe * STRIP + self.rng.randrange(STRIP // BLOCK) * BLOCK
            d.corrupt(at)
            self.assertEqual(self.divergent(), [stripe], f"member {i}, stripe {stripe}")
            # what the verification found, it did not touch
            self.assertEqual(self.divergent(), [stripe])
            d.corrupt(at)
            self.assertEqual(self.divergent(), [])
        # elsewhere than where it is, nothing
        d.corrupt(self.data_offset() + 5 * STRIP)
        self.assertEqual(self.verify(0, 5)["divergent_blocks"], 0)
        self.assertEqual(self.verify(6, 5)["divergent_blocks"], 0)
        self.assertEqual(self.verify(5, 1)["divergent_blocks"], STRIPE_BLOCKS)
        self.refused(errno.EINVAL, self.tgt, "bdev_raid_verify_ranges", name="r",
                     ranges=[{"start_lba": 1, "num_blocks": STRIPE_BLOCKS}])
        self.refused(errno.EINVAL, self.tgt, "bdev_raid_rebuild_ranges", name="r",
                     ranges=[{"start_lba": 0, "num_blocks": STRIPE_BLOCKS - 1}])

    def test_without_a_member(self):
        """Every read is served without a member, and counted. Then the member is rebuilt."""
        self.rpc("bdev_raid_remove_base_bdev", name="d2")
        self.vol.check(self)
        self.assertGreater(self.raid()["reconstruct_reads_absent"], 0)
        self.refused(errno.EAGAIN, self.tgt, "bdev_raid_verify_ranges", name="r")
        self.vol.write(7 * STRIPE_BLOCKS, STRIPE_BLOCKS)
        self.assertGreater(self.raid()["degraded_write_stripes"], 0)

        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="d2")
        self.until("the member is rebuilt", lambda: "d2" in self.members() and
                   rebuilt(self.tgt, "r"))
        self.assertEqual(self.divergent(), [])
        # what was rebuilt serves in its turn
        self.rpc("bdev_raid_remove_base_bdev", name="d0")
        self.vol.check(self)
        # two members out are one too many: an error, not a wrong answer
        self.rpc("bdev_raid_remove_base_bdev", name="d1")
        with self.assertRaises((NvmeError, ConnectionError, TimeoutError)):
            self.vol.host.wait(self.vol.host.start(0x02, 0, BLOCK), 5)

    def test_after_a_crash(self):
        """The process dies: the raid comes back from its superblocks. The stripes that were
        being written may not add up; the others do, and hold what was acknowledged."""
        torn = range(100, 108)
        for stripe in torn:
            values, data = self.vol.payload(stripe * STRIPE_BLOCKS, STRIPE_BLOCKS)
            self.vol.host.start(0x01, stripe * STRIPE, STRIPE, data)
            self.vol.spread(stripe * STRIPE_BLOCKS, values, False)
        self.tgt.kill()
        self.tgt.start()
        self.rpc = self.tgt.rpc
        for d in self.disks:
            d.plug(self.tgt)
        self.until("the raid is back", lambda: bdev(self.tgt, "r"))
        self.assertEqual(self.members(), [d.name for d in self.disks])
        self.serve()
        self.vol.check(self)
        self.assertLessEqual(set(self.divergent()), set(torn))


if __name__ == "__main__":
    unittest.main()
