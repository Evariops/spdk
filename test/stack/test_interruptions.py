# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""A volume on the disks of two other nodes, attached as the control plane attaches them
(docs/RPC-CONTRACT.md): what an interruption of one of them, or of both, does to its writes, and
to its members."""

import contextlib
import time
import unittest

from nvmf_tcp import KEEP_ALIVE, WRITE, Host, NvmeError, Queue, export
from stack import BLOCK, MIB, StackTest, bdev, free_port, rebuilt
from wire import Wire

OPTIONS = {"transport_ack_timeout": 11, "tcp_connect_timeout_ms": 1800}
TIMEOUTS = {"ctrlr_loss_timeout_sec": 30, "reconnect_delay_sec": 1, "fast_io_fail_timeout_sec": 1,
            "fabrics_connect_timeout_us": 3000000, "multipath": "disable"}
# A node that hangs is a lost connection so many seconds after its last answer, at best and at worst
LOST = (10, 15)
# What a Linux host gives to a Keep Alive as the control plane attaches it, and to a write
HOST_KEEP_ALIVE, HOST_WRITE = 5, 30
SERVED = "nqn.2026-12.io.evariops:volume"


class Interruptions(StackTest):
    def setUp(self):
        super().setUp()
        self.near, self.a, self.b = (self.target(name) for name in ("near", "a", "b"))
        self.near.rpc("bdev_nvme_set_options", **OPTIONS)
        self.ports, self.disks, self.wires = {}, {}, {}
        for leg in (self.a, self.b):
            self.ports[leg], self.disks[leg] = free_port(), self.disk(leg.name, 64 * MIB)
            self.serve(leg)
            self.wires[leg] = Wire(self.ports[leg])
            self.addCleanup(self.wires[leg].close)

    def serve(self, leg):
        self.disks[leg].plug(leg)
        export(leg, self.ports[leg], self.nqn(leg), leg.name)

    @staticmethod
    def nqn(leg):
        return "nqn.2026-12.io.evariops:" + leg.name

    def attach(self, **timeouts):
        for leg in (self.a, self.b):
            self.near.rpc("bdev_nvme_attach_controller", name=leg.name, trtype="TCP", adrfam="IPv4",
                          traddr="127.0.0.1", trsvcid=str(self.wires[leg].port),
                          subnqn=self.nqn(leg), **{**TIMEOUTS, **timeouts})
        self.create()

    def create(self):
        self.near.rpc("bdev_raid_create", name="r", raid_level="raid1", incarnation="i1",
                      base_bdevs=["an1", "bn1"])
        self.until("the raid is there", lambda: bdev(self.near, "r"))
        port = free_port()
        export(self.near, port, SERVED, "r")
        self.host = Host(port, SERVED)
        self.addCleanup(self.host.close)

    def members(self):
        raid = bdev(self.near, "r")
        return raid and [m["name"] for m in raid["driver_specific"]["raid"]["base_bdevs_list"]
                         if m["is_configured"]]

    def left(self, leg):
        """A write that missed a member is acknowledged once the miss is recorded, before that
        member is out of the list. Its controller comes back by itself; the member does not."""
        others = [m for m in ("an1", "bn1") if m != leg.name + "n1"]
        self.until("it has left", lambda: self.members() == others)
        self.connected()
        self.assertEqual(self.members(), others)

    def connected(self):
        self.until("they are connected again", lambda: [
            c["ctrlrs"][0]["state"] for c in self.near.rpc("bdev_nvme_get_controllers")
        ] == ["enabled", "enabled"])

    @contextlib.contextmanager
    def hung(self, *legs):
        with contextlib.ExitStack() as hung:
            for leg in legs:
                hung.enter_context(leg.hung())
            yield

    @contextlib.contextmanager
    def cut(self, leg):
        with contextlib.ExitStack() as cut:
            try:
                cut.enter_context(self.wires[leg].silent())
            except PermissionError:
                self.skipTest("this kernel cuts a connection for CAP_NET_ADMIN only")
            yield

    @contextlib.contextmanager
    def restarted(self, leg):
        """Another process has its disk and its port. It was started beforehand: that takes a time
        of its own, that of a sanitizer above all."""
        again = self.target(leg.name + "-again")
        leg.kill()
        yield
        self.disks[leg].plug(again)
        export(again, self.ports[leg], self.nqn(leg), leg.name)

    def write(self, interruption, seconds):
        """A write is sent as the interruption begins, that lasts so many seconds, or until the
        write is acknowledged. Returns how long that took. The Keep Alive of the host is answered
        meanwhile, whatever its writes wait for.

        Another one goes before: a connection still being made has nothing on its way, and is lost
        with that of the Keep Alives only, 5 s later."""
        self.host.write(0, b"a" * BLOCK)
        with interruption:
            started = time.monotonic()
            write = self.host.start(WRITE, 0, BLOCK, b"b" * BLOCK)
            time.sleep(0.5)
            admin = self.host.admin
            admin.wait(admin.submit(Queue.sqe(KEEP_ALIVE)), HOST_KEEP_ALIVE)
            with contextlib.suppress(TimeoutError):
                self.host.wait(write, seconds - 0.5)
                return time.monotonic() - started
        self.host.wait(write, 10)
        return time.monotonic() - started

    def waits(self, *legs):
        """Hung for 7 s: nobody leaves, and the write ends with them."""
        self.assertGreater(self.write(self.hung(*legs), 7), 7)
        self.assertEqual(self.members(), ["an1", "bn1"])
        self.connected()
        self.assertEqual(self.host.read(0, BLOCK), b"b" * BLOCK)

    def test_hung_for_7_seconds(self):
        self.attach()
        self.waits(self.a)
        self.waits(self.a, self.b)

    def test_hung_for_longer(self):
        """It leaves, and the other one acknowledges the write: a second for the member to come
        back, one until the write is tried again, and 3 for a slow machine. The end of an attempt
        to connect was waited for as well, 23 s in all. Given back to the volume, it has as long as
        the first time when it hangs again."""
        self.attach()
        for _ in range(2):
            took = self.write(self.hung(self.a), HOST_WRITE)
            self.assertGreater(took, LOST[0])
            self.assertLess(took, LOST[1] + 1 + 1 + 3)
            self.left(self.a)
            self.near.rpc("bdev_raid_add_base_bdev", raid_bdev="r", base_bdev="an1")
            self.until("it is a member again", lambda: "an1" in self.members() and
                       rebuilt(self.near, "r"))

    def test_both_hung_for_longer(self):
        """This node is alone. The host has an error, not silence, and the volume goes with its last
        member. Created again once they are back, it has what was acknowledged."""
        self.attach()
        self.host.write(BLOCK, b"a" * BLOCK)
        with self.assertRaises(NvmeError):
            self.write(self.hung(self.a, self.b), HOST_WRITE)
        self.until("the volume is gone", lambda: self.members() is None)
        self.connected()
        self.near.rpc("nvmf_delete_subsystem", nqn=SERVED)
        self.create()
        self.assertEqual(self.host.read(BLOCK, BLOCK), b"a" * BLOCK)
        self.waits(self.a, self.b)

    def test_cut_off(self):
        """The network says nothing. After some 2.5 s without an acknowledgement the connection is
        lost, fast_io_fail_timeout_sec later the member is too: 7.5 s, were that 5."""
        self.attach()
        self.assertLess(self.write(self.cut(self.a), 10), 7)
        self.left(self.a)

    def test_cut_for_4_seconds_with_5_to_wait(self):
        """The same cut loses the member with 1: see the contract."""
        self.attach(fast_io_fail_timeout_sec=5)
        self.assertGreater(self.write(self.cut(self.a), 4), 4)
        self.connected()
        self.assertEqual(self.members(), ["an1", "bn1"])

    def test_restarted(self):
        """The connection is refused at once: only fast_io_fail_timeout_sec passes."""
        self.attach()
        self.assertLess(self.write(self.restarted(self.a), 10), 4)
        self.left(self.a)

    def test_restarted_in_3_seconds_with_5_to_wait(self):
        self.attach(fast_io_fail_timeout_sec=5)
        self.assertGreater(self.write(self.restarted(self.a), 3), 3)
        self.connected()
        self.assertEqual(self.members(), ["an1", "bn1"])
        self.assertEqual(self.host.read(0, BLOCK), b"b" * BLOCK)


if __name__ == "__main__":
    unittest.main()
