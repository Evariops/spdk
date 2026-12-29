# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""What the thin volumes under a raid1 hold where the host trimmed."""

import errno

from nvmf_tcp import Host, Volume, export
from stack import BLOCK, MIB, RpcError, StackTest, bdev, free_port, rebuilt

CLUSTER = MIB // BLOCK
SIZE = 32


class Trims(StackTest):
    def setUp(self):
        super().setUp()
        self.tgt = self.target()
        self.rpc = self.tgt.rpc

    def leg(self, name, trims=True, tgt=None):
        """A thin volume, on a disk that takes trims or not."""
        rpc = (tgt or self.tgt).rpc
        disk = self.disk("d" + name, 128 * MIB)
        rpc("bdev_aio_create", name=disk.name, filename=disk.path, block_size=BLOCK,
            uuid=disk.uuid, fallocate=trims)
        rpc("bdev_lvol_create_lvstore", bdev_name=disk.name, lvs_name="s" + name,
            cluster_sz=MIB, clear_method="none")
        rpc("bdev_lvol_create", lvs_name="s" + name, lvol_name="v", size_in_mib=SIZE,
            thin_provision=True)
        return f"s{name}/v"

    def serve(self, *legs):
        self.rpc("bdev_raid_create", name="r", raid_level="raid1", superblock=True,
                 base_bdevs=list(legs), incarnation="i1")
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:r", "r")
        self.vol = Volume((SIZE - 1) * MIB, self.rng)
        self.vol.host = Host(port, "nqn.2026-12.io.evariops:r")
        for c in range(8):
            self.assertTrue(self.vol.write(c * CLUSTER, CLUSTER))

    def free(self, store, tgt=None):
        return (tgt or self.tgt).rpc("bdev_lvol_get_lvstores", lvs_name=store)[0]["free_clusters"]

    def divergent(self):
        """None while the raid makes its members alike."""
        try:
            return self.rpc("bdev_raid_verify_ranges", name="r")["divergent_blocks"]
        except RpcError as e:
            if not e.says(errno.EBUSY):
                raise
            return None

    def trim(self, *mibs):
        for m in mibs:
            self.vol.host.unmap(int(m * MIB), MIB)

    def said(self):
        return "did not do the same for a trim" in self.tgt.tail(100000)

    def test_a_disk_that_takes_no_trim(self):
        """The volumes over it do as the others: a whole cluster is released, what is left of one
        stays as it is."""
        self.serve(self.leg("a"), self.leg("b", trims=False))
        before = [self.free(s) for s in ("sa", "sb")]
        self.trim(2, 3)
        self.assertEqual([self.free(s) for s in ("sa", "sb")], [n + 2 for n in before])
        self.trim(5.5)
        self.assertEqual(self.divergent(), 0)
        self.assertFalse(self.said())

    def test_a_leg_of_another_node(self):
        """What its volume did for a trim comes through NVMe-oF, a trim in parts included."""
        other = self.target("other")
        port = free_port()
        export(other, port, "nqn.2026-12.io.evariops:leg", self.leg("b", tgt=other),
               dmrsl=3 * CLUSTER // 2)
        self.rpc("bdev_nvme_attach_controller", name="b", trtype="TCP", adrfam="IPv4",
                 traddr="127.0.0.1", trsvcid=str(port), subnqn="nqn.2026-12.io.evariops:leg")
        self.until("the leg", lambda: bdev(self.tgt, "bn1"))
        self.serve(self.leg("a"), "bn1")
        before = [self.free("sa"), self.free("sb", other)]
        self.trim(2, 3.5)
        self.assertEqual([self.free("sa"), self.free("sb", other)], [n + 1 for n in before])
        # 1.5 MiB at a time: the cluster at 4 MiB is cut in two, and stays
        self.vol.host.unmap(3 * MIB, 3 * MIB)
        self.assertEqual([self.free("sa"), self.free("sb", other)], [n + 3 for n in before])
        self.assertEqual(self.divergent(), 0)
        self.assertFalse(self.said())
        # a snapshot of one side only
        other.rpc("bdev_lvol_snapshot", lvol_name="sb/v", snapshot_name="snap")
        self.trim(5)
        self.assertTrue(self.said())
        self.until("the legs are alike", lambda: self.divergent() == 0, 90)

    def test_a_leg_without_the_snapshot_of_the_other(self):
        """The rebuild gave it the data, not the snapshot: it releases what the other one keeps.
        The raid makes them alike, and stops the trims for a while."""
        self.serve(self.leg("a"), self.leg("b"))
        for s in "ab":
            self.rpc("bdev_lvol_snapshot", lvol_name=f"s{s}/v", snapshot_name="snap")
        self.trim(1)
        self.assertEqual(self.divergent(), 0)
        self.assertFalse(self.said())
        self.rpc("bdev_raid_remove_base_bdev", name=bdev(self.tgt, "sb/v")["name"])
        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev=self.leg("c"))
        self.until("rebuilt", lambda: rebuilt(self.tgt, "r"))
        self.assertEqual(self.divergent(), 0)
        self.trim(2, 3, 4, 5)
        self.assertTrue(self.said())
        self.until("the legs are alike", lambda: self.divergent() == 0, 90)
        raid = bdev(self.tgt, "r")["driver_specific"]["raid"]
        self.assertEqual(raid["content_doubts"], 0)
        for c in range(2, 6):
            # the data or zeroes, the same whichever leg gives it
            seen = {self.vol.host.read(c * MIB, BLOCK) for _ in range(8)}
            self.assertEqual(len(seen), 1)


if __name__ == "__main__":
    import unittest
    unittest.main()
