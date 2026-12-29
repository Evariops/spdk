# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""The whole stack: a volume of two legs on two nodes. Each leg is an lvol on a tier; the
node of the volume joins its own over LOCAL and the other over TCP, in a raid1 with a cbt on
top, which it exports to the host. Then its parts are lost, one after the other."""

import errno
import time
import unittest
import uuid

from node import MIB, Node
from nvmf_tcp import WRITE, Host, NvmeError, Volume, export
from stack import BLOCK, RpcError, StackTest, bdev, free_port

SIZE = 64 * MIB
LINEAGE = "5b1fa3c2-0000-4000-8000-000000000001"


class ReplicatedVolume(StackTest):
    def setUp(self):
        super().setUp()
        self.a = Node(self, "a", ["d0", "d1", "d2"])
        self.b = Node(self, "b", ["d0", "d1", "d2"])
        self.ids = {self.a: uuid.uuid4(), self.b: uuid.uuid4()}
        for n in (self.a, self.b):
            n.format()
            n.create_lvol("leg", SIZE // MIB)
        self.view = 0
        # how long the raid waits for a leg that is lost
        self.patience = {"ctrlr_loss_timeout_sec": 1, "fast_io_fail_timeout_sec": 0}
        # the raid keeps the first MiB of each leg for its superblock
        self.vol = Volume(SIZE - MIB, self.rng)
        self.serve_leg(self.a)
        self.serve_leg(self.b)
        self.create()

    @property
    def rpc(self):
        return self.a.rpc

    # ── What the control plane does ──

    def serve_leg(self, node):
        port = free_port()
        nqn = f"nqn.2026-12.io.evariops:leg.{node.name}"
        if node is self.a:
            node.rpc("nvmf_create_transport", trtype="LOCAL")
            export(node.tgt, port, nqn, "lvs/leg", self.ids[node], listen=False)
            self.address = {"trtype": "LOCAL", "traddr": "a", "trsvcid": "1"}
            node.rpc("nvmf_subsystem_add_listener", nqn=nqn, listen_address=self.address)
        else:
            export(node.tgt, port, nqn, "lvs/leg", self.ids[node])
            self.port_b = port

    def attach(self, node):
        """Joins the leg of a node. Its bdev takes the name <node>n1."""
        where = self.address if node is self.a else {
            "trtype": "TCP", "adrfam": "IPv4", "traddr": "127.0.0.1", "trsvcid": str(self.port_b)}
        self.rpc("bdev_nvme_attach_controller", name=node.name, reconnect_delay_sec=1,
                 **self.patience,
                 subnqn=f"nqn.2026-12.io.evariops:leg.{node.name}", **where)
        self.until(f"the leg of {node.name}", lambda: bdev(self.a.tgt, node.name + "n1"))

    def create(self, legs=None):
        """The raid of the next view, its cbt, and the host of the volume."""
        self.view += 1
        for n in legs or (self.a, self.b):
            self.attach(n)
        self.rpc("bdev_raid_create", name="r", raid_level="raid1", superblock=True,
                 base_bdevs=[n.name + "n1" for n in legs or (self.a, self.b)],
                 incarnation=f"i{self.view}", lineage=LINEAGE, view_epoch=self.view)
        self.rpc("bdev_raid_journal_view_epoch", name="r", view_epoch=self.view,
                 expected_incarnation=f"i{self.view}", lineage=LINEAGE)
        self.rpc("bdev_cbt_create", base_bdev_name="r", name="vol", chunk_size_kb=64)
        port = free_port()
        export(self.a.tgt, port, "nqn.2026-12.io.evariops:vol", "vol")
        self.vol.host = Host(port, "nqn.2026-12.io.evariops:vol")

    def members(self):
        """The state of each leg that is there."""
        raid = bdev(self.a.tgt, "r")["driver_specific"]["raid"]
        return {m["name"]: m["state"] for m in raid["base_bdevs_list"]
                if m["name"] and m["state"] != "absent"}

    def epochs(self):
        return self.rpc("bdev_cbt_epoch_list", name="vol")["epochs"]

    def rejoin(self, node, token):
        """The seeded path of the contract: attach write-only, freeze, copy the delta, and only
        then let go of it."""
        name = node.name + "n1"
        epoch = self.epochs()[0]["epoch_id"]
        self.attach(node)
        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev=name, write_only=True)
        self.until("the leg is write-only", lambda: self.members().get(name) == "write_only")
        # not frozen since the leg came: its delta would lack what was written meanwhile
        self.refused(errno.EINVAL, self.a.tgt, "bdev_raid_start_seeded_rebuild_from_epoch",
                     name="r", base_bdev=name, cbt_bdev="vol", epoch_id=epoch)
        self.vol.write_some(10)
        self.rpc("bdev_cbt_epoch_freeze", name="vol", epoch_id=epoch)
        dirty = self.rpc("bdev_cbt_epoch_get_dirty_ranges", name="vol", epoch_id=epoch)
        self.refused(errno.EPERM, self.a.tgt, "bdev_cbt_epoch_close", name="vol", epoch_id=epoch,
                     mode="consumed", rebuild_token=token)
        self.rpc("bdev_raid_start_seeded_rebuild_from_epoch", name="r", base_bdev=name,
                 cbt_bdev="vol", epoch_id=epoch, rebuild_token=token,
                 expected_incarnation=f"i{self.view}")
        # the host goes on writing meanwhile
        self.vol.write_some(30)
        outcome = self.until("the end of the rebuild", lambda: self.finished(token))
        self.assertEqual((outcome["state"], outcome["verified"]), ("succeeded", True))
        # it copied the delta, not the volume
        self.assertLessEqual(outcome["bytes"], sum(r["length_blocks"] for r in dirty["ranges"]) *
                             BLOCK)
        self.assertEqual(self.members()[name], "configured")
        self.rpc("bdev_cbt_epoch_close", name="vol", epoch_id=epoch, mode="consumed",
                 rebuild_token=token)
        self.assertEqual(self.epochs(), [])

    def finished(self, token):
        outcome = self.rpc("bdev_raid_get_rebuild_outcomes", token=token)
        outcome = [o for o in outcome if o["token"] == token]
        return outcome[0] if outcome and outcome[0]["finished_at"] else None

    def verify(self):
        try:
            return self.rpc("bdev_raid_verify_ranges", name="r")
        except RpcError as e:
            if e.says(errno.EBUSY):
                return None
            raise

    def check_legs_agree(self):
        # the process that promoted a leg may take a moment to end
        r = self.until("the raid is free", self.verify)
        self.assertEqual((r["mode"], r["divergent_blocks"], r["verified_blocks"]),
                         ("copy-compare", 0, self.vol.blocks))

    # ── What happens to it ──

    def test_the_other_node_dies_and_comes_back(self):
        """The host sees nothing. The return of the leg copies what it missed, no more."""
        self.vol.write_some(200)
        self.check_legs_agree()
        for round_ in range(2):
            self.b.tgt.kill()
            self.assertEqual(self.vol.write_some(30), 30)
            self.until("the leg is ejected", lambda: "bn1" not in self.members())
            # the raid opened the round itself, for that member
            self.assertEqual(len(self.epochs()), 1)
            self.assertEqual(self.vol.write_some(30), 30)
            self.until("the controller is given up", lambda: bdev(self.a.tgt, "bn1") is None)
            self.b.reassemble()
            self.serve_leg(self.b)
            self.rejoin(self.b, f"round-{round_}")
            self.check_legs_agree()
            self.vol.check(self)

    def test_the_other_node_dies_during_its_rebuild(self):
        """The host writes where the leg was already copied: these writes fail on it."""
        self.vol.write_some(100)
        self.rpc("bdev_raid_remove_base_bdev", name="bn1")
        self.rpc("bdev_raid_set_envelopes", rebuild_nominal_mb_sec=8)
        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="bn1")
        copied = 2 * MIB // BLOCK
        self.until("the first windows are copied", lambda: self.rebuilt() > copied)
        self.b.tgt.kill()
        self.assertEqual(self.vol.write_some(30, (0, copied)), 30)
        self.until("the leg is ejected", lambda: "bn1" not in self.members())
        self.assertEqual(self.vol.write_some(30), 30)
        self.vol.check(self)

    def rebuilt(self):
        """How many blocks the rebuild under way has copied."""
        raid = bdev(self.a.tgt, "r")["driver_specific"]["raid"]
        return raid["process"]["progress"]["blocks"] if "process" in raid else 0

    def test_the_other_node_hangs(self):
        """Its connections stay up and nobody answers. The detach of the leg ends the wait of the
        host, and leaves nothing of the leg behind."""
        self.vol.write_some(20)
        with self.b.tgt.hung():
            values, data = self.vol.payload(0, 8)
            command = self.vol.host.start(WRITE, 0, len(data), data)
            with self.assertRaises(TimeoutError):
                self.vol.host.wait(command, 1)
            self.rpc("bdev_nvme_detach_controller", name="b")
            self.vol.host.wait(command, 1)
            self.vol.spread(0, values, True)
            self.assertNotIn("bn1", self.members())
            self.assertIsNone(bdev(self.a.tgt, "bn1"))
            self.assertEqual(self.vol.write_some(20), 20)
        self.vol.check(self)

    def test_the_node_of_the_volume_dies(self):
        """The volume is made again from both legs: every acknowledged write is there. Then
        from the leg that stayed, and the one behind is not let in."""
        self.vol.write_some(100)
        # the leg of b does not get the last writes
        with self.b.tgt.hung():
            self.assertEqual(self.vol.crash_writes(self.vol.anywhere(16, 8), 8, 0.5), 0)
            self.a.tgt.kill()
        self.a.reassemble()
        self.serve_leg(self.a)
        self.create()
        self.assertEqual(self.members(), {"an1": "configured", "bn1": "configured"})
        # what the host reads there once, it reads for good, whatever leg serves it later
        self.vol.check(self)
        self.check_legs_agree()
        self.vol.check(self)

        # one leg out, writes, and the death of the node: the leg out is behind
        self.rpc("bdev_raid_remove_base_bdev", name="bn1", expected_incarnation=f"i{self.view}")
        self.assertEqual(self.vol.write_some(50), 50)
        self.a.tgt.kill()
        self.a.reassemble()
        self.serve_leg(self.a)
        self.create()
        self.assertEqual(self.members(), {"an1": "configured"})
        self.vol.check(self)
        # what it missed was tracked by the target that died: an epoch opened now lacks it
        self.rpc("bdev_cbt_epoch_open", name="vol", epoch_id="late", generation=1,
                 stale_backend_id=str(self.ids[self.b]))
        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="bn1", write_only=True)
        self.until("the leg is write-only", lambda: self.members().get("bn1") == "write_only")
        self.rpc("bdev_cbt_epoch_freeze", name="vol", epoch_id="late")
        self.refused(errno.ENODATA, self.a.tgt, "bdev_raid_start_seeded_rebuild_from_epoch",
                     name="r", base_bdev="bn1", cbt_bdev="vol", epoch_id="late")
        self.rpc("bdev_cbt_epoch_close", name="vol", epoch_id="late")
        self.rpc("bdev_raid_remove_base_bdev", name="bn1")
        self.until("the leg is out", lambda: "bn1" not in self.members())
        # a full rebuild brings it back
        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="bn1")
        self.vol.write_some(50)
        self.until("the leg is rebuilt", lambda: self.members().get("bn1") == "configured")
        self.check_legs_agree()
        self.vol.check(self)

    def test_a_disk_dies_under_a_leg(self):
        """The clusters of the dead disk are remapped, then filled from the other leg."""
        self.vol.write_some(200)
        r = self.rpc("bdev_lvol_get_cluster_placement", name="lvs/leg")
        moved = [c["index"] for c in r["clusters"]][:12]
        lba, n = self.a.window(2)
        self.rpc("bdev_lvol_relocate_clusters", name="lvs/leg", tier_name="tier", clusters=[
            {"cluster_num": c, "dst_lba_start": lba, "dst_lba_count": n} for c in moved])
        self.vol.write_some(30)
        self.a.disks["d2"].unplug(self.a.tgt)
        # served by the other leg, reads and writes
        self.vol.check(self)
        self.assertEqual(self.members().get("bn1"), "configured")
        lba, n = self.a.window(1)
        r = self.rpc("bdev_lvol_remap_clusters", name="lvs/leg", tier_name="tier", clusters=[
            {"cluster_num": c, "dst_lba_start": lba, "dst_lba_count": n} for c in moved])
        self.assertEqual((r["remapped"], r["error"]), (len(moved), 0))
        lost = self.rpc("bdev_lvol_get_cluster_placement", name="lvs/leg")["num_lost_clusters"]
        self.assertGreater(lost, 0)
        if "an1" in self.members():
            self.rpc("bdev_raid_rebuild_ranges", name="r", ranges=[
                {"start_lba": c * MIB // BLOCK, "num_blocks": MIB // BLOCK} for c in moved])
            after = self.rpc("bdev_lvol_get_cluster_placement", name="lvs/leg")
            self.assertEqual(after["num_lost_clusters"], 0)
            self.check_legs_agree()
        self.vol.check(self)

    def test_silent_corruption(self):
        """A leg whose disk lies is found by the verification, at the right place. The leg is
        then rebuilt from the other one."""
        self.vol.write_some(100)
        self.vol.host.flush()
        self.check_legs_agree()
        block = min(self.vol.may_hold)
        disk = self.b.disks["d0"]
        disk.corrupt(self.find(disk, next(iter(self.vol.may_hold[block])) * (BLOCK // 16)))
        read = self.bytes_read("bn1")
        r = self.rpc("bdev_raid_verify_ranges", name="r")
        # its target told its checksums, and sent none of its blocks
        self.assertEqual(self.bytes_read("bn1"), read)
        self.assertEqual(len(r["divergent_ranges"]), 1)
        found = r["divergent_ranges"][0]
        self.assertTrue(found["start_lba"] <= block < found["start_lba"] + found["num_blocks"],
                        (found, block))
        # found is not repaired: which leg is right is for the control plane to say
        self.assertEqual(self.rpc("bdev_raid_verify_ranges", name="r"), r)
        self.rpc("bdev_raid_remove_base_bdev", name="bn1")
        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="bn1")
        self.until("the leg is rebuilt", lambda: self.members().get("bn1") == "configured")
        self.check_legs_agree()
        self.vol.check(self)

    def bytes_read(self, bdev):
        return self.rpc("bdev_get_iostat", names=[bdev])["bdevs"][0]["bytes_read"]

    def find(self, disk, data):
        with open(disk.path, "rb") as f:
            at = 0
            while chunk := f.read(MIB):
                i = chunk.find(data)
                while i >= 0 and i % BLOCK:
                    i = chunk.find(data, i + 1)
                if i >= 0:
                    return at + i
                at += len(chunk)
        self.fail("the block is not on that disk")

    def test_a_stop_during_a_rebuild(self):
        """An orderly stop finds a rebuild under way, and the leg it copies from is served by
        the process that stops."""
        self.stop_during_a_rebuild()

    def test_a_stop_waits_for_no_leg(self):
        """The same, on a raid that waits 15 s for a leg to come back. That one goes with the process
        that stops, which has 5 s to end its threads: past them, SPDK aborts."""
        self.patience = {"ctrlr_loss_timeout_sec": 30, "fast_io_fail_timeout_sec": 15}
        self.a.tgt.stop()
        self.a.reassemble()
        self.serve_leg(self.a)
        self.create()
        self.assertLess(self.stop_during_a_rebuild(), 10)

    def stop_during_a_rebuild(self):
        """Returns how long the stop took, in seconds."""
        self.vol.write_some(100)
        self.rpc("bdev_raid_remove_base_bdev", name="bn1")
        self.vol.write_some(5)
        self.rpc("bdev_raid_set_envelopes", rebuild_nominal_mb_sec=4)
        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="bn1")
        self.until("the rebuild runs", lambda:
                   bdev(self.a.tgt, "r")["driver_specific"]["raid"].get("process"))
        began = time.monotonic()
        self.a.tgt.stop()
        took = time.monotonic() - began
        self.a.reassemble()
        self.serve_leg(self.a)
        self.create()
        # the leg half copied is not taken for a good one
        self.assertEqual(self.members(), {"an1": "configured"})
        self.vol.check(self)
        return took


if __name__ == "__main__":
    unittest.main()
