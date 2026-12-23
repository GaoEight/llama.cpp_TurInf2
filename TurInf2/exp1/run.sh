#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

if [[ $# -lt 1 ]]; then
    printf 'Usage: %s MODEL_ON_HOST [N_PREDICT] [PROMPT]\n' "$0"
    exit 1
fi

MODEL_HOST=$1
if [[ ! -f "$MODEL_HOST" || ! -r "$MODEL_HOST" ]]; then
    printf 'Model file is not readable: %s\n' "$MODEL_HOST" >&2
    exit 1
fi

N_PREDICT=${2:-32}
PROMPT=${3:-Hello, my name is}
INSTALL_DIR=${INSTALL_DIR:-pkg-exp1}
TARGET_DIR=${TARGET_DIR:-/data/local/tmp/llama.cpp}
ADB_SERIAL=${ADB_SERIAL:-}
MODEL_NAME=$(basename -- "$MODEL_HOST")
MODEL_REMOTE=$TARGET_DIR/models/$MODEL_NAME
RESULT_DIR=${RESULT_DIR:-$SCRIPT_DIR/results}
mkdir -p "$RESULT_DIR"
RESULT_FILE=$RESULT_DIR/${MODEL_NAME%.gguf}-$(date +%Y%m%d-%H%M%S).log

ADB=(adb)
if [[ -n "$ADB_SERIAL" ]]; then
    ADB+=(-s "$ADB_SERIAL")
fi

printf -v MODEL_REMOTE_Q '%q' "$MODEL_REMOTE"
printf -v PROMPT_Q '%q' "$PROMPT"
printf -v TARGET_DIR_Q '%q' "$TARGET_DIR"

"${ADB[@]}" shell "mkdir -p $TARGET_DIR_Q/models"
"${ADB[@]}" push "$REPO_ROOT/$INSTALL_DIR/." "$TARGET_DIR/"
if "${ADB[@]}" shell "test -f $MODEL_REMOTE_Q"; then
    printf 'Model exists, skipping push: %s\n' "$MODEL_REMOTE"
else
    "${ADB[@]}" push "$MODEL_HOST" "$MODEL_REMOTE_Q"
fi
"${ADB[@]}" shell "cd $TARGET_DIR_Q && LD_LIBRARY_PATH=./lib ADSP_LIBRARY_PATH=./lib CDSP_LIBRARY_PATH=./lib GGML_HEXAGON_DEVICES=HTP0 GGML_HEXAGON_VERBOSE=1 ./bin/llama3-hex-demo -m $MODEL_REMOTE_Q -ngl 99 -n $N_PREDICT -p $PROMPT_Q" 2>&1 | tee "$RESULT_FILE"
printf 'Result: %s\n' "$RESULT_FILE"
