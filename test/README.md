# The tests of this repository

What a patch or a module does is tested in the unit suites next to it ([patches/README.md](../patches/README.md#unit-tests)). This directory holds what goes across them. It is copied to `test/evariops/` of the SPDK tree, and every pull request runs all of it.

## `unit/`: every failure, one by one

A suite `unit/<name>_faults/` takes a piece of the code that the fork wrote and fails each call of it that can fail: memory, a submission, a channel, a descriptor, the I/O of a disk. First one at a time, then from one on. After each, the suite checks that:

- the caller had one answer, an error or the work done;
- nothing leaks and nothing stays held;
- the same act, asked again, succeeds;
- no acknowledged write is lost, nor after a power cut.

[`unit/ut_faults.h`](unit/ut_faults.h) finds those calls at compile time and explains how to write a suite. **A call on a line of the fork that no test has failed breaks the suite**, so an allocation comes with the test of its failure. A call that cannot be reached is excused by name, with the reason. In the files of SPDK, the lines of the fork are those [`unit/fork-lines.sh`](unit/fork-lines.sh) finds.

The other suites of `unit/` cover code that no upstream suite compiles.

`unit/raid_random/` draws its sequences: I/O, RPCs, disks that go, come back or fail, a target that stops, in an order that nobody chose. It runs the same 400 each time and one more, whose seed it prints. A sequence that failed is run again, told step by step, by `RAID_RANDOM_SEED=<n>`; `RAID_RANDOM_FROM` and `RAID_RANDOM_COUNT` run others.

## `stack/`: the whole target

Real `spdk_tgt` processes, on files, driven over their RPC socket by [`stack/stack.py`](stack/stack.py), with an NVMe/TCP host written in Python ([`stack/nvmf_tcp.py`](stack/nvmf_tcp.py)). Neither hugepages, nor a privilege, nor a kernel module.

| File | What it does |
|:-----|:-------------|
| `test_replicated_volume.py` | the volume of the product: two nodes, a tier and an lvol on each, a raid1 over LOCAL and TCP, a cbt, a host. Loses a node, a disk, the bytes of a disk, has a node that hangs, dies with writes on their way, and stops during a rebuild. |
| `test_tier_lvol.py` | moves under load, quiesce, retirement of a disk, crashes, a metadata disk that leaves and comes back |
| `test_lvol_resized.py` | volumes grown between two snapshots, then without the snapshots, across stops and crashes |
| `test_parity.py` | raid5f: corruption on data and on parity, a missing member, a crash with writes on their way |
| `test_thin_members.py` | a raid1 over thin volumes whose stores are full after a snapshot |
| `test_reactors.py` | several hosts that write on every reactor while members leave, clusters move, snapshots are taken |
| `test_zero_copy.py` | a host disconnected with reads under way receives its own data or nothing. Goes by the address of a real interface: SPDK copies what it sends to the loopback. A read is answered with its data, without waiting for the host's TCP to acknowledge them. A target that may lock no more memory sends copies |
| `test_connections.py` | what a connection that ended leaves behind: a detach during a reconnection, a write that the network delivers late, one still at the disk, a node that rebooted, a discovered node that dies, sixty hosts |
| `test_interruptions.py` | two remote legs attached with the timeouts of the contract. One or both hang, for 7 s, then for longer than the timeouts. One loses its network, or its target restarts, for longer than `fast_io_fail_timeout_sec`, then for less. The Keep Alive of the host is answered meanwhile. The network is cut with a socket filter, which some kernels keep for `CAP_NET_ADMIN`: skipped there |
| `test_rpc_*.py` | the contract of each RPC of the fork ([`stack/contract.py`](stack/contract.py)) |

The host remembers each write it was acknowledged, and reads them all back: `Volume.check()`.

**The contract of a method** is held by `ContractTest.contract()`: a parameter unknown, missing or of the wrong type is refused, each refusal of [docs/RPC-CONTRACT.md](../docs/RPC-CONTRACT.md) has its errno, none of them changes the state of the target, and the good request answers. `run.py` fails when the fork registers a method that no test took through it.

**Races**: the same tests run on two reactors with ThreadSanitizer. [`stack/tsan/tsan_env.c`](stack/tsan/tsan_env.c) tells it what the rings and pools of DPDK promise, and [`stack/tsan/suppressions`](stack/tsan/suppressions) lists the races that do no harm, each with the reason.

## Running them

As CI does, sanitizers included (`docker build` is enough):

```sh
docker build -f images/spdk/Dockerfile --target unit-tests  --build-arg BUILD_TYPE=debug --build-arg SANITIZE=yes .
docker build -f images/spdk/Dockerfile --target stack-tests --build-arg BUILD_TYPE=debug --build-arg SANITIZE=yes .
docker build -f images/spdk/Dockerfile --target stack-tests --build-arg BUILD_TYPE=debug --build-arg SANITIZE=thread .
```

One test, against a tree already built, from `test/stack/`:

```sh
STACK_TGT=<tree>/build/bin/spdk_tgt python3 -m unittest -v test_parity.Parity.test_after_a_crash
```

A failure prints the seed of its random writes: `STACK_SEED=<n>` plays them again. `STACK_KEEP=1` keeps the disks and the logs.
