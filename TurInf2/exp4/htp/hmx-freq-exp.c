#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-variable"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <qurt.h>
#include <qurt_thread.h>
#include <AEEStdErr.h>
#include <HAP_farf.h>
#include <HAP_perf.h>
#include <HAP_power.h>

#define EXP4_START_DELAY_US  500000ULL
#define EXP4_SWEEP_MIN_MHZ   100
#define EXP4_SWEEP_MAX_MHZ   1900
#define EXP4_SWEEP_STEP_MHZ  25
#define EXP4_SWEEP_SETTLE_US 30000ULL
#define EXP4_SWEEP_MAX_PTS   200
#define EXP4_LAT_REPS        30
#define EXP4_LAT_SETTLE_US   30000ULL
#define EXP4_LAT_TIMEOUT_US  200000ULL
#define EXP4_LAT_FROM_MHZ    300
#define EXP4_LAT_TO_MHZ      1700

#if __HVX_ARCH__ >= 75

static void *        g_exp4_ctx;
static qurt_thread_t g_exp4_thread;
static uint8_t       g_exp4_stack[16384] __attribute__((aligned(4096)));

static uint32_t g_sweep_up_actual[EXP4_SWEEP_MAX_PTS];
static uint32_t g_sweep_down_actual[EXP4_SWEEP_MAX_PTS];
static int      g_sweep_n;

static int g_lat_up_timeout;
static int g_lat_down_timeout;

static inline uint64_t exp4_qtimer(void) {
    return HAP_perf_get_qtimer_count();
}

static inline uint64_t exp4_qtimer_to_us(uint64_t ticks) {
    return HAP_perf_qtimer_count_to_us(ticks);
}

static inline int exp4_read_hmx(uint32_t * hz) {
    HAP_power_response_t resp;
    memset(&resp, 0, sizeof(resp));
    resp.type = HAP_power_get_hmx_core_clk_Freq;
    int err = HAP_power_get(NULL, &resp);
    if (hz) {
        *hz = resp.clkFreqHz;
    }
    return err;
}

static int exp4_vote_hmx_mhz(uint32_t mhz) {
    HAP_power_request_t req;
    memset(&req, 0, sizeof(req));
    req.type = HAP_power_set_HMX_v2;
    req.hmx_v2.set_clock      = TRUE;
    req.hmx_v2.pick_default   = FALSE;
    req.hmx_v2.target_corner  = 0;
    req.hmx_v2.min_corner     = 0;
    req.hmx_v2.max_corner     = 0;
    req.hmx_v2.perf_mode      = HAP_CLK_PERF_HIGH;
    req.hmx_v2.freq_mhz       = mhz;
    req.hmx_v2.floor_freq_mhz = 0;
    return HAP_power_set(g_exp4_ctx, &req);
}

static void exp4_sleep_us(uint64_t us) {
    qurt_sleep(us);
}

static void exp4_sweep(void) {
    int i = 0;
    for (int mhz = EXP4_SWEEP_MIN_MHZ; mhz <= EXP4_SWEEP_MAX_MHZ; mhz += EXP4_SWEEP_STEP_MHZ) {
        if (i >= EXP4_SWEEP_MAX_PTS) {
            break;
        }
        int set_err = exp4_vote_hmx_mhz((uint32_t) mhz);
        exp4_sleep_us(EXP4_SWEEP_SETTLE_US);
        uint32_t actual = 0;
        int read_err = exp4_read_hmx(&actual);
        g_sweep_up_actual[i] = actual;
        FARF(ERROR,"EXP4_SWEEP pass=up vote_mhz=%d actual_hz=%u set_err=%d read_err=%d",
             mhz, actual, set_err, read_err);
        i++;
    }
    g_sweep_n = i;

    i = 0;
    for (int mhz = EXP4_SWEEP_MAX_MHZ; mhz >= EXP4_SWEEP_MIN_MHZ; mhz -= EXP4_SWEEP_STEP_MHZ) {
        if (i >= EXP4_SWEEP_MAX_PTS) {
            break;
        }
        int set_err = exp4_vote_hmx_mhz((uint32_t) mhz);
        exp4_sleep_us(EXP4_SWEEP_SETTLE_US);
        uint32_t actual = 0;
        int read_err = exp4_read_hmx(&actual);
        g_sweep_down_actual[i] = actual;
        FARF(ERROR,"EXP4_SWEEP pass=down vote_mhz=%d actual_hz=%u set_err=%d read_err=%d",
             mhz, actual, set_err, read_err);
        i++;
    }

    uint32_t seen[EXP4_SWEEP_MAX_PTS * 2];
    int n_seen = 0;
    for (int k = 0; k < g_sweep_n; k++) {
        int found = 0;
        for (int m = 0; m < n_seen; m++) {
            if (seen[m] == g_sweep_up_actual[k]) {
                found = 1;
                break;
            }
        }
        if (!found) {
            seen[n_seen++] = g_sweep_up_actual[k];
        }
        found = 0;
        for (int m = 0; m < n_seen; m++) {
            if (seen[m] == g_sweep_down_actual[k]) {
                found = 1;
                break;
            }
        }
        if (!found) {
            seen[n_seen++] = g_sweep_down_actual[k];
        }
    }

    int monotonic = 1;
    for (int k = 1; k < g_sweep_n; k++) {
        if (g_sweep_up_actual[k] < g_sweep_up_actual[k - 1]) {
            monotonic = 0;
        }
    }

    int hysteresis = 0;
    for (int k = 0; k < g_sweep_n; k++) {
        if (g_sweep_up_actual[k] != g_sweep_down_actual[g_sweep_n - 1 - k]) {
            hysteresis = 1;
        }
    }

    FARF(ERROR,"EXP4_SWEEP_END values=%d distinct_bins=%d monotonic=%d hysteresis=%d",
         g_sweep_n * 2, n_seen, monotonic, hysteresis);
}

static void exp4_latency_one(int up, int rep, uint64_t poll_cost_us) {
    uint32_t from_mhz = up ? EXP4_LAT_FROM_MHZ : EXP4_LAT_TO_MHZ;
    uint32_t to_mhz   = up ? EXP4_LAT_TO_MHZ   : EXP4_LAT_FROM_MHZ;

    exp4_vote_hmx_mhz(from_mhz);
    exp4_sleep_us(EXP4_LAT_SETTLE_US);
    uint32_t f_from = 0;
    exp4_read_hmx(&f_from);

    uint64_t t0 = exp4_qtimer();
    int set_err = exp4_vote_hmx_mhz(to_mhz);
    uint64_t t1 = exp4_qtimer();

    uint32_t cur = f_from;
    uint64_t t2 = t1;
    int timeout = 0;
    while (1) {
        exp4_read_hmx(&cur);
        t2 = exp4_qtimer();
        if (cur != f_from) {
            break;
        }
        if (exp4_qtimer_to_us(t2 - t0) > EXP4_LAT_TIMEOUT_US) {
            timeout = 1;
            break;
        }
    }

    exp4_sleep_us(EXP4_LAT_SETTLE_US);
    uint32_t f_to = 0;
    int read_err = exp4_read_hmx(&f_to);

    uint64_t vote_us   = exp4_qtimer_to_us(t1 - t0);
    uint64_t settle_us = exp4_qtimer_to_us(t2 - t1);
    uint64_t total_us  = exp4_qtimer_to_us(t2 - t0);

    FARF(ERROR,"EXP4_LAT dir=%s rep=%d from_mhz=%u to_mhz=%u from_hz=%u to_hz=%u vote_us=%llu settle_us=%llu total_us=%llu poll_cost_us=%llu set_err=%d read_err=%d timeout=%d",
         up ? "up" : "down", rep, from_mhz, to_mhz, f_from, f_to,
         (unsigned long long) vote_us, (unsigned long long) settle_us, (unsigned long long) total_us,
         (unsigned long long) poll_cost_us, set_err, read_err, timeout);

    if (up) {
        g_lat_up_timeout += timeout;
    } else {
        g_lat_down_timeout += timeout;
    }
}

static void exp4_latency(void) {
    uint32_t tmp = 0;
    uint64_t pc0 = exp4_qtimer();
    for (int i = 0; i < 100; i++) {
        exp4_read_hmx(&tmp);
    }
    uint64_t pc1 = exp4_qtimer();
    uint64_t poll_cost_us = exp4_qtimer_to_us(pc1 - pc0) / 100;
    FARF(ERROR,"EXP4_LAT_POLL_COST poll_cost_us=%llu", (unsigned long long) poll_cost_us);

    g_lat_up_timeout = 0;
    g_lat_down_timeout = 0;
    for (int i = 0; i < EXP4_LAT_REPS; i++) {
        exp4_latency_one(1, i, poll_cost_us);
        exp4_latency_one(0, i, poll_cost_us);
    }
    FARF(ERROR,"EXP4_LAT_END reps_up=%d reps_down=%d timeout_up=%d timeout_down=%d",
         EXP4_LAT_REPS, EXP4_LAT_REPS, g_lat_up_timeout, g_lat_down_timeout);
}

static void exp4_freq_exp_thread(void * arg) {
    (void) arg;
    exp4_sleep_us(EXP4_START_DELAY_US);
    FARF(ERROR,"EXP4_HMX_EXP_START");
    exp4_sweep();
    exp4_latency();
    FARF(ERROR,"EXP4_HMX_EXP_END status=0");
}

static void exp4_start_experiment(void) {
    qurt_thread_attr_t attr;
    qurt_thread_attr_init(&attr);
    qurt_thread_attr_set_stack_addr(&attr, g_exp4_stack);
    qurt_thread_attr_set_stack_size(&attr, sizeof(g_exp4_stack));
    int prio = qurt_thread_get_priority(qurt_thread_get_id());
    if (prio < 1) {
        prio = 1;
    }
    qurt_thread_attr_set_priority(&attr, prio);
    qurt_thread_attr_set_name(&attr, "exp4-freq");
    int err = qurt_thread_create(&g_exp4_thread, &attr, exp4_freq_exp_thread, NULL);
    if (err) {
        FARF(ERROR, "EXP4: thread create failed (%d)", err);
        g_exp4_thread = 0;
    }
}

#endif // __HVX_ARCH__ >= 75

int exp4_hap_power_set(void * ctx, HAP_power_request_t * request) {
#if __HVX_ARCH__ >= 75
    if (request && request->type == HAP_power_set_HMX_v2 &&
        request->hmx_v2.set_power && request->hmx_v2.power_up) {
        // Power up HMX without a clock vote; the experiment thread owns the HMX clock.
        request->hmx_v2.set_clock = FALSE;
        int err = HAP_power_set(ctx, request);
        if (err == AEE_SUCCESS) {
            g_exp4_ctx = ctx;
            FARF(ERROR, "EXP4_HMX_POWER_UP_HOOK");
            exp4_start_experiment();
        }
        return err;
    }
#endif
    return HAP_power_set(ctx, request);
}
