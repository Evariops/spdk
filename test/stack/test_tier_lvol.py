# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""A storage node: disks, a tier made of them, an lvolstore, a volume and its host."""

import errno
import os
import tempfile
import unittest

from node import ACTIVE, DEGRADED, RETIRED, Node
from nvmf_tcp import WRITE, Host, NvmeError, Volume, export
from stack import BLOCK, MIB, RpcError, StackTest, bdev, free_port, io_uring

CLUSTER = MIB
PER_CLUSTER = CLUSTER // BLOCK


class TierLvol(StackTest):
    def setUp(self):
        super().setUp()
        self.node = Node(self, "node", ["fast0", "fast1", "slow"])
        self.node.format()
        self.vol = Volume(64 * MIB, self.rng)
        self.node.create_lvol("vol", 64)
        self.vol.host = self.node.serve("vol")

    def ranges(self):
        r = self.node.rpc("bdev_lvol_get_allocated_ranges", name="lvs/vol")
        return [(a["offset_bytes"] // CLUSTER, a["length_bytes"] // CLUSTER) for a in r["ranges"]]

    def move(self, clusters, band):
        lba, n = self.node.window(band)
        r = self.node.rpc("bdev_lvol_relocate_clusters", name="lvs/vol", tier_name="tier", clusters=[
            {"cluster_num": c, "dst_lba_start": lba, "dst_lba_count": n} for c in clusters])
        self.assertEqual(r, {"relocated": len(clusters), "requested": len(clusters), "error": 0})

    def test_moves_under_load(self):
        """Clusters move between bands while the host writes, and no byte moves."""
        rpc, vol = self.node.rpc, self.vol
        self.assertEqual(self.ranges(), [])
        for cluster in (0, 1, 7, 40):
            vol.write(cluster * PER_CLUSTER, 8)
        self.assertEqual(self.ranges(), [(0, 2), (7, 1), (40, 1)])
        paged = rpc("bdev_lvol_get_allocated_ranges", name="lvs/vol", max_ranges=1)
        self.assertEqual((len(paged["ranges"]), paged["next_offset_bytes"]), (1, 2 * CLUSTER))

        for cluster in range(20):
            vol.write(cluster * PER_CLUSTER, 64)
        slow = self.node.window(2)
        # one cluster, then a batch, with writes in flight to the clusters that move
        for i in range(8):
            move = self.node.send("bdev_lvol_relocate_cluster", name="lvs/vol", tier_name="tier",
                                  cluster_num=i, dst_lba_start=slow[0], dst_lba_count=slow[1])
            vol.write_some(8, (0, 20 * PER_CLUSTER))
            self.node.wait(move)
            self.assertEqual(self.node.band_of("vol", i), 2)
        batch = self.node.send("bdev_lvol_relocate_clusters", name="lvs/vol", tier_name="tier", clusters=[
            {"cluster_num": i, "dst_lba_start": slow[0], "dst_lba_count": slow[1]}
            for i in range(8, 20)])
        vol.write_some(60, (0, 20 * PER_CLUSTER))
        self.assertEqual(self.node.wait(batch), {"relocated": 12, "requested": 12, "error": 0})
        self.assertEqual({self.node.band_of("vol", i) for i in range(20)}, {2})
        vol.zero(3 * PER_CLUSTER, 100)
        vol.zero(4 * PER_CLUSTER, PER_CLUSTER, unmap=True)
        vol.check(self)

        # the space is given back: a move with no room says so, and leaves the cluster
        self.refused(errno.ENOSPC, self.node.tgt, "bdev_lvol_relocate_cluster", name="lvs/vol",
                     tier_name="tier", cluster_num=0, dst_lba_start=self.node.lba_of("vol", 1),
                     dst_lba_count=PER_CLUSTER)
        self.assertEqual(self.node.band_of("vol", 0), 2)
        vol.check(self)

    def test_quiesce(self):
        """A quiesced volume holds its writes, until it is released or its time is up."""
        rpc, vol = self.node.rpc, self.vol
        vol.write(0, 8)
        for release in (True, False):
            rpc("bdev_lvol_quiesce", name="lvs/vol", ttl_ms=30000 if release else 500)
            values, data = vol.payload(0, 1)
            held = vol.host.start(WRITE, 0, BLOCK, data)
            with self.assertRaises(TimeoutError):
                vol.host.wait(held, 0.3)
            if release:
                rpc("bdev_lvol_unquiesce", name="lvs/vol")
            vol.host.wait(held, 5)
            vol.spread(0, values, True)
            vol.check(self)
        self.refused(errno.ENOENT, self.node.tgt, "bdev_lvol_unquiesce", name="lvs/vol")

    def test_crashes(self):
        """The process dies under writes and moves, several times. Every acknowledged write is
        there afterwards, and the lvolstore counts its clusters right."""
        vol = self.vol
        slow = self.node.window(2)
        for round_ in range(4):
            vol.write_some(120)
            for i in range(6):
                self.node.send("bdev_lvol_relocate_cluster", name="lvs/vol", tier_name="tier",
                               cluster_num=round_ * 6 + i, dst_lba_start=slow[0],
                               dst_lba_count=slow[1])
            vol.crash_writes(vol.anywhere(64, 8), 8, 0.005)
            self.node.tgt.kill()
            self.node.reassemble()
            vol.host = self.node.serve("vol")
            vol.check(self)
            self.node.check_accounting()

    def test_snapshots_under_first_writes(self):
        """The volume is snapshotted, and its snapshots deleted, with writes under way to clusters
        it does not have yet. What was acknowledged is there after a restart, and so is the
        lvolstore."""
        rpc, vol = self.node.rpc, self.vol
        vol.write(0, 1)
        for i in range(7):
            under_way = []
            for c in range(1 + 8 * i, 9 + 8 * i):
                values, data = vol.payload(c * PER_CLUSTER, 1)
                under_way.append((vol.host.start(WRITE, c * CLUSTER, BLOCK, data), c, values))
            if i % 2 == 0:
                rpc("bdev_lvol_snapshot", lvol_name="lvs/vol", snapshot_name=f"s{i}")
            else:
                rpc("bdev_lvol_delete", name=f"lvs/s{i - 1}")
            for command, c, values in under_way:
                vol.host.wait(command)
                vol.spread(c * PER_CLUSTER, values, True)
        vol.check(self)
        self.node.tgt.stop()
        self.node.reassemble()
        vol.host = self.node.serve("vol")
        vol.check(self)
        self.node.check_accounting()

    def test_a_metadata_disk_leaves_and_comes_back(self):
        """A leg of the metadata mirror goes. The volume goes on, on what is left; the leg is
        copied again; then the other one can go in its turn."""
        rpc, vol = self.node.rpc, self.vol
        vol.write_some(100)
        lost = sorted({b // PER_CLUSTER for b in vol.may_hold})[:10]
        self.move(lost, 1)
        self.node.disks["fast1"].unplug(self.node.tgt)
        self.assertEqual(self.node.bands()[1]["state"], DEGRADED)
        for c in lost:
            with self.assertRaises(NvmeError):
                vol.host.read(c * CLUSTER, BLOCK)
        vol.check(self, [b for b in vol.may_hold if b // PER_CLUSTER not in lost])
        # a leg that is not there cannot be copied to
        self.refused(errno.ENODEV, self.node.tgt, "bdev_tier_resync_md", name="tier", band_id=1)
        self.node.tgt.stop()
        self.node.reassemble()
        self.assertEqual(self.node.bands()[1]["state"], DEGRADED)
        rpc = self.node.rpc
        # what the band missed is not known: its clusters are remapped, and lost until rewritten
        slow = self.node.window(2)
        r = rpc("bdev_lvol_remap_clusters", name="lvs/vol", tier_name="tier", clusters=[
            {"cluster_num": c, "dst_lba_start": slow[0], "dst_lba_count": slow[1]}
            for c in lost[1:]])
        self.assertEqual(r["remapped"], len(lost) - 1)
        rpc("bdev_lvol_remap_cluster", name="lvs/vol", tier_name="tier", cluster_num=lost[0],
            dst_lba_start=slow[0], dst_lba_count=slow[1])
        vol.host = self.node.serve("vol")
        for c in lost:
            with self.assertRaises(NvmeError):
                vol.host.read(c * CLUSTER, BLOCK)
        vol.write(lost[0] * PER_CLUSTER, 8)
        vol.check(self, range(lost[0] * PER_CLUSTER, lost[0] * PER_CLUSTER + 8))
        with self.assertRaises(NvmeError):
            vol.host.read(lost[0] * CLUSTER, 9 * BLOCK)
        for c in lost:
            vol.write(c * PER_CLUSTER, PER_CLUSTER)
        rpc("bdev_tier_resync_md", name="tier", band_id=1)
        self.assertEqual(self.node.bands()[1]["state"], ACTIVE)
        vol.check(self)

        vol.write_some(50)
        self.node.tgt.kill()
        self.node.reassemble(without="fast0")
        self.assertEqual(self.node.bands()[0]["state"], DEGRADED)
        vol.host = self.node.serve("vol")
        gone = [c for c in range(64) if self.node.band_of("vol", c) == 0]
        vol.check(self, [b for b in vol.may_hold if b // PER_CLUSTER not in gone])

    def test_retire_then_delete(self):
        """A band emptied then retired stays so. A tier deleted under its lvstore gives its
        disks back, with everything on them."""
        rpc, vol = self.node.rpc, self.vol
        self.refused(errno.EBUSY, self.node.tgt, "bdev_tier_retire_band", name="tier", band_id=0)
        vol.write_some(100)
        clusters = sorted({b // PER_CLUSTER for b in vol.may_hold})
        self.move(clusters, 2)
        self.move(clusters, 0)
        for _ in range(2):
            rpc("bdev_tier_retire_band", name="tier", band_id=2)
        self.assertEqual(self.node.bands()[2]["state"], RETIRED)
        rpc("bdev_tier_delete", name="tier")
        self.assertEqual(rpc("bdev_lvol_get_lvstores"), [])
        for d in self.node.disks.values():
            d.unplug(self.node.tgt)
        self.node.assemble()
        self.assertEqual(self.node.bands()[2]["state"], RETIRED)
        vol.host = self.node.serve("vol")
        vol.check(self)

    def test_zeroes_of_a_file(self):
        """The zeroes and the trims of bdev_uring are the filesystem's: they read as zeroes, where
        it takes both ways of it (ext4, xfs) and where it takes one (tmpfs). Where the kernel
        refuses io_uring, as in an image build, so is the disk, and the target lives."""
        rpc = self.node.rpc
        for where in (self.dir, "/dev/shm"):
            with tempfile.NamedTemporaryFile(dir=where) as f:
                f.truncate(4 * MIB)
                if not io_uring():
                    with self.assertRaises(RpcError):
                        rpc("bdev_uring_create", name="u", filename=f.name, block_size=BLOCK)
                    self.assertIsNone(bdev(self.node.tgt, "u"))
                    continue
                rpc("bdev_uring_create", name="u", filename=f.name, block_size=BLOCK)
                types = bdev(self.node.tgt, "u")["supported_io_types"]
                self.assertEqual((types["write_zeroes"], types["unmap"]), (True, True), where)
                port = free_port()
                export(self.node.tgt, port, "nqn.2026-12.io.evariops:u", "u")
                host = Host(port, "nqn.2026-12.io.evariops:u")
                for zero in (host.write_zeroes, host.unmap):
                    host.write(0, b"x" * 16 * BLOCK)
                    zero(3 * BLOCK, 5 * BLOCK)
                    host.flush()
                    want = b"x" * 3 * BLOCK + bytes(5 * BLOCK) + b"x" * 8 * BLOCK
                    self.assertEqual(host.read(0, 16 * BLOCK), want, where)
                    self.assertEqual(os.pread(f.fileno(), 16 * BLOCK, 0), want, where)
                host.close()
                rpc("nvmf_delete_subsystem", nqn="nqn.2026-12.io.evariops:u")
                rpc("bdev_uring_delete", name="u")


if __name__ == "__main__":
    unittest.main()
