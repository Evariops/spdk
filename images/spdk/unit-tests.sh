#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
#
# unit-tests.sh <patches_dir> <map>
#
# Run from the root of an SPDK tree that is already built (the image's builder
# stage). Builds and runs the upstream unit-test suites the patch series owes
# (unit-tests.map says which suites a patched file names), every suite of the
# out-of-tree modules (module/bdev/<module>/ut), and every suite of this repository
# (its test/, copied to test/evariops/ of the tree).
#
# The suites are compiled against the libraries of that build: SPDK is not
# built a second time. Each suite is built from its own leaf directory, because
# the parent Makefiles skip some suites with a mere warning (blob.c wants
# CUnit 2.1-3), and a skip must not read as a pass. A suite whose binary is
# missing after its build fails the stage, as does a suite that fails, or one
# that has not ended after UNIT_TEST_TIMEOUT seconds (600).
set -euo pipefail

# UBSAN only prints by default, and a suite that printed would pass. No effect on a
# build without the sanitizers.
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"

patches_dir="${1:?usage: unit-tests.sh <patches_dir> <map>}"
map="${2:?usage: unit-tests.sh <patches_dir> <map>}"

# Plain bash 3 on purpose (no mapfile, no associative arrays): the selection is
# checkable on any workstation, not only in the builder.

# ── The files the series patches ──
touched=()
while IFS= read -r f; do
	touched+=("${f}")
done < <(sed -n 's|^+++ b/||p' "${patches_dir}"/[0-9]*.patch | sort -u)

# ── The map ──
prefixes=()
suites_of=()
while read -r prefix rest; do
	[[ -z "${prefix}" || "${prefix}" == \#* ]] && continue
	prefixes+=("${prefix}")
	suites_of+=("${rest}")
done < "${map}"

# ── Suites owed ──
owed=()
unmapped=()
for f in "${touched[@]}"; do
	case "${f}" in
		test/unit/*)
			d="$(dirname "${f}")"
			if compgen -G "${d}/*_ut.c" > /dev/null; then
				# A patch's own tests: the leaf directory of the file it touches.
				owed+=("${d}")
			elif [[ "${f}" != */Makefile && "${f}" != test/unit/unittest.sh ]]; then
				# What the suites below share. (Upstream's lists of suites, the two
				# exceptions, hold no test: a suite is found by its sources.)
				while IFS= read -r t; do
					owed+=("$(dirname "${t}")")
				done < <(find "${d}" -name '*_ut.c')
			fi
			continue
			;;
		lib/*.c | module/*.c | app/*.c) ;;
		*) continue ;;
	esac

	best=-1
	best_len=0
	for i in "${!prefixes[@]}"; do
		p="${prefixes[$i]}"
		if [[ "${f}" == "${p}"* && ${#p} -gt ${best_len} ]]; then
			best=${i}
			best_len=${#p}
		fi
	done
	if ((best < 0)); then
		unmapped+=("${f}")
		continue
	fi
	for s in ${suites_of[$best]}; do
		[[ "${s}" == "-" ]] || owed+=("test/unit/${s}")
	done
done

if ((${#unmapped[@]} > 0)); then
	echo "FATAL: patched file(s) with no line in unit-tests.map (map them; \"-\" when upstream has no suite):" >&2
	printf '  %s\n' "${unmapped[@]}" >&2
	exit 1
fi

# ── The modules' own suites: all of them, whatever the series touches ──
for d in module/bdev/*/ut; do
	[[ -d "${d}" ]] && owed+=("${d}")
done
# A module of this repository without a suite is an omission, not a choice.
for m in cbt tier; do
	if [[ ! -d "module/bdev/${m}/ut" ]]; then
		echo "FATAL: module/bdev/${m} has no ut/ directory in this tree" >&2
		exit 1
	fi
done

# ── The suites of this repository, and the lines they answer for (ut_faults.h) ──
for f in test/evariops/unit/*/*_ut.c; do
	[[ -f "${f}" ]] || {
		echo "FATAL: this tree has no suite in test/evariops/unit" >&2
		exit 1
	}
	owed+=("$(dirname "${f}")")
done
UT_FAULTS_FORK_LINES="$(mktemp)"
export UT_FAULTS_FORK_LINES
bash test/evariops/unit/fork-lines.sh > "${UT_FAULTS_FORK_LINES}"
if [[ ! -s "${UT_FAULTS_FORK_LINES}" ]]; then
	echo "FATAL: nothing differs from upstream in this tree: whose lines are to be tested?" >&2
	exit 1
fi

suites=()
while IFS= read -r s; do
	suites+=("${s}")
done < <(printf '%s\n' "${owed[@]}" | sort -u)
echo "Unit-test suites to run (${#suites[@]}):"
printf '  %s\n' "${suites[@]}"

# ── Build ──
# The ut library is built with the tests only (lib/Makefile), and the image
# configures them off. Every suite is built even after one fails, and so run
# below: one pass reports every broken suite, not the first one in the list.
make -C lib/ut -j"$(nproc)"
logs="$(mktemp -d)"
failed=()
for s in "${suites[@]}"; do
	if [[ ! -d "${s}" ]]; then
		echo "FATAL: unit-tests.map names ${s}, which does not exist" >&2
		exit 1
	fi
	if ! make -C "${s}" -j"$(nproc)" > "${logs}/${s//\//_}.build.log" 2>&1; then
		echo "FAIL ${s}: does not build"
		{ grep -E 'error|undefined reference' "${logs}/${s//\//_}.build.log" | head -n 40 | sed 's/^/     /'; } || true
		failed+=("${s}")
	fi
done

# ── Run, side by side: each one is a process of its own, that no other knows of ──
binary_of() {
	local src
	src="$(find "$1" -maxdepth 1 -name '*_ut.c' | head -n 1)"
	echo "${src%.c}"
}

for s in "${suites[@]}"; do
	bin="$(binary_of "${s}")"
	[[ -x "${bin}" ]] || continue
	while (($(jobs -rp | wc -l) >= $(nproc))); do
		wait -n || true
	done
	(
		start=${SECONDS}
		rc=0
		timeout "${UNIT_TEST_TIMEOUT:-600}" "${bin}" > "${logs}/${s//\//_}.log" 2>&1 || rc=$?
		echo "${rc} $((SECONDS - start))" > "${logs}/${s//\//_}.rc"
	) &
done
wait

for s in "${suites[@]}"; do
	bin="$(binary_of "${s}")"
	log="${logs}/${s//\//_}.log"
	if [[ -z "${bin}" ]]; then
		echo "FATAL: ${s} holds no *_ut.c" >&2
		exit 1
	fi
	if [[ ! -x "${bin}" ]]; then
		# A build that failed is reported above; a build that "succeeded"
		# without its binary (a skip) is reported here.
		[[ " ${failed[*]} " == *" ${s} "* ]] || {
			echo "FAIL ${s}: ${bin} was not built"
			failed+=("${s}")
		}
		continue
	fi
	read -r rc seconds < "${logs}/${s//\//_}.rc"
	if ((rc == 0)); then
		echo "PASS ${s} (${seconds} s)"
		grep -E '^\s+(suites|tests|asserts)\s' "${log}" | sed 's/^/     /' || true
	else
		echo "FAIL ${s} (exit ${rc}, ${seconds} s)"
		tail -n 80 "${log}" | sed 's/^/     /'
		failed+=("${s}")
	fi
done

if ((${#failed[@]} > 0)); then
	echo "FAILED: ${#failed[@]} of ${#suites[@]} suites: ${failed[*]}" >&2
	exit 1
fi
echo "All ${#suites[@]} suites passed."
