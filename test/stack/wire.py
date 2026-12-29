# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""A network that a test can cut."""

import contextlib
import ctypes
import selectors
import socket
import struct
import threading

SO_ATTACH_FILTER, SO_DETACH_FILTER = 26, 27
# One instruction of a socket filter: keep 0 bytes of the packet
FILTER = ctypes.create_string_buffer(struct.pack("HBBI", 0x06, 0, 0, 0), 8)
DROP_ALL = struct.pack("HP", 1, ctypes.addressof(FILTER))


class Wire:
    """The network between a host and the port of a target. It can keep what the host sends, lose
    the connection on the side of the host alone, and deliver what it kept afterwards: as a network
    that comes back does, or a target that hung, whose kernel had received it all."""

    def __init__(self, port):
        self.to = port
        self.lock = threading.Lock()
        self.selector = selectors.DefaultSelector()
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.links = []         # [host's end, target's end, what is kept or None]
        self.says = (b"", b"")  # what the target says, and what the host hears instead
        self.closed = False
        self.selector.register(self.listener, selectors.EVENT_READ)
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        while not self.closed:
            for key, _ in self.selector.select(0.05):
                with self.lock:
                    if key.fileobj is self.listener:
                        self._link(self.listener.accept()[0])
                    elif key.fileobj.fileno() >= 0:
                        self._forward(key.fileobj, key.data)

    def _link(self, host):
        try:
            target = socket.create_connection(("127.0.0.1", self.to))
        except ConnectionRefusedError:
            host.close()
            return
        self.links.append([host, target, None])
        for end in (host, target):
            self.selector.register(end, selectors.EVENT_READ, self.links[-1])

    def _forward(self, end, link):
        host, target, kept = link
        try:
            data = end.recv(1 << 20)
        except ConnectionError:
            data = b""
        if data and end is host and kept is not None:
            kept.extend(data)
        elif data:
            if end is target:
                data = data.replace(*self.says) if self.says[0] else data
            with contextlib.suppress(OSError):
                (target if end is host else host).sendall(data)
        else:
            self._close(end)
            if kept is None:
                self._close(target if end is host else host)

    def _close(self, end):
        if end.fileno() >= 0:
            self.selector.unregister(end)
            end.close()

    def keep(self):
        """Nothing that the host sends arrives any more, on the connections of now."""
        with self.lock:
            for link in self.links:
                link[2] = bytearray()

    def kept(self):
        with self.lock:
            return sum(len(link[2] or b"") for link in self.links)

    def cut(self):
        """The host loses them. The target does not know."""
        with self.lock:
            for link in self.links:
                if link[2] is not None:
                    self._close(link[0])

    def deliver(self):
        """What was kept arrives, where somebody still listens to it."""
        with self.lock:
            for _, target, kept in self.links:
                if kept and target.fileno() >= 0:
                    with contextlib.suppress(OSError):
                        target.sendall(kept)

    @contextlib.contextmanager
    def silent(self):
        """Nothing passes, in either direction, and nobody is told: the kernel throws away what
        comes for these sockets, connections that begin included, and acknowledges none of it."""
        with self.lock:
            for sock in (self.listener, *(end for link in self.links for end in link[:2])):
                if sock.fileno() >= 0:
                    sock.setsockopt(socket.SOL_SOCKET, SO_ATTACH_FILTER, DROP_ALL)
        try:
            yield
        finally:
            with self.lock:
                for sock in (self.listener, *(end for link in self.links for end in link[:2])):
                    if sock.fileno() >= 0:
                        sock.setsockopt(socket.SOL_SOCKET, SO_DETACH_FILTER, 0)

    def close(self):
        self.closed = True
        self.thread.join()
        for link in self.links:
            for end in link[:2]:
                self._close(end)
        self.listener.close()
