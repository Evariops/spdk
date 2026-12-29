# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""A real spdk_tgt, its disks (files), its RPC socket, and what every test of the stack
asks of it.

A target runs without hugepages, without a privilege and without a special kernel: the
tests run in an image build. It is the debug build with the sanitizers, so a stop is a
check too: clean exit, no report, no leak.
"""

import contextlib
import ctypes
import errno
import glob
import itertools
import json
import os
import random
import shutil
import signal
import socket
import subprocess
import tempfile
import time
import unittest
import uuid

TGT = os.environ.get("STACK_TGT", "build/bin/spdk_tgt")
REACTORS = int(os.environ.get("STACK_CORES", "0x1"), 16).bit_count()
# One of the tests that run side by side (see run.py)
SLOT = int(os.environ.get("STACK_SLOT", "0"))
# One line per RPC, for the contract (see run.py): what was asked, and whether it was done.
CALLS = os.environ.get("STACK_CALLS")

INVALID_PARAMS = -32602

BLOCK = 4096
KIB = 1024
MIB = 1024 * KIB

REPORTS = ("ERROR: AddressSanitizer", "ERROR: LeakSanitizer", "runtime error:", "Assertion `",
           "WARNING: ThreadSanitizer")


PR_SET_PDEATHSIG = 1
# The same number on every architecture
IO_URING_SETUP = 425
LIBC = ctypes.CDLL(None, use_errno=True)


def die_with_the_test():
    LIBC.prctl(PR_SET_PDEATHSIG, signal.SIGKILL)


class RpcError(Exception):
    def __init__(self, method, error):
        super().__init__(f"{method}: {error}")
        self.code = error["code"]
        self.message = error.get("message", "")

    def says(self, err):
        """The errno, as the code or in the message: the fork's RPCs do one or the other. The
        code of invalid parameters is JSON-RPC's own."""
        return (self.code == -err or os.strerror(err) in self.message or
                (err == errno.EINVAL and self.code == INVALID_PARAMS))


class Rpc:
    """One connection. An answer is waited for by its id, so that a test can ask for
    something else while an RPC runs."""

    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
        self.buf = ""
        self.ids = itertools.count(1)
        self.answers = {}
        self.methods = {}

    def send(self, method, params=None):
        i = next(self.ids)
        req = {"jsonrpc": "2.0", "id": i, "method": method}
        if params is not None:
            req["params"] = params
        self.methods[i] = method
        self.sock.sendall(json.dumps(req).encode())
        return i

    def wait(self, i, timeout=60):
        end = time.monotonic() + timeout
        decoder = json.JSONDecoder()
        while i not in self.answers:
            try:
                answer, n = decoder.raw_decode(self.buf)
                self.buf = self.buf[n:].lstrip()
                self.answers[answer["id"]] = answer
                continue
            except ValueError:
                pass
            self.sock.settimeout(max(0.01, end - time.monotonic()))
            try:
                data = self.sock.recv(1 << 20)
            except TimeoutError:
                raise TimeoutError(f"{self.methods[i]} did not answer in {timeout} s") from None
            if not data:
                raise ConnectionError(f"the target closed its socket under {self.methods[i]}")
            self.buf += data.decode()
        answer, method = self.answers.pop(i), self.methods.pop(i)
        if CALLS:
            with open(CALLS, "a", encoding="utf-8") as f:
                f.write(f"{method} {'refused' if 'error' in answer else 'done'}\n")
        if "error" in answer:
            raise RpcError(method, answer["error"])
        return answer["result"]

    def __call__(self, method, timeout=60, **params):
        return self.wait(self.send(method, params or None), timeout)


def cores(n):
    """The mask of the nth target. A reactor never sleeps: two on one core answer each other a time
    slice later, some milliseconds, whatever they do."""
    cpus = sorted(os.sched_getaffinity(0))
    return sum({1 << cpus[((SLOT + n) * REACTORS + i) % len(cpus)] for i in range(REACTORS)})


class Target:
    started = itertools.count()

    def __init__(self, workdir, name="tgt"):
        self.cores = cores(next(Target.started))
        self.dir = workdir
        self.name = name
        self.sock = os.path.join(workdir, name + ".sock")
        self.log = os.path.join(workdir, name + ".log")
        self.proc = None
        self.rpc = None
        self.start()

    def start(self):
        with open(self.log, "ab") as log:
            self.proc = subprocess.Popen(
                [TGT, "--no-huge", "-s", "1024", "-m", hex(self.cores), "-r", self.sock,
                 "--num-trace-entries", "0", "--disable-cpumask-locks"],
                stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=self.dir,
                preexec_fn=die_with_the_test)
        end = time.monotonic() + 60
        while True:
            if self.proc.poll() is not None:
                raise RuntimeError(f"{self.name} did not start\n{self.tail()}")
            try:
                self.rpc = Rpc(self.sock)
                self.rpc("spdk_get_version")
                return
            except (FileNotFoundError, ConnectionError):
                if time.monotonic() > end:
                    raise
                time.sleep(0.05)
            except RpcError:
                # not initialized yet
                time.sleep(0.05)

    def tail(self, lines=40):
        with open(self.log, encoding="utf-8", errors="replace") as f:
            return "".join(f.readlines()[-lines:])

    def reports(self):
        """What the sanitizers and the asserts said, in full: a line each, and what follows it."""
        with open(self.log, encoding="utf-8", errors="replace") as f:
            lines = f.readlines()
        at = [i for i, line in enumerate(lines) if any(r in line for r in REPORTS)]
        return [lines[i].strip() for i in at], "".join(lines[at[0]:at[0] + 200] if at else [])

    def kill(self):
        """The process is gone at once, whatever it was doing."""
        self.proc.send_signal(signal.SIGKILL)
        self.proc.wait()
        self._gone()

    @contextlib.contextmanager
    def hung(self):
        """Its connections are up, and nobody answers."""
        self.proc.send_signal(signal.SIGSTOP)
        while not self._stopped():
            time.sleep(0.001)
        try:
            yield
        finally:
            self.proc.send_signal(signal.SIGCONT)

    def _stopped(self):
        """Every thread of it: a reactor goes on until the thread that has the signal is run."""
        for task in glob.glob(f"/proc/{self.proc.pid}/task/*/stat"):
            with open(task, encoding="ascii") as f:
                if f.read().rpartition(")")[2].split()[0] != "T":
                    return False
        return True

    def stop(self):
        """An orderly stop. The sanitizers have their say on the way out."""
        self.proc.send_signal(signal.SIGTERM)
        try:
            rc = self.proc.wait(60)
        except subprocess.TimeoutExpired:
            self.kill()
            raise AssertionError(f"{self.name} does not stop\n{self.tail()}") from None
        self._gone()
        if rc != 0:
            raise AssertionError(f"{self.name} stopped with {rc}\n{self.tail()}")

    def _gone(self):
        self.rpc.sock.close()
        for path in (self.sock, self.sock + ".lock"):
            if os.path.exists(path):
                os.unlink(path)


class Disk:
    """A file served by bdev_aio. It keeps its content when the target dies, and its uuid as a
    real disk does: a raid knows its members by it."""

    def __init__(self, workdir, name, size):
        self.name = name
        self.path = os.path.join(workdir, name + ".img")
        self.uuid = str(uuid.uuid4())
        with open(self.path, "wb") as f:
            f.truncate(size)

    def plug(self, tgt):
        tgt.rpc("bdev_aio_create", name=self.name, filename=self.path, block_size=BLOCK,
                uuid=self.uuid)

    def unplug(self, tgt):
        tgt.rpc("bdev_aio_delete", name=self.name)

    def read(self, offset, length):
        with open(self.path, "rb") as f:
            f.seek(offset)
            return f.read(length)

    def corrupt(self, offset, length=BLOCK):
        """Flips the bits behind the back of the target, whose reads go to the device."""
        with open(self.path, "r+b") as f:
            f.seek(offset)
            data = f.read(length)
            f.seek(offset)
            f.write(bytes(b ^ 0xff for b in data))
            f.flush()
            os.fsync(f.fileno())
        fd = os.open(self.path, os.O_RDONLY)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        os.close(fd)


def io_uring():
    """Whether the kernel gives rings here. Docker's seccomp profile refuses them, in an image build
    too: local-functional sets STACK_IO_URING, for a test that must have them."""
    if os.environ.get("STACK_IO_URING"):
        return True
    ctypes.set_errno(0)
    LIBC.syscall(IO_URING_SETUP, 0, None)
    return ctypes.get_errno() not in (errno.EPERM, errno.ENOSYS)


# Below those that the kernel gives to connections: a test run side by side would have one of these
# before the target listens, or while it is restarted.
PORTS = itertools.count(10000 + 100 * SLOT)


def free_port():
    for port in PORTS:
        with socket.socket() as s, contextlib.suppress(OSError):
            s.bind(("127.0.0.1", port))
            return port


class StackTest(unittest.TestCase):
    """Has its own directory, targets and ports: the files of tests run side by side."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="stack.")
        self.targets = []
        seed = int(os.environ.get("STACK_SEED", random.randrange(1 << 32)))
        self.rng = random.Random(seed)
        self.seed = seed

    def tearDown(self):
        so_far = self._outcome.result
        failed = any(test is self for test, _ in so_far.failures + so_far.errors)
        reports = []
        try:
            for t in self.targets:
                if t.proc.poll() is None:
                    if failed:
                        t.kill()
                    else:
                        t.stop()
                elif t.proc.returncode not in (0, -signal.SIGKILL):
                    reports.append(f"{t.name} died: {t.proc.returncode}")
        finally:
            for t in self.targets:
                said, in_full = t.reports()
                reports += said
                if failed or reports:
                    print(f"── {self.id()} (STACK_SEED={self.seed}), the log of {t.name} ──")
                    print(in_full, t.tail(60), sep="⋯\n")
            keep = os.environ.get("STACK_KEEP")
            if keep:
                print("kept:", self.dir)
            else:
                shutil.rmtree(self.dir, ignore_errors=True)
        self.assertEqual(reports, [], "a target reported a defect")

    def target(self, name="tgt"):
        t = Target(self.dir, name)
        self.targets.append(t)
        return t

    def disk(self, name, size=256 * MIB):
        return Disk(self.dir, name, size)

    def refused(self, err, tgt, method, **params):
        with self.assertRaises(RpcError, msg=f"{method} {params}") as caught:
            tgt.rpc(method, **params)
        self.assertTrue(caught.exception.says(err),
                        f"{caught.exception}, instead of {errno.errorcode[err]}")

    def until(self, what, cond, timeout=30):
        end = time.monotonic() + timeout
        while True:
            value = cond()
            if value:
                return value
            self.assertLess(time.monotonic(), end, f"{what}: not after {timeout} s")
            time.sleep(0.05)


def rebuilt(tgt, name):
    """No rebuild of the raid is under way, nor about to be. The raid alone does not say so: a
    member is in its place before its rebuild shows, but not before its outcome is open."""
    return (all(o["finished_at"] for o in tgt.rpc("bdev_raid_get_rebuild_outcomes")) and
            "process" not in bdev(tgt, name)["driver_specific"]["raid"])


def bdev(tgt, name):
    """The bdev, or None."""
    try:
        return tgt.rpc("bdev_get_bdevs", name=name)[0]
    except RpcError as e:
        if e.says(errno.ENODEV):
            return None
        raise
