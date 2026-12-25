#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

MODEL_HOST=${1:-}
N_PREDICT=${2:-32}
PROMPT=${3:-Hello, my name is}
INSTALL_DIR=${INSTALL_DIR:-pkg-exp2}
TARGET_DIR=${TARGET_DIR:-/data/local/tmp/llama.cpp}
ADB_SERIAL=${ADB_SERIAL:-}
MODEL_NAME=${MODEL_NAME:-Llama-3.2-1B-Instruct-f16.gguf}
POWER_MODE=${POWER_MODE:-burst}
PROFILE=${PROFILE:-0}
RESULT_DIR=${RESULT_DIR:-$SCRIPT_DIR/results}
TIMESTAMP=$(date +%Y%m%d-%H%M%S)
RAW_LOG=$RESULT_DIR/hmx-$TIMESTAMP.log
DSP_LOG=$RESULT_DIR/hmx-$TIMESTAMP-dsp.log
RESULT_FILE=$RESULT_DIR/hmx-$TIMESTAMP.csv
mkdir -p "$RESULT_DIR"

ADB=(adb)
if [[ -n "$ADB_SERIAL" ]]; then
    ADB+=(-s "$ADB_SERIAL")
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

"${ADB[@]}" shell "mkdir -p $TARGET_DIR_Q/models"
"${ADB[@]}" push "$REPO_ROOT/$INSTALL_DIR/." "$TARGET_DIR/" >/dev/null
if [[ -n "$MODEL_HOST" ]]; then
    if "${ADB[@]}" shell "test -f $MODEL_REMOTE_Q"; then
        printf 'Model exists, skipping push: %s\n' "$MODEL_REMOTE"
    else
        "${ADB[@]}" push "$MODEL_HOST" "$MODEL_REMOTE_Q"
    fi
fi

LOGCAT_SINCE=$(date '+%m-%d %H:%M:%S.000')
set +e
"${ADB[@]}" shell "cd $TARGET_DIR_Q && LD_LIBRARY_PATH=./lib ADSP_LIBRARY_PATH=./lib CDSP_LIBRARY_PATH=./lib GGML_HEXAGON_DEVICES=HTP0 GGML_HEXAGON_POWER_MODE=$POWER_MODE_Q GGML_HEXAGON_PROFILE=$PROFILE ./bin/llama3-hmx-idle-demo -m $MODEL_REMOTE_Q -ngl 99 -n $N_PREDICT -p $PROMPT_Q" 2>&1 | tee "$RAW_LOG"
RUN_STATUS=${PIPESTATUS[0]}
set -e
"${ADB[@]}" logcat -d -v threadtime -T "$LOGCAT_SINCE" >"$DSP_LOG"

if [[ $RUN_STATUS -ne 0 ]]; then
    printf 'Inference failed with status %d: %s\n' "$RUN_STATUS" "$RAW_LOG" >&2
    exit "$RUN_STATUS"
fi
if ! awk '/EXP2_INFERENCE_END status=0/ { found = 1 } END { exit !found }' "$RAW_LOG"; then
    printf 'Inference end marker is missing: %s\n' "$RAW_LOG" >&2
    exit 1
fi

SUMMARY=$(awk '/EXP2_HMX_SUMMARY/ { line = $0 } END { print line }' "$RAW_LOG" "$DSP_LOG")
if [[ -z "$SUMMARY" ]]; then
    printf 'HMX summary is missing; inspect %s and %s\n' "$RAW_LOG" "$DSP_LOG" >&2
    exit 1
fi

declare -A METRICS
for FIELD in $SUMMARY; do
    case "$FIELD" in
        power_on_qtimer=*|last_stop_qtimer=*|busy_ticks=*|total_us=*|busy_us=*|idle_us=*|busy_ppm=*|idle_ppm=*|calls=*|overflow=*)
            METRICS[${FIELD%%=*}]=${FIELD#*=}
            ;;
    esac
done
for KEY in power_on_qtimer last_stop_qtimer busy_ticks total_us busy_us idle_us busy_ppm idle_ppm calls overflow; do
    if [[ -z "${METRICS[$KEY]:-}" ]]; then
        printf 'HMX summary field %s is missing: %s\n' "$KEY" "$SUMMARY" >&2
        exit 1
    fi
done
if (( ${METRICS[overflow]} != 0 || ${METRICS[calls]} == 0 || ${METRICS[total_us]} == 0 || ${METRICS[busy_ticks]} == 0 )); then
    printf 'Invalid HMX summary: %s\n' "$SUMMARY" >&2
    exit 1
fi
if (( ${METRICS[busy_us]} + ${METRICS[idle_us]} > ${METRICS[total_us]} + 2 )); then
    printf 'Inconsistent HMX summary: %s\n' "$SUMMARY" >&2
    exit 1
fi

DECODED=$(awk -F'decoded_tokens=' '/EXP2_INFERENCE_END/ { print $2 }' "$RAW_LOG" | awk '{ print $1 }')
{
    printf 'timestamp,model,power_mode,n_predict,decoded_tokens,power_on_qtimer,last_stop_qtimer,busy_ticks,total_us,busy_us,idle_us,busy_ppm,idle_ppm,calls,status\n'
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,ok\n' "$TIMESTAMP" "$MODEL_NAME" "$POWER_MODE" "$N_PREDICT" "$DECODED" \
        "${METRICS[power_on_qtimer]}" "${METRICS[last_stop_qtimer]}" "${METRICS[busy_ticks]}" \
        "${METRICS[total_us]}" "${METRICS[busy_us]}" "${METRICS[idle_us]}" "${METRICS[busy_ppm]}" "${METRICS[idle_ppm]}" "${METRICS[calls]}"
} >"$RESULT_FILE"

printf '%s\n' "$SUMMARY"
printf 'Result: %s\n' "$RESULT_FILE"
