#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

MODEL_HOST=${1:-}
N_PREDICT=${2:-16}
PROMPT=${3:-Hello, my name is}
INSTALL_DIR=${INSTALL_DIR:-pkg-exp3}
TARGET_DIR=${TARGET_DIR:-/data/local/tmp/llama.cpp}
ADB_SERIAL=${ADB_SERIAL:-}
MODEL_NAME=${MODEL_NAME:-Llama-3.2-1B-Instruct-f16.gguf}
POWER_MODE=${POWER_MODE:-burst}
PROFILE=${PROFILE:-0}
TRACE_MODE=${TRACE_MODE:-full}
RESULT_DIR=${RESULT_DIR:-$SCRIPT_DIR/results}
TIMESTAMP=$(date +%Y%m%d-%H%M%S)
LABEL=${LABEL:-$TRACE_MODE}
RUN_DIR=${RUN_DIR:-$RESULT_DIR/$LABEL-$TIMESTAMP}
TRACE_REMOTE=$TARGET_DIR/exp3-trace
RAW_LOG=$RUN_DIR/app.log
DSP_LOG=$RUN_DIR/dsp-logcat.log
mkdir -p "$RUN_DIR"

ADB=(adb)
if [[ -n "$ADB_SERIAL" ]]; then
    ADB+=(-s "$ADB_SERIAL")
fi

case "$TRACE_MODE" in
    off|hmx|full) ;;
    *) printf 'Invalid TRACE_MODE: %s\n' "$TRACE_MODE" >&2; exit 1 ;;
esac
if [[ "$TRACE_MODE" != off && "$PROFILE" != 0 ]]; then
    printf 'GGML_HEXAGON_PROFILE must be 0 while Trace is enabled\n' >&2
    exit 1
fi

if [[ -n "$MODEL_HOST" ]]; then
    if [[ ! -f "$MODEL_HOST" || ! -r "$MODEL_HOST" ]]; then
        printf 'Model file is not readable: %s\n' "$MODEL_HOST" >&2
        exit 1
    fi
    MODEL_NAME=$(basename -- "$MODEL_HOST")
fi
MODEL_REMOTE=$TARGET_DIR/models/$MODEL_NAME

printf -v MODEL_REMOTE_Q '%q' "$MODEL_REMOTE"
printf -v PROMPT_Q '%q' "$PROMPT"
printf -v TARGET_DIR_Q '%q' "$TARGET_DIR"
printf -v POWER_MODE_Q '%q' "$POWER_MODE"
printf -v TRACE_REMOTE_Q '%q' "$TRACE_REMOTE"

{
    printf 'timestamp=%s\n' "$TIMESTAMP"
    printf 'label=%s\n' "$LABEL"
    printf 'model=%s\n' "$MODEL_NAME"
    printf 'power_mode=%s\n' "$POWER_MODE"
    printf 'n_predict=%s\n' "$N_PREDICT"
    printf 'trace_mode=%s\n' "$TRACE_MODE"
    printf 'profile=%s\n' "$PROFILE"
    printf 'adb_serial=%s\n' "${ADB_SERIAL:-default}"
    printf 'prompt=%q\n' "$PROMPT"
} >"$RUN_DIR/config.txt"

"${ADB[@]}" shell "mkdir -p $TARGET_DIR_Q/models"
"${ADB[@]}" push "$REPO_ROOT/$INSTALL_DIR/." "$TARGET_DIR/" >/dev/null
if [[ -n "$MODEL_HOST" ]]; then
    if "${ADB[@]}" shell "test -f $MODEL_REMOTE_Q"; then
        printf 'Model exists, skipping push: %s\n' "$MODEL_REMOTE"
    else
        "${ADB[@]}" push "$MODEL_HOST" "$MODEL_REMOTE_Q"
    fi
fi
if ! "${ADB[@]}" shell "test -f $MODEL_REMOTE_Q"; then
    printf 'Model is missing on device: %s\n' "$MODEL_REMOTE" >&2
    exit 1
fi
"${ADB[@]}" shell "rm -rf $TRACE_REMOTE_Q && mkdir -p $TRACE_REMOTE_Q"

LOGCAT_SINCE=$(date '+%m-%d %H:%M:%S.000')
set +e
"${ADB[@]}" shell "cd $TARGET_DIR_Q && LD_LIBRARY_PATH=./lib ADSP_LIBRARY_PATH=./lib CDSP_LIBRARY_PATH=./lib GGML_HEXAGON_DEVICES=HTP0 GGML_HEXAGON_POWER_MODE=$POWER_MODE_Q GGML_HEXAGON_PROFILE=$PROFILE GGML_HEXAGON_TRACE=$TRACE_MODE GGML_HEXAGON_TRACE_DIR=$TRACE_REMOTE_Q ./bin/llama3-npu-trace-demo -m $MODEL_REMOTE_Q -ngl 99 -n $N_PREDICT -p $PROMPT_Q" 2>&1 | tee "$RAW_LOG"
RUN_STATUS=${PIPESTATUS[0]}
set -e
"${ADB[@]}" logcat -d -v threadtime -T "$LOGCAT_SINCE" >"$DSP_LOG"

if [[ $RUN_STATUS -ne 0 ]]; then
    printf 'Inference failed with status %d: %s\n' "$RUN_STATUS" "$RAW_LOG" >&2
    exit "$RUN_STATUS"
fi
if ! awk '/EXP3_INFERENCE_END status=0/ { found = 1 } END { exit !found }' "$RAW_LOG"; then
    printf 'Inference end marker is missing: %s\n' "$RAW_LOG" >&2
    exit 1
fi

if [[ "$TRACE_MODE" != off ]]; then
    "${ADB[@]}" pull "$TRACE_REMOTE/." "$RUN_DIR/" >/dev/null
    if ! awk '/EXP3_TRACE_EXPORT status=0/ { found = 1 } END { exit !found }' "$RAW_LOG"; then
        printf 'Trace export failed or is incomplete: %s\n' "$RAW_LOG" >&2
        exit 1
    fi
    if ! awk -F= '/^dropped=/ { if ($2 != 0) exit 1; found = 1 } END { exit !found }' "$RUN_DIR/export.meta"; then
        printf 'Trace events were dropped: %s\n' "$RUN_DIR/export.meta" >&2
        exit 1
    fi
    if ! awk -F= '/^id_overflow=/ { if ($2 != 0) exit 1; found = 1 } END { exit !found }' "$RUN_DIR/export.meta"; then
        printf 'Trace ID overflow: %s\n' "$RUN_DIR/export.meta" >&2
        exit 1
    fi
    python3 "$SCRIPT_DIR/analyze.py" "$RUN_DIR"
fi

printf 'Result: %s\n' "$RUN_DIR"
