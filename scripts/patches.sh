#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
#
# patches.sh — tooling for the Evariops SPDK patch series.
#
# Hand-editing a .patch file silently corrupts its hunk offsets, and the damage
# only surfaces at build time. This script makes the round trip mechanical
# instead — edit sources in a worktree, regenerate, verify:
#
#   patches.sh check   <spdk_src>     verify the whole series applies in order
#                                      (non-destructive: checks against a scratch
#                                      index, never touches the caller's tree).
#   patches.sh apply   <spdk_src>     git-apply the series into an SPDK checkout.
#   patches.sh regen   <spdk_worktree>   regenerate patches/*.patch from a
#                                      worktree whose commits (one per patch,
#                                      in order) sit on top of the pinned base.
#                                      Every commit is checked before a patch is
#                                      written, and the series replaced at once.
#   patches.sh index                   check that patches/README.md has one row
#                                      per patch, in order, and no other.
#   patches.sh verify  [<spdk_src>]   clone the pinned upstream into a temp dir
#                                      and run `check` against it (no local SPDK
#                                      needed; requires network + git).
#
# The pinned upstream is read from images/spdk/Dockerfile (ARG SPDK_COMMIT_SHA),
# so the script and the container build can never disagree.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PATCH_DIR="$REPO_ROOT/patches"
DOCKERFILE="$REPO_ROOT/images/spdk/Dockerfile"

# The whole hash: a prefix is not a pin.
pinned_sha() {
	local sha
	sha="$(sed -n 's/^ARG SPDK_COMMIT_SHA=\([0-9a-f]*\).*/\1/p' "$DOCKERFILE")"
	if [[ ! "$sha" =~ ^[0-9a-f]{40}$ ]]; then
		echo "FATAL: SPDK_COMMIT_SHA is not a full commit hash in $DOCKERFILE: '$sha'" >&2
		return 1
	fi
	echo "$sha"
}
pinned_tag() { sed -n 's/^ARG SPDK_VERSION=\(v[^ ]*\).*/\1/p' "$DOCKERFILE"; }

# NUL-delimited list so a patch path with spaces/globs is never word-split.
patches() { find "$PATCH_DIR" -maxdepth 1 -name '[0-9]*.patch' -print0 | sort -z; }
patches_count() { patches | tr -cd '\0' | wc -c | tr -d ' '; }

# Non-destructive: `git apply --check` verifies the WHOLE series applies in order
# without touching the caller's tree. --check alone stops at the first patch, so
# each subsequent patch is checked against a scratch index (git apply --cached
# into a temporary index copied from HEAD), leaving the working tree untouched.
cmd_check() {
	local src="${1:?usage: patches.sh check <spdk_src>}"
	local tmpidx err p rc=0
	tmpidx="$(mktemp)"
	err="$(mktemp)"
	# Seed the scratch index from HEAD so --cached checks stack in order.
	GIT_INDEX_FILE="$tmpidx" git -C "$src" read-tree HEAD
	while IFS= read -r -d '' p; do
		if GIT_INDEX_FILE="$tmpidx" git -C "$src" apply --cached --check "$p" 2>"$err"; then
			GIT_INDEX_FILE="$tmpidx" git -C "$src" apply --cached "$p"
			echo "OK   $(basename "$p")"
		else
			echo "FAIL $(basename "$p")"
			sed 's/^/     /' "$err"
			rc=1
			break
		fi
	done < <(patches)
	rm -f "$tmpidx" "$err"
	[ "$rc" -eq 0 ] && echo "All $(patches_count) patches apply cleanly."
	return "$rc"
}

cmd_apply() {
	local src="${1:?usage: patches.sh apply <spdk_src>}"
	local p
	while IFS= read -r -d '' p; do
		echo "Applying $(basename "$p")"
		git -C "$src" apply "$p"
	done < <(patches)
}

# Regenerate patches/*.patch as RAW git diffs, one per commit on top of the
# pinned base, in order. The commit SUBJECT is the patch filename stem and
# must match NNNN-name. Raw diffs (no mail header) are the series format:
# `git apply` consumes them (Dockerfile + check/apply); `git am` is NOT part
# of the contract (it chokes on raw diffs — build the worktree with
# `git apply` + one commit per patch, subject = filename stem).
cmd_regen() {
	local wt="${1:?usage: patches.sh regen <spdk_worktree>}"
	local base commit subject last="" out n=0
	base="$(pinned_sha)"
	if ! git -C "$wt" merge-base --is-ancestor "$base" HEAD; then
		echo "FATAL: $wt is not on top of the pinned base $base" >&2
		return 1
	fi
	out="$(mktemp -d "$PATCH_DIR/.regen.XXXXXX")"
	# shellcheck disable=SC2064  # the directory of this call, not of the exit
	trap "rm -rf '$out'" EXIT
	while IFS= read -r commit; do
		subject="$(git -C "$wt" log -1 --format=%s "$commit")"
		if [[ ! "$subject" =~ ^[0-9]{4}-[A-Za-z0-9._-]+$ ]]; then
			echo "FATAL: commit $commit subject '$subject' is not NNNN-name (the subject IS the patch filename)" >&2
			return 1
		fi
		# The numbers are the apply order: two commits under one number, or out of
		# order, would come back as another series.
		if [[ -n "$last" && ! "${subject%%-*}" > "$last" ]]; then
			echo "FATAL: commit $commit '$subject' comes after $last" >&2
			return 1
		fi
		last="${subject%%-*}"
		git -C "$wt" -c core.abbrev=7 diff --no-ext-diff --no-color --src-prefix=a/ --dst-prefix=b/ \
			"$commit^..$commit" > "$out/$subject.patch"
		if [[ ! -s "$out/$subject.patch" ]]; then
			echo "FATAL: commit $commit '$subject' changes nothing" >&2
			return 1
		fi
		n=$((n + 1))
	done < <(git -C "$wt" rev-list --reverse "$base..HEAD")
	if [[ "$n" -eq 0 ]]; then
		echo "FATAL: no commit on top of $base in $wt" >&2
		return 1
	fi
	rm -f "$PATCH_DIR"/[0-9]*.patch
	mv "$out"/*.patch "$PATCH_DIR"/
	echo "Regenerated $n raw-diff patches from $wt ($base..HEAD)."
}

cmd_index() {
	local readme="$PATCH_DIR/README.md" files rows
	files="$(patches | xargs -0 -n1 basename | sed 's/-.*//')"
	rows="$(sed -n 's/^| \([0-9]\{4\}\) |.*/\1/p' "$readme")"
	if ! diff <(echo "$files") <(echo "$rows"); then
		echo "FATAL: patches/ (<) and the table of $readme (>) differ" >&2
		return 1
	fi
	if ! grep -qF "(\`$(head -n1 <<< "$files")\` … \`$(tail -n1 <<< "$files")\`)" "$readme"; then
		echo "FATAL: $readme does not say that the series goes to $(tail -n1 <<< "$files")" >&2
		return 1
	fi
	echo "$(patches_count) patches, one row each."
}

cmd_verify() {
	local src="${1:-}"
	if [[ -z "$src" ]]; then
		src="$(mktemp -d)/spdk"
		echo "Cloning $(pinned_tag) into $src ..."
		git clone --branch "$(pinned_tag)" --depth 1 "https://github.com/spdk/spdk.git" "$src" >/dev/null 2>&1
		local actual expected
		expected="$(pinned_sha)"
		actual="$(git -C "$src" rev-parse HEAD)"
		if [[ "$actual" != "$expected" ]]; then
			echo "FATAL: $(pinned_tag) resolves to $actual, expected $expected (tag moved?)" >&2
			return 1
		fi
	fi
	cmd_check "$src"
}

case "${1:-}" in
	check)  shift; cmd_check "$@";;
	apply)  shift; cmd_apply "$@";;
	regen)  shift; cmd_regen "$@";;
	index)  shift; cmd_index "$@";;
	verify) shift; cmd_verify "$@";;
	*) sed -n '2,27p' "${BASH_SOURCE[0]}"; exit 1;;
esac
