#!/usr/bin/env bash
# test-enrich-sbom.sh — enrich-sbom.sh over documents of the shape sbom-action writes.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
cd "${work}"

cat > spdx.json <<'EOF'
{"spdxVersion": "SPDX-2.3", "SPDXID": "SPDXRef-DOCUMENT", "name": "image",
 "packages": [{"SPDXID": "SPDXRef-Package-binary-x", "name": "x"},
              {"SPDXID": "SPDXRef-DocumentRoot-Image", "name": "ghcr.io/evariops/spdk"}],
 "relationships": [{"spdxElementId": "SPDXRef-DOCUMENT", "relatedSpdxElement": "SPDXRef-DocumentRoot-Image",
                    "relationshipType": "DESCRIBES"}]}
EOF
echo '{"bomFormat": "CycloneDX", "specVersion": "1.6", "components": []}' > cdx.json
printf 'glibc\t0\t2.42-17.fc43\tx86_64\nopenssl-libs\t1\t3.5.9-1.fc43\tx86_64\n' > rpms.tsv

enrich() {
	"${here}/enrich-sbom.sh" --name spdk --version 26.09 --supplier "SPDK Project" \
		--license BSD-3-Clause --purl "pkg:github/spdk/spdk@v26.09" \
		--download "https://example.invalid/spdk.tar.gz" --vcs "https://example.invalid/spdk" \
		--runtime-packages rpms.tsv --spdx "$1" --cdx "$2" > /dev/null
}
check() { # <what> <file> <jq filter that must be true>
	jq -e "$3" "$2" > /dev/null || {
		echo "FAIL: $1" >&2
		jq . "$2" >&2
		exit 1
	}
	echo "ok: $1"
}

enrich spdx.json cdx.json
check "the packages are the document's own" spdx.json \
	'(has("predicate") | not) and ([.packages[].name] == ["x", "ghcr.io/evariops/spdk", "spdk", "glibc", "openssl-libs"])'
check "every SPDX id is defined once, and every relationship is between two of them" spdx.json \
	'([.SPDXID, .packages[].SPDXID]) as $ids | ($ids | length == (unique | length)) and
	 all(.relationships[]; (.spdxElementId | IN($ids[])) and (.relatedSpdxElement | IN($ids[])))'
check "the image is generated from the source and contains the libraries" spdx.json \
	'[.relationships[] | select(.spdxElementId == "SPDXRef-DocumentRoot-Image") | .relationshipType] ==
	 ["GENERATED_FROM", "CONTAINS", "CONTAINS"]'
check "a package url carries the epoch" spdx.json \
	'[.packages[].externalRefs[]?.referenceLocator] | index("pkg:rpm/fedora/openssl-libs@3.5.9-1.fc43?arch=x86_64&epoch=1") != null'
check "CycloneDX has the same" cdx.json \
	'[.components[] | "\(.name)@\(.version)"] == ["spdk@26.09", "glibc@2.42-17.fc43", "openssl-libs@3.5.9-1.fc43"]'

# A document that is not what the script takes it for is an error, not a silent no-op.
echo '{"predicate": {"packages": []}}' > statement.json
echo '{"bomFormat": "CycloneDX", "components": []}' > cdx2.json
if enrich statement.json cdx2.json 2> /dev/null; then
	echo "FAIL: an in-toto statement was taken for an SPDX document" >&2
	exit 1
fi
echo "ok: an in-toto statement is refused"
