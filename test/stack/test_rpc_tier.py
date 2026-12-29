# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""The contract of the tier RPCs, and of those of the lvol that place its clusters."""

import errno
import os
import unittest

from contract import ContractTest
from node import ACTIVE, CLUSTER_BLOCKS, DEGRADED, MD_BLOCKS, RETIRED
from nvmf_tcp import Host, Volume, export
from stack import BLOCK, MIB, bdev, free_port

SIZE = 64 * MIB
UNKNOWN = (errno.ENODEV, {"name": "nobody"})
UUID = "00112233445566778899aabbccddeeff"
HUGE = (1 << 64) - 1
WHOLE = {"part_uuid": "", "part_start_lba": 0, "part_size_blocks": 0}
IDENTITY = [(errno.EINVAL, {"part_uuid": "abc"}), (errno.EINVAL, {"part_uuid": UUID.upper()}),
            # a partition has a place, a whole disk has none
            (errno.EINVAL, {"part_uuid": UUID}), (errno.EINVAL, {"part_size_blocks": 5})]


class Tier(ContractTest):
    def setUp(self):
        super().setUp()
        self.tgt = self.target()
        self.rpc = self.tgt.rpc
        self.disks = [self.disk(f"d{i}", SIZE) for i in range(4)]
        for d in self.disks:
            d.plug(self.tgt)

    def ask(self, method, required=None, optional=None, refused=()):
        return self.contract(self.tgt, method, required, optional, refused)

    def bands(self):
        return {b["band_id"]: b for b in self.rpc("bdev_tier_get_bands", name="t")["bands"]}

    def format(self):
        # the metadata of an lvolstore of this size takes one cluster
        self.rpc("bdev_tier_create", name="t", md_num_blocks=CLUSTER_BLOCKS,
                 cluster_blocks=CLUSTER_BLOCKS)
        for i in range(3):
            self.rpc("bdev_tier_add_band", name="t", base_bdev_name=f"d{i}", tier=0, wwn=f"w{i}")
        self.rpc("bdev_tier_register", name="t")

    def test_life_of_a_tier(self):
        blank = self.ask("bdev_tier_read_sb", {"name": "d0"}, refused=[UNKNOWN])
        self.assertFalse(blank["valid"])
        create = {"name": "t", "md_num_blocks": MD_BLOCKS}
        self.ask("bdev_tier_create", create, {"cluster_blocks": CLUSTER_BLOCKS},
                 [(errno.EINVAL, {"md_num_blocks": 0}), (errno.EINVAL, {"md_num_blocks": HUGE}),
                  (errno.EINVAL, {"cluster_blocks": 1})])
        self.refused(errno.EEXIST, self.tgt, "bdev_tier_create", **create)
        self.refused(errno.EINVAL, self.tgt, "bdev_tier_register", name="t")
        small = self.disk("small", 2 * MIB)
        small.plug(self.tgt)
        band = {"name": "t", "base_bdev_name": "d0", "tier": 0}
        self.ask("bdev_tier_add_band", band, {"wwn": "w0", "serial": "s0", **WHOLE},
                 [UNKNOWN, (errno.ENODEV, {"base_bdev_name": "nobody"}),
                  (errno.EINVAL, {"tier": 9}), (errno.ENOSPC, {"base_bdev_name": "small"}),
                  *IDENTITY])
        second = {**band, "base_bdev_name": "d1", "wwn": "w1"}
        self.refused(errno.ENOTUNIQ, self.tgt, "bdev_tier_add_band", **{**second, "wwn": "w0"})
        self.rpc("bdev_tier_add_band", **second)
        self.rpc("bdev_tier_add_band", **{**band, "base_bdev_name": "d2", "wwn": "w2",
                                          "part_uuid": UUID, "part_start_lba": 7,
                                          "part_size_blocks": 9})
        self.refused(errno.ENOTUNIQ, self.tgt, "bdev_tier_add_band",
                     **{**band, "base_bdev_name": "d3", "wwn": "w3", "part_uuid": UUID,
                        "part_start_lba": 1, "part_size_blocks": 2})
        self.assertIsNone(bdev(self.tgt, "t"))
        self.ask("bdev_tier_register", {"name": "t"}, refused=[UNKNOWN])
        self.assertIsNotNone(bdev(self.tgt, "t"))
        self.refused(errno.EEXIST, self.tgt, "bdev_tier_register", name="t")
        self.refused(errno.EBUSY, self.tgt, "bdev_tier_add_band",
                     **{**band, "base_bdev_name": "d3", "wwn": "w3"})
        bands = self.ask("bdev_tier_get_bands", {"name": "t"}, refused=[UNKNOWN])["bands"]
        self.assertEqual([(b["band_id"], b["wwn"], b["state"], b["part_uuid"], b["usage_valid"])
                          for b in bands],
                         [(0, "w0", ACTIVE, "", False), (1, "w1", ACTIVE, "", False),
                          (2, "w2", ACTIVE, UUID, False)])

        # ── Its bands leave ──
        self.ask("bdev_tier_retire_band", {"name": "t", "band_id": 2},
                 refused=[UNKNOWN, (errno.ENODEV, {"band_id": 7}), (errno.EBUSY, {"band_id": 0})])
        self.rpc("bdev_tier_retire_band", name="t", band_id=2)
        self.assertEqual(self.bands()[2]["state"], RETIRED)
        sb = [self.rpc("bdev_tier_read_sb", name=d) for d in ("d0", "d1", "d3")]
        self.assertEqual([s["valid"] for s in sb], [True, True, False])
        self.assertEqual(sb[0]["generation_uuid"], sb[1]["generation_uuid"])
        self.ask("bdev_tier_delete", {"name": "t"}, refused=[UNKNOWN])
        self.assertIsNone(bdev(self.tgt, "t"))
        self.refused(errno.ENODEV, self.tgt, "bdev_tier_delete", name="t")
        # its disks are free at once
        self.assertFalse(bdev(self.tgt, "d0")["claimed"])

        # ── And it is assembled again ──
        self.rpc("bdev_tier_create", cluster_blocks=CLUSTER_BLOCKS, **create)
        stored = {b["band_id"]: b for b in max(sb[:2], key=lambda s: s["seq"])["bands"]}

        def place(i, **change):
            b = stored[i]
            return {"name": "t", "base_bdev_name": f"d{i}", "band_id": i, "tier": b["tier"],
                    "lba_start": b["lba_start"], "num_blocks": b["num_blocks"], "wwn": f"w{i}",
                    "state": b["state"], "is_md": i < 2, **change}

        whole = place(0)
        required = {k: whole.pop(k) for k in
                    ("name", "base_bdev_name", "band_id", "tier", "lba_start", "num_blocks")}
        self.ask("bdev_tier_assemble_band", required, {**whole, "serial": "s0", **WHOLE},
                 [UNKNOWN, (errno.ENODEV, {"base_bdev_name": "nobody"}),
                  (errno.EINVAL, {"tier": 9}), (errno.EINVAL, {"band_id": 64}),
                  (errno.EINVAL, {"state": 3}), (errno.EINVAL, {"num_blocks": 0}),
                  # beyond the end of the disk
                  (errno.ENOSPC, {"num_blocks": SIZE // BLOCK}), *IDENTITY])
        # the same request again is told from another one that is wrong
        self.refused(errno.EEXIST, self.tgt, "bdev_tier_assemble_band", **place(0))
        self.refused(errno.ENOTUNIQ, self.tgt, "bdev_tier_assemble_band", **place(1, wwn="w0"))
        self.refused(errno.EADDRINUSE, self.tgt, "bdev_tier_assemble_band",
                     **place(1, lba_start=stored[0]["lba_start"]))
        self.rpc("bdev_tier_assemble_band", **place(1, state=DEGRADED))
        self.refused(errno.EPROTO, self.tgt, "bdev_tier_add_band",
                     **{**band, "base_bdev_name": "d3", "wwn": "w3"})
        self.rpc("bdev_tier_register", name="t")
        self.refused(errno.EBUSY, self.tgt, "bdev_tier_assemble_band", **place(2))
        # the band that nobody assembled is known all the same
        self.assertEqual({i: b["state"] for i, b in self.bands().items()},
                         {0: ACTIVE, 1: DEGRADED, 2: RETIRED})
        self.ask("bdev_tier_resync_md", {"name": "t", "band_id": 1},
                 refused=[UNKNOWN, (errno.ENODEV, {"band_id": 7}), (errno.ENODEV, {"band_id": 2})])
        self.assertEqual(self.bands()[1]["state"], ACTIVE)

    def test_capabilities(self):
        said = self.ask("evariops_get_capabilities")
        self.assertEqual(said["single_reactor_assumed"], False)
        self.assertEqual(set(said["methods"]) - set(self.rpc("rpc_get_methods")), set())
        self.assertEqual(said["boot_id"], self.rpc("evariops_get_capabilities")["boot_id"])
        self.tgt.stop()
        self.tgt.start()
        self.assertNotEqual(said["boot_id"], self.tgt.rpc("evariops_get_capabilities")["boot_id"])

    def test_clusters_of_an_lvol(self):
        self.format()
        self.rpc("bdev_tier_create", name="other", md_num_blocks=MD_BLOCKS,
                 cluster_blocks=CLUSTER_BLOCKS)
        self.rpc("bdev_tier_add_band", name="other", base_bdev_name="d3", tier=0, wwn="w3")
        self.rpc("bdev_tier_register", name="other")
        self.rpc("bdev_lvol_create_lvstore", bdev_name="t", lvs_name="lvs", cluster_sz=MIB)
        self.rpc("bdev_lvol_create", lvol_name="v", size_in_mib=32, lvs_name="lvs",
                 thin_provision=True)
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:v", "lvs/v")
        vol = Volume(32 * MIB, self.rng)
        vol.host = Host(port, "nqn.2026-12.io.evariops:v")
        for c in (0, 1, 2, 5, 6):
            vol.write(c * CLUSTER_BLOCKS, 9)

        name = {"name": "lvs/v"}
        got = self.ask("bdev_lvol_get_allocated_ranges", name,
                       {"offset_bytes": 0, "max_ranges": 100}, [UNKNOWN])
        self.assertEqual([(r["offset_bytes"] // MIB, r["length_bytes"] // MIB)
                          for r in got["ranges"]], [(0, 3), (5, 2)])
        place = self.ask("bdev_lvol_get_cluster_placement", name,
                         {"start_cluster": 0, "max_clusters": 100}, [UNKNOWN])
        self.assertEqual([c["index"] for c in place["clusters"]], [0, 1, 2, 5, 6])
        lba = {c["index"]: c["lba"] for c in place["clusters"]}

        def band(cluster):
            at = {c["index"]: c["lba"] for c in self.rpc(
                "bdev_lvol_get_cluster_placement", **name)["clusters"]}[cluster]
            return next(i for i, b in self.bands().items()
                        if b["lba_start"] <= at < b["lba_start"] + b["num_blocks"])

        def window(i):
            b = self.bands()[i]
            return {"dst_lba_start": b["lba_start"], "dst_lba_count": b["num_blocks"]}

        # ── Moved ──
        start = window(2)
        elsewhere = [UNKNOWN, (errno.ENODEV, {"tier_name": "nobody"}),
                     (errno.EINVAL, {"tier_name": "other"})]
        one = {**name, "tier_name": "t", "cluster_num": 1, **start}
        wrong = [*elsewhere, (errno.ENOENT, {"cluster_num": 3}),
                 (errno.EINVAL, {"dst_lba_start": HUGE - 5}),
                 # no whole cluster in the window
                 (errno.ENOSPC, {"dst_lba_count": CLUSTER_BLOCKS - 1})]
        self.ask("bdev_lvol_relocate_cluster", one, refused=wrong)
        self.assertEqual(band(1), 2)

        def items(*clusters, **change):
            return {"clusters": [{"cluster_num": c, **start, **change} for c in clusters]}

        many = {**name, "tier_name": "t", **items(0, 2)}
        lists = [(errno.EINVAL, {"clusters": []}), (errno.ENOENT, items(*[3] * 1000)),
                 (errno.EINVAL, items(0, stray=1)), (errno.ENOENT, items(3, 0))]
        done = self.ask("bdev_lvol_relocate_clusters", many, {"verify": True},
                        [*elsewhere, *lists])
        self.assertEqual(done, {"relocated": 2, "requested": 2, "error": 0})
        # what is wrong after the first one is told with what was done
        done = self.rpc("bdev_lvol_relocate_clusters", **{**many, **items(5, 3, 6)})
        self.assertEqual(done, {"relocated": 1, "requested": 3, "error": -errno.ENOENT})
        self.assertEqual([band(c) for c in (0, 1, 2, 5)], [2] * 4)
        vol.check(self)

        # ── Quiesced ──
        self.refused(errno.ENOENT, self.tgt, "bdev_lvol_unquiesce", **name)
        self.ask("bdev_lvol_quiesce", name, {"ttl_ms": 9000},
                 [UNKNOWN, (errno.EINVAL, {"ttl_ms": 0}), (errno.EINVAL, {"ttl_ms": 1 << 30})])
        self.refused(errno.EALREADY, self.tgt, "bdev_lvol_quiesce", **name)
        held = vol.host.start(0x02, 0, BLOCK)
        with self.assertRaises(TimeoutError):
            vol.host.wait(held, 0.3)
        self.ask("bdev_lvol_unquiesce", name, refused=[(errno.ENOENT, {"name": "nobody"})])
        vol.host.wait(held)

        # ── The disk under four of them dies ──
        self.refused(errno.EINVAL, self.tgt, "bdev_tier_resync_md", name="t", band_id=2)
        self.refused(errno.EINVAL, self.tgt, "bdev_lvol_remap_cluster", **{**one, **window(1)})
        self.disks[2].unplug(self.tgt)
        self.until("the band is degraded", lambda: self.bands()[2]["state"] == DEGRADED)
        start = window(1)
        one = {**one, **start}
        wrong = [*elsewhere, (errno.ENOENT, {"cluster_num": 3}),
                 (errno.EINVAL, {"cluster_num": 6}), (errno.EINVAL, window(2)),
                 (errno.ENOSPC, {"dst_lba_count": CLUSTER_BLOCKS - 1})]
        self.ask("bdev_lvol_remap_cluster", one, refused=wrong)
        lists = [(errno.EINVAL, {"clusters": []}), (errno.ENOENT, items(*[3] * 1000)),
                 (errno.EINVAL, items(0, stray=1)), (errno.EINVAL, items(6, 0))]
        done = self.ask("bdev_lvol_remap_clusters", {**many, **items(0, 2)},
                        refused=[*elsewhere, *lists])
        self.assertEqual(done, {"remapped": 2, "requested": 2, "error": 0})
        self.assertEqual([band(c) for c in (0, 1, 2)], [1] * 3)
        place = self.rpc("bdev_lvol_get_cluster_placement", **name)
        self.assertEqual((place["num_lost_clusters"],
                          [c["index"] for c in place["clusters"] if c.get("lost")]), (3, [0, 1, 2]))
        self.refused(errno.ENODATA, self.tgt, "bdev_lvol_relocate_cluster", **one)
        for c in range(3):
            vol.host.write(c * MIB, bytes(MIB))
        self.assertEqual(self.rpc("bdev_lvol_get_cluster_placement",
                                  **name)["num_lost_clusters"], 0)

        # ── A snapshot keeps its clusters where they are ──
        self.rpc("bdev_lvol_snapshot", lvol_name="lvs/v", snapshot_name="s")
        for method in ("bdev_lvol_relocate_cluster", "bdev_lvol_remap_cluster"):
            self.refused(errno.EBUSY, self.tgt, method, **{**one, "name": "lvs/s"})
        for method in ("bdev_lvol_relocate_clusters", "bdev_lvol_remap_clusters"):
            self.refused(errno.EBUSY, self.tgt, method, **{**many, "name": "lvs/s"})
        self.assertNotEqual(lba, {})
        vol.host.close()

    def test_inflate_by_steps(self):
        self.format()
        self.rpc("bdev_lvol_create_lvstore", bdev_name="t", lvs_name="lvs", cluster_sz=MIB)
        self.rpc("bdev_lvol_create", lvol_name="v", size_in_mib=8, lvs_name="lvs",
                 thin_provision=True)
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:v", "lvs/v")
        vol = Volume(8 * MIB, self.rng)
        vol.host = Host(port, "nqn.2026-12.io.evariops:v")
        for c in range(5):
            vol.write(c * CLUSTER_BLOCKS, 9)
        self.rpc("bdev_lvol_snapshot", lvol_name="lvs/v", snapshot_name="s")

        def volume():
            return bdev(self.tgt, "lvs/v")["driver_specific"]["lvol"]

        # ── Detached from its snapshot, and written meanwhile ──
        name = {"name": "lvs/v"}
        step = self.ask("bdev_lvol_inflate_step", name,
                        {"decouple": True, "start_cluster": 0, "max_clusters": 2},
                        [UNKNOWN, (errno.ENODEV, {"name": "d3"})])
        # the first one is its own since the snapshot (0222)
        self.assertEqual(step, {"complete": False, "next_cluster": 3, "copied_clusters": 2})
        self.assertTrue(volume()["clone"])
        vol.write(3 * CLUSTER_BLOCKS, 9)
        copied = 0
        while not step["complete"]:
            step = self.rpc("bdev_lvol_inflate_step", decouple=True, max_clusters=1,
                            start_cluster=step["next_cluster"], **name)
            copied += step["copied_clusters"]
        self.assertEqual((copied, step["next_cluster"]), (1, 0))
        self.assertFalse(volume()["clone"])
        self.assertTrue(volume()["thin_provision"])
        self.refused(errno.EINVAL, self.tgt, "bdev_lvol_inflate_step", decouple=True, **name)
        self.rpc("bdev_lvol_delete", name="lvs/s")
        vol.check(self)

        # ── Then given all its clusters, in one step ──
        step = self.rpc("bdev_lvol_inflate_step", **name)
        self.assertEqual(step, {"complete": True, "next_cluster": 0, "copied_clusters": 3})
        self.assertFalse(volume()["thin_provision"])
        vol.check(self)
        vol.host.close()

    def test_delete_during_a_copy(self):
        """A volume that a copy reads is not deleted, nor the snapshot under it, and both stay within
        reach. The refusal came once the volume had left its store: its clusters were lost until the
        next load, that brought it back."""
        def free_clusters():
            return self.rpc("bdev_lvol_get_lvstores", lvs_name="lvs")[0]["free_clusters"]

        self.rpc("bdev_lvol_create_lvstore", bdev_name="d0", lvs_name="lvs", cluster_sz=MIB)
        free = free_clusters()
        self.rpc("bdev_lvol_create", lvol_name="v", size_in_mib=8, lvs_name="lvs",
                 thin_provision=True)
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:v", "lvs/v")
        vol = Volume(8 * MIB, self.rng)
        vol.host = Host(port, "nqn.2026-12.io.evariops:v")
        for snapshot in ("s1", "s2"):
            for c in range(5):
                vol.write(c * CLUSTER_BLOCKS, 9)
            self.rpc("bdev_lvol_snapshot", lvol_name="lvs/v", snapshot_name=snapshot)

        ms = 1000
        self.rpc("bdev_delay_create", base_bdev_name="d1", name="slow", avg_read_latency=0,
                 p99_read_latency=0, avg_write_latency=400 * ms, p99_write_latency=400 * ms)
        # bdev_delay_create answers while the bdev is still examined, open for writing: a copy to it
        # is refused until then, -EPERM.
        self.rpc("bdev_wait_for_examine")
        copy = self.rpc("bdev_lvol_start_shallow_copy", src_lvol_name="lvs/s2",
                        dst_bdev_name="slow")["operation_id"]
        for name in ("lvs/s2", "lvs/s1"):
            self.refused(errno.EBUSY, self.tgt, "bdev_lvol_delete", name=name)
            bdev(self.tgt, name)

        def state():
            return self.rpc("bdev_lvol_check_shallow_copy", operation_id=copy)["state"]
        self.assertEqual(state(), "in progress")
        self.until("the copy ends", lambda: state() != "in progress", 30)
        for name in ("lvs/s2", "lvs/s1"):
            self.rpc("bdev_lvol_delete", name=name)
        vol.check(self)
        vol.host.close()
        self.rpc("bdev_lvol_delete", name="lvs/v")
        self.assertEqual(free_clusters(), free)

    def test_flat_copy(self):
        """A snapshot of three layers is copied in one go, each cluster once, from the layer that has it."""
        def free_clusters():
            return self.rpc("bdev_lvol_get_lvstores", lvs_name="lvs")[0]["free_clusters"]

        def ends(copy):
            # the end of a copy is said once
            said = []

            def ended():
                said.append(self.rpc("bdev_lvol_check_shallow_copy", operation_id=copy))
                return said[-1]["state"] != "in progress"
            self.until("the copy ends", ended, 30)
            return said[-1]

        self.rpc("bdev_lvol_create_lvstore", bdev_name="d0", lvs_name="lvs", cluster_sz=MIB)
        free = free_clusters()
        self.rpc("bdev_lvol_create", lvol_name="v", size_in_mib=8, lvs_name="lvs",
                 thin_provision=True)
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:v", "lvs/v")
        vol = Volume(8 * MIB, self.rng)
        vol.host = Host(port, "nqn.2026-12.io.evariops:v")
        # 0 to 4 in the oldest, 0 to 2 in the next one, 0 in the last: 9 clusters for 5 that are read
        for snapshot, clusters in (("s1", 5), ("s2", 3), ("s3", 1)):
            for c in range(clusters):
                vol.write(c * CLUSTER_BLOCKS, CLUSTER_BLOCKS)
            self.rpc("bdev_lvol_snapshot", lvol_name="lvs/v", snapshot_name=snapshot)
        vol.host.close()
        self.rpc("nvmf_delete_subsystem", nqn="nqn.2026-12.io.evariops:v")
        self.rpc("bdev_lvol_create", lvol_name="d", size_in_mib=8, lvs_name="lvs",
                 thin_provision=True)
        self.rpc("bdev_lvol_create", lvol_name="small", size_in_mib=4, lvs_name="lvs",
                 thin_provision=True)

        copy = self.contract(self.tgt, "bdev_lvol_start_flat_copy",
                             {"src_lvol_name": "lvs/s3", "dst_bdev_name": "lvs/d"}, refused=(
                                 (errno.ENODEV, {"src_lvol_name": "lvs/none"}),
                                 (errno.ENODEV, {"dst_bdev_name": "none"})))["operation_id"]
        self.assertEqual(ends(copy), {"state": "complete", "copied_clusters": 5,
                                      "total_clusters": 5})
        # said once it has begun: a volume that is written, a destination too small
        for src, dst, err in (("lvs/v", "lvs/d", errno.EPERM), ("lvs/s3", "lvs/small", errno.EINVAL)):
            copy = self.rpc("bdev_lvol_start_flat_copy", src_lvol_name=src,
                            dst_bdev_name=dst)["operation_id"]
            failed = ends(copy)
            self.assertEqual((failed["state"], failed["copied_clusters"]), ("error", 0))
            self.assertEqual(failed["error"], os.strerror(err))
        self.assertEqual(bdev(self.tgt, "lvs/d")["driver_specific"]["lvol"]
                         ["num_allocated_clusters"], 5)
        # ended: neither side is held any more
        port = free_port()
        export(self.tgt, port, "nqn.2026-12.io.evariops:d", "lvs/d")
        vol.host = Host(port, "nqn.2026-12.io.evariops:d")
        vol.check(self)
        vol.host.close()
        for name in ("lvs/v", "lvs/s3", "lvs/s2", "lvs/s1", "lvs/small", "lvs/d"):
            self.rpc("bdev_lvol_delete", name=name)
        self.assertEqual(free_clusters(), free)

    def test_trim_of_what_is_free(self):
        """A disk that was full of something is given back all that no volume has, by steps, and keeps
        what one has."""
        old = self.disk("old", SIZE)
        with open(old.path, "r+b") as f:
            f.write(b"\xee" * SIZE)
        self.rpc("bdev_aio_create", name="old", filename=old.path, block_size=BLOCK, fallocate=True)
        uuid = self.rpc("bdev_lvol_create_lvstore", bdev_name="old", lvs_name="lvs", cluster_sz=MIB,
                        clear_method="none")
        self.rpc("bdev_lvol_create_lvstore", bdev_name="d0", lvs_name="deaf", cluster_sz=MIB)
        self.rpc("bdev_lvol_create", lvol_name="v", size_in_mib=8, lvs_name="lvs",
                 thin_provision=True)
        nqn = "nqn.2026-12.io.evariops:v"
        port = free_port()
        export(self.tgt, port, nqn, "lvs/v")
        vol = Volume(8 * MIB, self.rng)
        vol.host = Host(port, nqn)
        for c in range(0, 8, 2):
            vol.write(c * CLUSTER_BLOCKS, CLUSTER_BLOCKS)

        def held():
            return os.stat(old.path).st_blocks * 512

        def free():
            return next(s for s in self.rpc("bdev_lvol_get_lvstores")
                        if s["name"] == "lvs")["free_clusters"]
        before, total = held(), free()
        self.assertGreater(total, 40)
        step = self.ask("bdev_lvol_trim_free", optional={"lvs_name": "lvs", "start_cluster": 0,
                                                         "max_clusters": 10},
                        refused=[(errno.EINVAL, {"lvs_name": None}), (errno.EINVAL, {"uuid": uuid}),
                                 (errno.EINVAL, {"max_clusters": 0}),
                                 (errno.ENODEV, {"lvs_name": "nobody"}),
                                 # a disk that takes no unmap
                                 (errno.ENOTSUP, {"lvs_name": "deaf"})])
        self.assertEqual(step["trimmed_clusters"], 10)
        trimmed = 10
        while step["next_cluster"]:
            vol.write(self.rng.randrange(4) * 2 * CLUSTER_BLOCKS, 9)
            step = self.rpc("bdev_lvol_trim_free", uuid=uuid, start_cluster=step["next_cluster"],
                            max_clusters=10)
            self.assertLessEqual(step["trimmed_clusters"], 10)
            trimmed += step["trimmed_clusters"]
        self.assertEqual((trimmed, free()), (total, total))
        self.assertLessEqual(held(), before - total * MIB)
        vol.check(self)
        vol.host.close()

    def test_layers_deleted_during_a_flat_copy(self):
        """A flat copy reads all the layers until its end. Those under the snapshot are deleted in the
        meantime, but for the one it stands on, and the copy is the snapshot as it was."""
        self.rpc("bdev_lvol_create_lvstore", bdev_name="d0", lvs_name="lvs", cluster_sz=MIB)
        self.rpc("bdev_lvol_create", lvol_name="v", size_in_mib=8, lvs_name="lvs",
                 thin_provision=True)
        nqn = "nqn.2026-12.io.evariops:v"
        port = free_port()
        export(self.tgt, port, nqn, "lvs/v")
        vol = Volume(8 * MIB, self.rng)
        vol.host = Host(port, nqn)
        # each layer has a cluster that none after it has, and one that all have
        for i in range(4):
            for c in (0, 1 + i, 5 + i % 3):
                vol.write(c * CLUSTER_BLOCKS, CLUSTER_BLOCKS)
            self.rpc("bdev_lvol_snapshot", lvol_name="lvs/v", snapshot_name=f"s{i}")
        vol.host.close()

        ms = 1000
        self.rpc("bdev_delay_create", base_bdev_name="d1", name="slow", avg_read_latency=0,
                 p99_read_latency=0, avg_write_latency=300 * ms, p99_write_latency=300 * ms)
        self.rpc("bdev_wait_for_examine")
        copy = self.rpc("bdev_lvol_start_flat_copy", src_lvol_name="lvs/s3",
                        dst_bdev_name="slow")["operation_id"]

        def status():
            return self.rpc("bdev_lvol_check_shallow_copy", operation_id=copy)
        self.refused(errno.EBUSY, self.tgt, "bdev_lvol_delete", name="lvs/s3")
        self.refused(errno.EBUSY, self.tgt, "bdev_lvol_delete", name="lvs/s2")
        self.until("a cluster is copied", lambda: status()["copied_clusters"] >= 1, 10)
        for name in ("lvs/s1", "lvs/s0"):
            self.rpc("bdev_lvol_delete", name=name)
        self.assertEqual(status()["state"], "in progress")
        said = []
        self.until("the copy ends",
                   lambda: said.append(status()) or said[-1]["state"] != "in progress", 30)
        self.assertEqual((said[-1]["state"], said[-1]["copied_clusters"]), ("complete", 8))

        self.rpc("bdev_delay_delete", name="slow")
        nqn = "nqn.2026-12.io.evariops:d1"
        port = free_port()
        export(self.tgt, port, nqn, "d1")
        vol.host = Host(port, nqn)
        vol.check(self)
        vol.host.close()


if __name__ == "__main__":
    unittest.main()
