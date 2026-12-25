include_directories(
    ${EXP2_REPO_ROOT}/ggml/include
    ${EXP2_REPO_ROOT}/ggml/src
    ${EXP2_REPO_ROOT}/ggml/src/ggml-hexagon)
set_property(SOURCE main.c APPEND PROPERTY COMPILE_OPTIONS -include ${EXP2_HMX_POWER_HOOK})
