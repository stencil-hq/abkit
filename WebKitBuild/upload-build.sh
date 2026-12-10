#!/usr/bin/env bash
# Publishes an ABKit build to build.stencil.so from GitHub Actions.
#
#   WebKitBuild/upload-build.sh VERSION FILE:PLATFORM:ARCH...
#
#   WebKitBuild/upload-build.sh 0.1.0 dist/abkit-0.1.0-darwin-arm64.tar.gz:macos:arm64
#
# First writes the build's manifest (product, version, channel, the commit
# $GITHUB_SHA, every file's name, target, size and sha256) and signs it with
# the Stencil release key in Cloud KMS through `gcloud`, which the workflow
# has authenticated as codesign-ci (google-github-actions/auth), then checks
# the signature against the pinned public key below: a build that cannot be
# signed is not published. Clients (omp, Tern) install only builds whose
# manifest verifies.
#
# Then authenticates with the job's GitHub OIDC token (the workflow needs
# `permissions: id-token: write`) for audience $BUILD_AUDIENCE (default
# build.stencil.so), declares the build of product `abkit` with each file's
# name, size and sha256, PUTs every file to the presigned URL the service
# returns, then publishes the build. PLATFORM is macos, linux, linux-musl or
# windows; ARCH is arm64 or x86_64. Every file is an `archive`; the manifest
# and its signature are added as the `web` files abkit-build-manifest.json and
# abkit-build-manifest.json.sig. $BUILD_URL (default https://build.stencil.so)
# selects the service. The service accepts only runs of stencil-hq/abkit for
# the tag `v<VERSION>`.
set -euo pipefail

if (($# < 2)); then
	echo "usage: $0 VERSION FILE:PLATFORM:ARCH..." >&2
	exit 2
fi
version=$1
shift
: "${ACTIONS_ID_TOKEN_REQUEST_URL:?not set: run in GitHub Actions with permissions: id-token: write}"
: "${ACTIONS_ID_TOKEN_REQUEST_TOKEN:?not set: run in GitHub Actions with permissions: id-token: write}"
if [[ ! ${GITHUB_SHA:-} =~ ^[0-9a-f]{40}$ ]]; then
	echo "$0: GITHUB_SHA does not name a commit: run in GitHub Actions" >&2
	exit 2
fi
url=${BUILD_URL:-https://build.stencil.so}
audience=${BUILD_AUDIENCE:-build.stencil.so}

# The Stencil release key's public half (Cloud KMS
# projects/stencil-base/locations/us/keyRings/codesign/cryptoKeys/stencil-labs-authenticode/cryptoKeyVersions/1),
# as clients pin it.
release_key='-----BEGIN PUBLIC KEY-----
MIIBojANBgkqhkiG9w0BAQEFAAOCAY8AMIIBigKCAYEA2TicY6aI2WCeyXRkWzQi
GpiMU4R7kFR0bF2oj1zlZaG8zlftHHxmlAuJix+AUsalrkBKrJhmsjI3nr1c9aWb
vVhDJsiSh7z9u3BEoiGjgqFOp9XwkcCjKeG8MkkoMlWXLEsAk0XqeI3U+7j1CU+0
nKabtTHUM1yF/gh2MAOW1p/4Gi1JH+GaB+RR6u0WfxRDxvdNNlgeZ6GW/xGDn/9N
eEzFcf6ZH40E4NYrlxDsQrxJvX3Q6pwA47MH1k0cbzOMWp5JK/UC6wDDPtZoCgkS
KM3+qMdfOJS5J0CoALTRm4caW5iecqPB/CA+aTY+MM9iRGvcWbWndcUZnMr9Ux+1
K94E5/tVkTnCsPUwaYHEpB2tsXjfqLldV4XTeEzI1RXt0xf7cgdmDOyvze49ub6Q
DpC9u9oPwOa+sAeydeYpBuFPC9PL53xMtmrsfYCTo0OgJJaDdNxM1tLPf4BPxGoQ
c6riTAkyoC9llu8ohDNiAp5oZsvM+cAk/3QK/ZsLUD97AgMBAAE=
-----END PUBLIC KEY-----'

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# curl with the given arguments: prints the response body, or on an HTTP
# error prints it to stderr and fails.
request() {
	local body
	if ! body=$(curl --fail-with-body --silent --show-error "$@"); then
		printf '%s\n' "$body" >&2
		return 1
	fi
	printf '%s' "$body"
}

# Splits FILE:PLATFORM:ARCH into $file, $platform and $arch, from the right.
parse() {
	arch=${1##*:}
	local rest=${1%:*}
	platform=${rest##*:}
	file=${rest%:*}
	if [[ $rest == "$1" || $file == "$rest" || -z $platform || -z $arch || ! -f $file ]]; then
		echo "$0: $1: expected FILE:PLATFORM:ARCH naming an existing file" >&2
		exit 2
	fi
}

# Appends $1 to the build's files ($files, $paths) as a file of the given
# platform, arch and kind.
add_file() {
	local size sha256
	size=$(stat -c%s "$1" 2>/dev/null || stat -f%z "$1")
	sha256=$(shasum -a 256 "$1" | cut -d' ' -f1)
	files=$(jq -c --arg name "$(basename "$1")" --arg platform "$2" --arg arch "$3" --arg kind "$4" \
		--argjson size "$size" --arg sha256 "$sha256" \
		'. + [{name: $name, platform: $platform, arch: $arch, kind: $kind, size: $size, sha256: $sha256}]' <<<"$files")
	paths+=("$1")
}

files='[]'
paths=()
for spec in "$@"; do
	parse "$spec"
	add_file "$file" "$platform" "$arch" archive
done

# The manifest: compact JSON in exactly this key order, signed as written. Each
# file's target is the build service target it is uploaded for.
manifest=$work/abkit-build-manifest.json
jq -cjn --arg version "$version" --arg commit "$GITHUB_SHA" --argjson files "$files" \
	'{v: 1, product: "abkit", version: $version, channel: "stable", commit: $commit,
	  files: [$files[] | {name, target: "\(.platform)-\(.arch)", size, sha256}]}' >"$manifest"
if [[ $(jq -r '[.files[].name] | (length == (unique | length))' "$manifest") != true ]]; then
	echo "$0: file names are not unique" >&2
	exit 2
fi
if (($(wc -c <"$manifest") > 65536)); then
	echo "$0: the manifest exceeds 64 KiB" >&2
	exit 2
fi
# The signed message: the context line, then the manifest bytes.
printf 'stencil.build-manifest.v1\n' >"$work/message.bin"
cat "$manifest" >>"$work/message.bin"
gcloud kms asymmetric-sign --project stencil-base --location us --keyring codesign \
	--key stencil-labs-authenticode --version 1 --digest-algorithm sha256 \
	--input-file "$work/message.bin" --signature-file "$manifest.sig"
printf '%s\n' "$release_key" >"$work/release-key.pem"
if ! openssl dgst -sha256 -verify "$work/release-key.pem" -signature "$manifest.sig" "$work/message.bin" >/dev/null; then
	echo "$0: the manifest's signature does not verify under the pinned release key; not publishing" >&2
	exit 1
fi
echo "signed the manifest of abkit $version"
add_file "$manifest" web wasm32 web
add_file "$manifest.sig" web wasm32 web

token=$(request --header "Authorization: bearer $ACTIONS_ID_TOKEN_REQUEST_TOKEN" \
	"$ACTIONS_ID_TOKEN_REQUEST_URL&audience=$(jq -rn --arg a "$audience" '$a | @uri')")
token=$(jq -r .value <<<"$token")

created=$(jq -n --arg version "$version" --argjson files "$files" '{version: $version, files: $files}' |
	request --header "Authorization: Bearer $token" \
		--header "Content-Type: application/json" \
		--data-binary @- \
		"$url/api/products/abkit/builds")
id=$(jq -r .build.id <<<"$created")
echo "created abkit build $id ($version)"

for file in "${paths[@]}"; do
	name=$(basename "$file")
	upload=$(jq -r --arg name "$name" '.uploads[] | select(.name == $name) | .url' <<<"$created")
	echo "uploading $name"
	request --retry 3 --upload-file "$file" "$upload"
done

published=$(request --retry 3 --header "Authorization: Bearer $token" \
	--data-binary '' \
	"$url/api/products/abkit/builds/$id/publish")
echo "published abkit build $id"
jq -r --arg url "$url" '.build.files[] | "  \(.kind)\t\($url)\(.url)"' <<<"$published"
