#ifndef EXP3_HOST_TRACE_H
#define EXP3_HOST_TRACE_H

#include "exp3-trace.h"

#include <cstdint>

uint32_t exp3_host_trace_mode();
void exp3_host_session_start(int64_t handle);
void exp3_host_export(int64_t handle);
void exp3_host_finalize();

class exp3_host_scope {
public:
    exp3_host_scope(uint16_t begin_event, uint16_t end_event, uint64_t batch_seq = UINT64_MAX);
    ~exp3_host_scope();

private:
    uint16_t begin_event_;
    uint16_t end_event_;
    uint64_t batch_seq_;
    uint32_t task_id_;
};

class exp3_host_phase_scope {
public:
    exp3_host_phase_scope(int phase, uint32_t n_tokens);
    ~exp3_host_phase_scope();

private:
    int phase_;
    uint32_t n_tokens_;
    uint32_t task_id_;
};

#endif
