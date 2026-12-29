include_directories(
    ${EXP4_REPO_ROOT}/ggml/include
    ${EXP4_REPO_ROOT}/ggml/src
    ${EXP4_REPO_ROOT}/ggml/src/ggml-hexagon)
set_property(SOURCE main.c APPEND PROPERTY COMPILE_OPTIONS -include ${EXP4_HMX_POWER_HOOK})
