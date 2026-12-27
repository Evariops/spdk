#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
#
# build.sh
#
# From the root of an SPDK tree built with --enable-tsan: makes of its spdk_tgt one that starts,
# and that reports races only. Links it over tsan_env.c, which says whom it wraps by the names
# it defines.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
obj="$(mktemp --suffix=.o)"
trap 'rm -f "${obj}"' EXIT

cc -g -O1 -fsanitize=thread -Wall -Wextra -Werror -Iinclude -c "${here}/tsan_env.c" -o "${obj}"
wrapped="$(nm --defined-only "${obj}" | sed -n 's/.* T __wrap_//p')"
flags="${obj}"
for name in ${wrapped}; do
	flags+=" -Wl,--wrap=${name}"
done
# gcc instruments the resolver of a target_clones function, which runs before the sanitizer is
# there to answer: the process dies as it is loaded.
rm -f lib/util/math.o
CFLAGS="'-Dtarget_clones(...)='" make -C lib/util
rm -f build/bin/spdk_tgt
LDFLAGS="${flags}" make -C app/spdk_tgt
# Not grep -q: it leaves at the first match, nm dies of SIGPIPE, and pipefail makes that a failure.
nm build/bin/spdk_tgt | grep " T __wrap_spdk_ring_enqueue" > /dev/null
