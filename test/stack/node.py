# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
"""A storage node as the control plane drives it: a tier of several disks, an lvolstore on
it, volumes exported over NVMe/TCP, and the reassembly from the superblocks after a
restart (docs/RPC-CONTRACT.md, "Assembly rules")."""

import uuid

from nvmf_tcp import Host, export
from stack import BLOCK, MIB, free_port

CLUSTER_BLOCKS = MIB // BLOCK
# What the metadata of an lvolstore of this size takes: the mirrored region holds nothing
# else, or a volume would have clusters there, in no band.
MD_BLOCKS = 3 * CLUSTER_BLOCKS
ACTIVE, DEGRADED, RETIRED = range(3)


class Node:
    def __init__(self, test, name, disks, size=256 * MIB):
        self.test = test
        self.name = name
        self.disks = {d: test.disk(f"{name}.{d}", size) for d in disks}
        self.bdev = {d: disk.name for d, disk in self.disks.items()}
        self.tgt = test.target(name)

    @property
    def rpc(self):
        return self.tgt.rpc

    def send(self, method, **params):
        return self.tgt.rpc.send(method, params)

    def wait(self, i):
        return self.tgt.rpc.wait(i)

    def format(self):
        """The two first disks carry the mirror of the metadata."""
        for d in self.disks.values():
            d.plug(self.tgt)
        self.rpc("bdev_tier_create", name="tier", md_num_blocks=MD_BLOCKS, cluster_blocks=CLUSTER_BLOCKS)
        for i, d in enumerate(self.disks.values()):
            self.rpc("bdev_tier_add_band", name="tier", base_bdev_name=d.name, tier=i,
                     wwn=f"wwn.{d.name}")
        self.rpc("bdev_tier_register", name="tier")
        self.rpc("bdev_lvol_create_lvstore", bdev_name="tier", lvs_name="lvs", cluster_sz=MIB)

    def reassemble(self, without=None):
        """A new process."""
        self.tgt.start()
        self.assemble(without)

    def assemble(self, without=None):
        """What the superblocks say, the newest first."""
        sbs = {}
        for name, d in self.disks.items():
            if name == without:
                continue
            d.plug(self.tgt)
            sb = self.rpc("bdev_tier_read_sb", name=d.name)
            if sb["valid"]:
                sbs[d.name] = sb
        newest = max(sbs.values(), key=lambda sb: sb["seq"])
        by_wwn = {f"wwn.{name}": name for name, sb in sbs.items()
                  if sb["generation_uuid"] == newest["generation_uuid"]}
        self.rpc("bdev_tier_create", name="tier", md_num_blocks=newest["md_num_blocks"],
                 cluster_blocks=newest["cluster_blocks"])
        for band in newest["bands"]:
            if band["wwn"] not in by_wwn:
                continue
            name = by_wwn[band["wwn"]]
            state = band["state"]
            is_md = band["band_id"] in (newest["md_mirror_a"], newest["md_mirror_b"])
            if is_md and sbs[name]["seq"] < newest["seq"] and state == ACTIVE:
                state = DEGRADED
            self.rpc("bdev_tier_assemble_band", name="tier", base_bdev_name=name,
                     band_id=band["band_id"], tier=band["tier"], wwn=band["wwn"],
                     lba_start=band["lba_start"], num_blocks=band["num_blocks"], state=state,
                     is_md=is_md)
        self.rpc("bdev_tier_register", name="tier")
        self.test.until("the lvolstore is loaded", lambda: self.rpc("bdev_lvol_get_lvstores"))

    def bands(self):
        """By id: their state, their place."""
        return {b["band_id"]: b for b in self.rpc("bdev_tier_get_bands", name="tier")["bands"]}

    def window(self, band):
        b = self.bands()[band]
        return b["lba_start"], b["num_blocks"]

    def create_lvol(self, name, mib):
        self.rpc("bdev_lvol_create", lvol_name=name, size_in_mib=mib, lvs_name="lvs",
                 thin_provision=True)

    def lba_of(self, lvol, cluster):
        r = self.rpc("bdev_lvol_get_cluster_placement", name=f"lvs/{lvol}", start_cluster=cluster,
                     max_clusters=1)
        for c in r["clusters"]:
            if c["index"] == cluster:
                return c["lba"]
        return None

    def band_of(self, lvol, cluster):
        lba = self.lba_of(lvol, cluster)
        if lba is None:
            return None
        return next(i for i, b in self.bands().items()
                    if b["lba_start"] <= lba < b["lba_start"] + b["num_blocks"])

    def check_accounting(self):
        """The clusters the lvolstore has not free are those its volumes hold."""
        lvs = self.rpc("bdev_lvol_get_lvstores")[0]
        held = sum(v["num_allocated_clusters"] for v in self.rpc("bdev_lvol_get_lvols"))
        self.test.assertEqual(lvs["total_data_clusters"] - lvs["free_clusters"], held)

    def serve(self, lvol, uid=None):
        """Exports the volume, again if need be, and connects a host to it."""
        port = free_port()
        nqn = f"nqn.2026-12.io.evariops:{self.name}.{lvol}"
        if any(s["nqn"] == nqn for s in self.rpc("nvmf_get_subsystems")):
            self.rpc("nvmf_delete_subsystem", nqn=nqn)
        export(self.tgt, port, nqn, f"lvs/{lvol}", uid or uuid.uuid4())
        self.port, self.nqn = port, nqn
        return Host(port, nqn)
