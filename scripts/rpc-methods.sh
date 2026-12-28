#!/usr/bin/env bash
# The JSON-RPC methods this fork adds to upstream SPDK, read from the sources: what
# evariops_get_capabilities may report (g_evariops_methods in vbdev_tier_rpc.c).
#
#   rpc-methods.sh list    print them, sorted
#   rpc-methods.sh check   fail when the table misses one, or names one nothing registers
set -euo pipefail
cd "$(dirname "$0")/.."
table=module/bdev/tier/vbdev_tier_rpc.c

fork_methods() {
	{
		grep -rhoE '^SPDK_RPC_REGISTER\("[a-z0-9_]+"' module --include='*.c' | sed 's/^/+/'
		# A line a later patch takes out, or changes, counts back.
		cat patches/[0-9]*.patch | grep -oE '^[+-]SPDK_RPC_REGISTER\("[a-z0-9_]+"'
	} | awk -F'"' '{ n[$2] += /^\+/ ? 1 : -1 } END { for (m in n) if (n[m] > 0) print m }' | sort
}

listed_methods() {
	sed -n '/g_evariops_methods\[\] = {/,/^};/p' "$table" | grep -oE '"[a-z0-9_]+"' | tr -d '"' | sort
}

case "${1:-}" in
list) fork_methods ;;
check)
	missing="$(comm -23 <(fork_methods) <(listed_methods))"
	unknown="$(comm -13 <(fork_methods) <(listed_methods))"
	twice="$(listed_methods | uniq -d)"
	[[ -z "$missing" ]] || echo "registered, not in g_evariops_methods:" $missing >&2
	[[ -z "$unknown" ]] || echo "in g_evariops_methods, registered by nothing here:" $unknown >&2
	[[ -z "$twice" ]] || echo "twice in g_evariops_methods:" $twice >&2
	[[ -z "$missing$unknown$twice" ]] || exit 1
	echo "$(listed_methods | wc -l) methods, all listed"
	;;
*)
	sed -n '2,7p' "$0" >&2
	exit 2
	;;
esac
