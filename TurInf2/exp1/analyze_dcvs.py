#!/usr/bin/env python3
import csv
import re
import statistics
import sys
from collections import defaultdict
from pathlib import Path

NAME_RE = re.compile(r"dcvs-(?P<mode>.+)-(?P<timestamp>\d{8}-\d{6})-r(?P<run>\d+)\.csv$")
DECODE_RE = re.compile(r"decoded (?P<tokens>\d+) tokens in (?P<seconds>[0-9.]+) s, speed: (?P<speed>[0-9.]+) t/s")


def summarize(sample_path):
    match = NAME_RE.match(sample_path.name)
    if not match:
        raise ValueError(f"unexpected sample filename: {sample_path.name}")
    with sample_path.open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    if len(rows) < 2:
        raise ValueError(f"not enough samples: {sample_path}")

    core = [int(row["core_hz"]) for row in rows]
    hmx = [int(row["hmx_hz"]) for row in rows]
    qtimer = [int(row["qtimer"]) for row in rows]
    pcycles = [int(row["pcycles"]) for row in rows]
    if min(core + hmx) <= 0 or any(b <= a for a, b in zip(qtimer, qtimer[1:])):
        raise ValueError(f"invalid frequency or QTimer data: {sample_path}")
    if any(b < a for a, b in zip(pcycles, pcycles[1:])):
        raise ValueError(f"non-monotonic pcycles data: {sample_path}")

    denominator = sum(
        (qtimer[index] - qtimer[index - 1]) / 19200000 * core[index]
        for index in range(1, len(rows))
    )
    log_path = sample_path.with_suffix(".log")
    log = log_path.read_text()
    decode = DECODE_RE.search(log)
    if not decode or "EXP1_INFERENCE_END status=0" not in log:
        raise ValueError(f"incomplete inference log: {log_path}")

    return {
        "mode": match["mode"],
        "timestamp": match["timestamp"],
        "run": int(match["run"]),
        "samples": len(rows),
        "duration_us": qtimer[-1] * 1000000 // 19200000 - qtimer[0] * 1000000 // 19200000,
        "core_min_mhz": min(core) / 1000000,
        "core_max_mhz": max(core) / 1000000,
        "core_levels_mhz": ";".join(f"{value / 1000000:g}" for value in sorted(set(core))),
        "core_changes": sum(a != b for a, b in zip(core, core[1:])),
        "hmx_min_mhz": min(hmx) / 1000000,
        "hmx_max_mhz": max(hmx) / 1000000,
        "hmx_levels_mhz": ";".join(f"{value / 1000000:g}" for value in sorted(set(hmx))),
        "hmx_changes": sum(a != b for a, b in zip(hmx, hmx[1:])),
        "core_busy_ratio": (pcycles[-1] - pcycles[0]) / denominator,
        "decoded_tokens": int(decode["tokens"]),
        "decode_seconds": float(decode["seconds"]),
        "decode_tokens_per_second": float(decode["speed"]),
        "sample_file": sample_path.name,
        "log_file": log_path.name,
    }


def main():
    result_dir = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).parent / "results/dcvs-hmx")
    paths = sorted(path for path in result_dir.glob("dcvs-*.csv") if NAME_RE.match(path.name))
    if not paths:
        raise ValueError(f"no experiment CSV files in {result_dir}")
    summaries = [summarize(path) for path in paths]
    output = result_dir / "summary.csv"
    with output.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(summaries[0]))
        writer.writeheader()
        writer.writerows(summaries)

    grouped = defaultdict(list)
    for item in summaries:
        grouped[item["mode"]].append(item)
    aggregates = []
    for mode, items in sorted(grouped.items()):
        speeds = [item["decode_tokens_per_second"] for item in items]
        aggregates.append({
            "mode": mode,
            "runs": len(items),
            "decode_tokens_per_second_median": statistics.median(speeds),
            "decode_tokens_per_second_min": min(speeds),
            "decode_tokens_per_second_max": max(speeds),
            "core_busy_ratio_median": statistics.median(item["core_busy_ratio"] for item in items),
            "core_levels_mhz": ";".join(sorted({level for item in items for level in item["core_levels_mhz"].split(";")}, key=float)),
            "core_changes_median": statistics.median(item["core_changes"] for item in items),
            "hmx_levels_mhz": ";".join(sorted({level for item in items for level in item["hmx_levels_mhz"].split(";")}, key=float)),
            "hmx_changes_median": statistics.median(item["hmx_changes"] for item in items),
        })
    aggregate_output = result_dir / "aggregate.csv"
    with aggregate_output.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(aggregates[0]))
        writer.writeheader()
        writer.writerows(aggregates)

    for item in summaries:
        print(
            f"{item['mode']} r{item['run']}: "
            f"core={item['core_levels_mhz']} MHz ({item['core_changes']} changes), "
            f"HMX={item['hmx_levels_mhz']} MHz ({item['hmx_changes']} changes), "
            f"decode={item['decode_tokens_per_second']} t/s"
        )
    print(f"Summary: {output}")
    print(f"Aggregate: {aggregate_output}")


if __name__ == "__main__":
    main()
