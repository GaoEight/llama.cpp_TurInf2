#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

CONTAINER_NAME=${CONTAINER_NAME:-affectionate_shaw}
PRESET=${PRESET:-arm64-android-snapdragon-release}
BUILD_DIR=${BUILD_DIR:-build-snapdragon-exp2}
INSTALL_DIR=${INSTALL_DIR:-pkg-exp2}
HTP_ARCHS=${HTP_ARCHS:-v73;v75;v79;v81}
JOBS=${JOBS:-$(nproc)}

if ! docker inspect --format '{{.State.Running}}' "$CONTAINER_NAME" 2>/dev/null | awk '$1 == "true" { found = 1 } END { exit !found }'; then
    docker start "$CONTAINER_NAME"
fi

docker exec -w /workspace "$CONTAINER_NAME" bash -c 'test -d "$HEXAGON_SDK_ROOT" && test -d "$HEXAGON_TOOLS_ROOT"'
docker exec -w /workspace "$CONTAINER_NAME" cmake --preset "$PRESET" -B "$BUILD_DIR" -DGGML_OPENCL=OFF -DGGML_HEXAGON_HTP_ARCHS="$HTP_ARCHS"
docker exec -w /workspace "$CONTAINER_NAME" cmake --build "$BUILD_DIR" --parallel "$JOBS"
docker exec -w /workspace "$CONTAINER_NAME" cmake --install "$BUILD_DIR" --prefix "$INSTALL_DIR"

printf 'Package: %s/%s\n' "$REPO_ROOT" "$INSTALL_DIR"
