#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
#
# fork-lines.sh [<upstream commit>]
#
# From the root of an SPDK tree with the series applied: the lines the series wrote in the
# files of SPDK, one "<file> <first> <last>" per run of lines. ut_faults.h holds the suites
# to these (UT_FAULTS_FORK_LINES). In the image's builder stage the patches are applied to
# the working tree, and HEAD is upstream; a tree with one commit per patch names its base.
# --minimal: without it, a file the series changed a lot has whole functions of upstream among them.
set -euo pipefail

# The files that the patches and the modules add, whole: git does not know them there.
git ls-files --others --exclude-standard -- lib module app | while IFS= read -r file; do
	case "${file}" in
		*.c | *.h) echo "${file} 1 $(wc -l < "${file}")" ;;
	esac
done

git diff -U0 --minimal --no-color --no-ext-diff "${1:-HEAD}" -- lib module app | awk '
	/^\+\+\+ / { file = ($2 == "/dev/null") ? "" : substr($2, 3); next }
	/^@@ / && file != "" {
		n = split(substr($3, 2), r, ",")
		count = (n > 1) ? r[2] : 1
		if (count > 0) {
			print file, r[1], r[1] + count - 1
		}
	}'
