# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""What the control plane does to a volume, while several hosts write it at once on every
reactor. Each host has a part of the volume of its own, and finds there what it wrote. The
races are ThreadSanitizer's to find (tsan/), on more than one reactor (STACK_CORES)."""

import errno
import random
import threading
import unittest
import uuid

from node import Node
from nvmf_tcp import WRITE, Host, NvmeError, Queue, Volume, export
from stack import BLOCK, KIB, MIB, RpcError, StackTest, bdev, free_port, rebuilt

HOSTS = 3
PER_CLUSTER = MIB // BLOCK


class Load:
    """Writers, each a thread with a host of its own."""

    def __init__(self, test, connect, size, align=1, trims=False):
        self.test, self.align, self.trims = test, align, trims
        part = size // BLOCK // HOSTS // align * align
        self.areas = [(i * part, (i + 1) * part) for i in range(HOSTS)]
        self.vols = []
        for _ in self.areas:
            vol = Volume(size, random.Random(test.rng.random()))
            vol.host = connect()
            self.vols.append(vol)
        self.stopping = threading.Event()
        self.failures = []
        self.rounds = [0] * HOSTS

    def _write(self, i):
        vol, (first, last) = self.vols[i], self.areas[i]
        rng = vol.rng
        try:
            while not self.stopping.is_set():
                if self.align == 1:
                    vol.write_some(6, (first, last))
                    vol.zero(rng.randrange(first, last - 8), 8, unmap=self.trims and rng.random() < 0.5)
                    vol.host.flush()
                else:
                    vol.write(rng.randrange(first, last, self.align), self.align)
                vol.check(self.test, blocks=rng.sample(sorted(vol.may_hold), 1))
                self.rounds[i] += 1
        except Exception as e:  # pylint: disable=broad-except
            self.failures.append(e)

    def __enter__(self):
        self.threads = [threading.Thread(target=self._write, args=(i,)) for i in range(HOSTS)]
        for t in self.threads:
            t.start()
        self.go_on()
        return self

    def go_on(self, rounds=3):
        """Until each host has written some more."""
        goal = [r + rounds for r in self.rounds]
        self.test.until("the hosts write", lambda: self.failures or all(
            r >= g for r, g in zip(self.rounds, goal)), 60)
        if self.failures:
            raise self.failures[0]

    def __exit__(self, kind, value, trace):
        self.stopping.set()
        for t in self.threads:
            t.join()
        if kind is None:
            if self.failures:
                raise self.failures[0]
            self.check()

    def check(self):
        for vol in self.vols:
            vol.check(self.test)


class Reactors(StackTest):
    def connect(self, name):
        """What makes one more host of the bdev, exported once."""
        port, nqn = free_port(), f"nqn.2026-12.io.evariops:{name}"
        export(self.tgt, port, nqn, name)
        return lambda: Host(port, nqn)

    def plug(self, names, size=48 * MIB):
        self.tgt = self.target()
        self.rpc = self.tgt.rpc
        for d in names:
            self.disk(d, size).plug(self.tgt)

    def states(self):
        raid = bdev(self.tgt, "r")["driver_specific"]["raid"]
        return {m["name"]: m["state"] for m in raid["base_bdevs_list"]
                if m["name"] and m["state"] != "absent"}

    def outcome(self, token):
        found = self.rpc("bdev_raid_get_rebuild_outcomes", token=token)
        return found[0] if found and found[0]["finished_at"] else None

    def agree(self, blocks, token):
        r = self.rpc("bdev_raid_verify_ranges", name="r", token=token,
                     ranges=[{"start_lba": 0, "num_blocks": blocks}])
        self.assertEqual((r["verified_blocks"], r["divergent_blocks"]), (blocks, 0))

    def test_raid1_and_cbt(self):
        """A member leaves and comes back twice, from an epoch then in full; the change map and
        the heat are read, and turned over, all along."""
        self.plug(["a", "b", "c"])
        size = 24 * MIB
        self.rpc("bdev_raid_create", name="r", raid_level="raid1", base_bdevs=["a", "b", "c"],
                 superblock=True, incarnation="i1")
        self.rpc("bdev_cbt_create", base_bdev_name="r", name="vol", chunk_size_kb=64)
        self.rpc("vbdev_nexus_enable_heat", name="r", region_mib=1)
        with Load(self, self.connect("vol"), size) as load:
            self.agree(size // BLOCK, "v1")
            for pref in ("b", None):
                self.rpc("bdev_raid_set_read_preference", name="r", **({"base_bdev": pref} if pref else {}))
                load.go_on(1)
            self.rpc("bdev_cbt_reset", name="vol")

            # the member leaves: the cbt opens an epoch for it
            self.rpc("bdev_raid_remove_base_bdev", name="c")
            epoch = self.until("an epoch", lambda: self.rpc("bdev_cbt_epoch_list", name="vol")["epochs"])
            load.go_on()
            self.assertTrue(self.rpc("vbdev_nexus_get_heat", name="r", max_regions=100)["regions"])
            self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="c", write_only=True)
            self.until("the member takes the writes", lambda: self.states().get("c") == "write_only")
            epoch = {"name": "vol", "epoch_id": epoch[0]["epoch_id"]}
            self.rpc("bdev_cbt_epoch_freeze", **epoch)
            self.rpc("bdev_cbt_epoch_get_dirty_ranges", **epoch)
            self.rpc("bdev_raid_start_seeded_rebuild_from_epoch", name="r", base_bdev="c",
                     cbt_bdev="vol", epoch_id=epoch["epoch_id"], rebuild_token="t1",
                     expected_incarnation="i1")
            done = self.until("the end of the seeded rebuild", lambda: self.outcome("t1"), 60)
            self.assertEqual((done["state"], done["verified"]), ("succeeded", True))
            self.rpc("bdev_cbt_epoch_close", mode="consumed", rebuild_token="t1", **epoch)
            self.agree(size // BLOCK, "v2")

            # in full
            self.rpc("bdev_raid_remove_base_bdev", name="c")
            load.go_on()
            self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="c")
            self.until("the member is back", lambda: self.states().get("c") == "configured" and
                       rebuilt(self.tgt, "r"), 60)
            self.agree(size // BLOCK, "v3")
            self.rpc("bdev_raid_rebuild_ranges", name="r", ranges=[{"start_lba": 0, "num_blocks": 256}])
            self.rpc("vbdev_nexus_disable_heat", name="r")
        load.check()

    def test_cbt_copies(self):
        """The delta of an epoch is copied by the cbt itself."""
        self.plug(["base", "copy"])
        self.rpc("bdev_cbt_create", base_bdev_name="base", name="vol", chunk_size_kb=64)
        with Load(self, self.connect("vol"), 24 * MIB) as load:
            for generation in range(1, 4):
                epoch = {"name": "vol", "epoch_id": f"e{generation}"}
                self.rpc("bdev_cbt_epoch_open", stale_backend_id="copy", generation=generation, **epoch)
                load.go_on()
                self.rpc("bdev_cbt_epoch_freeze", **epoch)
                rebuild = self.rpc("bdev_cbt_start_rebuild", target_bdev_name="copy", **epoch)["rebuild_id"]
                self.until("the end of the copy", lambda: self.rpc(
                    "bdev_cbt_get_rebuild_status", rebuild_id=rebuild)["state"] == "completed")
                self.rpc("bdev_cbt_epoch_close", mode="preserve", **epoch)

    def test_raid5f(self):
        """A parity member leaves and is rebuilt, and the stripes add up."""
        self.plug(["a", "b", "c", "d"])
        stripe = 3 * 64 * KIB // BLOCK
        size = 96 * stripe * BLOCK
        self.rpc("bdev_raid_create", name="r", raid_level="raid5f", strip_size_kb=64,
                 base_bdevs=["a", "b", "c", "d"], superblock=True, incarnation="i1")
        connect = self.connect("r")
        # stripes that were never written add up too: the files are full of zeroes
        with Load(self, connect, size, align=stripe) as load:
            self.agree(size // BLOCK, "v1")
            self.rpc("bdev_raid_remove_base_bdev", name="b")
            load.go_on()
            self.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="b")
            self.until("the member is back", lambda: self.states().get("b") == "configured" and
                       rebuilt(self.tgt, "r"), 60)
            self.agree(size // BLOCK, "v2")

    def test_tier_and_lvol(self):
        """Clusters move, the volume is paused, quiesced, frozen in a snapshot; a band fills."""
        node = Node(self, "node", ["fast0", "fast1", "slow"])
        self.tgt, self.rpc = node.tgt, node.rpc
        node.format()
        node.create_lvol("vol", 24)
        name = {"name": "lvs/vol"}
        with Load(self, self.connect("lvs/vol"), 24 * MIB, trims=True) as load:
            for band in (2, 1, 2):
                lba, n = node.window(band)
                held = [c["index"] for c in self.rpc("bdev_lvol_get_cluster_placement", **name)["clusters"]]
                r = self.rpc("bdev_lvol_relocate_clusters", tier_name="tier", clusters=[
                    {"cluster_num": c, "dst_lba_start": lba, "dst_lba_count": n} for c in held], **name)
                self.assertEqual(r["error"], 0)
                self.rpc("bdev_lvol_get_allocated_ranges", **name)
                self.rpc("bdev_tier_get_bands", name="tier")
            for i in range(3):
                self.rpc("bdev_lvol_quiesce", ttl_ms=5000, **name)
                self.rpc("bdev_lvol_unquiesce", **name)
                load.go_on(1)
                nqn = self.rpc("nvmf_get_subsystems")[-1]["nqn"]
                self.rpc("nvmf_subsystem_pause", nqn=nqn)
                self.rpc("nvmf_subsystem_resume", nqn=nqn)
                load.go_on(1)
                self.rpc("bdev_lvol_snapshot", lvol_name="lvs/vol", snapshot_name=f"s{i}")
                # copies on write, on every reactor
                load.go_on()
            self.rpc("bdev_lvol_decouple_parent", **name)
            load.go_on()
            self.rpc("bdev_tier_retire_band", name="tier", band_id=2)
            load.go_on()
        node.check_accounting()

    def test_flush_under_a_snapshot(self):
        """A snapshot changes its volume with the I/O held. A flush is not held: it goes to the
        disk, whatever the volume is becoming."""
        self.plug(["a"])
        self.rpc("bdev_lvol_create_lvstore", bdev_name="a", lvs_name="lvs", cluster_sz=MIB)
        self.rpc("bdev_lvol_create", lvs_name="lvs", lvol_name="vol", size_in_mib=8,
                 thin_provision=True)
        connect = self.connect("lvs/vol")
        stopping, failures, flushes = threading.Event(), [], [0] * HOSTS

        def flush(i, host):
            try:
                while not stopping.is_set():
                    host.flush()
                    flushes[i] += 1
            except Exception as e:  # pylint: disable=broad-except
                failures.append(e)

        threads = [threading.Thread(target=flush, args=(i, connect())) for i in range(HOSTS)]
        for t in threads:
            t.start()
        try:
            for i in range(20):
                self.rpc("bdev_lvol_snapshot", lvol_name="lvs/vol", snapshot_name=f"s{i}")
        finally:
            stopping.set()
            for t in threads:
                t.join()
        self.assertEqual(failures, [])
        self.assertTrue(all(flushes), flushes)

    def test_writes_as_a_volume_is_released(self):
        """A snapshot and a decouple change the volume with its I/O held, then release it. A write
        of the other reactor may go before it is told, and finds the volume as it is now."""
        self.plug(["a"], 128 * MIB)
        self.rpc("bdev_lvol_create_lvstore", bdev_name="a", lvs_name="lvs", cluster_sz=MIB)
        self.rpc("bdev_lvol_create", lvs_name="lvs", lvol_name="vol", size_in_mib=HOSTS,
                 thin_provision=True)
        connect = self.connect("lvs/vol")
        stopping, failures, rounds = threading.Event(), [], [0] * HOSTS

        def write(i, host):
            data = bytes([i + 1]) * BLOCK
            try:
                while not stopping.is_set():
                    for command in [host.start(WRITE, i * MIB + b * BLOCK, BLOCK, data)
                                    for b in range(32)]:
                        host.wait(command)
                    rounds[i] += 1
                self.assertEqual(host.read(i * MIB, 32 * BLOCK), 32 * data)
            except Exception as e:  # pylint: disable=broad-except
                failures.append(e)

        threads = [threading.Thread(target=write, args=(i, connect())) for i in range(HOSTS)]
        for t in threads:
            t.start()
        try:
            for i in range(20):
                self.rpc("bdev_lvol_snapshot", lvol_name="lvs/vol", snapshot_name=f"s{i}")
                self.rpc("bdev_lvol_decouple_parent", name="lvs/vol")
        finally:
            stopping.set()
            for t in threads:
                t.join()
        self.assertEqual(failures, [])
        self.assertTrue(all(rounds), rounds)

    def test_hosts_leave_under_notices(self):
        """Every reactor tells its hosts of a namespace that comes or goes, and of an access
        state that changes, while other hosts connect and leave."""
        self.plug(["a", "b"])
        port, nqn = free_port(), "nqn.2026-12.io.evariops:notices"
        listen = {"trtype": "TCP", "adrfam": "IPv4", "traddr": "127.0.0.1", "trsvcid": str(port)}
        self.rpc("nvmf_create_transport", trtype="TCP")
        self.rpc("nvmf_create_subsystem", nqn=nqn, allow_any_host=True, max_namespaces=2,
                 ana_reporting=True)
        self.rpc("nvmf_subsystem_add_ns", nqn=nqn, namespace={"bdev_name": "a", "nsid": 1})
        self.rpc("nvmf_subsystem_add_listener", nqn=nqn, listen_address=listen)

        stopping, failures, visits = threading.Event(), [], [0] * HOSTS

        def visit(i):
            try:
                while not stopping.is_set():
                    # an admin queue alone: the controller goes as soon as it does
                    Queue(port, nqn, uuid.uuid4(), 0).close()
                    visits[i] += 1
            except Exception as e:  # pylint: disable=broad-except
                failures.append(e)

        threads = [threading.Thread(target=visit, args=(i,)) for i in range(HOSTS)]
        for t in threads:
            t.start()
        try:
            for _ in range(40):
                self.rpc("nvmf_subsystem_add_ns", nqn=nqn, namespace={"bdev_name": "b", "nsid": 2})
                self.rpc("nvmf_subsystem_remove_ns", nqn=nqn, nsid=2)
                for state in ("inaccessible", "optimized"):
                    self.rpc("nvmf_subsystem_listener_set_ana_state", nqn=nqn,
                             listen_address=listen, ana_state=state)
        finally:
            stopping.set()
            for t in threads:
                t.join()
        self.assertEqual(failures, [])
        self.assertTrue(all(visits), visits)

    def test_a_transport_created_by_two(self):
        """The two agents of a node find a new target without its transport, and both create it. One
        is refused, and takes nothing from the transport in place."""
        self.plug([])
        asked = [self.rpc.send("nvmf_create_transport", {"trtype": "TCP"}) for _ in range(2)]
        done = 0
        for i in asked:
            try:
                done += self.rpc.wait(i)
            except RpcError as e:
                self.assertTrue("already exists" in e.message or "(-17)" in e.message, e)
        self.assertEqual(done, 1)
        self.assertEqual([t["trtype"] for t in self.rpc("nvmf_get_transports")], ["TCP"])
        self.assertIn("nvmf_TCP", [m["module"] for m in self.rpc("iobuf_get_stats")])


if __name__ == "__main__":
    unittest.main()
