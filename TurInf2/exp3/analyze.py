#!/usr/bin/env python3
import csv
import json
import math
import pathlib
import struct
import sys
from dataclasses import dataclass

QTIMER_HZ = 19_200_000
ID_NONE = 0xFFFFFFFF
HEADER = struct.Struct("<8sIIII5I")
LANE_HEADER = struct.Struct("<4I")
EVENT = struct.Struct("<QIIHHI")

EVENT_NAMES = {
    1: "BATCH_BEGIN", 2: "BATCH_END", 3: "OP_META", 4: "OP_BEGIN", 5: "OP_END",
    6: "DSP_EXEC_BEGIN", 7: "DSP_EXEC_END", 8: "HMX_SUBMIT", 9: "HMX_EXEC_BEGIN",
    10: "HMX_EXEC_END", 11: "HMX_WAIT_BEGIN", 12: "HMX_WAIT_END", 13: "HVX_SUBMIT",
    14: "HVX_EXEC_BEGIN", 15: "HVX_EXEC_END", 16: "HVX_WAIT_BEGIN", 17: "HVX_WAIT_END",
    18: "DMA_SUBMIT", 19: "DMA_DUMMY", 20: "DMA_WAIT_BEGIN", 21: "DMA_WAIT_END",
    22: "DMA_DONE_OBSERVED", 23: "DMA_NOWAIT_RETIRE", 24: "VTCM_ALLOC_BEGIN",
    25: "VTCM_ALLOC_END", 26: "VTCM_ACQUIRE_BEGIN", 27: "VTCM_ACQUIRE_END",
    28: "VTCM_RELEASE_REQUEST", 29: "VTCM_RELEASE_BEGIN", 30: "VTCM_RELEASE_END",
    31: "VTCM_FREE_BEGIN", 32: "VTCM_FREE_END", 33: "CPU_GRAPH_BEGIN",
    34: "CPU_GRAPH_END", 35: "CPU_RPC_WRITE_BEGIN", 36: "CPU_RPC_WRITE_END",
    37: "CPU_RPC_READ_BEGIN", 38: "CPU_RPC_READ_END", 39: "CPU_SYNC_BEGIN",
    40: "CPU_SYNC_END", 41: "CPU_PHASE_BEGIN", 42: "CPU_PHASE_END",
}

PAIRS = {
    1: ("BATCH", 2), 4: ("OP", 5), 6: ("DSP_EXEC", 7), 9: ("HMX_EXEC", 10),
    11: ("HMX_WAIT", 12), 14: ("HVX_EXEC", 15), 16: ("HVX_WAIT", 17),
    20: ("DMA_WAIT", 21), 24: ("VTCM_ALLOC", 25), 26: ("VTCM_ACQUIRE", 27),
    29: ("VTCM_RELEASE", 30), 31: ("VTCM_FREE", 32), 33: ("CPU_GRAPH", 34),
    35: ("CPU_RPC_WRITE", 36), 37: ("CPU_RPC_READ", 38), 39: ("CPU_SYNC", 40),
    41: ("CPU_PHASE", 42),
}
END_TO_BEGIN = {end: (begin, kind) for begin, (kind, end) in PAIRS.items()}
INSTANTS = {3, 8, 13, 18, 19, 22, 23, 28}


@dataclass(slots=True)
class Event:
    source: str
    lane: int
    timestamp: int
    op_id: int
    tile_id: int
    resource_id: int
    event_type: int
    task_id: int
    cpu_ns: float = 0.0
    sequence: int = 0

    @property
    def name(self):
        return EVENT_NAMES.get(self.event_type, f"UNKNOWN_{self.event_type}")


@dataclass(slots=True)
class Interval:
    kind: str
    begin: Event
    end: Event

    @property
    def resource_id(self):
        return self.begin.resource_id

    @property
    def native_duration(self):
        return self.end.timestamp - self.begin.timestamp

    @property
    def native_unit(self):
        return "ns" if self.begin.source == "cpu" else "qtimer_ticks"

    @property
    def duration_us(self):
        return (self.end.cpu_ns - self.begin.cpu_ns) / 1000.0


def resource_name(resource_id):
    if resource_id == 1:
        return "DSP"
    if 16 <= resource_id < 26:
        return f"HVX[{resource_id - 16}]"
    if resource_id == 32:
        return "HMX"
    if 48 <= resource_id < 58:
        return f"DMA[{resource_id - 48}]"
    if resource_id == 64:
        return "VTCM"
    if resource_id == 80:
        return "CPU"
    return f"RESOURCE[{resource_id}]"


def lane_name(event):
    if event.source == "cpu":
        return "CPU"
    if 48 <= event.resource_id < 58:
        return f"DMA[{event.resource_id - 48}]"
    if event.lane == 0:
        return "DSP"
    if 1 <= event.lane <= 10:
        return f"HVX[{event.lane - 1}]"
    if event.lane == 11:
        return "HMX"
    if event.lane == 12:
        return "VTCM"
    return f"DSP_LANE[{event.lane}]"


def track_id(track):
    if track == "CPU":
        return 1
    if track == "DSP":
        return 2
    if track.startswith("HVX["):
        return 10 + int(track[4:-1])
    if track == "HMX":
        return 30
    if track.startswith("DMA["):
        return 40 + int(track[4:-1])
    if track == "VTCM":
        return 60
    return 100


def read_event_file(path, source):
    data = path.read_bytes()
    if len(data) < HEADER.size:
        raise RuntimeError(f"short Trace header: {path}")
    magic, version, event_size, lane_count, *reserved = HEADER.unpack_from(data)
    if magic != b"EXP3TR1\0" or version != 1 or event_size != EVENT.size:
        raise RuntimeError(f"invalid Trace header: {path}")
    offset = HEADER.size
    events = []
    lanes = []
    for expected_lane in range(lane_count):
        if offset + LANE_HEADER.size > len(data):
            raise RuntimeError(f"short lane header: {path}")
        lane, written, dropped, capacity = LANE_HEADER.unpack_from(data, offset)
        offset += LANE_HEADER.size
        if lane != expected_lane or written > capacity:
            raise RuntimeError(f"invalid lane header: {path} lane={lane}")
        size = written * EVENT.size
        if offset + size > len(data):
            raise RuntimeError(f"short event data: {path} lane={lane}")
        lanes.append({"source": source, "lane": lane, "written": written, "dropped": dropped, "capacity": capacity})
        for index in range(written):
            timestamp, op_id, tile_id, resource_id, event_type, task_id = EVENT.unpack_from(data, offset)
            offset += EVENT.size
            events.append(Event(source, lane, timestamp, op_id, tile_id, resource_id, event_type, task_id))
    if offset != len(data):
        raise RuntimeError(f"trailing bytes in {path}: {len(data) - offset}")
    return events, lanes


def read_calibration(path):
    with path.open(newline="") as file:
        rows = list(csv.DictReader(file))
    samples = []
    for row in rows:
        before = int(row["cpu_before"])
        qtimer = int(row["dsp_qtimer"])
        after = int(row["cpu_after"])
        if before > after:
            raise RuntimeError("invalid calibration RTT")
        samples.append({"stage": int(row["stage"]), "before": before, "qtimer": qtimer,
                        "after": after, "mid": (before + after) / 2.0, "rtt": after - before})
    if sum(s["stage"] == 0 for s in samples) < 2 or sum(s["stage"] == 1 for s in samples) < 2:
        raise RuntimeError("both calibration stages need at least two samples")
    return samples


def fit_clock(samples):
    selected = []
    for stage in (0, 1):
        stage_samples = sorted((s for s in samples if s["stage"] == stage), key=lambda s: s["rtt"])
        selected.extend(stage_samples[:min(8, len(stage_samples))])
    origin_q = selected[0]["qtimer"]
    origin_c = selected[0]["mid"]
    dx = [s["qtimer"] - origin_q for s in selected]
    dy = [s["mid"] - origin_c for s in selected]
    denominator = sum(x * x for x in dx)
    slope = 1.0 / QTIMER_HZ * 1_000_000_000 if denominator == 0 else sum(x * y for x, y in zip(dx, dy)) / denominator
    if not math.isfinite(slope) or slope <= 0:
        raise RuntimeError("invalid clock calibration slope")

    def map_qtimer(qtimer):
        return origin_c + slope * (qtimer - origin_q)

    for sample in samples:
        sample["selected"] = sample in selected
        sample["mapped"] = map_qtimer(sample["qtimer"])
        sample["residual_ns"] = sample["mapped"] - sample["mid"]
    residuals = [abs(s["residual_ns"]) for s in selected]
    stage_residuals = {}
    for stage in (0, 1):
        stage_selected = [s["residual_ns"] for s in selected if s["stage"] == stage]
        stage_residuals[stage] = sum(stage_selected) / len(stage_selected)
    rtt_us = max(s["rtt"] for s in selected) / 2000.0
    residual_us = max(residuals) / 1000.0
    drift_us = abs(stage_residuals[1] - stage_residuals[0]) / 1000.0
    error_us = rtt_us + residual_us + drift_us
    stats = {"slope_ns_per_tick": slope, "origin_qtimer": origin_q, "origin_cpu_ns": origin_c,
             "calib_rtt_us": rtt_us, "calib_residual_us": residual_us,
             "calib_drift_us": drift_us, "calib_error_us": error_us,
             "selected_samples": len(selected)}
    return map_qtimer, stats


def pair_events(events):
    ordered = sorted(events, key=lambda e: (e.timestamp, e.source, e.lane, e.sequence))
    active = {}
    intervals = []
    for event in ordered:
        if event.event_type in PAIRS:
            kind, _ = PAIRS[event.event_type]
            key = pair_key(kind, event)
            kind_active = active.setdefault(kind, {})
            if key in kind_active:
                raise RuntimeError(f"nested {kind} interval at op={event.op_id} task={event.task_id}")
            kind_active[key] = event
        elif event.event_type in END_TO_BEGIN:
            begin_type, kind = END_TO_BEGIN[event.event_type]
            key = pair_key(kind, event)
            if key not in active.get(kind, {}):
                raise RuntimeError(f"unmatched {event.name} at op={event.op_id} task={event.task_id}")
            begin = active[kind].pop(key)
            if begin.event_type != begin_type:
                raise RuntimeError(f"interval type mismatch for {kind}")
            intervals.append(Interval(kind, begin, event))
    unmatched = [(kind, key) for kind, values in active.items() for key in values]
    if unmatched:
        raise RuntimeError(f"unclosed intervals: {unmatched[:3]}")
    return ordered, intervals


def pair_key(kind, event):
    if kind == "BATCH":
        return event.task_id, event.tile_id
    if kind in {"OP", "DSP_EXEC"}:
        return event.op_id,
    if kind in {"HMX_EXEC", "HVX_EXEC", "HMX_WAIT", "HVX_WAIT"}:
        return event.op_id, event.tile_id, event.task_id
    if kind == "DMA_WAIT":
        return event.task_id,
    if kind.startswith("VTCM_"):
        return event.lane,
    if kind.startswith("CPU_"):
        return event.task_id,
    raise RuntimeError(f"unknown interval kind {kind}")


def merge_ranges(ranges):
    ordered = sorted(ranges)
    merged = []
    for begin, end in ordered:
        if not merged or begin > merged[-1][1]:
            merged.append([begin, end])
        elif end > merged[-1][1]:
            merged[-1][1] = end
    return merged


def union_us(intervals):
    return sum(end - begin for begin, end in merge_ranges((i.begin.cpu_ns, i.end.cpu_ns) for i in intervals)) / 1000.0


def overlap_us(first, second):
    a = merge_ranges((i.begin.cpu_ns, i.end.cpu_ns) for i in first)
    b = merge_ranges((i.begin.cpu_ns, i.end.cpu_ns) for i in second)
    total = 0.0
    i = j = 0
    while i < len(a) and j < len(b):
        total += max(0.0, min(a[i][1], b[j][1]) - max(a[i][0], b[j][0]))
        if a[i][1] < b[j][1]:
            i += 1
        else:
            j += 1
    return total / 1000.0


def batch_seq(event):
    if event.tile_id == ID_NONE or event.task_id == ID_NONE:
        return None
    return (event.tile_id << 32) | event.task_id


def event_args(event, op_meta, op_batch, calibration_error):
    batch = op_batch.get(event.op_id)
    if event.event_type in {1, 2, 35, 36, 37, 38}:
        batch = batch_seq(event)
    args = {"source": event.source, "lane": event.lane, "resource": resource_name(event.resource_id),
            "event": event.name, "op_id": event.op_id, "tile_id": event.tile_id,
            "task_id": event.task_id, "raw_timestamp": event.timestamp,
            "calib_error_us": round(calibration_error, 6)}
    if batch is not None:
        args["batch_seq"] = batch
    if event.op_id in op_meta:
        args["op_index"] = op_meta[event.op_id]["op_index"]
        args["opcode"] = op_meta[event.op_id]["opcode"]
    return args


def write_events(path, events, origin, op_meta, op_batch, calibration_error):
    fields = ["sequence", "source", "lane", "track", "resource", "event", "op_id", "op_index", "opcode",
              "tile_id", "task_id", "batch_seq", "raw_timestamp", "cpu_ns", "ts_us", "calib_error_us"]
    with path.open("w", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=fields)
        writer.writeheader()
        for event in events:
            args = event_args(event, op_meta, op_batch, calibration_error)
            writer.writerow({"sequence": event.sequence, "source": event.source, "lane": event.lane,
                             "track": lane_name(event), "resource": resource_name(event.resource_id),
                             "event": event.name, "op_id": event.op_id,
                             "op_index": args.get("op_index", ""), "opcode": args.get("opcode", ""),
                             "tile_id": event.tile_id, "task_id": event.task_id,
                             "batch_seq": args.get("batch_seq", ""), "raw_timestamp": event.timestamp,
                             "cpu_ns": f"{event.cpu_ns:.0f}", "ts_us": f"{(event.cpu_ns - origin) / 1000.0:.3f}",
                             "calib_error_us": f"{calibration_error:.6f}"})


def write_resource_summary(path, events, intervals, lanes, calibration_error):
    by_resource = {}
    for event in events:
        by_resource.setdefault(resource_name(event.resource_id), []).append(event)
    groups = {}
    for interval in intervals:
        key = resource_name(interval.resource_id), interval.kind
        groups.setdefault(key, []).append(interval)
    hvx = [i for i in intervals if i.kind == "HVX_EXEC"]
    hmx = [i for i in intervals if i.kind == "HMX_EXEC"]
    if hvx:
        groups["HVX_ALL", "HVX_EXEC"] = hvx
    fields = ["resource", "span_kind", "event_count", "interval_count", "span_sum_native", "native_unit",
              "span_sum_us", "span_union_us", "wait_sum_us", "wait_union_us", "submit_count",
              "done_observation_count", "nowait_retire_count", "dropped", "calib_error_us", "overlap_us"]
    dropped = sum(lane["dropped"] for lane in lanes)
    with path.open("w", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=fields)
        writer.writeheader()
        for (resource, kind), values in sorted(groups.items()):
            is_wait = kind.endswith("_WAIT")
            related = by_resource.get(resource, [])
            if resource == "HVX_ALL":
                related = [event for name, items in by_resource.items() if name.startswith("HVX[") for event in items]
            writer.writerow({"resource": resource, "span_kind": kind, "event_count": len(related),
                             "interval_count": len(values),
                             "span_sum_native": "" if is_wait else sum(i.native_duration for i in values),
                             "native_unit": values[0].native_unit,
                             "span_sum_us": "" if is_wait else f"{sum(i.duration_us for i in values):.3f}",
                             "span_union_us": "" if is_wait else f"{union_us(values):.3f}",
                             "wait_sum_us": f"{sum(i.duration_us for i in values):.3f}" if is_wait else "",
                             "wait_union_us": f"{union_us(values):.3f}" if is_wait else "",
                             "submit_count": sum(e.event_type in {8, 13, 18} for e in related),
                             "done_observation_count": sum(e.event_type == 22 for e in related),
                             "nowait_retire_count": sum(e.event_type == 23 for e in related),
                             "dropped": dropped, "calib_error_us": f"{calibration_error:.6f}", "overlap_us": ""})
        writer.writerow({"resource": "HMX_HVX", "span_kind": "EXEC_OVERLAP", "event_count": 0,
                         "interval_count": 0, "span_sum_native": "", "native_unit": "qtimer_ticks",
                         "span_sum_us": "", "span_union_us": "", "wait_sum_us": "", "wait_union_us": "",
                         "submit_count": 0, "done_observation_count": 0, "nowait_retire_count": 0,
                         "dropped": dropped, "calib_error_us": f"{calibration_error:.6f}",
                         "overlap_us": f"{overlap_us(hmx, hvx):.3f}"})


def dma_observation_intervals(events):
    submits = {e.task_id: e for e in events if e.event_type == 18}
    observed = {e.task_id: e for e in events if e.event_type == 22}
    return [Interval("DMA_SUBMIT_TO_DONE_OBSERVED", submits[task_id], observed[task_id])
            for task_id in submits.keys() & observed.keys()]


def write_op_summaries(metadata_path, summary_path, events, intervals, op_meta, op_batch):
    op_begin = {e.op_id: e for e in events if e.event_type == 4}
    op_end = {e.op_id: e for e in events if e.event_type == 5}
    submits = {e.task_id: e for e in events if e.event_type in {8, 18}}
    observed = {e.task_id: e for e in events if e.event_type == 22}
    with metadata_path.open("w", newline="") as file:
        fields = ["op_id", "batch_seq", "op_index", "opcode", "op_begin_qtimer", "op_end_qtimer", "op_duration_us"]
        writer = csv.DictWriter(file, fieldnames=fields)
        writer.writeheader()
        for op_id in sorted(op_meta):
            meta = op_meta[op_id]
            begin = op_begin.get(op_id)
            end = op_end.get(op_id)
            writer.writerow({"op_id": op_id, "batch_seq": op_batch.get(op_id, ""), "op_index": meta["op_index"],
                             "opcode": meta["opcode"], "op_begin_qtimer": begin.timestamp if begin else "",
                             "op_end_qtimer": end.timestamp if end else "",
                             "op_duration_us": f"{(end.cpu_ns - begin.cpu_ns) / 1000.0:.3f}" if begin and end else ""})
    fields = ["op_id", "batch_seq", "op_index", "opcode", "op_duration_us", "dsp_exec_duration_us",
              "hvx_task_count", "hvx_worker_span_sum_us", "hvx_worker_span_union_us", "hmx_tile_count",
              "hmx_exec_sum_us", "hmx_exec_union_us", "hmx_queue_delay_sum_us", "hmx_wait_sum_us",
              "hvx_hmx_overlap_us", "dma_submit_count", "dma_wait_sum_us", "dma_done_observation_count",
              "dma_submit_to_observed_sum_us"]
    with summary_path.open("w", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=fields)
        writer.writeheader()
        for op_id in sorted(op_meta):
            meta = op_meta[op_id]
            own = [i for i in intervals if i.begin.op_id == op_id]
            hvx = [i for i in own if i.kind == "HVX_EXEC"]
            hmx = [i for i in own if i.kind == "HMX_EXEC"]
            op = next((i for i in own if i.kind == "OP"), None)
            dsp = next((i for i in own if i.kind == "DSP_EXEC"), None)
            dma_events = [e for e in events if e.op_id == op_id and e.resource_id >= 48 and e.resource_id < 58]
            upper = [(observed[e.task_id].cpu_ns - e.cpu_ns) / 1000.0 for e in dma_events
                     if e.event_type == 18 and e.task_id in observed]
            writer.writerow({"op_id": op_id, "batch_seq": op_batch.get(op_id, ""), "op_index": meta["op_index"],
                             "opcode": meta["opcode"],
                             "op_duration_us": f"{op.duration_us:.3f}" if op else "",
                             "dsp_exec_duration_us": f"{dsp.duration_us:.3f}" if dsp else "",
                             "hvx_task_count": len({i.begin.task_id for i in hvx}),
                             "hvx_worker_span_sum_us": f"{sum(i.duration_us for i in hvx):.3f}",
                             "hvx_worker_span_union_us": f"{union_us(hvx):.3f}",
                             "hmx_tile_count": len(hmx), "hmx_exec_sum_us": f"{sum(i.duration_us for i in hmx):.3f}",
                             "hmx_exec_union_us": f"{union_us(hmx):.3f}",
                             "hmx_queue_delay_sum_us": f"{sum((i.begin.cpu_ns - submits[i.begin.task_id].cpu_ns) / 1000.0 for i in hmx if i.begin.task_id in submits):.3f}",
                             "hmx_wait_sum_us": f"{sum(i.duration_us for i in own if i.kind == 'HMX_WAIT'):.3f}",
                             "hvx_hmx_overlap_us": f"{overlap_us(hmx, hvx):.3f}",
                             "dma_submit_count": sum(e.event_type == 18 for e in dma_events),
                             "dma_wait_sum_us": f"{sum(i.duration_us for i in own if i.kind == 'DMA_WAIT'):.3f}",
                             "dma_done_observation_count": sum(e.event_type == 22 for e in dma_events),
                             "dma_submit_to_observed_sum_us": f"{sum(upper):.3f}"})


class TraceWriter:
    def __init__(self, path, origin, stats):
        self.file = path.open("w")
        self.origin = origin
        self.stats = stats
        self.first = True
        self.file.write('{"displayTimeUnit":"ns","traceEvents":[')

    def add(self, event):
        if not self.first:
            self.file.write(",")
        self.first = False
        self.file.write(json.dumps(event, separators=(",", ":")))

    def ts(self, event):
        return round((event.cpu_ns - self.origin) / 1000.0, 3)

    def close(self, config):
        self.file.write('],"otherData":')
        self.file.write(json.dumps({**{k: f"{v:.9g}" if isinstance(v, float) else v for k, v in self.stats.items()},
                                    "config": config}, separators=(",", ":")))
        self.file.write("}")
        self.file.close()


def write_trace(path, events, intervals, origin, stats, op_meta, op_batch, config):
    writer = TraceWriter(path, origin, stats)
    tracks = sorted({lane_name(e) for e in events}, key=track_id)
    for track in tracks:
        writer.add({"ph": "M", "pid": 1, "tid": track_id(track), "name": "thread_name", "args": {"name": track}})
    error_us = stats["calib_error_us"]
    for interval in sorted(intervals, key=lambda i: (i.begin.cpu_ns, i.kind)):
        event = interval.begin
        writer.add({"ph": "X", "pid": 1, "tid": track_id(lane_name(event)), "ts": writer.ts(event),
                    "dur": round(interval.duration_us, 3), "name": interval.kind,
                    "cat": resource_name(event.resource_id),
                    "args": event_args(event, op_meta, op_batch, error_us)})
    for event in events:
        if event.event_type not in INSTANTS:
            continue
        writer.add({"ph": "i", "s": "t", "pid": 1, "tid": track_id(lane_name(event)), "ts": writer.ts(event),
                    "name": event.name, "cat": resource_name(event.resource_id),
                    "args": event_args(event, op_meta, op_batch, error_us)})
    add_flows(writer, events, intervals)
    writer.close(config)


def add_flows(writer, events, intervals):
    submits = [e for e in events if e.event_type in {8, 13, 18}]
    for event in submits:
        writer.add({"ph": "s", "pid": 1, "tid": track_id(lane_name(event)), "ts": writer.ts(event),
                    "name": event.name, "cat": "flow", "id": str(event.task_id), "args": {"task_id": event.task_id}})
    for interval in intervals:
        if interval.kind not in {"HMX_EXEC", "HVX_EXEC"}:
            continue
        event = interval.begin
        writer.add({"ph": "t", "pid": 1, "tid": track_id(lane_name(event)), "ts": writer.ts(event),
                    "name": interval.kind, "cat": "flow", "id": str(event.task_id),
                    "args": {"task_id": event.task_id, "tile_id": event.tile_id}})
    starts = {e.task_id: e for e in submits}
    finishes = {}
    for interval in intervals:
        if interval.kind in {"HMX_WAIT", "HVX_WAIT"}:
            finishes[interval.end.task_id] = interval.end
    for event in events:
        if event.event_type in {22, 23}:
            finishes[event.task_id] = event
    for interval in intervals:
        if interval.kind in {"HMX_EXEC", "HVX_EXEC"} and interval.end.task_id not in finishes:
            current = finishes.get(interval.end.task_id)
            if current is None or interval.end.cpu_ns > current.cpu_ns:
                finishes[interval.end.task_id] = interval.end
    for task_id, event in finishes.items():
        if task_id not in starts:
            raise RuntimeError(f"flow finish without submit: task={task_id}")
        writer.add({"ph": "f", "pid": 1, "tid": track_id(lane_name(event)), "ts": writer.ts(event),
                    "name": EVENT_NAMES[event.event_type], "cat": "flow", "id": str(task_id),
                    "args": {"task_id": task_id}})


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: analyze.py RUN_DIR")
    run_dir = pathlib.Path(sys.argv[1])
    dsp_events, dsp_lanes = read_event_file(run_dir / "dsp-events.bin", "dsp")
    cpu_events, cpu_lanes = read_event_file(run_dir / "cpu-events.bin", "cpu")
    events = dsp_events + cpu_events
    lanes = dsp_lanes + cpu_lanes
    with (run_dir / "export.meta").open() as file:
        export = dict(line.strip().split("=", 1) for line in file if "=" in line)
    if int(export["dropped"]) != 0 or int(export["id_overflow"]) != 0:
        raise RuntimeError("Trace contains dropped events or ID overflow")
    if len(events) != int(export["events"]):
        raise RuntimeError(f"event count mismatch: files={len(events)} meta={export['events']}")
    for sequence, event in enumerate(events):
        event.sequence = sequence
    samples = read_calibration(run_dir / "calibration.csv")
    map_qtimer, stats = fit_clock(samples)
    for event in events:
        event.cpu_ns = float(event.timestamp) if event.source == "cpu" else map_qtimer(event.timestamp)
    ordered, intervals = pair_events(events)
    intervals.extend(dma_observation_intervals(events))

    op_meta = {}
    op_batch = {}
    for event in events:
        if event.event_type == 3:
            if event.op_id in op_meta:
                raise RuntimeError(f"duplicate OP_META: {event.op_id}")
            op_meta[event.op_id] = {"op_index": event.tile_id, "opcode": event.task_id}
        elif event.event_type == 4:
            if event.op_id in op_batch:
                raise RuntimeError(f"duplicate OP_BEGIN: {event.op_id}")
            op_batch[event.op_id] = batch_seq(event)
    if set(op_meta) != set(op_batch):
        raise RuntimeError("OP_META and OP_BEGIN sets differ")
    origin = min(event.cpu_ns for event in events)

    with (run_dir / "calibration-fit.csv").open("w", newline="") as file:
        fields = ["stage", "cpu_before", "dsp_qtimer", "cpu_after", "rtt_ns", "selected", "mapped_cpu_ns", "residual_ns"]
        writer = csv.DictWriter(file, fieldnames=fields)
        writer.writeheader()
        for sample in samples:
            writer.writerow({"stage": sample["stage"], "cpu_before": sample["before"], "dsp_qtimer": sample["qtimer"],
                             "cpu_after": sample["after"], "rtt_ns": sample["rtt"], "selected": int(sample["selected"]),
                             "mapped_cpu_ns": f"{sample['mapped']:.3f}", "residual_ns": f"{sample['residual_ns']:.3f}"})
    config = {}
    if (run_dir / "config.txt").exists():
        with (run_dir / "config.txt").open() as file:
            config = dict(line.strip().split("=", 1) for line in file if "=" in line)
    write_events(run_dir / "events.csv", ordered, origin, op_meta, op_batch, stats["calib_error_us"])
    write_resource_summary(run_dir / "resource-summary.csv", events, intervals, lanes, stats["calib_error_us"])
    write_op_summaries(run_dir / "op-metadata.csv", run_dir / "op-summary.csv", events, intervals, op_meta, op_batch)
    write_trace(run_dir / "trace.json", events, intervals, origin, stats, op_meta, op_batch, config)
    with (run_dir / "analysis.meta").open("w") as file:
        file.write("status=ok\n")
        file.write(f"events={len(events)}\nops={len(op_meta)}\n")
        file.write(f"batches={sum(e.event_type == 1 for e in events)}\nintervals={len(intervals)}\n")
        for key, value in stats.items():
            file.write(f"{key}={value}\n")
    print(f"EXP3_ANALYSIS status=0 events={len(events)} ops={len(op_meta)} "
          f"calib_error_us={stats['calib_error_us']:.3f} trace={run_dir / 'trace.json'}")


if __name__ == "__main__":
    main()
