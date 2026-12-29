#ifndef EXP3_TRACE_H
#define EXP3_TRACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EXP3_TRACE_VERSION 1
#define EXP3_QTIMER_HZ 19200000ULL
#define EXP3_TRACE_ID_NONE UINT32_MAX
#define EXP3_TRACE_LANE_DSP 0
#define EXP3_TRACE_LANE_HVX_BASE 1
#define EXP3_TRACE_LANE_HMX 11
#define EXP3_TRACE_LANE_VTCM 12
#define EXP3_TRACE_LANE_COUNT 13

#define EXP3_TRACE_DSP_CAPACITY 131072U
#define EXP3_TRACE_HVX_CAPACITY 65536U
#define EXP3_TRACE_HMX_CAPACITY 262144U
#define EXP3_TRACE_VTCM_CAPACITY 16384U

enum exp3_trace_mode {
    EXP3_TRACE_MODE_OFF = 0,
    EXP3_TRACE_MODE_HMX = 1,
    EXP3_TRACE_MODE_FULL = 2,
};

enum exp3_resource_id {
    EXP3_RESOURCE_DSP = 1,
    EXP3_RESOURCE_HVX_BASE = 16,
    EXP3_RESOURCE_HMX = 32,
    EXP3_RESOURCE_DMA_BASE = 48,
    EXP3_RESOURCE_VTCM = 64,
    EXP3_RESOURCE_CPU = 80,
};

enum exp3_event_type {
    EXP3_EVT_BATCH_BEGIN = 1,
    EXP3_EVT_BATCH_END,
    EXP3_EVT_OP_META,
    EXP3_EVT_OP_BEGIN,
    EXP3_EVT_OP_END,
    EXP3_EVT_DSP_EXEC_BEGIN,
    EXP3_EVT_DSP_EXEC_END,
    EXP3_EVT_HMX_SUBMIT,
    EXP3_EVT_HMX_EXEC_BEGIN,
    EXP3_EVT_HMX_EXEC_END,
    EXP3_EVT_HMX_WAIT_BEGIN,
    EXP3_EVT_HMX_WAIT_END,
    EXP3_EVT_HVX_SUBMIT,
    EXP3_EVT_HVX_EXEC_BEGIN,
    EXP3_EVT_HVX_EXEC_END,
    EXP3_EVT_HVX_WAIT_BEGIN,
    EXP3_EVT_HVX_WAIT_END,
    EXP3_EVT_DMA_SUBMIT,
    EXP3_EVT_DMA_DUMMY,
    EXP3_EVT_DMA_WAIT_BEGIN,
    EXP3_EVT_DMA_WAIT_END,
    EXP3_EVT_DMA_DONE_OBSERVED,
    EXP3_EVT_DMA_NOWAIT_RETIRE,
    EXP3_EVT_VTCM_ALLOC_BEGIN,
    EXP3_EVT_VTCM_ALLOC_END,
    EXP3_EVT_VTCM_ACQUIRE_BEGIN,
    EXP3_EVT_VTCM_ACQUIRE_END,
    EXP3_EVT_VTCM_RELEASE_REQUEST,
    EXP3_EVT_VTCM_RELEASE_BEGIN,
    EXP3_EVT_VTCM_RELEASE_END,
    EXP3_EVT_VTCM_FREE_BEGIN,
    EXP3_EVT_VTCM_FREE_END,
    EXP3_EVT_CPU_GRAPH_BEGIN,
    EXP3_EVT_CPU_GRAPH_END,
    EXP3_EVT_CPU_RPC_WRITE_BEGIN,
    EXP3_EVT_CPU_RPC_WRITE_END,
    EXP3_EVT_CPU_RPC_READ_BEGIN,
    EXP3_EVT_CPU_RPC_READ_END,
    EXP3_EVT_CPU_SYNC_BEGIN,
    EXP3_EVT_CPU_SYNC_END,
    EXP3_EVT_CPU_PHASE_BEGIN,
    EXP3_EVT_CPU_PHASE_END,
};

enum exp3_phase {
    EXP3_PHASE_PREFILL = 1,
    EXP3_PHASE_DECODE = 2,
    EXP3_PHASE_ENCODE = 3,
};

struct exp3_trace_event {
    uint64_t timestamp;
    uint32_t op_id;
    uint32_t tile_id;
    uint16_t resource_id;
    uint16_t event_type;
    uint32_t task_id;
};

#ifdef __cplusplus
static_assert(sizeof(struct exp3_trace_event) == 24, "unexpected trace event layout");
#else
_Static_assert(sizeof(struct exp3_trace_event) == 24, "unexpected trace event layout");
#endif

struct exp3_trace_lane {
    struct exp3_trace_event * events;
    uint32_t capacity;
    uint32_t written;
    uint32_t dropped;
};

struct exp3_trace_state {
    struct exp3_trace_event * allocation;
    struct exp3_trace_lane lanes[EXP3_TRACE_LANE_COUNT];
    uint32_t mode;
    uint32_t enabled;
    uint32_t next_op_id;
    uint32_t next_task_id;
    uint32_t id_overflow;
};

#if defined(__HEXAGON_ARCH__) || defined(__hexagon__)
#include <HAP_perf.h>

static inline bool exp3_trace_active(struct exp3_trace_state * state) {
    return __atomic_load_n(&state->enabled, __ATOMIC_RELAXED) != 0;
}

static inline uint32_t exp3_trace_next_op_id(struct exp3_trace_state * state) {
    if (!exp3_trace_active(state)) {
        return EXP3_TRACE_ID_NONE;
    }
    uint32_t id = __atomic_add_fetch(&state->next_op_id, 1, __ATOMIC_RELAXED);
    if (id == 0 || id == EXP3_TRACE_ID_NONE) {
        __atomic_store_n(&state->id_overflow, 1, __ATOMIC_RELAXED);
    }
    return id;
}

static inline uint32_t exp3_trace_next_task_id(struct exp3_trace_state * state) {
    if (!exp3_trace_active(state)) {
        return EXP3_TRACE_ID_NONE;
    }
    uint32_t id = __atomic_add_fetch(&state->next_task_id, 1, __ATOMIC_RELAXED);
    if (id == 0 || id == EXP3_TRACE_ID_NONE) {
        __atomic_store_n(&state->id_overflow, 1, __ATOMIC_RELAXED);
    }
    return id;
}

static inline void exp3_trace_emit(struct exp3_trace_state * state, uint16_t lane_id, uint16_t resource_id, uint16_t event_type,
                                   uint32_t op_id, uint32_t tile_id, uint32_t task_id) {
    if (!exp3_trace_active(state) || lane_id >= EXP3_TRACE_LANE_COUNT) {
        return;
    }
    if (state->mode == EXP3_TRACE_MODE_HMX && resource_id != EXP3_RESOURCE_DSP && resource_id != EXP3_RESOURCE_HMX) {
        return;
    }

    struct exp3_trace_lane * lane = &state->lanes[lane_id];
    uint32_t index = __atomic_fetch_add(&lane->written, 1, __ATOMIC_RELAXED);
    if (index >= lane->capacity) {
        __atomic_add_fetch(&lane->dropped, 1, __ATOMIC_RELAXED);
        return;
    }

    struct exp3_trace_event * event = &lane->events[index];
    event->timestamp = HAP_perf_get_qtimer_count();
    event->op_id = op_id;
    event->tile_id = tile_id;
    event->resource_id = resource_id;
    event->event_type = event_type;
    event->task_id = task_id;
}
#endif

#ifdef __cplusplus
extern "C" {
#endif

int exp3_trace_init(struct exp3_trace_state * state, uint32_t mode);
void exp3_trace_free(struct exp3_trace_state * state);
void exp3_trace_freeze(struct exp3_trace_state * state);
void exp3_trace_set_lane(uint16_t lane_id);
uint16_t exp3_trace_get_lane(void);

#ifdef __cplusplus
}
#endif

#endif
