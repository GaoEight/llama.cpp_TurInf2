#!/usr/bin/env python3
import csv
import glob
import os
import statistics
import sys


def kv(line):
    d = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            d[k] = v
    return d


def find_files(results_dir):
    files = sorted(glob.glob(os.path.join(results_dir, "*-dsp.log")))
    if not files:
        files = sorted(glob.glob(os.path.join(results_dir, "*.log")))
    return files


def median_of(vals):
    if not vals:
        return ("", "", "")
    med = statistics.median(vals)
    return (f"{min(vals)}", f"{med:.1f}", f"{max(vals)}")


def main():
    results_dir = sys.argv[1] if len(sys.argv) > 1 else "."
    files = find_files(results_dir)
    if not files:
        print(f"No log files under {results_dir}", file=sys.stderr)
        sys.exit(1)

    summary_rows = []
    for f in files:
        base = os.path.basename(f)
        if base.endswith("-dsp.log"):
            stem = base[: -len("-dsp.log")]
        elif base.endswith(".log"):
            stem = base[: -len(".log")]
        else:
            stem = base

        sweeps = []
        lats = []
        sweep_end = None
        lat_end = None
        poll_cost = None
        exp_end = False

        with open(f, "r") as fh:
            for line in fh:
                if "EXP4_SWEEP pass=" in line:
                    sweeps.append(kv(line))
                elif "EXP4_LAT dir=" in line:
                    lats.append(kv(line))
                elif "EXP4_SWEEP_END" in line:
                    sweep_end = kv(line)
                elif "EXP4_LAT_POLL_COST" in line:
                    poll_cost = kv(line)
                elif "EXP4_LAT_END" in line:
                    lat_end = kv(line)
                elif "EXP4_HMX_EXP_END" in line:
                    exp_end = True

        if not sweeps and not lats:
            print(f"No EXP4 data in {f}, skipping", file=sys.stderr)
            continue

        if sweeps:
            sweep_csv = os.path.join(results_dir, stem + "-sweep.csv")
            with open(sweep_csv, "w", newline="") as out:
                w = csv.writer(out)
                w.writerow(["pass", "vote_mhz", "actual_hz", "actual_mhz", "set_err", "read_err"])
                for d in sweeps:
                    actual_hz = int(d.get("actual_hz", 0))
                    w.writerow([
                        d.get("pass", ""),
                        d.get("vote_mhz", ""),
                        actual_hz,
                        f"{actual_hz / 1e6:.4f}",
                        d.get("set_err", ""),
                        d.get("read_err", ""),
                    ])

        if lats:
            lat_csv = os.path.join(results_dir, stem + "-latency.csv")
            with open(lat_csv, "w", newline="") as out:
                w = csv.writer(out)
                w.writerow([
                    "dir", "rep", "from_mhz", "to_mhz", "from_hz", "to_hz",
                    "vote_us", "settle_us", "total_us", "poll_cost_us",
                    "set_err", "read_err", "timeout",
                ])
                for d in lats:
                    w.writerow([
                        d.get("dir", ""), d.get("rep", ""),
                        d.get("from_mhz", ""), d.get("to_mhz", ""),
                        d.get("from_hz", ""), d.get("to_hz", ""),
                        d.get("vote_us", ""), d.get("settle_us", ""),
                        d.get("total_us", ""), d.get("poll_cost_us", ""),
                        d.get("set_err", ""), d.get("read_err", ""),
                        d.get("timeout", ""),
                    ])

        up_total = [int(d["total_us"]) for d in lats if d.get("dir") == "up" and d.get("timeout") == "0"]
        down_total = [int(d["total_us"]) for d in lats if d.get("dir") == "down" and d.get("timeout") == "0"]
        up_min, up_med, up_max = median_of(up_total)
        down_min, down_med, down_max = median_of(down_total)

        summary_rows.append({
            "file": stem,
            "values": sweep_end.get("values", "") if sweep_end else "",
            "distinct_bins": sweep_end.get("distinct_bins", "") if sweep_end else "",
            "monotonic": sweep_end.get("monotonic", "") if sweep_end else "",
            "hysteresis": sweep_end.get("hysteresis", "") if sweep_end else "",
            "poll_cost_us": poll_cost.get("poll_cost_us", "") if poll_cost else "",
            "reps_up": lat_end.get("reps_up", "") if lat_end else "",
            "reps_down": lat_end.get("reps_down", "") if lat_end else "",
            "timeout_up": lat_end.get("timeout_up", "") if lat_end else "",
            "timeout_down": lat_end.get("timeout_down", "") if lat_end else "",
            "up_total_min_us": up_min, "up_total_med_us": up_med, "up_total_max_us": up_max,
            "down_total_min_us": down_min, "down_total_med_us": down_med, "down_total_max_us": down_max,
            "exp_end": "1" if exp_end else "0",
        })

    if not summary_rows:
        print("No EXP4 runs found", file=sys.stderr)
        sys.exit(1)

    summary_csv = os.path.join(results_dir, "summary.csv")
    cols = [
        "file", "values", "distinct_bins", "monotonic", "hysteresis", "poll_cost_us",
        "reps_up", "reps_down", "timeout_up", "timeout_down",
        "up_total_min_us", "up_total_med_us", "up_total_max_us",
        "down_total_min_us", "down_total_med_us", "down_total_max_us", "exp_end",
    ]
    with open(summary_csv, "w", newline="") as out:
        w = csv.DictWriter(out, fieldnames=cols)
        w.writeheader()
        for r in summary_rows:
            w.writerow(r)
    print(f"Wrote {summary_csv} with {len(summary_rows)} run(s)")


if __name__ == "__main__":
    main()
