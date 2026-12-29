#include "exp3-trace.h"

#include <stdlib.h>
#include <string.h>

static _Thread_local uint16_t exp3_current_lane = EXP3_TRACE_LANE_DSP;

static uint32_t exp3_lane_capacity(uint32_t lane) {
    if (lane == EXP3_TRACE_LANE_DSP) {
        return EXP3_TRACE_DSP_CAPACITY;
    }
    if (lane == EXP3_TRACE_LANE_HMX) {
        return EXP3_TRACE_HMX_CAPACITY;
    }
    if (lane == EXP3_TRACE_LANE_VTCM) {
        return EXP3_TRACE_VTCM_CAPACITY;
    }
    return EXP3_TRACE_HVX_CAPACITY;
}

int exp3_trace_init(struct exp3_trace_state * state, uint32_t mode) {
    memset(state, 0, sizeof(*state));
    state->mode = mode;
    if (mode == EXP3_TRACE_MODE_OFF) {
        return 0;
    }

    size_t total = 0;
    for (uint32_t i = 0; i < EXP3_TRACE_LANE_COUNT; ++i) {
        total += exp3_lane_capacity(i);
    }

    state->allocation = memalign(64, total * sizeof(struct exp3_trace_event));
    if (!state->allocation) {
        return -1;
    }

    size_t offset = 0;
    for (uint32_t i = 0; i < EXP3_TRACE_LANE_COUNT; ++i) {
        uint32_t capacity = exp3_lane_capacity(i);
        state->lanes[i].events = state->allocation + offset;
        state->lanes[i].capacity = capacity;
        offset += capacity;
    }

    __atomic_store_n(&state->enabled, 1, __ATOMIC_RELEASE);
    return 0;
}

void exp3_trace_free(struct exp3_trace_state * state) {
    exp3_trace_freeze(state);
    free(state->allocation);
    state->allocation = NULL;
}

void exp3_trace_freeze(struct exp3_trace_state * state) {
    __atomic_store_n(&state->enabled, 0, __ATOMIC_RELEASE);
}

void exp3_trace_set_lane(uint16_t lane_id) {
    exp3_current_lane = lane_id;
}

uint16_t exp3_trace_get_lane(void) {
    return exp3_current_lane;
}
