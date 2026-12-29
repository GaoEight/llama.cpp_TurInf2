#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

MODEL_HOST=${1:-}
INSTALL_DIR=${INSTALL_DIR:-pkg-exp4}
TARGET_DIR=${TARGET_DIR:-/data/local/tmp/llama.cpp}
ADB_SERIAL=${ADB_SERIAL:-}
MODEL_NAME=${MODEL_NAME:-Llama-3.2-1B-Instruct-f16.gguf}
POWER_MODE=${POWER_MODE:-burst}
HOST_SLEEP_US=${HOST_SLEEP_US:-30000000}
RESULT_DIR=${RESULT_DIR:-$SCRIPT_DIR/results}
TIMESTAMP=$(date +%Y%m%d-%H%M%S)
RAW_LOG=$RESULT_DIR/hmx-freq-$TIMESTAMP.log
DSP_LOG=$RESULT_DIR/hmx-freq-$TIMESTAMP-dsp.log
mkdir -p "$RESULT_DIR"

if [[ -n "$MODEL_HOST" ]]; then
    if [[ ! -r "$MODEL_HOST" ]]; then
        printf 'Model file is not readable: %s\n' "$MODEL_HOST" >&2
        exit 1
    fi
    MODEL_NAME=$(basename -- "$MODEL_HOST")
fi
MODEL_REMOTE=$TARGET_DIR/models/$MODEL_NAME

ADB=(adb)
if [[ -n "$ADB_SERIAL" ]]; then
    ADB+=(-s "$ADB_SERIAL")
fi

printf -v MODEL_REMOTE_Q '%q' "$MODEL_REMOTE"
printf -v TARGET_DIR_Q '%q' "$TARGET_DIR"
printf -v POWER_MODE_Q '%q' "$POWER_MODE"

"${ADB[@]}" shell "mkdir -p $TARGET_DIR_Q/models"
"${ADB[@]}" push "$REPO_ROOT/$INSTALL_DIR/." "$TARGET_DIR/" >/dev/null
if [[ -n "$MODEL_HOST" ]]; then
    if "${ADB[@]}" shell "test -f $MODEL_REMOTE_Q"; then
        printf 'Model exists, skipping push: %s\n' "$MODEL_REMOTE"
    else
        "${ADB[@]}" push "$MODEL_HOST" "$MODEL_REMOTE_Q" >/dev/null
    fi
elif ! "${ADB[@]}" shell "test -r $MODEL_REMOTE_Q"; then
    printf 'Model is not present on device: %s\n' "$MODEL_REMOTE" >&2
    exit 1
fi

LOGCAT_SINCE=$(date '+%m-%d %H:%M:%S.000')
set +e
"${ADB[@]}" shell "cd $TARGET_DIR_Q && LD_LIBRARY_PATH=./lib ADSP_LIBRARY_PATH=./lib CDSP_LIBRARY_PATH=./lib GGML_HEXAGON_DEVICES=HTP0 GGML_HEXAGON_POWER_MODE=$POWER_MODE_Q EXP4_HOST_SLEEP_US=$HOST_SLEEP_US ./bin/llama3-hmx-freq-demo -m $MODEL_REMOTE_Q -ngl 99" 2>&1 | tee "$RAW_LOG"
RUN_STATUS=${PIPESTATUS[0]}
set -e
"${ADB[@]}" logcat -d -v threadtime -T "$LOGCAT_SINCE" >"$DSP_LOG"

if [[ $RUN_STATUS -ne 0 ]]; then
    printf 'Host program failed with status %d: %s\n' "$RUN_STATUS" "$RAW_LOG" >&2
    exit "$RUN_STATUS"
fi
if ! awk '/EXP4_HOST_END status=0/ { found = 1 } END { exit !found }' "$RAW_LOG"; then
    printf 'Host end marker is missing: %s\n' "$RAW_LOG" >&2
    exit 1
fi
if ! awk '/EXP4_HMX_EXP_END status=0/ { found = 1 } END { exit !found }' "$DSP_LOG" "$RAW_LOG"; then
    printf 'Experiment end marker is missing (sweep may have been cut off): %s %s\n' "$DSP_LOG" "$RAW_LOG" >&2
    exit 1
fi

printf 'Result logs: %s / %s\n' "$RAW_LOG" "$DSP_LOG"
python3 "$SCRIPT_DIR/analyze.py" "$RESULT_DIR"
