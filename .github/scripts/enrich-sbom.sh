#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────
# Enrich syft-generated SBOMs with what a scan of the image cannot see: the source
# package it was built from, and the distribution packages of its libraries.
#
# Usage:
#   enrich-sbom.sh \
#     --name spdk \
#     --version 26.01 \
#     --supplier "SPDK Project (Linux Foundation)" \
#     --license BSD-3-Clause \
#     --purl "pkg:github/spdk/spdk@v26.01" \
#     --download "https://github.com/spdk/spdk/archive/refs/tags/v26.01.tar.gz" \
#     --vcs "https://github.com/spdk/spdk" \
#     --runtime-packages runtime-packages.tsv \
#     --spdx sbom.spdx.json \
#     --cdx  sbom.cdx.json
# ──────────────────────────────────────────────────────────────────
set -euo pipefail

# ── Parse arguments ──────────────────────────────────────────────
while [[ $# -gt 0 ]]; do
  case "$1" in
    --name)       NAME="$2";       shift 2 ;;
    --version)    VERSION="$2";    shift 2 ;;
    --supplier)   SUPPLIER="$2";   shift 2 ;;
    --license)    LICENSE="$2";    shift 2 ;;
    --purl)       PURL="$2";       shift 2 ;;
    --download)   DOWNLOAD="$2";   shift 2 ;;
    --vcs)        VCS="$2";        shift 2 ;;
    --runtime-packages) RUNTIME_PACKAGES="$2"; shift 2 ;;
    --spdx)       SPDX="$2";       shift 2 ;;
    --cdx)        CDX="$2";        shift 2 ;;
    *) echo "Unknown option: $1" >&2; exit 1 ;;
  esac
done

for var in NAME VERSION SUPPLIER LICENSE PURL DOWNLOAD VCS RUNTIME_PACKAGES SPDX CDX; do
  if [[ -z "${!var:-}" ]]; then
    echo "Missing required argument: --$(echo "$var" | tr '[:upper:]_' '[:lower:]-')" >&2
    exit 1
  fi
done

# ── The runtime packages: name, epoch, version-release, arch ─────
PACKAGES="$(jq -Rn '[inputs | select(length > 0) | split("\t") |
    if length != 4 then error("malformed runtime package: \(.)") else . end |
    {name: .[0], epoch: .[1], version: .[2], arch: .[3]} |
    .purl = "pkg:rpm/fedora/\(.name)@\(.version)?arch=\(.arch)" +
            (if .epoch == "0" then "" else "&epoch=\(.epoch)" end)]' "${RUNTIME_PACKAGES}")"

# ── SPDX enrichment ─────────────────────────────────────────────
# sbom-action writes the SPDX document itself, not an in-toto statement around it:
# cosign adds that one, at the attestation. The packages go at the top level, tied to
# the one the document describes.
jq \
  --arg name     "$NAME" \
  --arg ver      "$VERSION" \
  --arg supplier "$SUPPLIER" \
  --arg license  "$LICENSE" \
  --arg purl     "$PURL" \
  --arg download "$DOWNLOAD" \
  --argjson rpms "$PACKAGES" \
'
  def purl_ref(p): [{referenceCategory: "PACKAGE-MANAGER", referenceType: "purl", referenceLocator: p}];
  def rpm_id: "SPDXRef-Package-rpm-" + (.name | gsub("[^A-Za-z0-9.-]"; "-"));
  if (.packages | type) != "array" then error("not an SPDX document: no .packages") else . end |
  ([.relationships[]? | select(.relationshipType == "DESCRIBES") | .relatedSpdxElement][0]
    // .documentDescribes[0] // error("the document describes nothing")) as $root |
  .packages += [{
    "SPDXID":                ("SPDXRef-Package-source-" + $name),
    "name":                  $name,
    "versionInfo":           $ver,
    "supplier":              ("Organization: " + $supplier),
    "downloadLocation":      $download,
    "filesAnalyzed":         false,
    "primaryPackagePurpose": "SOURCE",
    "licenseConcluded":      $license,
    "licenseDeclared":       $license,
    "copyrightText":         "NOASSERTION",
    "externalRefs":          purl_ref($purl)
  }] + [$rpms[] | {
    "SPDXID":                rpm_id,
    "name":                  .name,
    "versionInfo":           .version,
    "supplier":              "Organization: Fedora Project",
    "downloadLocation":      "NOASSERTION",
    "filesAnalyzed":         false,
    "primaryPackagePurpose": "LIBRARY",
    "licenseConcluded":      "NOASSERTION",
    "licenseDeclared":       "NOASSERTION",
    "copyrightText":         "NOASSERTION",
    "externalRefs":          purl_ref(.purl)
  }] |
  .relationships += [{
    "spdxElementId":      $root,
    "relatedSpdxElement": ("SPDXRef-Package-source-" + $name),
    "relationshipType":   "GENERATED_FROM"
  }] + [$rpms[] | {
    "spdxElementId":      $root,
    "relatedSpdxElement": rpm_id,
    "relationshipType":   "CONTAINS"
  }]
' "$SPDX" > "${SPDX}.tmp"
mv "${SPDX}.tmp" "$SPDX"

echo "SPDX enriched: added ${NAME}@${VERSION} and $(jq length <<< "$PACKAGES") runtime packages to ${SPDX}"

# ── CycloneDX enrichment ────────────────────────────────────────
jq \
  --arg name     "$NAME" \
  --arg ver      "$VERSION" \
  --arg supplier "$SUPPLIER" \
  --arg license  "$LICENSE" \
  --arg purl     "$PURL" \
  --arg vcs      "$VCS" \
  --argjson rpms "$PACKAGES" \
'
  if .bomFormat != "CycloneDX" then error("not a CycloneDX document") else . end |
  .components += [{
    "type":     "library",
    "name":     $name,
    "version":  $ver,
    "purl":     $purl,
    "supplier": { "name": $supplier },
    "licenses": [{ "license": { "id": $license } }],
    "externalReferences": [{
      "type": "vcs",
      "url":  $vcs
    }]
  }] + [$rpms[] | {
    "type":     "library",
    "name":     .name,
    "version":  .version,
    "purl":     .purl,
    "supplier": { "name": "Fedora Project" }
  }]
' "$CDX" > "${CDX}.tmp"
mv "${CDX}.tmp" "$CDX"

echo "CycloneDX enriched: added the same to ${CDX}"
