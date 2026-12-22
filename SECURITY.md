# Security

## Reporting a vulnerability

Report it privately, through [GitHub's private vulnerability reporting](https://github.com/Evariops/spdk/security/advisories/new). Do not open a public issue.

Say which image (tag or digest), what an attacker needs (network access to a listener, access to the RPC socket, a crafted disk), and how to reproduce it. A flaw that is also in unmodified SPDK should be reported to [the SPDK project](https://spdk.io/) as well.

## Supported versions

The latest release of the latest upstream version. A fix is released as a new patch version, not backported.

## Trust boundaries

- **The RPC socket is the administration boundary.** It is created with mode 0600 and has no authentication or authorization of its own. Whoever can connect to it can read, overwrite or delete every volume. Destructive calls are logged with the caller's pid, uid and gid: this is a trail, not a control. Do not expose it over TCP.
- **NVMe-oF listeners are open to any host that the subsystem allows.** Restrict subsystems to their hosts (`allow_any_host: false`), and the network to the nodes.
- **The debug image is for debugging.** It has a shell, gdb, strace and Python. Do not deploy it.

## Checking what you run

Images are signed with cosign and carry SPDX and CycloneDX SBOMs: see the [README](README.md). The release image has no package database, so scan the SBOM and not the image.
