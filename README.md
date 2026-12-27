# SPDK Container Image

Hardened, minimal SPDK container image — built from source, multi-arch, signed, and SBOM-attested.

- **Built from source** — no pre-built binaries from third parties
- **Multi-arch** — native `amd64` and `arm64` builds
- **`scratch`-based** — no shell, no package manager, minimal attack surface
- **Signed** — Sigstore cosign (keyless) with full provenance
- **SBOM-attested** — SPDX and CycloneDX attached as OCI attestations

---

## Available images

| Image | What it does | Upstream | Final size |
|-------|-------------|----------|------------|
| **[spdk]** | NVMe-oF/TCP and ublk storage engine | [spdk/spdk](https://github.com/spdk/spdk) | ~14 MB |
| **[spdk-debug]** | Debug variant with gdb, strace, perf, RPC scripts | [spdk/spdk](https://github.com/spdk/spdk) | ~300 MB |

[spdk]: https://ghcr.io/evariops/spdk
[spdk-debug]: https://ghcr.io/evariops/spdk-debug

### Pull an image

```bash
docker pull ghcr.io/evariops/spdk:<tag>

# Debug variant
docker pull ghcr.io/evariops/spdk-debug:<tag>
```

---

## How tags work

Deploy an exact tag, or better its digest. The two others move.

```
ghcr.io/evariops/spdk:v26.09.0   ← exact version: a rebuild takes a new patch number
ghcr.io/evariops/spdk:v26.09     ← floating, follows the latest patch
ghcr.io/evariops/spdk:latest     ← floating, follows the latest release
```

A version with a suffix (`v26.09.6-rc1`) moves neither of them.

The version scheme is **`v<upstream>.<patch>`** where the patch number tracks our rebuilds (Dockerfile changes, dependency bumps) of the same upstream release.

> Git tags follow the convention `spdk/v26.09.0`.

---

## K8s securityContext

The image runs as uid 1000 by default. That is enough to serve bdevs that need no device (malloc, NVMe-oF/TCP initiators, LOCAL) over NVMe-oF/TCP, with no capability:

```yaml
securityContext:
  runAsNonRoot: true
  runAsUser: 1000
  allowPrivilegeEscalation: false
  readOnlyRootFilesystem: true
  capabilities:
    drop: [ALL]
```

**Capabilities added to a container that runs as uid 1000 have no effect**: Kubernetes puts them in the bounding set only, and the process starts with none (`CapEff: 0`). What needs them needs uid 0: ublk (`/dev/ublk-control` asks for `SYS_ADMIN`), and NVMe drives through VFIO (locked memory, `IPC_LOCK`).

```yaml
securityContext:
  runAsUser: 0
  readOnlyRootFilesystem: true
  capabilities:
    drop: [ALL]
    add: [SYS_ADMIN, IPC_LOCK]
```

Volume mounts:
- `/dev/hugepages` (hostPath), writable by the uid the container runs as. Without hugepages, start the target with `--no-huge -s <MiB>`.
- `/var/tmp` (emptyDir, shared with the sidecar). The RPC socket is created there with mode 0600: **the sidecar must run as the same uid**, or as root.
- `XDG_RUNTIME_DIR=/var/tmp` if the root is read-only and `/tmp` is not mounted, for DPDK's runtime directory.

Whoever can write to the RPC socket controls every volume of the node. There is no other authorization: see [SECURITY.md](SECURITY.md).

---

## Verify a signature

All images are signed with [Sigstore cosign](https://docs.sigstore.dev/) (keyless — no keys to manage).

```bash
cosign verify \
  --certificate-identity-regexp="https://github.com/Evariops/spdk/" \
  --certificate-oidc-issuer="https://token.actions.githubusercontent.com" \
  ghcr.io/evariops/spdk:<tag>
```

---

## Inspect the SBOM

Both SPDX and CycloneDX SBOMs are attached to each image.

```bash
# View SPDX SBOM
cosign verify-attestation --type spdxjson \
  --certificate-identity-regexp="https://github.com/Evariops/spdk/" \
  --certificate-oidc-issuer="https://token.actions.githubusercontent.com" \
  ghcr.io/evariops/spdk:<tag> 2>/dev/null | jq -r '.payload' | base64 -d | jq .
```

Replace `spdxjson` with `cyclonedx` for the CycloneDX format.

The release image is `FROM scratch`: a vulnerability scanner pointed at it finds no package, hence no vulnerability, which says nothing about glibc or OpenSSL. Scan the SBOM instead: it lists the Fedora packages the image's libraries come from. The same list is in the image, at `/usr/local/share/spdk/runtime-packages.tsv`.

---

## Development

- [`patches/README.md`](patches/README.md): the patch series, and how a change is tested. Every fix comes with the unit test that fails without it.
- [`docs/RPC-CONTRACT.md`](docs/RPC-CONTRACT.md): what a control plane can rely on.

---

## License

[Apache-2.0](LICENSE)
