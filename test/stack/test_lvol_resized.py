# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""Volumes resized between two snapshots, as a claim that grows does, then without the snapshots."""

import unittest

from nvmf_tcp import Host, Volume, export
from stack import BLOCK, MIB, StackTest, bdev, free_port

GIB = 1024 * MIB
PER_CLUSTER = MIB // BLOCK


class ResizedLvol(StackTest):
    """The leg of a volume of the product has 1 MiB more than the volume, for its raid, on clusters of
    1 MiB: its size is never a whole number of extent pages, which are of 512 clusters."""

    def setUp(self):
        super().setUp()
        self.tgt = self.target()
        self.node_disk = self.disk("d0", 8 * GIB)
        self.node_disk.plug(self.tgt)
        self.tgt.rpc("bdev_lvol_create_lvstore", bdev_name="d0", lvs_name="lvs", cluster_sz=MIB)
        self.vol = None
        self.port = None

    def rpc(self, method, **params):
        return self.tgt.rpc(method, **params)

    def serve(self):
        """The host connects to a volume that has just been grown, or after a restart."""
        nqn = "nqn.2026-12.io.evariops:leg"
        if self.port is None:
            self.port = free_port()
            export(self.tgt, self.port, nqn, "lvs/leg")
        else:
            self.vol.host.close()
        self.vol.host = Host(self.port, nqn)

    def create(self, size_in_mib):
        self.rpc("bdev_lvol_create", lvs_name="lvs", lvol_name="leg", size_in_mib=size_in_mib,
                 thin_provision=True)
        self.vol = Volume(4 * GIB, self.rng)
        self.serve()

    def write(self, *clusters):
        for c in clusters:
            self.vol.write(c * PER_CLUSTER, 1)

    def resize(self, size_in_mib):
        self.rpc("bdev_lvol_resize", name="lvs/leg", size_in_mib=size_in_mib)
        self.serve()

    def restart(self, clean):
        self.vol.host.flush()
        if clean:
            self.tgt.stop()
        else:
            self.tgt.kill()
        self.tgt.start()
        self.node_disk.plug(self.tgt)
        self.rpc("bdev_wait_for_examine")
        self.port, host = None, self.vol.host
        host.close()

    def is_whole(self, size_in_mib):
        leg = bdev(self.tgt, "lvs/leg")
        self.assertIsNotNone(leg, "the volume is not there any more")
        self.assertEqual(leg["num_blocks"] * leg["block_size"], size_in_mib * MIB)
        if self.port is None:
            self.serve()
        self.vol.check(self)

    def test_the_snapshot_of_a_grown_volume_goes(self):
        """A claim of 1 GiB is snapshotted, grown to 2, and its snapshot deleted. After a restart, the
        volume had the size of the snapshot, or was not there any more."""
        for size, grown, touched, clean in (
                (1025, 2049, (1600,), True), (1025, 2049, (1600,), False),
                (1025, 2049, (1600, 1100), False), (401, 500, (), True)):
            with self.subTest(size=size, grown=grown, touched=touched, clean=clean):
                self.create(size)
                self.write(0, 1, size - 1)
                self.rpc("bdev_lvol_snapshot", lvol_name="lvs/leg", snapshot_name="snap")
                self.resize(grown)
                self.write(*touched)
                self.rpc("bdev_lvol_delete", name="lvs/snap")
                self.is_whole(grown)
                self.restart(clean)
                self.is_whole(grown)
                self.write(size - 1, size, grown - 1)
                self.restart(not clean)
                self.is_whole(grown)
                self.vol.host.close()
                self.port = None
                self.rpc("nvmf_delete_subsystem", nqn="nqn.2026-12.io.evariops:leg")
                self.rpc("bdev_lvol_delete", name="lvs/leg")

    def test_snapshots_between_the_growths(self):
        """A snapshot before each growth, and a volume restored from the first one. They go one after
        the other, as a schedule that keeps the last ones has them go."""
        sizes = (1025, 1537, 2049, 3073)
        self.create(sizes[0])
        for i, size in enumerate(sizes[1:]):
            self.write(0, sizes[i] - 1)
            self.rpc("bdev_lvol_snapshot", lvol_name="lvs/leg", snapshot_name=f"s{i}")
            self.resize(size)
        self.rpc("bdev_lvol_clone", snapshot_name="lvs/s0", clone_name="restored")
        self.rpc("bdev_lvol_resize", name="lvs/restored", size_in_mib=2049)
        for i, gone in enumerate(("s1", "s2", "leg_s0")):
            if gone == "leg_s0":
                # its only clone, from here on, is the one that was restored
                self.vol.host.close()
                self.rpc("nvmf_delete_subsystem", nqn="nqn.2026-12.io.evariops:leg")
                self.rpc("bdev_lvol_delete", name="lvs/leg")
                self.rpc("bdev_lvol_rename", old_name="lvs/restored", new_name="leg")
                self.vol, self.port = Volume(4 * GIB, self.rng), None
                gone = "s0"
            self.rpc("bdev_lvol_delete", name=f"lvs/{gone}")
            size = 3073 if i < 2 else 2049
            self.is_whole(size)
            self.restart(clean=i == 1)
            self.is_whole(size)

    def test_a_grown_volume_leaves_the_snapshot_it_was_restored_from(self):
        """As a restored claim does, that asked for more than the snapshot has: the target read past the end
        of the map of the snapshot, and copied clusters of nobody, or crashed."""
        self.create(1025)
        self.write(0, 700, 1024)
        self.rpc("bdev_lvol_snapshot", lvol_name="lvs/leg", snapshot_name="snap")
        self.vol.host.close()
        self.rpc("nvmf_delete_subsystem", nqn="nqn.2026-12.io.evariops:leg")
        self.port = None
        self.rpc("bdev_lvol_delete", name="lvs/leg")
        self.rpc("bdev_lvol_clone", snapshot_name="lvs/snap", clone_name="leg")
        self.resize(3073)
        self.write(1, 2000)
        self.rpc("bdev_lvol_decouple_parent", name="lvs/leg")
        self.is_whole(3073)
        # three of the snapshot, two of its own, and nothing for what neither has
        self.assertEqual(bdev(self.tgt, "lvs/leg")["driver_specific"]["lvol"]["num_allocated_clusters"], 5)
        self.rpc("bdev_lvol_delete", name="lvs/snap")
        self.is_whole(3073)
        self.restart(clean=False)
        self.is_whole(3073)


if __name__ == "__main__":
    unittest.main()
