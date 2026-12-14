#!/usr/bin/env bash
set -euo pipefail

runtime_image=${1:?Expected runtime image}
test_image=${2:?Expected build/test image}
container_id=
fixture_volume=
volume_id=

cleanup() {
    if [[ -n "$container_id" ]]; then
        docker rm -f "$container_id" >/dev/null
    fi
    if [[ -n "$volume_id" ]]; then
        docker volume rm "$volume_id" >/dev/null
    fi
    if [[ -n "$fixture_volume" ]]; then
        docker volume rm "$fixture_volume" >/dev/null
    fi
}
trap cleanup EXIT

docker image inspect --format 'image_id={{.Id}} architecture={{.Architecture}} user={{.Config.User}} revision={{index .Config.Labels "org.opencontainers.image.revision"}}' "$runtime_image"
fixture_volume=$(docker volume create)
volume_id=$(docker volume create)
docker run --rm --network none \
    --mount "type=volume,src=$fixture_volume,dst=/run/stakan" \
    --mount "type=volume,src=$volume_id,dst=/var/lib/stakan" \
    "$test_image" sh -ec '
        python3 -B /src/tests/container_smoke.py prepare /run/stakan
        chown 10001:10001 /var/lib/stakan
        chmod 0750 /var/lib/stakan
    '

start_server() {
    docker run --detach --network none \
        --mount "type=volume,src=$fixture_volume,dst=/run/stakan,readonly" \
        --mount "type=volume,src=$volume_id,dst=/var/lib/stakan" \
        "$runtime_image"
}

check_phase() {
    if ! docker run --rm --network "container:$container_id" \
        --mount "type=volume,src=$fixture_volume,dst=/run/stakan-test,readonly" \
        "$test_image" python3 -B /src/tests/container_smoke.py "$1" /run/stakan-test/tokens; then
        docker logs "$container_id" >&2
        return 1
    fi
}

container_id=$(start_server)
check_phase before-crash
docker kill --signal KILL "$container_id" >/dev/null
docker rm "$container_id" >/dev/null
container_id=
container_id=$(start_server)
check_phase after-crash
