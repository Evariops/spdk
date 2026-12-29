# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""An NVMe/TCP host, enough of it to be the client of a volume: connect, read, write,
flush, unmap, write zeroes, several commands at once. The kernel's host needs a privilege
and a module that an image build has not.
"""

import hashlib
import select
import socket
import struct
import time
import uuid

from stack import BLOCK, MIB

ICREQ, ICRESP, CMD, RSP, H2C_DATA, C2H_DATA, R2T = 0, 1, 4, 5, 6, 7, 9
FLUSH, WRITE, READ, WRITE_ZEROES, DSM = 0x00, 0x01, 0x02, 0x08, 0x09
KEEP_ALIVE = 0x18
FABRICS = 0x7f
IN_CAPSULE = 16384

PATH_ERROR = 3


class NvmeError(Exception):
    """A command completed with an error. The status is (type, code)."""

    def __init__(self, status):
        super().__init__(f"sct {status >> 8 & 7:#x} sc {status & 0xff:#x}")
        self.sct = status >> 8 & 7
        self.sc = status & 0xff


class Queue:
    def __init__(self, port, nqn, host, qid, cntlid=0xffff, addr="127.0.0.1"):
        self.sock = socket.create_connection((addr, port), 10)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.next_cid = 0
        self.done = {}
        self.reads = {}
        self.writes = {}
        self.sock.sendall(struct.pack("<BBBBIHBBI", ICREQ, 0, 128, 0, 128, 0, 0, 0, 0) + bytes(112))
        self.max_h2c = struct.unpack_from("<I", self._recv(128), 12)[0]
        data = bytearray(1024)
        data[0:16] = host.bytes
        struct.pack_into("<H", data, 16, cntlid)
        hostnqn = f"nqn.2014-08.org.nvmexpress:uuid:{host}"
        data[256:256 + len(nqn)] = nqn.encode()
        data[512:512 + len(hostnqn)] = hostnqn.encode()
        sqe = self.sqe(FABRICS)
        sqe[4] = 1
        struct.pack_into("<HHHBxI", sqe, 40, 0, qid, 31, 0, 0)
        self.cntlid = self.wait(self.submit(sqe, data=bytes(data))) & 0xffff

    @staticmethod
    def sqe(opcode, nsid=0):
        sqe = bytearray(64)
        sqe[0], sqe[1] = opcode, 0x40
        struct.pack_into("<I", sqe, 4, nsid)
        return sqe

    def _recv(self, n):
        buf = bytearray()
        while len(buf) < n:
            data = self.sock.recv(n - len(buf))
            if not data:
                raise ConnectionError("the target closed the connection")
            buf += data
        return bytes(buf)

    def submit(self, sqe, data=None, length=0):
        self.next_cid = self.next_cid % 60000 + 1
        cid = self.next_cid
        struct.pack_into("<H", sqe, 2, cid)
        if data is not None and len(data) <= IN_CAPSULE:
            struct.pack_into("<QI", sqe, 24, 0, len(data))
            sqe[39] = 0x01
            self.sock.sendall(struct.pack("<BBBBI", CMD, 0, 72, 72, 72 + len(data)) + sqe + data)
            return cid
        n = len(data) if data is not None else length
        struct.pack_into("<QI", sqe, 24, 0, n)
        sqe[39] = 0x5a if n else 0x01
        if data is not None:
            self.writes[cid] = data
        elif length:
            self.reads[cid] = bytearray(length)
        self.sock.sendall(struct.pack("<BBBBI", CMD, 0, 72, 0, 72) + sqe)
        return cid

    def _pump(self):
        kind, flags, _, offset, length = struct.unpack("<BBBBI", self._recv(8))
        pdu = self._recv(length - 8)
        if kind == RSP:
            dw0, _, _, _, cid, status = struct.unpack("<IIHHHH", pdu[:16])
            self.done[cid] = (status >> 1 & 0x7ff, dw0)
        elif kind == C2H_DATA:
            cid, _, at, n = struct.unpack("<HHII", pdu[:12])
            self.reads[cid][at:at + n] = pdu[offset - 8:offset - 8 + n]
            if flags & 8:
                self.done[cid] = (0, 0)
        elif kind == R2T:
            cid, tag, at, n = struct.unpack("<HHII", pdu[:12])
            data = self.writes[cid][at:at + n]
            for i in range(0, n, self.max_h2c):
                part = data[i:i + self.max_h2c]
                last = 4 if i + len(part) == n else 0
                self.sock.sendall(struct.pack("<BBBBIHHIII", H2C_DATA, last, 24, 24, 24 + len(part),
                                              cid, tag, at + i, len(part), 0) + part)
        else:
            raise ConnectionError(f"PDU {kind}: {pdu[:32].hex()}")

    def wait(self, cid, timeout=30):
        """The first dword of the completion. TimeoutError when there is none."""
        self.sock.settimeout(timeout)
        while cid not in self.done:
            self._pump()
        status, dw0 = self.done.pop(cid)
        self.writes.pop(cid, None)
        if status != 0:
            self.reads.pop(cid, None)
            raise NvmeError(status)
        return dw0

    def close(self):
        self.sock.close()


class Host:
    """A controller with two I/O queues, used in turn. Offsets and lengths are in bytes.

    Two, for three connections in all: a target of two reactors deals them out one after the
    other, and the I/O of a host with one queue would never leave the reactor of its first."""

    def __init__(self, port, nqn, host=None, addr="127.0.0.1"):
        host = host or uuid.uuid4()
        self.admin = Queue(port, nqn, host, 0, addr=addr)
        # CC: enabled, I/O queue entries of 64 and 16 bytes
        sqe = Queue.sqe(FABRICS)
        struct.pack_into("<IQ", sqe, 44, 0x14, 0x460001)
        self.admin.wait(self.admin.submit(sqe))
        end = time.monotonic() + 10
        while not self._ready():
            if time.monotonic() > end:
                raise TimeoutError("the controller is not ready")
        self.io = [Queue(port, nqn, host, qid, self.admin.cntlid, addr) for qid in (1, 2)]

    def _ready(self):
        sqe = Queue.sqe(FABRICS)
        sqe[4] = 4
        struct.pack_into("<I", sqe, 44, 0x1c)
        return self.admin.wait(self.admin.submit(sqe)) & 1

    def start(self, opcode, offset, length, data=None, nsid=1):
        assert length <= MIB or opcode == DSM, "more than a host may send in one command"
        sqe = Queue.sqe(opcode, nsid)
        if opcode == DSM:
            data = struct.pack("<IIQ", 0, length // BLOCK, offset // BLOCK)
            struct.pack_into("<II", sqe, 40, 0, 4)
        elif opcode != FLUSH:
            struct.pack_into("<QH", sqe, 40, offset // BLOCK, length // BLOCK - 1)
        io = self.io.pop(0)
        self.io.append(io)
        return io, io.submit(sqe, data, length if opcode == READ else 0)

    def wait(self, command, timeout=30):
        io, cid = command
        io.wait(cid, timeout)
        return bytes(io.reads.pop(cid, b""))

    def read(self, offset, length, **kw):
        return self.wait(self.start(READ, offset, length, **kw))

    def write(self, offset, data, **kw):
        self.wait(self.start(WRITE, offset, len(data), data, **kw))

    def write_zeroes(self, offset, length):
        self.wait(self.start(WRITE_ZEROES, offset, length))

    def unmap(self, offset, length):
        self.wait(self.start(DSM, offset, length))

    def flush(self):
        self.wait(self.start(FLUSH, 0, 0))

    def push(self, commands, seconds):
        """Sends the target the data that it asks for, for so long at most. Returns, for each
        command, whether it was answered."""
        end = time.monotonic() + seconds
        queues = {io.sock: io for io, _ in commands}
        while (left := end - time.monotonic()) > 0 and any(c not in io.done for io, c in commands):
            for sock in select.select(queues, [], [], left)[0]:
                queues[sock].sock.settimeout(10)
                queues[sock]._pump()
        return [cid in io.done for io, cid in commands]

    def close(self):
        for q in (*self.io, self.admin):
            q.close()


def export(tgt, port, nqn, bdev_name, uid=None, listen=True, addr="127.0.0.1", **opts):
    """Serves the bdev as namespace 1 of a subsystem of its own, over TCP."""
    if not any(t["trtype"] == "TCP" for t in tgt.rpc("nvmf_get_transports")):
        tgt.rpc("nvmf_create_transport", trtype="TCP", max_io_size=1048576)
    tgt.rpc("nvmf_create_subsystem", nqn=nqn, allow_any_host=True, max_namespaces=2, **opts)
    ns = {"bdev_name": bdev_name, "nsid": 1}
    if uid is not None:
        # An identity of its own: a bdev_nvme of the same process registers it as a name
        ns.update(uuid=str(uid), nguid=uid.hex.upper())
    tgt.rpc("nvmf_subsystem_add_ns", nqn=nqn, namespace=ns)
    if listen:
        tgt.rpc("nvmf_subsystem_add_listener", nqn=nqn, listen_address={
            "trtype": "TCP", "adrfam": "IPv4", "traddr": addr, "trsvcid": str(port)})


class Volume:
    """What the host of a volume knows of it: each block holds what the last acknowledged
    write put there, or what a write that was never acknowledged may have put there."""

    def __init__(self, size, rng):
        self.blocks = size // BLOCK
        self.rng = rng
        self.host = None
        # block -> the set of values it may hold; a block not in it is all zeroes
        self.may_hold = {}
        self.stamp = 0
        # value -> the write that it is of, and the block
        self.origin = {}

    def payload(self, block, count):
        """A digest, or the parity of an old block and a new one would pass for a third one."""
        self.stamp += 1
        values = [hashlib.md5(b"%d %d" % (self.stamp, block + i)).digest() for i in range(count)]
        self.origin.update((v, (self.stamp, block + i)) for i, v in enumerate(values))
        return values, b"".join(v * (BLOCK // 16) for v in values)

    def spread(self, block, values, acknowledged):
        for i, v in enumerate(values):
            self.may_hold[block + i] = {v} if acknowledged else \
                self.may_hold.get(block + i, {bytes(16)}) | {v}

    def write(self, block, count):
        """True once acknowledged; False when it failed, and the blocks may hold either."""
        values, data = self.payload(block, count)
        try:
            self.host.write(block * BLOCK, data)
        except NvmeError:
            self.spread(block, values, False)
            return False
        except (ConnectionError, TimeoutError):
            self.spread(block, values, False)
            raise
        self.spread(block, values, True)
        return True

    def zero(self, block, count, unmap=False):
        """An unmapped block reads as zeroes, or as before: a trim is a hint."""
        (self.host.unmap if unmap else self.host.write_zeroes)(block * BLOCK, count * BLOCK)
        self.spread(block, [bytes(16)] * count, not unmap)

    def write_some(self, n, area=None, longest=64):
        """n random writes; returns how many were acknowledged."""
        first, last = area or (0, self.blocks)
        acked = 0
        for _ in range(n):
            count = self.rng.choice((1, 1, 2, 7, longest))
            acked += self.write(self.rng.randrange(first, last - count + 1), count)
        return acked

    def crash_writes(self, blocks, count, seconds):
        """Writes sent together, of count blocks at each of these. The target has so long to do
        them: it is about to die. Returns how many it answered."""
        sent = []
        for block in blocks:
            values, data = self.payload(block, count)
            sent.append((block, values, self.host.start(WRITE, block * BLOCK, len(data), data)))
        answered = self.host.push([command for _, _, command in sent], seconds)
        for (block, values, _), done in zip(sent, answered):
            self.spread(block, values, done)
        return sum(answered)

    def anywhere(self, n, count):
        """n places for as many blocks each, that do not overlap."""
        return [i * count for i in self.rng.sample(range(self.blocks // count), n)]

    def check(self, test, blocks=None, read=None):
        """Every block written, or those given, holds one of the values it may hold. The value
        found is the block's from now on: a later read must find the same."""
        read = read or self.host.read
        blocks = sorted(self.may_hold if blocks is None else blocks)
        while blocks:
            count = 1
            while count < min(256, len(blocks)) and blocks[count] == blocks[0] + count:
                count += 1
            data = read(blocks[0] * BLOCK, count * BLOCK)
            for i, block in enumerate(blocks[:count]):
                self._check_block(test, block, data[i * BLOCK:(i + 1) * BLOCK])
            del blocks[:count]

    def _check_block(self, test, block, data):
        value = data[:16]
        if data != value * (BLOCK // 16):
            test.fail(f"block {block} is torn")
        if value not in self.may_hold.get(block, {bytes(16)}):
            test.fail(f"block {block} holds (write, block) {self.origin.get(value, value.hex())}, "
                      f"instead of {[self.origin.get(v, 0) for v in self.may_hold.get(block, ())]}")
        self.may_hold[block] = {value}
