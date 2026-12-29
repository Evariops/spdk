# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""The contract of the raid RPCs."""

import errno
import shutil
import unittest

from contract import ContractTest
from nvmf_tcp import Host, Volume, export
from stack import BLOCK, KIB, MIB, bdev, free_port

SIZE = 32 * MIB
BLOCKS = SIZE // BLOCK
LINEAGE = "5b1fa3c2-0000-4000-8000-000000000001"
OTHER = "5b1fa3c2-0000-4000-8000-000000000002"
LONG = "x" * 300
UNKNOWN = (errno.ENODEV, {"name": "nobody"})
STALE = (errno.ESTALE, {"expected_incarnation": "another"})
NOT_A_MEMBER = (errno.ENODEV, {"base_bdev": "nobody"})


def blocks(*ranges, lba="start_lba", num="num_blocks"):
    return {"ranges": [{lba: a, num: n} for a, n in ranges]}


def seeds(*ranges):
    return blocks(*ranges, lba="offset_blocks", num="length_blocks")


class Raid(ContractTest):
    def setUp(self):
        super().setUp()
        self.tgt = self.target()
        self.rpc = self.tgt.rpc
        self.a, self.b, self.c, self.d = (self.disk(n, SIZE + MIB) for n in "abcd")
        for d in (self.a, self.b, self.c, self.d):
            d.plug(self.tgt)

    def ask(self, method, required=None, optional=None, refused=()):
        return self.contract(self.tgt, method, required, optional, refused)

    def raid(self, name="r"):
        found = [r for r in self.rpc("bdev_raid_get_bdevs", category="all") if r["name"] == name]
        return found[0] if found else None

    def members(self):
        raid = bdev(self.tgt, "r")["driver_specific"]["raid"]
        return {m["name"]: m for m in raid["base_bdevs_list"] if m["name"]}

    def states(self):
        return {n: m["state"] for n, m in self.members().items() if m["state"] != "absent"}

    def outcome(self, token):
        return self.rpc("bdev_raid_get_rebuild_outcomes", token=token)

    def finished(self, token):
        found = self.outcome(token)
        return found[0] if found and found[0]["finished_at"] else None

    def serve(self, name, size=SIZE):
        port = free_port()
        nqn = f"nqn.2026-12.io.evariops:{name}"
        export(self.tgt, port, nqn, name)
        vol = Volume(size, self.rng)
        vol.host = Host(port, nqn)
        return vol

    def restart(self):
        """The process dies, and its raid comes back from its superblocks, nobody's."""
        self.tgt.kill()
        self.tgt.start()
        self.rpc = self.tgt.rpc
        for d in (self.a, self.b, self.c, self.d):
            d.plug(self.tgt)

    def test_life_of_a_raid1(self):
        create = {"name": "r", "raid_level": "raid1", "base_bdevs": ["a", "b"], "incarnation": "i1"}
        view = {"superblock": True, "lineage": LINEAGE, "view_epoch": 5}
        self.ask("bdev_raid_create", create, view,
                 [(errno.EINVAL, {"incarnation": ""}), (errno.EINVAL, {"incarnation": "x" * 64}),
                  # a view is a raid1 with a superblock, of a volume, at an epoch
                  (errno.EINVAL, {"view_epoch": None}), (errno.EINVAL, {"lineage": None}),
                  (errno.EINVAL, {"superblock": False}),
                  (errno.EINVAL, {"raid_level": "raid0", "strip_size_kb": 64}),
                  (errno.EINVAL, {"force_restamp": True}),
                  (errno.EINVAL, {"expected_view_epoch": 4}),
                  (errno.ENODEV, {"base_bdevs": ["a", "nobody"]})])
        self.assertEqual(self.states(), {"a": "configured", "b": "configured"})
        self.refused(errno.EEXIST, self.tgt, "bdev_raid_create",
                     **{**create, "base_bdevs": ["c", "d"]})
        mine = {"expected_incarnation": "i1"}
        name = {"name": "r"}

        # ── Its owner ──
        journal = {**name, "view_epoch": 6, **mine}
        self.ask("bdev_raid_journal_view_epoch", journal, {"lineage": LINEAGE},
                 [UNKNOWN, STALE, (errno.EEXIST, {"lineage": OTHER}), (errno.EINVAL, {"view_epoch": 0}),
                  (errno.ESTALE, {"view_epoch": 4})])
        self.assertEqual([m["view_epoch"] for m in self.members().values()], [6, 6])
        self.ask("bdev_raid_set_read_preference", name, {"base_bdev": "b"}, [UNKNOWN, NOT_A_MEMBER])
        self.assertEqual({n: m["read_preferred"] for n, m in self.members().items()},
                         {"a": False, "b": True})
        self.rpc("bdev_raid_set_read_preference", **name)
        self.assertEqual({n: m["read_preferred"] for n, m in self.members().items()},
                         {"a": False, "b": False})

        self.ask("bdev_raid_settle", name, {}, [UNKNOWN])

        # ── What it serves ──
        vol = self.serve("r")
        self.refused(errno.ENODEV, self.tgt, "vbdev_nexus_get_heat", **name)
        self.ask("vbdev_nexus_enable_heat", name, {"region_mib": 1}, [UNKNOWN])
        for region in (2, 7):
            vol.write(region * MIB // BLOCK, 4)
        vol.check(self, blocks=range(2 * MIB // BLOCK, 2 * MIB // BLOCK + 4))
        heat = self.ask("vbdev_nexus_get_heat", name, {"start_region": 0, "max_regions": 100},
                        [UNKNOWN])
        self.assertEqual([(r["region"], r["writes"]) for r in heat["regions"]], [(2, 1), (7, 1)])
        self.ask("vbdev_nexus_disable_heat", name)
        self.refused(errno.ENODEV, self.tgt, "vbdev_nexus_get_heat", **name)
        for area in range(0, BLOCKS, 128):
            vol.write(area, 16)

        # ── The caps ──
        caps = {f"{what}_{when}_mb_sec": 0 for what in ("rebuild", "verify", "relocate")
                for when in ("nominal", "maintenance")}
        caps = {**caps, "verify_nominal_mb_sec": 3000, "rebuild_nominal_mb_sec": 4000,
                "max_concurrent_rebuilds": 2, "regime": "maintenance"}
        self.ask("bdev_raid_set_envelopes", None, caps, [(errno.EINVAL, {"regime": "whatever"})])
        said = self.ask("bdev_raid_get_envelopes")
        self.assertEqual({k: said[k] for k in caps}, caps)
        self.rpc("bdev_raid_set_envelopes", regime="nominal", verify_nominal_mb_sec=0,
                 rebuild_nominal_mb_sec=0)

        # ── Are the legs alike ──
        area = blocks((0, 256), (1024, 256))
        r = self.ask("bdev_raid_verify_ranges", name, {**area, **mine, "token": "v1"},
                     [UNKNOWN, STALE, (errno.EINVAL, blocks((0, 0))),
                      (errno.EINVAL, blocks((BLOCKS, 1))), (errno.EINVAL, blocks((1, BLOCKS))),
                      (errno.EINVAL, {"start_lba": 8}), (errno.ENAMETOOLONG, {"token": LONG})])
        self.assertEqual((r["mode"], r["verified_blocks"], r["divergent_blocks"]),
                         ("copy-compare", 512, 0))
        self.b.corrupt(MIB + 1030 * BLOCK)
        r = self.rpc("bdev_raid_verify_ranges", token="v2", **name, **area)
        self.assertEqual((r["divergent_blocks"] > 0, self.finished("v2")["state"]),
                         (True, "divergent"))
        seen = self.ask("bdev_raid_get_rebuild_outcomes", None, {"token": "v1"})
        self.assertEqual([(o["token"], o["raid_bdev"], o["state"]) for o in seen],
                         [("v1", "r", "succeeded")])
        self.assertEqual({o["token"] for o in self.rpc("bdev_raid_get_rebuild_outcomes")},
                         {"v1", "v2"})
        # a repair writes on every leg what one of them reads: here, the leg read first
        self.ask("bdev_raid_rebuild_ranges", {**name, **blocks((1024, 256))},
                 refused=[UNKNOWN, (errno.EINVAL, {"ranges": []}), (errno.EINVAL, blocks((0, 0))),
                          (errno.EINVAL, blocks((BLOCKS, 1))),
                          (errno.EINVAL, blocks((1, BLOCKS)))])
        self.assertEqual(self.rpc("bdev_raid_verify_ranges", **name)["divergent_blocks"], 0)
        vol.check(self)

        # ── A member leaves, and comes back ──
        self.ask("bdev_raid_remove_base_bdev", {"name": "b"}, mine,
                 [(errno.ENODEV, {"name": "c"}), STALE])
        self.assertEqual(self.states(), {"a": "configured"})
        self.refused(errno.EINVAL, self.tgt, "bdev_raid_verify_ranges", **name)
        self.refused(errno.ENODEV, self.tgt, "bdev_raid_rebuild_ranges", **name, **area)
        vol.write(300, 8)
        self.ask("bdev_raid_add_base_bdev", {"raid_bdev": "r", "base_bdev": "b"},
                 {"write_only": True, **mine},
                 [(errno.ENODEV, {"raid_bdev": "nobody"}), NOT_A_MEMBER, STALE,
                  # trusted, or to be rebuilt
                  (errno.EINVAL, {"skip_rebuild": True}), (errno.EPERM, {"base_bdev": "a"})])
        self.assertEqual(self.states(), {"a": "configured", "b": "write_only"})
        seeded = {**name, "base_bdev": "b", **seeds((512, 256), (256, 128))}
        self.ask("bdev_raid_start_seeded_rebuild", seeded, {**mine, "rebuild_token": "s1"},
                 [UNKNOWN, NOT_A_MEMBER, STALE, (errno.EINVAL, {"base_bdev": "a"}),
                  (errno.EINVAL, seeds((0, 0))), (errno.EINVAL, seeds((BLOCKS, 1))),
                  (errno.EINVAL, seeds((1, BLOCKS))), (errno.EINVAL, seeds((0, 9), (8, 1))),
                  (errno.ENAMETOOLONG, {"rebuild_token": LONG})])
        outcome = self.until("the end of the rebuild", lambda: self.finished("s1"))
        self.assertEqual((outcome["state"], outcome["verified"], outcome["base_bdev"]),
                         ("succeeded", True, "b"))
        self.until("the member serves", lambda: self.states()["b"] == "configured")
        self.assertEqual(self.until("the raid is free", self.verified)["divergent_blocks"], 0)

        # ── It ends, and leaves its disks as they are ──
        vol.host.close()
        self.refused(errno.EPERM, self.tgt, "bdev_raid_clear_superblock", base_bdev="a")
        self.ask("bdev_raid_delete", name, mine, [UNKNOWN, STALE])
        self.assertIsNone(self.raid())
        # another volume, an older view: the legs say no
        again = {**create, **view, "incarnation": "i2"}
        self.refused(errno.EEXIST, self.tgt, "bdev_raid_create", **{**again, "lineage": OTHER,
                                                                    "view_epoch": 9})
        self.refused(errno.EBUSY, self.tgt, "bdev_raid_create", **{**again, "view_epoch": 6})
        self.refused(errno.ESTALE, self.tgt, "bdev_raid_create",
                     **{**again, "force_restamp": True, "expected_view_epoch": 3})
        self.assertIsNone(self.raid())

        # ── The next view, in another process: the disks do not make the raid by themselves ──
        self.restart()
        self.assertIsNone(self.raid())
        self.rpc("bdev_raid_create", **{**again, "view_epoch": 7})
        self.assertEqual(self.states(), {"a": "configured", "b": "configured"})
        vol.host = self.serve("r").host
        vol.check(self)
        vol.host.close()
        self.rpc("bdev_raid_delete", name="r", expected_incarnation="i2")

        # ── A copy of a member takes its place ──
        self.a.unplug(self.tgt)
        self.b.unplug(self.tgt)
        shutil.copy(self.a.path, self.b.path)
        self.b.plug(self.tgt)
        copy = {"base_bdev": "b", "member_uuid": self.b.uuid, "source_uuid": self.a.uuid,
                "lineage": LINEAGE}
        self.ask("bdev_raid_restamp_copied_member", copy,
                 refused=[NOT_A_MEMBER, (errno.EINVAL, {"base_bdev": "c"}),
                          (errno.EEXIST, {"lineage": OTHER}), (errno.ENOENT, {"source_uuid": OTHER}),
                          (errno.ENOENT, {"source_uuid": self.b.uuid})])
        self.ask("bdev_raid_clear_superblock", {"base_bdev": "b"}, refused=[NOT_A_MEMBER])
        self.assertEqual(self.rpc("bdev_raid_clear_superblock", base_bdev="b"), {"cleared": False})
        self.assertEqual(self.b.read(0, 8), bytes(8))

    def verified(self):
        raid = bdev(self.tgt, "r")["driver_specific"]["raid"]
        return None if raid.get("process") else self.rpc("bdev_raid_verify_ranges", name="r")

    def test_claim(self):
        """A raid of no volume comes back from its superblocks, and is nobody's until it is
        claimed."""
        self.rpc("bdev_raid_create", name="r", raid_level="raid1", base_bdevs=["a", "b"],
                 superblock=True, incarnation="i1")
        self.refused(errno.EEXIST, self.tgt, "bdev_raid_claim", name="r", incarnation="i2")
        self.restart()
        self.until("the raid is back", lambda: bdev(self.tgt, "r"))
        self.refused(errno.ESTALE, self.tgt, "bdev_raid_delete", name="r",
                     expected_incarnation="i1")
        self.ask("bdev_raid_claim", {"name": "r", "incarnation": "i3"},
                 refused=[UNKNOWN, (errno.EINVAL, {"incarnation": ""}),
                          (errno.EINVAL, {"incarnation": "x" * 64})])
        self.assertEqual(bdev(self.tgt, "r")["driver_specific"]["raid"]["incarnation"], "i3")
        self.rpc("bdev_raid_delete", name="r", expected_incarnation="i3")

    def test_seeded_from_an_epoch(self):
        self.rpc("bdev_raid_create", name="r", raid_level="raid1", base_bdevs=["a", "b"],
                 superblock=True, incarnation="i1")
        for name, base in (("c1", "r"), ("c2", "c")):
            self.rpc("bdev_cbt_create", base_bdev_name=base, name=name, chunk_size_kb=64)
        vol = self.serve("c1")
        self.rpc("bdev_raid_remove_base_bdev", name="b")
        epoch = self.rpc("bdev_cbt_epoch_list", name="c1")["epochs"][0]
        self.assertEqual(epoch["stale_backend_id"], self.b.uuid)
        vol.write_some(30)
        self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="b", write_only=True)
        self.rpc("bdev_cbt_epoch_freeze", name="c1", epoch_id=epoch["epoch_id"])
        # an epoch of the same raid that is about another member
        self.rpc("bdev_cbt_epoch_open", name="c1", epoch_id="other", generation=1,
                 stale_backend_id=self.a.uuid)
        self.rpc("bdev_cbt_epoch_freeze", name="c1", epoch_id="other")
        # one about the right member, on a cbt that is not over the raid
        self.rpc("bdev_cbt_epoch_open", name="c2", epoch_id=epoch["epoch_id"], generation=1,
                 stale_backend_id=self.b.uuid)
        self.rpc("bdev_cbt_epoch_freeze", name="c2", epoch_id=epoch["epoch_id"])
        self.ask("bdev_raid_start_seeded_rebuild_from_epoch",
                 {"name": "r", "base_bdev": "b", "cbt_bdev": "c1", "epoch_id": epoch["epoch_id"]},
                 {"expected_incarnation": "i1", "rebuild_token": "s1"},
                 [UNKNOWN, NOT_A_MEMBER, STALE, (errno.EINVAL, {"base_bdev": "a"}),
                  (errno.ENODEV, {"cbt_bdev": "nobody"}), (errno.ENOENT, {"epoch_id": "nothing"}),
                  (errno.EXDEV, {"epoch_id": "other"}), (errno.EXDEV, {"cbt_bdev": "c2"}),
                  (errno.ENAMETOOLONG, {"rebuild_token": LONG})])
        outcome = self.until("the end of the rebuild", lambda: self.finished("s1"))
        self.assertEqual((outcome["state"], outcome["verified"]), ("succeeded", True))
        self.assertEqual(self.until("the raid is free", self.verified)["divergent_blocks"], 0)
        # its delta was copied and compared: this once, it may be let go
        self.rpc("bdev_cbt_epoch_close", name="c1", epoch_id=epoch["epoch_id"], mode="consumed",
                 rebuild_token="s1")
        vol.check(self)
        vol.host.close()

    def test_other_levels(self):
        self.rpc("bdev_raid_create", name="r5", raid_level="raid5f", strip_size_kb=64,
                 base_bdevs=["a", "b", "c"], incarnation="i1")
        stripe = 2 * 64 * KIB // BLOCK
        self.refused(errno.ENOTSUP, self.tgt, "bdev_raid_set_read_preference", name="r5",
                     base_bdev="a")
        self.refused(errno.EINVAL, self.tgt, "bdev_raid_journal_view_epoch", name="r5",
                     view_epoch=1, lineage=LINEAGE, expected_incarnation="i1")
        for bad in ((1, stripe), (0, stripe - 1)):
            self.refused(errno.EINVAL, self.tgt, "bdev_raid_rebuild_ranges", name="r5",
                         **blocks(bad))
        self.rpc("bdev_raid_rebuild_ranges", name="r5", **blocks((stripe, stripe)))
        self.rpc("bdev_raid_delete", name="r5")
        self.rpc("bdev_raid_create", name="r0", raid_level="raid0", strip_size_kb=64,
                 base_bdevs=["a", "b"], incarnation="i1")
        self.refused(errno.ENOTSUP, self.tgt, "bdev_raid_rebuild_ranges", name="r0",
                     **blocks((0, 32)))
        self.refused(errno.EINVAL, self.tgt, "bdev_raid_verify_ranges", name="r0")


if __name__ == "__main__":
    unittest.main()
