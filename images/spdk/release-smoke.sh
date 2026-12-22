#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Evariops.
#
# release-smoke.sh <image>
#
# Starts the release image as it is deployed (uid 1000, read-only root, no added
# capability, /var/tmp shared with the client of its RPC socket) and makes it serve
# a volume: a missing library, a config the loader rejects or a directory it cannot
# write only show here, since the image has no shell to look in and every other test
# runs in the debug image. No hugepages and no device are needed.
set -euo pipefail

image="${1:?usage: release-smoke.sh <image>}"
work="$(mktemp -d)"
name="spdk-release-smoke-$$"
cleanup() {
	docker rm -f "${name}" > /dev/null 2>&1 || true
	rm -rf "${work}" 2> /dev/null || sudo rm -rf "${work}"
}
trap cleanup EXIT
chmod 0777 "${work}"

run=(docker run --user 1000:1000 --read-only --cap-drop ALL
	--security-opt no-new-privileges -v "${work}:/var/tmp")

echo "== features"
"${run[@]}" --rm --entrypoint /usr/local/bin/spdk-features "${image}" | tee "${work}/features"
for f in spdk ublk nvmf-local; do
	grep -qx "${f}" "${work}/features" || {
		echo "FAIL: spdk-features does not list ${f}" >&2
		exit 1
	}
done

echo "== start"
"${run[@]}" -d --name "${name}" "${image}" \
	-r /var/tmp/spdk.sock -m 0x1 --no-huge -s 1024 --no-pci --wait-for-rpc > /dev/null

# The socket is 0600 and belongs to uid 1000: the client runs as the same uid, as a
# sidecar does.
client=(python3 -)
if [[ "$(id -u)" != 1000 ]]; then
	client=(setpriv --reuid 1000 --regid 1000 --clear-groups python3 -)
	[[ "$(id -u)" == 0 ]] || client=(sudo "${client[@]}")
fi
if ! timeout 90 "${client[@]}" "${work}/spdk.sock" <<'EOF'; then
import json, os, socket, stat, sys, time

path = sys.argv[1]

def rpc(method, params=None):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(30)
    s.connect(path)
    req = {"jsonrpc": "2.0", "id": 1, "method": method}
    if params is not None:
        req["params"] = params
    s.sendall(json.dumps(req).encode())
    buf = b""
    while True:
        chunk = s.recv(1 << 20)
        if not chunk:
            sys.exit(f"{method}: connection closed")
        buf += chunk
        try:
            res = json.loads(buf)
        except ValueError:
            continue
        if "error" in res:
            sys.exit(f"{method}: {res['error']}")
        return res["result"]

for _ in range(150):
    if os.path.exists(path):
        try:
            rpc("rpc_get_methods")
            break
        except OSError:
            pass
    time.sleep(0.2)
else:
    sys.exit("the RPC socket never answered")

mode = stat.S_IMODE(os.stat(path).st_mode)
if mode != 0o600:
    sys.exit(f"the RPC socket is {mode:o}, not 600")
rpc("framework_start_init")
rpc("framework_wait_init")
caps = rpc("evariops_get_capabilities")
print("capabilities:", len(caps["methods"]), "methods, boot_id", caps["boot_id"])

nqn = "nqn.2016-06.io.spdk:smoke"
for i in range(2):
    rpc("bdev_malloc_create", {"name": f"m{i}", "num_blocks": 8192, "block_size": 4096})
rpc("bdev_tier_create", {"name": "tier", "md_num_blocks": 1024, "cluster_blocks": 256})
for i in range(2):
    rpc("bdev_tier_add_band", {"name": "tier", "base_bdev_name": f"m{i}", "tier": 1})
rpc("bdev_tier_register", {"name": "tier"})
rpc("bdev_lvol_create_lvstore", {"bdev_name": "tier", "lvs_name": "lvs", "cluster_sz": 1048576})
vol = rpc("bdev_lvol_create", {"lvs_name": "lvs", "lvol_name": "v", "size_in_mib": 8,
                               "thin_provision": True})
rpc("nvmf_create_transport", {"trtype": "TCP"})
rpc("nvmf_create_subsystem", {"nqn": nqn, "allow_any_host": True})
rpc("nvmf_subsystem_add_ns", {"nqn": nqn, "namespace": {"bdev_name": vol}})
rpc("nvmf_subsystem_add_listener", {"nqn": nqn, "listen_address": {
    "trtype": "TCP", "adrfam": "IPv4", "traddr": "127.0.0.1", "trsvcid": "4420"}})
print("a volume over a tier composite is served over NVMe/TCP")
EOF
	echo "FAIL: the image did not serve; its log:" >&2
	docker logs "${name}" 2>&1 | tail -n 60 >&2
	exit 1
fi

echo "== stop"
docker stop -t 30 "${name}" > /dev/null
code="$(docker inspect -f '{{.State.ExitCode}}' "${name}")"
if [[ "${code}" != 0 ]]; then
	echo "FAIL: exit code ${code} on SIGTERM; its log:" >&2
	docker logs "${name}" 2>&1 | tail -n 60 >&2
	exit 1
fi
echo "PASS: ${image} starts as uid 1000, serves and stops"
