#include "exp3-host-trace.h"

#include "htp_iface.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <time.h>

namespace {

constexpr size_t HOST_EVENT_CAPACITY = 131072;
constexpr size_t CALIBRATION_ROUNDS = 32;

struct calibration_sample {
    uint64_t cpu_before;
    uint64   qtimer; // IDL uint64 (unsigned long long), not uint64_t
    uint64_t cpu_after;
    uint32_t stage;
};

struct disk_header {
    char magic[8];
    uint32_t version;
    uint32_t event_size;
    uint32_t lane_count;
    uint32_t reserved[5];
};

struct disk_lane_header {
    uint32_t lane;
    uint32_t written;
    uint32_t dropped;
    uint32_t capacity;
};

exp3_trace_event host_events[HOST_EVENT_CAPACITY];
calibration_sample calibration_samples[CALIBRATION_ROUNDS * 2];
std::atomic<uint32_t> host_written { 0 };
std::atomic<uint32_t> host_dropped { 0 };
std::atomic<uint32_t> host_task_id { 0 };
std::atomic<uint32_t> calibration_count { 0 };
std::atomic<uint32_t> trace_mode { EXP3_TRACE_MODE_OFF };
bool session_started = false;
bool session_exported = false;
bool session_calibrated = false;
int64_t session_handle = -1;

uint64_t host_now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

void host_event(uint16_t event_type, uint32_t op_id, uint32_t tile_id, uint32_t task_id) {
    if (trace_mode.load(std::memory_order_relaxed) == EXP3_TRACE_MODE_OFF) {
        return;
    }
    uint32_t index = host_written.fetch_add(1, std::memory_order_relaxed);
    if (index >= HOST_EVENT_CAPACITY) {
        host_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    exp3_trace_event & event = host_events[index];
    event.timestamp = host_now();
    event.op_id = op_id;
    event.tile_id = tile_id;
    event.resource_id = EXP3_RESOURCE_CPU;
    event.event_type = event_type;
    event.task_id = task_id;
}

uint32_t next_host_task() {
    return host_task_id.fetch_add(1, std::memory_order_relaxed) + 1;
}

bool calibrate(int64_t handle, uint32_t stage) {
    for (uint32_t i = 0; i < CALIBRATION_ROUNDS; ++i) {
        calibration_sample sample {};
        sample.cpu_before = host_now();
        int err = htp_iface_trace_qtimer(handle, &sample.qtimer);
        sample.cpu_after = host_now();
        sample.stage = stage;
        if (err != 0) {
            std::fprintf(stderr, "EXP3_TRACE_CALIBRATE status=%d stage=%u\n", err, stage);
            return false;
        }
        uint32_t index = calibration_count.fetch_add(1, std::memory_order_relaxed);
        if (index >= CALIBRATION_ROUNDS * 2) {
            return false;
        }
        calibration_samples[index] = sample;
    }
    return true;
}

bool write_header(FILE * file, uint32_t lanes) {
    disk_header header {};
    std::memcpy(header.magic, "EXP3TR1", 7);
    header.version = EXP3_TRACE_VERSION;
    header.event_size = sizeof(exp3_trace_event);
    header.lane_count = lanes;
    return std::fwrite(&header, sizeof(header), 1, file) == 1;
}

bool write_cpu_events(const std::filesystem::path & path) {
    FILE * file = std::fopen(path.c_str(), "wb");
    if (!file) {
        return false;
    }
    uint32_t written = std::min(host_written.load(), (uint32_t) HOST_EVENT_CAPACITY);
    disk_lane_header lane { 0, written, host_dropped.load(), (uint32_t) HOST_EVENT_CAPACITY };
    bool ok = write_header(file, 1) && std::fwrite(&lane, sizeof(lane), 1, file) == 1;
    if (ok && written) {
        ok = std::fwrite(host_events, sizeof(exp3_trace_event), written, file) == written;
    }
    ok = std::fclose(file) == 0 && ok;
    return ok;
}

bool write_dsp_events(int64_t handle, const std::filesystem::path & path, const htp_trace_info & info) {
    FILE * file = std::fopen(path.c_str(), "wb");
    if (!file) {
        return false;
    }
    bool ok = write_header(file, info.lanes);
    for (uint32_t lane = 0; ok && lane < info.lanes; ++lane) {
        disk_lane_header lane_header { lane, info.written[lane], info.dropped[lane], info.capacity[lane] };
        ok = std::fwrite(&lane_header, sizeof(lane_header), 1, file) == 1;
        uint32_t start = 0;
        while (ok && start < info.written[lane]) {
            htp_trace_chunk chunk {};
            uint32_t count = std::min(512u, info.written[lane] - start);
            int err = htp_iface_trace_read(handle, lane, start, count, &chunk);
            if (err != 0 || chunk.n != count) {
                std::fprintf(stderr, "EXP3_DEBUG read_fail lane=%u start=%u count=%u err=%d n=%u written=%u\n",
                             lane, start, count, err, chunk.n, info.written[lane]);
                ok = false;
                break;
            }
            for (uint32_t i = 0; i < chunk.n; ++i) {
                exp3_trace_event event {};
                event.timestamp = (uint64_t) chunk.data[i * 6] | ((uint64_t) chunk.data[i * 6 + 1] << 32);
                event.op_id = chunk.data[i * 6 + 2];
                event.tile_id = chunk.data[i * 6 + 3];
                event.resource_id = chunk.data[i * 6 + 4] & 0xffff;
                event.event_type = chunk.data[i * 6 + 4] >> 16;
                event.task_id = chunk.data[i * 6 + 5];
                ok = std::fwrite(&event, sizeof(event), 1, file) == 1;
                if (!ok) {
                    break;
                }
            }
            start += chunk.n;
        }
    }
    ok = std::fclose(file) == 0 && ok;
    return ok;
}

bool write_calibration(const std::filesystem::path & path) {
    FILE * file = std::fopen(path.c_str(), "wb");
    if (!file) {
        return false;
    }
    std::fprintf(file, "stage,cpu_before,dsp_qtimer,cpu_after\n");
    uint32_t count = calibration_count.load();
    for (uint32_t i = 0; i < count; ++i) {
        const calibration_sample & sample = calibration_samples[i];
        std::fprintf(file, "%u,%llu,%llu,%llu\n", sample.stage,
                     (unsigned long long) sample.cpu_before,
                     (unsigned long long) sample.qtimer,
                     (unsigned long long) sample.cpu_after);
    }
    return std::fclose(file) == 0;
}

} // namespace

uint32_t exp3_host_trace_mode() {
    uint32_t current = trace_mode.load(std::memory_order_relaxed);
    if (current != EXP3_TRACE_MODE_OFF || session_started) {
        return current;
    }
    const char * value = std::getenv("GGML_HEXAGON_TRACE");
    if (value) {
        if (std::strcmp(value, "full") == 0 || std::strcmp(value, "1") == 0) {
            current = EXP3_TRACE_MODE_FULL;
        } else if (std::strcmp(value, "hmx") == 0) {
            current = EXP3_TRACE_MODE_HMX;
        }
    }
    trace_mode.store(current, std::memory_order_relaxed);
    return current;
}

void exp3_host_session_start(int64_t handle) {
    if (exp3_host_trace_mode() == EXP3_TRACE_MODE_OFF || session_started) {
        return;
    }
    session_started = true;
    session_handle = handle;
    session_calibrated = calibrate(handle, 0);
}

void exp3_host_finalize() {
    // session_handle is a remote_handle64 (unsigned), which reads as negative
    // in int64_t, so guard on session_started instead of the handle value
    if (session_started) {
        exp3_host_export(session_handle);
    }
}

void exp3_host_export(int64_t handle) {
    uint32_t mode = exp3_host_trace_mode();
    if (mode == EXP3_TRACE_MODE_OFF || session_exported) {
        return;
    }
    session_exported = true;

    bool end_calibrated = calibrate(handle, 1);
    bool ok = session_calibrated && end_calibrated;
    htp_trace_info info {};
    int err = htp_iface_trace_freeze(handle, &info);
    if (err != 0 || info.lanes > EXP3_TRACE_LANE_COUNT) {
        std::fprintf(stderr, "EXP3_TRACE_EXPORT status=%d lanes=%u\n", err ? err : 1, info.lanes);
        return;
    }
    for (uint32_t i = 0; i < info.lanes; ++i) {
        std::fprintf(stderr, "EXP3_DEBUG lane=%u written=%u dropped=%u capacity=%u\n",
                     i, info.written[i], info.dropped[i], info.capacity[i]);
    }

    const char * value = std::getenv("GGML_HEXAGON_TRACE_DIR");
    std::filesystem::path dir = value ? value : "/data/local/tmp/llama.cpp/exp3-trace";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    ok = !ec && ok;

    uint64_t total = 0;
    uint64_t dropped = host_dropped.load();
    for (uint32_t i = 0; i < info.lanes; ++i) {
        total += info.written[i];
        dropped += info.dropped[i];
    }
    total += std::min(host_written.load(), (uint32_t) HOST_EVENT_CAPACITY);

    if (ok) {
        ok = write_dsp_events(handle, dir / "dsp-events.bin", info);
    }
    if (ok) {
        ok = write_cpu_events(dir / "cpu-events.bin");
    }
    if (ok) {
        ok = write_calibration(dir / "calibration.csv");
    }
    if (ok) {
        FILE * meta = std::fopen((dir / "export.meta").c_str(), "w");
        if (meta) {
            std::fprintf(meta, "mode=%u\nevents=%llu\ndropped=%llu\nid_overflow=%u\n",
                         mode, (unsigned long long) total, (unsigned long long) dropped, info.id_overflow);
            ok = std::fclose(meta) == 0;
        } else {
            ok = false;
        }
    }
    std::fprintf(stderr, "EXP3_TRACE_EXPORT status=%d events=%llu dropped=%llu id_overflow=%u path=%s\n",
                 ok ? 0 : 1, (unsigned long long) total, (unsigned long long) dropped,
                 info.id_overflow, dir.c_str());
}

exp3_host_scope::exp3_host_scope(uint16_t begin_event, uint16_t end_event, uint64_t batch_seq)
    : begin_event_(begin_event), end_event_(end_event), batch_seq_(batch_seq) {
    task_id_ = batch_seq_ == UINT64_MAX ? next_host_task() : (uint32_t) batch_seq_;
    host_event(begin_event_, EXP3_TRACE_ID_NONE,
               batch_seq_ == UINT64_MAX ? EXP3_TRACE_ID_NONE : (uint32_t) (batch_seq_ >> 32), task_id_);
}

exp3_host_scope::~exp3_host_scope() {
    host_event(end_event_, EXP3_TRACE_ID_NONE,
               batch_seq_ == UINT64_MAX ? EXP3_TRACE_ID_NONE : (uint32_t) (batch_seq_ >> 32), task_id_);
}

exp3_host_phase_scope::exp3_host_phase_scope(int phase, uint32_t n_tokens)
    : phase_(phase), n_tokens_(n_tokens), task_id_(next_host_task()) {
    host_event(EXP3_EVT_CPU_PHASE_BEGIN, phase_, n_tokens_, task_id_);
}

exp3_host_phase_scope::~exp3_host_phase_scope() {
    host_event(EXP3_EVT_CPU_PHASE_END, phase_, n_tokens_, task_id_);
}
