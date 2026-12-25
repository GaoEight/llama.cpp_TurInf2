#pragma clang diagnostic ignored "-Wunused-function"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <qurt_thread.h>
#include <qurt_futex.h>
#include <qurt_hvx.h>

#include <AEEStdErr.h>
#include <HAP_compute_res.h>
#include <HAP_perf.h>
#include <HAP_power.h>

#include "hmx-queue.h"

#define QURT_LOWEST_PRIO (254)
#define EXP2_QTIMER_HZ 19200000ULL

static uint64_t exp2_power_on_qtimer;
static uint64_t exp2_busy_ticks;
static uint64_t exp2_last_stop_qtimer;
static uint64_t exp2_hmx_calls;

int exp2_hap_power_set(void * ctx, HAP_power_request_t * request) {
    int err = HAP_power_set(ctx, request);
    if (err == AEE_SUCCESS && request) {
        bool power_up = false;
#if __HVX_ARCH__ >= 75
        if (request->type == HAP_power_set_HMX_v2) {
            power_up = request->hmx_v2.set_power && request->hmx_v2.power_up;
        }
#else
        if (request->type == HAP_power_set_HMX) {
            power_up = request->hmx.power_up;
        }
#endif
        if (power_up) {
            exp2_power_on_qtimer = HAP_perf_get_qtimer_count();
            exp2_busy_ticks      = 0;
            exp2_last_stop_qtimer = 0;
            exp2_hmx_calls       = 0;
            FARF(ERROR, "EXP2_HMX_POWER_ON qtimer=%llu", (unsigned long long) exp2_power_on_qtimer);
        }
    }
    return err;
}

static uint64_t exp2_ticks_to_us(uint64_t ticks) {
    return (ticks * 1000000ULL) / EXP2_QTIMER_HZ;
}

static void exp2_hmx_summary(void) {
    uint64_t total_ticks = exp2_last_stop_qtimer - exp2_power_on_qtimer;
    bool overflow = !exp2_power_on_qtimer || !exp2_hmx_calls || exp2_last_stop_qtimer < exp2_power_on_qtimer || exp2_busy_ticks > total_ticks;
    uint64_t idle_ticks = overflow ? 0 : total_ticks - exp2_busy_ticks;
    uint32_t busy_ppm = !overflow && total_ticks ? (uint32_t) ((exp2_busy_ticks * 1000000ULL) / total_ticks) : 0;
    uint32_t idle_ppm = !overflow && total_ticks ? 1000000 - busy_ppm : 0;

    FARF(ERROR, "EXP2_HMX_SUMMARY power_on_qtimer=%llu last_stop_qtimer=%llu busy_ticks=%llu total_us=%llu busy_us=%llu idle_us=%llu busy_ppm=%u idle_ppm=%u calls=%llu overflow=%u",
         (unsigned long long) exp2_power_on_qtimer, (unsigned long long) exp2_last_stop_qtimer,
         (unsigned long long) exp2_busy_ticks,
         (unsigned long long) exp2_ticks_to_us(total_ticks),
         (unsigned long long) exp2_ticks_to_us(exp2_busy_ticks),
         (unsigned long long) exp2_ticks_to_us(idle_ticks),
         busy_ppm, idle_ppm, (unsigned long long) exp2_hmx_calls, overflow ? 1 : 0);
}

static inline void hmx_lock(hmx_queue_t q) {
    if (!q->hmx_locked) {
        HAP_compute_res_hmx_lock(q->hap_rctx);
        q->hmx_locked = true;
    }
}

static inline void hmx_unlock(hmx_queue_t q) {
    if (q->hmx_locked) {
        HAP_compute_res_hmx_unlock(q->hap_rctx);
        q->hmx_locked = false;
    }
}

static inline void hmx_queue_process(hmx_queue_t q, bool * killed) {
    unsigned int ir = atomic_load(&q->idx_read);

    while (ir != atomic_load(&q->idx_write)) {
        struct hmx_queue_desc * d = &q->desc[ir];
        if (!d->done) {
            FARF(HIGH, "hmx-queue-process: ir %u func %p data %p", ir, d->func, d->data);

            uintptr_t sig = (uintptr_t) d->func;
            switch (sig) {
                case HMX_QUEUE_NOOP:    break;
                case HMX_QUEUE_KILL:    *killed = true; break;
                case HMX_QUEUE_SUSPEND: hmx_unlock(q); exp2_hmx_summary(); break;
                case HMX_QUEUE_WAKEUP:  hmx_lock(q);    break;
                default:
                    hmx_lock(q);
                    htp_trace_event_start(q->trace, HTP_TRACE_EVT_HMX_COMP, ir);
                    uint64_t start = HAP_perf_get_qtimer_count();
                    d->func(d->data);
                    uint64_t stop = HAP_perf_get_qtimer_count();
                    exp2_busy_ticks += stop - start;
                    exp2_last_stop_qtimer = stop;
                    exp2_hmx_calls++;
                    htp_trace_event_stop(q->trace, HTP_TRACE_EVT_HMX_COMP, ir);
                    break;
            }

            atomic_fetch_add(&d->done, 1);
        }

        ir = (ir + 1) & q->idx_mask;
        atomic_store(&q->idx_read, ir);
    }
}

static void hmx_queue_thread(void * arg) {
    hmx_queue_t q = (hmx_queue_t) arg;

    FARF(HIGH, "hmx-queue-thread: started");

    bool killed = false;
    unsigned int poll_cnt = HMX_QUEUE_POLL_COUNT;
    unsigned int prev_seqn = 0;
    while (!killed) {
        unsigned int seqn = atomic_load(&q->seqn);
        if (seqn == prev_seqn) {
            if (poll_cnt > 1 && poll_cnt == HMX_QUEUE_POLL_COUNT) {
                qurt_hvx_unlock();
            }
            if (--poll_cnt) {
                hex_pause();
                continue;
            }
            FARF(HIGH, "hmx-queue-thread: sleeping");
            qurt_futex_wait(&q->seqn, prev_seqn);
            poll_cnt = HMX_QUEUE_POLL_COUNT;
            continue;
        }
        prev_seqn = seqn;
        poll_cnt = HMX_QUEUE_POLL_COUNT;

        FARF(HIGH, "hmx-queue-thread: new work");
        hmx_queue_process(q, &killed);
    }

    FARF(HIGH, "hmx-queue-thread: stopped");
}

size_t hmx_queue_sizeof(size_t capacity, uint32_t stack_size) {
    capacity = hex_ceil_pow2(capacity);
    size_t size_q = hex_align_up(sizeof(struct hmx_queue_s), HEX_L2_LINE_SIZE);
    size_t size_desc = hex_align_up(capacity * sizeof(struct hmx_queue_desc), HEX_L2_LINE_SIZE);
    size_t size_stack = stack_size;
    return size_q + size_desc + size_stack;
}

size_t hmx_queue_alignof(void) {
    return HEX_L2_LINE_SIZE;
}

hmx_queue_t hmx_queue_init(void * ptr, size_t capacity, uint32_t stack_size, uint32_t hap_rctx, struct htp_thread_trace * trace) {
    capacity = hex_ceil_pow2(capacity);
    size_t size_q = hex_align_up(sizeof(struct hmx_queue_s), HEX_L2_LINE_SIZE);
    size_t size_desc = hex_align_up(capacity * sizeof(struct hmx_queue_desc), HEX_L2_LINE_SIZE);

    uint8_t * block = (uint8_t *) ptr;
    hmx_queue_t q = (hmx_queue_t) block;
    block += size_q;
    memset(q, 0, sizeof(struct hmx_queue_s));

    q->capacity = capacity;
    q->idx_mask = capacity - 1;
    q->hap_rctx = hap_rctx;
    q->external_mem = true;

    q->desc = (struct hmx_queue_desc *) block;
    block += size_desc;
    memset(q->desc, 0, capacity * sizeof(struct hmx_queue_desc));

    q->stack = block;
    memset(q->stack, 0, stack_size);
    q->trace = trace;

    int prio = qurt_thread_get_priority(qurt_thread_get_id());
    if (prio < 1) {
        prio = 1;
    }
    if (prio > QURT_LOWEST_PRIO) {
        prio = QURT_LOWEST_PRIO;
    }

    qurt_thread_attr_t attr;
    qurt_thread_attr_init(&attr);
    qurt_thread_attr_set_stack_addr(&attr, q->stack);
    qurt_thread_attr_set_stack_size(&attr, stack_size);
    qurt_thread_attr_set_priority(&attr, prio);
    qurt_thread_attr_set_name(&attr, "hmx-queue");

    int err = qurt_thread_create(&q->thread, &attr, hmx_queue_thread, q);
    if (err) {
        FARF(ERROR, "hmx-worker: thread create failed (%d)", err);
        return NULL;
    }

    FARF(HIGH, "hmx-queue: capacity %u\n", capacity);
    return q;
}

void hmx_queue_free(hmx_queue_t q) {
    if (!q) {
        return;
    }

    hmx_queue_flush(q);
    hmx_queue_signal(q, HMX_QUEUE_KILL);
    hmx_queue_flush(q);

    int status;
    qurt_thread_join(q->thread, &status);
}
