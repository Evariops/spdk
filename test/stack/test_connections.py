# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""The connection of a node to a disk of another one: what becomes of it, and of the I/O, when it
is cut, when nobody answers, when it comes back, and when it is taken away meanwhile."""

import contextlib
import time
import unittest
import uuid

from nvmf_tcp import WRITE, Host, export
from stack import BLOCK, KIB, RpcError, StackTest, bdev, free_port
from wire import Wire

NQN = "nqn.2026-12.io.evariops:disk"
SERVED = "nqn.2026-12.io.evariops:served"


class Connections(StackTest):
    def setUp(self):
        super().setUp()
        self.near, self.far = self.target("near"), self.target("far")
        self.far_disk = self.disk("d")
        self.far_disk.plug(self.far)
        self.port = free_port()
        export(self.far, self.port, NQN, "d")

    def attach(self, name="n", port=None, **options):
        self.near.rpc("bdev_nvme_attach_controller", name=name, trtype="TCP", adrfam="IPv4",
                      traddr="127.0.0.1", trsvcid=str(port or self.port), subnqn=NQN, **options)
        self.until("the disk is there", lambda: bdev(self.near, name + "n1"))

    def test_a_detach_during_a_reconnection_ends(self):
        """Whether the target answers again or not, nothing is left of the disk and its name is
        free."""
        for answers in (True, False):
            self.attach(ctrlr_loss_timeout_sec=30, reconnect_delay_sec=1)
            with self.far.hung():
                reset = self.near.rpc.send("bdev_nvme_reset_controller", {"name": "n"})
                detach = self.near.rpc.send("bdev_nvme_detach_controller", {"name": "n"})
                self.until("its disk is gone", lambda: bdev(self.near, "nn1") is None)
                if not answers:
                    self.near.rpc.wait(detach, 5)
            if answers:
                self.near.rpc.wait(detach, 5)
            self.assertEqual(self.near.rpc("bdev_nvme_get_controllers"), [])
            self.assertIsNone(bdev(self.near, "nn1"))
            with contextlib.suppress(RpcError):
                self.near.rpc.wait(reset, 5)

    def serve(self, name="nn1"):
        """The disk of the other node, served by this one."""
        port = free_port()
        export(self.near, port, SERVED, name)
        host = Host(port, SERVED)
        self.addCleanup(host.close)
        return host

    def wire(self):
        wire = Wire(self.port)
        self.addCleanup(wire.close)
        return wire

    def test_a_write_that_arrives_late_changes_nothing(self):
        """A write was sent, its connection is lost, it is made again through the next one, and the
        same block is written once more. The first one arrives now: it must not be served."""
        wire = self.wire()
        self.attach(port=wire.port, ctrlr_loss_timeout_sec=30, reconnect_delay_sec=1)
        host = self.serve()
        host.read(0, BLOCK)     # the connection of its writes is there
        wire.keep()
        write = host.start(WRITE, 0, BLOCK, b"a" * BLOCK)
        self.until("the write is on its way", lambda: wire.kept() > BLOCK)
        wire.cut()
        host.wait(write)
        host.write(0, b"b" * BLOCK)
        wire.deliver()
        time.sleep(1)
        self.assertEqual(host.read(0, BLOCK), b"b" * BLOCK)

    def test_a_write_of_a_detached_disk_arrives_late(self):
        """The same, of a disk that was detached from a target that did not answer, and attached
        again."""
        wire = self.wire()
        self.attach(port=wire.port)
        host = self.serve()
        host.read(0, BLOCK)     # the connection of its writes is there
        wire.keep()
        host.start(WRITE, 0, BLOCK, b"a" * BLOCK)
        self.until("the write is on its way", lambda: wire.kept() > BLOCK)
        self.near.rpc("bdev_nvme_detach_controller", name="n")
        self.near.rpc("nvmf_delete_subsystem", nqn=SERVED)
        self.attach(port=wire.port)
        host = self.serve()
        host.write(0, b"b" * BLOCK)
        wire.deliver()
        time.sleep(1)
        self.assertEqual(host.read(0, BLOCK), b"b" * BLOCK)

    def test_a_connection_waits_for_the_writes_of_the_last_one(self):
        """They are at the disk when the connection ends. The next one is not accepted before they
        have ended: what it writes would be older than they are, for the disk."""
        self.disk("e").plug(self.far)
        self.far.rpc("bdev_delay_create", base_bdev_name="e", name="slow", avg_read_latency=0,
                     p99_read_latency=0, avg_write_latency=2000000, p99_write_latency=2000000)
        nqn, port = NQN + "2", free_port()
        export(self.far, port, nqn, "slow")
        host = Host(port, nqn)
        host.start(WRITE, 0, BLOCK, b"a" * BLOCK)
        time.sleep(0.2)
        started = time.monotonic()
        host.close()
        again = Host(port, nqn)
        self.addCleanup(again.close)
        self.assertGreater(time.monotonic() - started, 1.5)
        self.assertEqual(again.read(0, BLOCK), b"a" * BLOCK)

    def state(self, name="n"):
        """Of the controller, or None."""
        for c in self.near.rpc("bdev_nvme_get_controllers"):
            if c["name"] == name:
                return c["ctrlrs"][0]["state"]
        return None

    def raid(self, port):
        """A volume on a disk of each node, served by this one."""
        self.attach(port=port, ctrlr_loss_timeout_sec=30, reconnect_delay_sec=1)
        self.disk("e").plug(self.near)
        self.near.rpc("bdev_raid_create", name="r", raid_level="raid1", incarnation="i1",
                      base_bdevs=["e", "nn1"])
        self.until("the raid is there", lambda: bdev(self.near, "r"))
        return self.serve("r")

    def members(self):
        raid = bdev(self.near, "r")["driver_specific"]["raid"]
        return [m["name"] for m in raid["base_bdevs_list"] if m["is_configured"]]

    def test_a_target_that_comes_back(self):
        """Its process was restarted: its disk goes on. Its machine lost its power: the disk lost
        what was in its volatile cache, and leaves the volume, which has nothing else to tell it."""
        with open("/proc/sys/kernel/random/boot_id", encoding="ascii") as f:
            boot = uuid.UUID(f.read().strip()).bytes
        wire = self.wire()
        host = self.raid(wire.port)
        host.write(0, b"a" * BLOCK)
        for rebooted in (False, True):
            self.far.kill()
            if rebooted:
                wire.says = (boot, uuid.uuid4().bytes)
            self.far.start()
            self.far_disk.plug(self.far)
            export(self.far, self.port, NQN, "d")
            if rebooted:
                self.until("the disk has left", lambda: self.members() == ["e"])
                self.until("so has its controller",
                           lambda: self.near.rpc("bdev_nvme_get_controllers") == [])
            else:
                self.until("it is connected", lambda: self.state() == "enabled")
                host.write(BLOCK, b"b" * BLOCK)
                self.assertEqual(self.members(), ["e", "nn1"])
        self.assertEqual(host.read(0, 2 * BLOCK), b"a" * BLOCK + b"b" * BLOCK)
        host.write(0, b"c" * BLOCK)

    def test_a_discovered_node_that_dies(self):
        """Its discovery controller is lost first, then its disk, and the process that had them goes
        on. Both are there again when it is."""
        def serve():
            self.far.rpc("nvmf_subsystem_add_listener",
                         nqn="nqn.2014-08.org.nvmexpress.discovery", listen_address={
                             "trtype": "TCP", "adrfam": "IPv4", "traddr": "127.0.0.1",
                             "trsvcid": str(self.port)})

        serve()
        self.near.rpc("bdev_nvme_start_discovery", name="n", trtype="TCP", adrfam="IPv4",
                      traddr="127.0.0.1", trsvcid=str(self.port), wait_for_attach=True,
                      ctrlr_loss_timeout_sec=2, reconnect_delay_sec=1)
        self.assertIsNotNone(bdev(self.near, "n0n1"))
        self.far.kill()
        self.until("its disk is gone",
                   lambda: self.near.rpc("bdev_nvme_get_controllers") == [])
        self.far.start()
        self.far_disk.plug(self.far)
        export(self.far, self.port, NQN, "d")
        serve()
        self.until("its disk is there again", lambda: bdev(self.near, "n1n1"))

    def test_many_hosts(self):
        """The connections of a target share the memory for the data that comes with a command:
        each had its own, 2 MiB, and the 17th host of this one was refused."""
        hosts = []
        self.addCleanup(lambda: [h.close() for h in hosts])
        for _ in range(60):
            hosts.append(Host(self.port, NQN))
        writes = [(host, host.start(WRITE, 0, 16 * KIB, bytes(16 * KIB)))
                  for host in hosts for _ in range(4)]
        for host, write in writes:
            host.wait(write)


if __name__ == "__main__":
    unittest.main()
