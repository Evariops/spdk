# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""A raid1 over thin volumes whose stores are full."""

import time

from nvmf_tcp import Host, Volume, export
from stack import BLOCK, MIB, StackTest, bdev, free_port

# a region of the write-intent map each
FAR = 64 * MIB // BLOCK
SIZE = 160


class ThinMembers(StackTest):
    def setUp(self):
        super().setUp()
        self.tgt = self.target()
        self.rpc = self.tgt.rpc
        for n in "ab":
            self.disk("d" + n, 256 * MIB).plug(self.tgt)
            self.rpc("bdev_lvol_create_lvstore", bdev_name="d" + n, lvs_name="s" + n,
                     cluster_sz=MIB, clear_method="none")
            self.rpc("bdev_lvol_create", lvs_name="s" + n, lvol_name="v", size_in_mib=SIZE,
                     thin_provision=True)
        self.rpc("bdev_raid_create", name="r", raid_level="raid1", superblock=True,
                 base_bdevs=["sa/v", "sb/v"], incarnation="i1")
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:r", "r")
        self.vol = Volume((SIZE - 1) * MIB, self.rng)
        self.vol.host = Host(port, "nqn.2026-12.io.evariops:r")

    def free(self, store):
        return self.rpc("bdev_lvol_get_lvstores", lvs_name=store)[0]["free_clusters"]

    def test_what_a_snapshot_leaves_to_write(self):
        """The volume has clusters of its own again for its data when the stores fill up. Its next
        write there needs the map, in a cluster that the snapshots took."""
        for block in (0, FAR):
            self.assertTrue(self.vol.write(block, 4))
        for store in ("sa", "sb"):
            self.rpc("bdev_lvol_snapshot", lvol_name=store + "/v", snapshot_name="snap")
        for block in (0, FAR):
            self.assertTrue(self.vol.write(block, 4))
        for store in ("sa", "sb"):
            self.rpc("bdev_lvol_create", lvs_name=store, lvol_name="other",
                     size_in_mib=self.free(store))
            self.assertEqual(self.free(store), 0)
        # none of the two is written lately any more
        time.sleep(17)
        for block in (0, FAR):
            self.assertTrue(self.vol.write(block, 4))
        raid = bdev(self.tgt, "r")["driver_specific"]["raid"]
        self.assertEqual([m["is_configured"] for m in raid["base_bdevs_list"]], [True, True])
        self.vol.check(self)
        self.vol.host.close()


if __name__ == "__main__":
    import unittest
    unittest.main()
