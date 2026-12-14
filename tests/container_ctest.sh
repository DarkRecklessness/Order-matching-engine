#!/usr/bin/env bash
set -euo pipefail

test_image=${1:?Expected build/test image}
report=${2:?Expected path for the JUnit report}
mkdir -p "$(dirname "$report")"
ctest_args=(--test-dir /build --output-on-failure --no-tests=error --output-junit /tmp/ctest.xml)
if [[ $# -ge 3 ]]; then
    ctest_args+=(-L "$3")
fi
container_id=$(docker create --network none "$test_image" ctest "${ctest_args[@]}")
trap 'docker rm -f "$container_id" >/dev/null' EXIT

status=0
docker start --attach "$container_id" || status=$?
if ! docker cp "$container_id:/tmp/ctest.xml" "$report"; then
    exit 1
fi
if [[ "$status" == 0 ]]; then
    status=$(docker inspect --format '{{.State.ExitCode}}' "$container_id")
fi
exit "$status"
