#!/usr/bin/env bash
set -euo pipefail

image=${1:?Expected local Stakan runtime image}
out_dir=${2:?Expected evidence directory}
mkdir -p "$out_dir"

revision=$(git rev-parse HEAD)
image_revision=$(docker image inspect "$image" --format '{{index .Config.Labels "org.opencontainers.image.revision"}}')
if [[ "$revision" != "$image_revision" ]]; then
    printf 'Image revision %s differs from expected revision %s\n' "$image_revision" "$revision" >&2
    exit 1
fi
image_id=$(docker image inspect "$image" --format '{{.Id}}')

{
    printf 'revision=%s\nimage_id=%s\n' "$revision" "$image_id"
    date -u +%FT%TZ
    trivy --version
} >"$out_dir/image-run-info.txt"

trivy image --timeout 5m --image-src docker --format cyclonedx \
    --output "$out_dir/runtime.cdx.json" "$image_id"
trivy image --timeout 5m --image-src docker --scanners vuln --format json \
    --output "$out_dir/image-scan.json" "$image_id"
trivy --version >>"$out_dir/image-run-info.txt"
