# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""The contract of the pause of an NVMe-oF subsystem, and of what ublk answers where the kernel
has no ublk."""

import errno
import os
import time
import unittest

from contract import ContractTest
from nvmf_tcp import WRITE, Host, Volume, export
from stack import BLOCK, MIB, RpcError, free_port

SIZE = 32 * MIB
NQN = "nqn.2026-12.io.evariops:v"
UNKNOWN = [(errno.ENOENT, {"nqn": "nqn.2026-12.io.evariops:nobody"}),
           (errno.ENODEV, {"tgt_name": "nobody"})]


class Pause(ContractTest):
    def setUp(self):
        super().setUp()
        self.tgt = self.target()
        self.rpc = self.tgt.rpc
        self.d = self.disk("d", 2 * SIZE)
        self.d.plug(self.tgt)
        self.rpc("bdev_lvol_create_lvstore", bdev_name="d", lvs_name="lvs", cluster_sz=MIB)
        self.rpc("bdev_lvol_create", lvol_name="v", size_in_mib=SIZE // MIB, lvs_name="lvs")
        port = free_port()
        export(self.tgt, port, NQN, "lvs/v")
        other = self.disk("other", MIB)
        other.plug(self.tgt)
        self.rpc("nvmf_subsystem_add_ns", nqn=NQN, namespace={"bdev_name": "other", "nsid": 2})
        self.vol = Volume(SIZE, self.rng)
        self.vol.host = Host(port, NQN)

    def held(self, block):
        """A write that the host sends, and that must not be answered yet."""
        data = os.urandom(BLOCK)
        cid = self.vol.host.start(WRITE, block * BLOCK, BLOCK, data)
        with self.assertRaises(TimeoutError):
            self.vol.host.wait(cid, 0.3)
        return cid, data

    def resume(self, **params):
        r = self.rpc("nvmf_subsystem_resume", nqn=NQN, **params)
        return r["resumed"], r["barrier_intact"]

    def pause(self, **params):
        return self.rpc("nvmf_subsystem_pause", nqn=NQN, **params)["token"]

    def test_pause(self):
        self.vol.write_some(20)
        who = {"tgt_name": "nvmf_tgt"}
        paused = self.contract(self.tgt, "nvmf_subsystem_pause", {"nqn": NQN},
                               {**who, "nsid": 1, "ttl_ms": 30000},
                               [*UNKNOWN, (errno.EINVAL, {"nsid": 9})])
        self.assertEqual((paused["paused"], paused["nsid"], paused["ttl_ms"]), (True, 1, 30000))
        # what is on the disk no longer moves: this is what a snapshot of a group takes
        first, data = self.held(3)
        frozen = self.d.read(0, 2 * SIZE)
        second, more = self.held(4)
        self.assertEqual(self.d.read(0, 2 * SIZE), frozen)
        # the first namespace is meant when none is said
        self.assertEqual(self.pause(), paused["token"])
        self.refused(errno.EBUSY, self.tgt, "nvmf_subsystem_pause", nqn=NQN, nsid=2)
        resumed = self.contract(self.tgt, "nvmf_subsystem_resume", {"nqn": NQN},
                                {**who, "token": paused["token"], "force": False},
                                [*UNKNOWN, (errno.EINVAL, {"token": ""}),
                                 (errno.EINVAL, {"token": "whatever"})])
        self.assertEqual((resumed["resumed"], resumed["barrier_intact"]), (True, True))
        for cid, wrote, block in ((first, data, 3), (second, more, 4)):
            self.vol.host.wait(cid)
            self.assertEqual(self.vol.host.read(block * BLOCK, BLOCK), wrote)

        # a snapshot under a pause has what was written before, and nothing of what came after
        token = self.pause()
        cid, data = self.held(9)
        self.rpc("bdev_lvol_snapshot", lvol_name="lvs/v", snapshot_name="s")
        self.assertEqual(self.resume(token=token), (True, True))
        self.vol.host.wait(cid)
        port = free_port()
        export(self.tgt, port, NQN + ".s", "lvs/s")
        snapshot = Host(port, NQN + ".s")
        self.vol.check(self, blocks=range(20, 200), read=snapshot.read)
        self.assertNotEqual(snapshot.read(9 * BLOCK, BLOCK), data)
        snapshot.close()

    def test_a_barrier_that_broke_says_so(self):
        # its time is over: the host goes on, and the token no longer stands for anything
        token = self.pause(ttl_ms=600)
        cid, _ = self.held(1)
        self.vol.host.wait(cid, 5)
        self.assertEqual(self.resume(token=token), (False, False))
        # somebody else forced it
        token = self.pause()
        self.assertEqual(self.resume(force=True)[0], True)
        self.assertEqual(self.resume(token=token), (False, False))
        # it is not the one that stands
        old, new = token, self.pause()
        self.assertFalse(self.resume(token=old)[1])
        cid, _ = self.held(1)
        self.assertEqual(self.resume(token=new), (True, True))
        self.vol.host.wait(cid)
        # nothing to resume
        self.assertFalse(self.resume()[0])

    def test_a_pause_that_cannot_drain(self):
        """An I/O that the disk does not answer: the pause gives up in time."""
        self.rpc("bdev_lvol_quiesce", name="lvs/v", ttl_ms=9000)
        stuck, _ = self.held(1)
        began = time.monotonic()
        self.refused(errno.ETIMEDOUT, self.tgt, "nvmf_subsystem_pause", nqn=NQN, ttl_ms=700)
        self.assertLess(time.monotonic() - began, 4)
        # another one is told to come back while this one drains, and can be given up
        waiting = self.rpc.send("nvmf_subsystem_pause", {"nqn": NQN, "ttl_ms": 20000})
        self.refused(errno.EAGAIN, self.tgt, "nvmf_subsystem_pause", nqn=NQN)
        self.refused(errno.EAGAIN, self.tgt, "nvmf_subsystem_resume", nqn=NQN)
        self.resume(force=True)
        with self.assertRaises(RpcError) as caught:
            self.rpc.wait(waiting)
        self.assertTrue(caught.exception.says(errno.ECANCELED), caught.exception)
        self.rpc("bdev_lvol_unquiesce", name="lvs/v")
        self.vol.host.wait(stuck)
        self.vol.write_some(5)
        self.vol.check(self)


class Ublk(ContractTest):
    """The disks themselves need the kernel: images/spdk/ublk-functional.sh."""

    def test_without_a_kernel(self):
        tgt = self.target()
        self.disk("d", 8 * MIB).plug(tgt)
        self.assertIsInstance(self.contract(tgt, "ublk_get_target"), dict)
        with self.assertRaises(RpcError):
            self.contract(tgt, "ublk_quiesce_disk", {"ublk_id": 1}, {"timeout_ms": 5},
                          [(errno.ENODEV, {"ublk_id": 7})])


if __name__ == "__main__":
    unittest.main()
