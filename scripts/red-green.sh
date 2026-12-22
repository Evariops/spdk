#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
#
# red-green.sh <spdk_worktree> [<rev-range>|<commit>...]
#
# Proves that the unit tests of a fix catch the defect it fixes. For each commit
# (one per patch, the layout `patches.sh regen` reads), every suite the commit
# touches is built and run twice:
#
#   red    the commit's tests on the sources as they were BEFORE it: at least one
#          of its suites must FAIL, on an assertion (or a crash), not on a build
#          error, which would prove nothing about the behavior;
#   green  the same tests on the commit's own sources: every suite must pass.
#
# The tests are files under a `test/` or `ut/` directory; the rest of the commit
# is its fix. The worktree must be built (libraries), clean, and configured with
# --enable-debug. It is left on the branch it was on.
#
# Exit status: 0 when every commit is proven, 1 otherwise. A commit whose tests do
# not fail without it, or that touches none, is reported UNPROVEN and fails the run,
# unless its message has a line `No-Test: <reason>`, which is printed: a refactoring,
# a build change. Its suites, if any, must still pass.
set -euo pipefail

wt="${1:?usage: red-green.sh <spdk_worktree> [<rev-range>|<commit>...]}"
shift
cd "${wt}"
if [[ -n "$(git status --porcelain --untracked-files=no)" ]]; then
	echo "FATAL: ${wt} has uncommitted changes" >&2
	exit 1
fi
start_ref="$(git symbolic-ref -q --short HEAD || git rev-parse HEAD)"
logs="$(mktemp -d)"
trap 'git checkout -q -f "${start_ref}"' EXIT

is_test() { [[ "$1" == test/* || "$1" == */test/* || "$1" == */ut/* ]]; }

# The leaf directories, holding a *_ut.c, of the test files of a commit.
suites_of() {
	local f d
	git diff --name-only --diff-filter=d "$1^" "$1" | while IFS= read -r f; do
		is_test "${f}" || continue
		d="$(dirname "${f}")"
		if compgen -G "${d}/*_ut.c" > /dev/null; then echo "${d}"; fi
	done | sort -u
}

suite_name() { basename "$(compgen -G "$1/*_ut.c" | head -n 1)" .c; }

# run_suite <dir> <log>: 0 pass, 1 test failure, 2 does not build
run_suite() {
	local src bin
	src="$(compgen -G "$1/*_ut.c" | head -n 1)"
	bin="${src%.c}"
	rm -f "${bin}" "${bin}.o"
	make -C "$1" > "$2.build" 2>&1 || return 2
	[[ -x "${bin}" ]] || return 2
	timeout "${RED_GREEN_TIMEOUT:-600}" "${bin}" > "$2" 2>&1 || return 1
}

commits=()
if (($# == 0)); then
	set -- "HEAD^..HEAD"
fi
for arg in "$@"; do
	if [[ "${arg}" == *..* ]]; then
		while IFS= read -r c; do commits+=("${c}"); done < <(git rev-list --reverse "${arg}")
	else
		commits+=("$(git rev-parse "${arg}")")
	fi
done

bad=0
for c in "${commits[@]}"; do
	name="$(git log -1 --format=%s "${c}")"
	git checkout -q -f --detach "${c}"
	why="$(git log -1 --format=%B "${c}" | sed -n 's/^No-Test: //p')"
	suites=()
	while IFS= read -r s; do suites+=("${s}"); done < <(suites_of "${c}")
	if ((${#suites[@]} == 0)); then
		if [[ -n "${why}" ]]; then
			echo "NO-TEST   ${name}: ${why}"
		else
			echo "UNPROVEN  ${name}: touches no unit test"
			bad=1
		fi
		continue
	fi

	# red: the sources of the commit's parent under the commit's tests
	while IFS=$'\t' read -r st f; do
		is_test "${f}" && continue
		if [[ "${st}" == A ]]; then rm -f "${f}"; else git checkout -q "${c}^" -- "${f}"; fi
	done < <(git diff --no-renames --name-status "${c}^" "${c}")
	red=""
	nobuild=""
	for s in "${suites[@]}"; do
		rc=0
		run_suite "${s}" "${logs}/red" || rc=$?
		case "${rc}" in
			1) red="${red:+${red}; }$(suite_name "${s}"): $(grep -m1 -oE 'Test: [A-Za-z0-9_]+ ?\.*FAILED|Assertion .* failed|AddressSanitizer: [a-z-]+|[0-9]+\. .*_ut\.c:[0-9]+  - .*' "${logs}/red" || echo "exit status")";;
			2) nobuild="${nobuild} $(suite_name "${s}")";;
		esac
	done

	git checkout -q -f "${c}" -- .
	git reset -q --hard "${c}"
	green=ok
	for s in "${suites[@]}"; do
		if ! run_suite "${s}" "${logs}/green"; then
			green="${s}"
			break
		fi
	done

	if [[ "${green}" != ok ]]; then
		echo "NOT GREEN ${name}: ${green}"
		{ tail -qn 25 "${logs}/green.build" "${logs}/green" 2> /dev/null || true; } | sed 's/^/     /'
		bad=1
	elif [[ -n "${red}" ]]; then
		echo "PROVEN    ${name}  [red: ${red}]"
	elif [[ -n "${why}" ]]; then
		echo "NO-TEST   ${name}: ${why}"
	elif [[ -n "${nobuild}" ]]; then
		echo "UNPROVEN  ${name}: without the fix its tests do not build (${nobuild# }), which proves no behavior"
		bad=1
	else
		echo "UNPROVEN  ${name}: its tests pass without the fix"
		bad=1
	fi
done
exit "${bad}"
