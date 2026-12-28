# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""What a host receives on a connection that the target closes with sends under way.

With zero copy the kernel sends from the target's buffers, until the host acknowledged them. SPDK
sends without it to a loopback address, so the host comes in by the address of a real interface."""

import socket
import time
import unittest

from nvmf_tcp import READ, Host, export
from stack import KIB, MIB, StackTest, free_port

OURS, OTHERS = 0x11, 0xee
PART = 128 * KIB
READS = 16


def own_address():
    """The address of an interface that is not the loopback, or None. Nothing is sent."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.connect(("192.0.2.1", 9))
        except OSError:
            return None
        addr = s.getsockname()[0]
    return None if addr.startswith("127.") else addr


class ZeroCopy(StackTest):
    def test_a_closed_connection_sends_nothing_else(self):
        """The target gives up the sends of a host that it disconnects, and uses their buffers
        for others. What that host still receives is its own data, or nothing."""
        addr = own_address()
        if addr is None:
            self.skipTest("no address but the loopback: SPDK does not send without a copy")
        tgt = self.target()
        for name in ("ours", "others"):
            tgt.rpc("bdev_malloc_create", name=name, num_blocks=4 * MIB // 4096, block_size=4096)
        port, other_port = free_port(), free_port()
        ours, others = ("nqn.2026-12.io.evariops:" + n for n in ("ours", "others"))
        export(tgt, port, ours, "ours", addr=addr)
        export(tgt, other_port, others, "others")

        writer = Host(port, ours, addr=addr)
        for i in range(READS):
            writer.write(i * PART, bytes([OURS]) * PART)
        writer.close()
        neighbour = Host(other_port, others)
        for i in range(READS):
            neighbour.write(i * PART, bytes([OTHERS]) * PART)

        # A host that asks and does not read: its window closes, the rest waits in the target
        host = Host(port, ours, addr=addr)
        queue = host.io[0]
        host.io = [queue]
        for i in range(READS):
            host.start(READ, i * PART, PART)
        time.sleep(0.5)

        tgt.rpc("nvmf_delete_subsystem", nqn=ours)
        for _ in range(8):
            for command in [neighbour.start(READ, i * PART, PART) for i in range(READS)]:
                self.assertEqual(neighbour.wait(command), bytes([OTHERS]) * PART)

        received = bytearray()
        queue.sock.settimeout(10)
        try:
            while part := queue.sock.recv(MIB):
                received += part
        except ConnectionResetError:
            pass
        self.assertGreater(received.count(OURS), 0, "the host received nothing: nothing is tested")
        self.assertLess(received.count(OURS), READS * PART, "nothing was left to give up")
        self.assertEqual(received.count(bytes([OTHERS]) * 512), 0,
                         "the host received the data of another")


if __name__ == "__main__":
    unittest.main()
