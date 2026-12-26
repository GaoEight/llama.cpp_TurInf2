#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

MODEL_HOST=${1:-}
N_PREDICT=${2:-64}
PROMPT_FILE=${PROMPT_FILE:-$REPO_ROOT/TurInf2/test_prompt/1.txt}
INSTALL_DIR=${INSTALL_DIR:-pkg-exp1}
TARGET_DIR=${TARGET_DIR:-/data/local/tmp/llama.cpp}
ADB_SERIAL=${ADB_SERIAL:-}
MODEL_NAME=${MODEL_NAME:-Llama-3.2-1B-Instruct-f16.gguf}
MODES=${MODES:-balanced free free-hmx-dcvs}
REPEAT=${REPEAT:-3}
RESULT_DIR=${RESULT_DIR:-$SCRIPT_DIR/results/dcvs-hmx}

if [[ ! -r "$PROMPT_FILE" ]]; then
    printf 'Prompt file is not readable: %s\n' "$PROMPT_FILE" >&2
    exit 1
fi
if [[ ! "$N_PREDICT" =~ ^[1-9][0-9]*$ || ! "$REPEAT" =~ ^[1-9][0-9]*$ ]]; then
    printf 'N_PREDICT and REPEAT must be positive integers\n' >&2
    exit 1
fi
if [[ -n "$MODEL_HOST" ]]; then
    if [[ ! -r "$MODEL_HOST" ]]; then
        printf 'Model file is not readable: %s\n' "$MODEL_HOST" >&2
        exit 1
    fi
    MODEL_NAME=$(basename -- "$MODEL_HOST")
fi
PROMPT=$(<"$PROMPT_FILE")
MODEL_REMOTE=$TARGET_DIR/models/$MODEL_NAME
mkdir -p "$RESULT_DIR"

ADB=(adb)
if [[ -n "$ADB_SERIAL" ]]; then
    ADB+=(-s "$ADB_SERIAL")
fi

printf -v MODEL_REMOTE_Q '%q' "$MODEL_REMOTE"
printf -v PROMPT_Q '%q' "$PROMPT"
printf -v TARGET_DIR_Q '%q' "$TARGET_DIR"

"${ADB[@]}" get-state >/dev/null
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

for RUN in $(seq 1 "$REPEAT"); do
    for POWER_MODE in $MODES; do
        TIMESTAMP=$(date +%Y%m%d-%H%M%S)
        BASE=$RESULT_DIR/dcvs-$POWER_MODE-$TIMESTAMP-r$RUN
        RAW_LOG=$BASE.log
        DSP_LOG=$BASE-dsp.log
        RESULT_FILE=$BASE.csv
        REMOTE_CSV=$TARGET_DIR/freq_samples-dcvs-$POWER_MODE-$TIMESTAMP-r$RUN.csv
        printf -v POWER_MODE_Q '%q' "$POWER_MODE"
        printf -v REMOTE_CSV_Q '%q' "$REMOTE_CSV"

        printf 'Run %d/%d, mode=%s, prompt=%s\n' "$RUN" "$REPEAT" "$POWER_MODE" "$PROMPT_FILE"
        "${ADB[@]}" shell "rm -f $REMOTE_CSV_Q"
        LOGCAT_SINCE=$(date '+%m-%d %H:%M:%S.000')
        set +e
        "${ADB[@]}" shell "cd $TARGET_DIR_Q && LD_LIBRARY_PATH=./lib ADSP_LIBRARY_PATH=./lib CDSP_LIBRARY_PATH=./lib GGML_HEXAGON_DEVICES=HTP0 GGML_HEXAGON_POWER_MODE=$POWER_MODE_Q GGML_HEXAGON_FREQ_SAMPLE=1 GGML_HEXAGON_FREQ_CSV=$REMOTE_CSV_Q ./bin/llama3-hex-demo -m $MODEL_REMOTE_Q -ngl 99 -n $N_PREDICT -p $PROMPT_Q" 2>&1 | tee "$RAW_LOG"
        RUN_STATUS=${PIPESTATUS[0]}
        set -e
        "${ADB[@]}" logcat -d -v threadtime -T "$LOGCAT_SINCE" >"$DSP_LOG"

        if [[ $RUN_STATUS -ne 0 ]]; then
            printf 'Inference failed with status %d: %s\n' "$RUN_STATUS" "$RAW_LOG" >&2
            exit "$RUN_STATUS"
        fi
        if ! awk '/EXP1_INFERENCE_END status=0/ { found = 1 } END { exit !found }' "$RAW_LOG"; then
            printf 'Inference end marker is missing: %s\n' "$RAW_LOG" >&2
            exit 1
        fi
        if ! awk -v path="$REMOTE_CSV" 'index($0, "wrote ") && index($0, " freq samples to ") && index($0, path) { found = 1 } END { exit !found }' "$RAW_LOG"; then
            printf 'Frequency dump marker is missing: %s\n' "$RAW_LOG" >&2
            exit 1
        fi
        "${ADB[@]}" pull "$REMOTE_CSV" "$RESULT_FILE" >/dev/null
        "${ADB[@]}" shell "rm -f $REMOTE_CSV_Q"
        if ! awk -F, 'NR == 1 { if ($0 != "qtimer_us,core_hz,hmx_hz,pcycles,qtimer") exit 1; next } NF != 5 || $1+0 <= 0 || $2+0 <= 0 || $3+0 <= 0 || $5+0 <= (previous+0) { exit 1 } { previous=$5; count++ } END { if (count < 2) exit 1 }' "$RESULT_FILE"; then
            printf 'Frequency CSV validation failed: %s\n' "$RESULT_FILE" >&2
            exit 1
        fi
        printf 'Result: %s\n' "$RESULT_FILE"
    done
done

python3 "$SCRIPT_DIR/analyze_dcvs.py" "$RESULT_DIR"
