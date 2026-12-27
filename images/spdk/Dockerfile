# syntax=docker/dockerfile:1
# ============================================================================
# SPDK Data Engine — Production container (scratch-based, ~14 MB)
# ============================================================================
#
# Multi-stage build:
#   Stage 1 (builder)    — Compiles SPDK from source on Fedora 43
#   Stage 1b (unit-tests) — Runs the unit tests of what the series patches and of
#                           the modules, on the tree built in stage 1
#   Stage 2 (collector)  — Collects exact runtime closure (binary + shared libs)
#   Stage 3 (final)      — Scratch-based, no shell, no package manager
#
# Build:
#   docker build -f images/spdk/Dockerfile -t ghcr.io/evariops/spdk:v26.09.0 .
#
# Required K8s securityContext:
#   capabilities:
#     add:  [SYS_ADMIN, IPC_LOCK]
#     drop: [ALL]
#   readOnlyRootFilesystem: true
#   runAsNonRoot: true
#   runAsUser: 1000
#
# Required volume mounts:
#   - /dev/hugepages (hostPath)
#   - /var/tmp       (emptyDir — shared with sidecar for RPC socket)
#
# ============================================================================

# ============================================================================
# Stage 1: Build SPDK from source
# ============================================================================
# Digest-pinned (2026-08-03): the rolling :43 tag shipped a broken python3-pip
# (pip-internal TypeError in pkgdep.sh) — this is the digest of the last green
# build (2026-07-16). Bump deliberately, never by drift.
FROM docker.io/library/fedora:43@sha256:f01112b9a1f1d0504ad962d9adfa401425033f8ab067e0a821904ebdde5b8ca5 AS builder

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

ARG SPDK_VERSION=v26.09
# Supply chain: a git TAG is mutable — pin the exact upstream commit and
# verify it after clone, so a moved/replaced tag fails the build instead of
# silently shipping different sources. The full hash: a short one is not a pin,
# another commit can be made to match it.
ARG SPDK_COMMIT_SHA=0bbb7fe4dccfb31e8d446da8822360704949d1e9

WORKDIR /build

# hadolint ignore=DL3041
RUN dnf install -y --setopt=install_weak_deps=False --nodocs git && \
    dnf clean all && rm -rf /var/cache/dnf

RUN git clone --branch "${SPDK_VERSION}" --depth 1 --recurse-submodules \
        https://github.com/spdk/spdk.git && \
    ACTUAL="$(git -C spdk rev-parse HEAD)" && \
    if [ "${ACTUAL}" != "${SPDK_COMMIT_SHA}" ]; then \
        echo "FATAL: tag ${SPDK_VERSION} resolves to ${ACTUAL}, expected ${SPDK_COMMIT_SHA} (tag moved?)" >&2; \
        exit 1; \
    fi

WORKDIR /build/spdk

# ── Build dependencies — BEFORE the modules and patches ──
# They depend on the upstream tree alone (pkgdep.sh is upstream's), so a change
# to a patch or a module no longer invalidates these layers: only the apply,
# configure and make below run again.

# Fedora's CMake rejects cmake_minimum_required(<3.5) in SPDK subprojects (ISA-L, etc.)
ENV CMAKE_POLICY_VERSION_MINIMUM=3.5
# PyPI drift-pin: pip 26.2 added a required kwarg to make_requirement_preparer
# that no pip-tools release passes yet — pkgdep's pip-compile dies on a
# pip-internal TypeError ('allow_editables'). Since v26.09, pkgdep itself
# installs "pip<26", so a pip 26.x pin no longer resolves: constrain the last
# pip below 26 with pip-tools 7.5.3 / setuptools 83.0.0. PIP_CONSTRAINT is
# honored by every pip invocation in pkgdep.sh. Bump deliberately.
RUN printf 'pip==25.3\npip-tools==7.5.3\nsetuptools==83.0.0\n' > /tmp/pip-constraints.txt
ENV PIP_CONSTRAINT=/tmp/pip-constraints.txt
RUN ./scripts/pkgdep.sh -d
# pkgdep installs the Python dependencies into this venv. The build needs them
# since v26.09: make generates the RPC decoders from schema/schema.yaml with
# scripts/genrpc.py (pyyaml, jinja2).
ENV PATH="/var/spdk/dependencies/pip/bin:${PATH}"

# Ensure io_uring and AIO dependencies are present (pkgdep.sh may not install them)
# and the sanitizers' runtimes for SANITIZE=yes.
RUN dnf install -y --setopt=install_weak_deps=False --nodocs liburing-devel libaio-devel glibc-static \
        libasan libubsan libtsan && \
    dnf clean all && rm -rf /var/cache/dnf

# ── Inject CBT + tier modules and patches ──
COPY module/bdev/cbt/ module/bdev/cbt/
COPY module/bdev/tier/ module/bdev/tier/
# The bench their unit suites share (compiled by the unit-tests stage only)
COPY module/bdev/ut/ module/bdev/ut/
COPY patches/ /build/patches/

# Register CBT + tier in the bdev module build, link list, and deps & apply patches
# hadolint ignore=SC2016
RUN sed -i '/^DIRS-y += delay/s/$/ cbt tier/' module/bdev/Makefile && \
    sed -i '/^BLOCKDEV_MODULES_LIST += bdev_zone_block/a BLOCKDEV_MODULES_LIST += bdev_cbt\nBLOCKDEV_MODULES_LIST += bdev_tier' mk/spdk.modules.mk && \
    sed -i '/^DEPDIRS-bdev_passthru/a DEPDIRS-bdev_cbt := $(BDEV_DEPS_THREAD)\nDEPDIRS-bdev_tier := $(BDEV_DEPS_THREAD)' mk/spdk.lib_deps.mk && \
    sed -i '/^DEPDIRS-bdev_lvol/s/$/ bdev_tier/' mk/spdk.lib_deps.mk && \
    for p in /build/patches/*.patch; do echo "Applying ${p}" && git apply "${p}" || exit 1; done

# Configure: static SPDK libs + minimal module set.
#
# --without-shared      All SPDK code linked statically into spdk_tgt.
#                        Only system .so files needed at runtime.
#
# Modules KEPT (required by project features):
#   bdev_lvol   — thin provisioning, snapshots, clones
#   bdev_raid   — raid0, raid1 (Nexus), concat (the real levels; SPDK has no
#                 raid6 or raid10)
#   raid5f      — XOR single-parity full-stripe-write raid (one parity strip;
#                 not Reed-Solomon) — the erasure-coded capacity tier
#   bdev_nvme   — NVMe-oF initiator for remote replicas
#   bdev_malloc — RAM disks for testing / fast scratch
#   bdev_uring  — io_uring bdev for modern kernels (>= 5.1), SATA SSDs
#   bdev_aio    — Linux AIO bdev fallback for all block devices
#   nvmf_tcp    — NVMe-oF TCP target
#   ublk        — a volume served to its own node's kernel as a block device
#                 (/dev/ublkb<id>), with no NVMe-oF in between; patches
#                 0058-0061 (request size, claim, resize, planned restart)
#
# Modules REMOVED (unused attack surface):
#   iscsi-initiator, vhost, virtio, fsdev (FUSE), daos, rbd (Ceph),
#   dpdk-compressdev
#
# STILL LINKED, though nothing here uses them: upstream's configure has no switch
# for the iSCSI target (lib/iscsi), NBD, FTL, or the error, delay, passthru, gpt,
# null and split bdevs. They are reachable through the RPC socket alone, whose mode
# (0600, patch 0010) is therefore the boundary; an iSCSI target listens only once a
# portal group is created.
#
# ublk is built only when asked for (--with-ublk), and the configure is checked
# for it: without the flag the image built, silently, with no ublk at all.
#
# Declared here and not at the top: an ARG is part of the cache key of every RUN
# after it, and the dependency layers above are the same for every build.
ARG TARGETARCH
ARG BUILD_TYPE=release
# "yes" builds with AddressSanitizer and UndefinedBehaviorSanitizer, "thread" with
# ThreadSanitizer: the trees the tests of a PR run on. Never for an image.
ARG SANITIZE=no
RUN SPDK_ARCH=$([ "${TARGETARCH}" = "arm64" ] && echo "armv8-a" || echo "nehalem") && \
    DEBUG_FLAG=$([ "${BUILD_TYPE}" = "debug" ] && echo "--enable-debug" || true) && \
    SANITIZE_FLAGS=$(case "${SANITIZE}" in \
        yes) echo "--enable-asan --enable-ubsan" ;; \
        thread) echo "--enable-tsan" ;; \
    esac) && \
    ./configure \
        ${DEBUG_FLAG} \
        ${SANITIZE_FLAGS} \
        --disable-tests \
        --disable-unit-tests \
        --disable-examples \
        --without-shared \
        --with-uring \
        --with-raid5f \
        --target-arch="${SPDK_ARCH}" \
        --without-iscsi-initiator \
        --without-vhost \
        --without-virtio \
        --without-nvme-cuse \
        --without-fsdev \
        --without-daos \
        --without-rbd \
        --with-ublk \
        --without-dpdk-compressdev && \
    grep -q "^CONFIG_UBLK?=y" mk/config.mk

RUN make -j"$(nproc)"

# The takeover proof: drives this image's spdk_tgt, or another image's, through a ublk disk's
# creation, release, recovery and return, on the node it runs on. Linked statically, so that it
# runs in the container of an image that does not carry it. Without arguments it prints its
# usage and exits 2.
COPY images/spdk/takeover-proof/ /build/takeover-proof/
RUN gcc -static -O2 -Wall -Wextra -Werror -o /build/spdk-takeover-proof /build/takeover-proof/spdk-takeover-proof.c && \
    { /build/spdk-takeover-proof 2> /dev/null; test $? -eq 2; } && \
    # Its own test: the tool against fake targets and disks, so that it fails when it must.
    gcc -O1 -g -Wall -Wextra -Werror -o /tmp/test_takeover_proof /build/takeover-proof/test_takeover_proof.c && \
    /tmp/test_takeover_proof && rm /tmp/test_takeover_proof

# What this image was built with, for a client that cannot run a shell in it (the
# release image is FROM scratch): the operator's image warmer runs it on each node
# before a rollout, and a node that serves ublk disks is not rolled onto an image
# without ublk. One feature per line, also written to the file named as argument
# (the container's termination log). Linked against the libc spdk_tgt already needs.
RUN { echo spdk; \
      grep -q "^CONFIG_UBLK?=y" mk/config.mk && echo ublk; \
      test -n "$(find /build/patches -name '0064-*.patch')" && echo ublk-identity; \
      test -n "$(find /build/patches -name '0065-*.patch')" && echo ublk-target-report; \
      test -n "$(find /build/patches -name '0067-*.patch')" && echo ublk-zero-copy; \
      test -n "$(find /build/patches -name '0070-*.patch')" && echo ublk-offset; \
      test -x /build/spdk-takeover-proof && echo takeover-proof; \
      test -n "$(find /build/patches -name '0073-*.patch')" && echo nvme-async-aen; \
      test -n "$(find /build/patches -name '0076-*.patch')" && echo nvmf-local; \
      test -n "$(find /build/patches -name '0078-*.patch')" && echo reactors-multi; \
      test -n "$(find /build/patches -name '0082-*.patch')" && echo ublk-auto-buf-reg; \
      true; } > /build/features.txt && \
    { printf '#include <stdio.h>\nstatic const char features[] =\n'; \
      sed 's/.*/"&\\n"/' /build/features.txt; \
      printf ';\nint main(int argc, char **argv)\n{\n\tFILE *out;\n\n\tfputs(features, stdout);\n'; \
      printf '\tif (argc > 1) {\n\t\tout = fopen(argv[1], "w");\n\t\tif (out == NULL) {\n\t\t\treturn 1;\n\t\t}\n'; \
      printf '\t\tfputs(features, out);\n\t\tfclose(out);\n\t}\n\treturn 0;\n}\n'; } > /build/spdk-features.c && \
    gcc -O2 -Wall -Werror -o /build/spdk-features /build/spdk-features.c && \
    /build/spdk-features

# Strip debug symbols in release mode (~30-40% binary size reduction)
# Debug builds keep symbols for perf top, perf record, gdb attach
RUN if [ "${BUILD_TYPE}" != "debug" ]; then \
      strip --strip-all build/bin/spdk_tgt; \
    fi


# ============================================================================
# Stage 1b: Unit tests of what the series patches, and of the modules
# ============================================================================
# On the tree just built, not a second build: the suites are compiled against
# the libraries above and run here. Both images derive from this stage (the
# collector below, and the debug image's COPY). The suites run in the DEBUG
# build (asserts on, the configuration upstream runs them in), on each arch; a
# failing suite fails that build, and the release publish needs every build of
# the matrix. The release build passes through at no cost. A PR runs this stage
# alone, with SANITIZE=yes, before anyone has approved an image build for it.
# images/spdk/unit-tests.map says which suites a patched file owes; see
# patches/README.md ("Unit tests").
FROM builder AS unit-tests

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

ARG BUILD_TYPE=release

COPY images/spdk/unit-tests.sh images/spdk/unit-tests.map /build/unit-tests/
COPY test/ test/evariops/
RUN if [ "${BUILD_TYPE}" = "debug" ]; then \
      /build/unit-tests/unit-tests.sh /build/patches /build/unit-tests/unit-tests.map; \
    else \
      echo "Unit tests run in the debug build of this pipeline (asserts on)."; \
    fi


# ============================================================================
# Stage 1c: The whole stack, on real targets
# ============================================================================
# The spdk_tgt just built, several of them, that serve files over NVMe/TCP and LOCAL to a
# host written for this: no hugepage, no privilege, no kernel module, so that every PR runs
# it (test/stack/run.py). With SANITIZE=thread, on two reactors, for the races between them.
# No image derives from this stage.
FROM builder AS stack-tests

ARG SANITIZE=no

COPY test/ test/evariops/
RUN if [ "${SANITIZE}" = "thread" ]; then \
      test/evariops/stack/tsan/build.sh && export STACK_CORES=0x3; \
    fi && \
    test/evariops/stack/run.py .


# ============================================================================
# Stage 2: Collect the exact runtime closure
# ============================================================================
FROM unit-tests AS collector

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN set -euo pipefail && \
    mkdir -p /rt/usr/local/bin /rt/etc /rt/var/tmp /rt/tmp && \
    \
    # ── Binary ──
    cp build/bin/spdk_tgt /rt/usr/local/bin/ && \
    cp /build/spdk-features /rt/usr/local/bin/ && \
    cp /build/spdk-takeover-proof /rt/usr/local/bin/ && \
    \
    # ── Shared libs: copy ONLY the .so files ldd reports ──
    ldd build/bin/spdk_tgt | awk '/=>/{print $3}' | sort -u > /tmp/libs.txt && \
    while read -r lib; do \
        [ -f "${lib}" ] || continue; \
        dir="/rt$(dirname "${lib}")"; \
        mkdir -p "${dir}"; \
        cp --dereference "${lib}" "${dir}/"; \
    done < /tmp/libs.txt && \
    \
    # ── The packages they come from: a scratch image has no package database, and
    #    an SBOM made of it would name neither glibc nor OpenSSL ──
    mkdir -p /rt/usr/local/share/spdk && \
    xargs -r rpm -qf --qf '%{NAME}\t%{EPOCHNUM}\t%{VERSION}-%{RELEASE}\t%{ARCH}\n' \
        < /tmp/libs.txt | sort -u > /rt/usr/local/share/spdk/runtime-packages.tsv && \
    grep -q '^glibc' /rt/usr/local/share/spdk/runtime-packages.tsv && \
    \
    # ── Dynamic linker (path hard-coded in ELF PT_INTERP) ──
    interp=$(readelf -l build/bin/spdk_tgt \
             | awk '/interpreter:/{gsub(/[\[\]]/, ""); print $NF}') && \
    mkdir -p "/rt$(dirname "${interp}")" && \
    cp --dereference "${interp}" "/rt${interp}" && \
    \
    # ── Minimal /etc so glibc works without NSS module lookups ──
    printf 'spdk:x:1000:1000::/:\n'            > /rt/etc/passwd        && \
    printf 'spdk:x:1000:\n'                    > /rt/etc/group         && \
    printf 'passwd: files\ngroup: files\n'     > /rt/etc/nsswitch.conf && \
    \
    # ── OpenSSL config (DPDK/SPDK init requires openssl.cnf) ──
    mkdir -p /rt/etc/pki/tls                                           && \
    printf '%s\n' \
        '# Minimal OpenSSL config for SPDK scratch image' \
        'openssl_conf = openssl_init' \
        '' \
        '[openssl_init]' \
        'ssl_conf = ssl_module' \
        '' \
        '[ssl_module]' \
        'system_default = system_default_sect' \
        '' \
        '[system_default_sect]' \
        'MinProtocol = TLSv1.2' \
        'CipherString = DEFAULT:@SECLEVEL=2' \
        '' \
        '[default_sect]' \
        > /rt/etc/pki/tls/openssl.cnf


# ============================================================================
# Stage 3: Debug image (Fedora-based — shell, gdb, strace, perf, RPC scripts)
# ============================================================================
# Built only when explicitly targeted:
#   docker build --target debug --build-arg BUILD_TYPE=debug .
# ============================================================================
# Same digest pin as the builder stage (see comment there).
FROM docker.io/library/fedora:43@sha256:f01112b9a1f1d0504ad962d9adfa401425033f8ab067e0a821904ebdde5b8ca5 AS debug

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

# Install runtime libs (same Fedora as builder — ABI-compatible) + debug tooling
RUN dnf install -y --setopt=install_weak_deps=False --nodocs \
        liburing \
        libaio \
        libuuid \
        openssl-libs \
        numactl-libs \
        libiscsi \
        gdb \
        strace \
        perf \
        lsof \
        procps-ng \
        iproute \
        nvme-cli \
        python3 \
        jq \
    && dnf clean all && rm -rf /var/cache/dnf

# Binary only (runtime .so provided by Fedora packages above). Copied from the
# unit-tests stage, so the debug image too is built only once its suites pass.
COPY --from=unit-tests /build/spdk/build/bin/spdk_tgt /usr/local/bin/spdk_tgt
COPY --from=unit-tests /build/spdk-features /usr/local/bin/spdk-features
COPY --from=unit-tests /build/spdk-takeover-proof /usr/local/bin/spdk-takeover-proof

# spdk_dd is the raid5f bench's full-stripe writer: raid5f only accepts full-stripe
# writes, and remote initiators are MDTS-bounded, so the writer must run INSIDE the
# target pod. Patch 0024 makes its exit code honest.
COPY --from=unit-tests /build/spdk/build/bin/spdk_dd /usr/local/bin/spdk_dd

# SPDK RPC scripts (useful for live debugging: rpc.py, spdkcli, etc.)
COPY --from=unit-tests /build/spdk/scripts/ /usr/local/share/spdk/scripts/

LABEL org.opencontainers.image.title="SPDK Data Engine (debug)" \
      org.opencontainers.image.description="Fedora-based SPDK debug image with gdb, strace, perf, and RPC scripts" \
      org.opencontainers.image.vendor="Evariops" \
      org.opencontainers.image.source="https://github.com/Evariops/spdk" \
      org.opencontainers.image.licenses="Apache-2.0" \
      io.k8s.security.capabilities.required="SYS_ADMIN,IPC_LOCK"

ENV PATH="/usr/local/bin:/usr/local/share/spdk/scripts:/usr/local/sbin:/usr/sbin:/usr/bin:/sbin:/bin" \
    LD_LIBRARY_PATH="/lib64:/lib:/usr/lib64:/usr/lib" \
    SPDK_RPC_SOCKET="/var/tmp/spdk.sock" \
    SPDK_CPU_MASK="0x1"

EXPOSE 4420

USER 1000:1000

ENTRYPOINT ["/usr/local/bin/spdk_tgt"]
CMD ["-r", "/var/tmp/spdk.sock", "-m", "0x1", "--wait-for-rpc"]


# ============================================================================
# Stage 4: Production image (scratch — nothing but spdk_tgt + its libs)
# ============================================================================
FROM scratch

LABEL org.opencontainers.image.title="SPDK Data Engine" \
      org.opencontainers.image.description="Ultra-minimal hardened SPDK for NVMe-oF TCP (built without RDMA)" \
      org.opencontainers.image.vendor="Evariops" \
      org.opencontainers.image.source="https://github.com/Evariops/spdk" \
      org.opencontainers.image.licenses="Apache-2.0" \
      io.k8s.security.capabilities.required="SYS_ADMIN,IPC_LOCK"

COPY --from=collector /rt/ /

ENV PATH="/usr/local/bin" \
    LD_LIBRARY_PATH="/lib64:/lib:/usr/lib64:/usr/lib" \
    SPDK_RPC_SOCKET="/var/tmp/spdk.sock" \
    SPDK_CPU_MASK="0x1"

EXPOSE 4420

# Non-root: enough for NVMe-oF/TCP. ublk and VFIO need uid 0 with SYS_ADMIN and
# IPC_LOCK: a capability added to a container that runs as uid 1000 is not effective
# (README, "K8s securityContext").
USER 1000:1000

ENTRYPOINT ["/usr/local/bin/spdk_tgt"]
CMD ["-r", "/var/tmp/spdk.sock", "-m", "0x1", "--wait-for-rpc"]
