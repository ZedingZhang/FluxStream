"""Summarize the W06 pixel join and W10 inference traces without rerunning either."""
from collections import Counter
import csv
from math import ceil
from statistics import median, mean

MODES = ("off", "observe", "apply")
SEGMENTS = ("source_to_capture", "capture_to_submit", "encode", "transport", "decode",
            "convert", "ready_to_present", "present_call")


def drained(report, version):
    """The first W14 traces (v2) predate the pre-close selection counter."""
    if version >= 3 and "ai_selected_at_close" not in report:
        return False
    return (report.get("drained") is True and type(report.get("ai_pending_at_close")) is bool
            and type(report.get("ai_selected_at_close", False)) is bool
            and all(report.get(key) is False for key in
                    ("ai_pending", "ai_selected", "input_authorized", "input_dragging"))
            and all(type(report.get(key)) is int and report[key] == 0 for key in
                    ("leased", "input_keys", "input_pending")))


def iter_records(path):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        for row in csv.DictReader(stream):
            yield {k: v if k in ("phase", "reason", "event") else int(v) for k, v in row.items()}


def records(path):
    return list(iter_records(path))


def percentile(values, rank=95):
    return sorted(values)[ceil(len(values)*rank/100)-1] if values else None


def inference(rows, encoded, mode, start, end, *, allow_loading=False):
    """Reconstruct the one in-flight ticket, including the job crossing warmup."""
    zero = dict(starts=0, completed=0, accepted=0, applied=0, observed=0, adoption=0.,
                total_ms=None, gpu_ms=None, age_ms=None, max_age_ms=None, blocks=None,
                map_ms=None, unmap_ms=None, reasons={})
    if mode == "off":
        if any(True for _ in rows):
            raise ValueError("Found inference in the disabled control")
        return zero
    reason = "observed" if mode == "observe" else "applied"
    pending = ready = None
    next_launch = 0
    counts = Counter()
    times = {k: [] for k in ("total", "gpu", "map", "unmap")}
    ages, blocks = [], []
    starts = accepted = 0
    for row, frame in zip(rows, encoded, strict=True):
        now = row["decision_us"]
        if (row["frame"] != frame["frame"] or row["capture_us"] != frame["capture_us"]
                or not frame["capture_us"] <= now <= frame["submit_us"]
                or not 0 <= row["blocks"] <= 1200 or row["revision"]
                or (row["width"], row["height"]) != (1920, 1080)):
            raise ValueError("Mismatched AI decision and encoded frame")
        if row["accepted"]:
            if not row["completed"] or row["reason"] != reason:
                raise ValueError("Accepted an unfinished or unused job")
            ready = pending
        if row["completed"]:
            if pending is None or row["total_us"] <= 0 or row["slot"] not in (0, 1):
                raise ValueError("Missing GPU ticket")
            pending = None
        if row["reason"] == reason:
            if (not ready or ready["frame"] != row["source"] or row["source"] >= row["frame"]
                    or row["layout"] != ready["layout"] or not row["signature"]
                    or row["age_us"] != now-ready["capture_us"] or not 0 <= row["age_us"] <= 150000):
                raise ValueError("Unmatched, expired or misaligned ROI")
        else:
            ready = None
            if row["source"] or row["reason"] in ("applied", "observed"):
                raise ValueError("Unexpected ROI use")
        if row["blocks"] and row["reason"] != "applied":
            raise ValueError("QP changed without an applicable ROI")
        if row["start"]:
            if pending or now < next_launch or not row["signature"]:
                raise ValueError("Invalid inference cadence or queue depth")
            pending = row
            next_launch = now + (200000 if mode == "slow" else 100000)
        if row["pending"] != int(pending is not None):
            raise ValueError("Invalid pending state")
        if start <= now < end:
            if row["phase"] != "live" and not (allow_loading and row["phase"] == "startup"
                                               and row["reason"] == "loading"):
                raise ValueError("TensorRT did not run in the measured interval")
            counts[row["reason"]] += 1
            starts += row["start"]
            if row["completed"]:
                accepted += row["accepted"]
                for name, values in times.items():
                    values.append(row[name+"_us"])
            if row["reason"] == reason:
                ages.append(row["age_us"]/1000)
                blocks.append(row["blocks"])
    if not times["total"]:
        raise ValueError("TensorRT did not run in the measured interval")
    if any(counts[x] for x in ("plugin", "runtime", "load", "missing", "qp_unsupported", "disabled")):
        raise ValueError("Unexpected AI fallback")
    stats = {k+"_ms": percentile(values)/1000 for k, values in times.items()}
    return dict(starts=starts, completed=len(times["total"]), accepted=accepted,
                applied=counts["applied"], observed=counts["observed"],
                adoption=counts["applied"]/counts.total(), age_ms=percentile(ages), max_age_ms=max(ages, default=None),
                blocks=mean(blocks) if counts["applied"] else None, **stats, reasons=dict(counts))


def transport(sender, receiver, start, end):
    """Include only whole report intervals. RTP retransmissions are a subset of payload."""
    tx, rx = ([r for r in stream if start <= r["time_us"] < end] for stream in (sender, receiver))
    if min(len(tx), len(rx)) < 2:
        raise ValueError("Missing RTC statistics")

    def delta(rows, key):
        value = rows[-1][key]-rows[0][key]
        if value < 0 and key != "packets_lost":
            raise ValueError(f"Counter {key} regressed")
        return value

    duration = delta(tx, "time_us")/1e6
    if duration <= 0:
        raise ValueError("Invalid stats interval")
    return dict(rtp_seconds=duration, payload_bps=8*delta(tx, "bytes")/duration,
                header_bps=8*delta(tx, "header_bytes")/duration,
                retransmit_bytes=delta(tx, "retransmitted_bytes"), retransmits=delta(tx, "retransmitted_packets"),
                rtt_ms=percentile([r["rtt_us"] for r in rx])/1000, lost=delta(rx, "packets_lost"),
                nacks=delta(rx, "nack_count"), plis=delta(rx, "pli_count"))


def validate_targets(encoded) -> None:
    """NVENC starts at 8 Mbps. Its target changes only with the effective cap."""
    if not encoded:
        raise ValueError("Missing NVENC frames")
    previous = 8_000_000
    for row in encoded:
        target = row["target_bps"]
        if (not 0 < target == min(row["allocation_bps"], row["budget_bps"])
                or row["reconfigured"] != int(target != previous)):
            raise ValueError("Invalid NVENC target or reconfiguration")
        previous = target


def budget_steps(commands, encoded, shown, tx, rx, end):
    """Observe 7 full seconds before/after each key. Budget changes are not link impairments."""
    changes = commands[1:]
    if ([(c["event"], c["budget_bps"]) for c in changes] != [("budget", 2000000), ("budget", 4000000)]
            or changes[0]["time_us"] < end or changes[1]["time_us"]-changes[0]["time_us"] < 7000000):
        raise ValueError("Missing 8 to 2 to 4 Mbps sequence")
    validate_targets(encoded)
    steady = []
    for i, cmd in enumerate([dict(time_us=end-7000000, budget_bps=8000000), *changes]):
        start, target = cmd["time_us"], cmd["budget_bps"]
        stop = start + 7000000
        frames = [r for r in encoded if start <= r["output_us"] < stop]
        visible = [r for r in shown if start <= r["present_us"] < stop]
        # An increased cap is not effective while the allocator is still
        # handing NVENC the old 2 Mbps (or less).
        active = [r for r in frames if r["budget_bps"] == target and r["submit_us"] >= start
                  and (i != 2 or r["target_bps"] > 2000000)]
        if not active or (i and not any(r["reconfigured"] for r in active)):
            raise ValueError("Missing NVENC reconfiguration")
        relevant = {r["frame"] for r in active}
        first = next((r for r in frames if r["frame"] in relevant), None)
        display = next((r for r in visible if r["content"] in relevant), None)
        if not first or not display or frames[-1]["budget_bps"] != target:
            raise ValueError("New encoder budget did not reach Viewer")
        bits = [0]*7
        for row in frames:
            bits[(row["output_us"]-start)//1000000] += 8*row["bytes"]
        # First two consecutive full seconds within 10% of the budget.
        stable = next((s+2 for s in range(6) if all(10*abs(b-target) <= target for b in bits[s:s+2])), None)
        tail = [r["target_bps"] for r in frames if r["output_us"] >= start+1000000]
        if not tail:
            raise ValueError("No steady-state encoder samples")
        steady.append((mean(tail), mean(bits[1:])))
        times = [start, *(r["present_us"] for r in visible), stop]
        gaps = [b-a for a, b in zip(times, times[1:])]
        yield dict(target=target, actual_bps=mean(bits), rates=bits, peak_bps=max(bits),
                   first_encoder_bps=first["target_bps"], tail_encoder_bps=steady[-1][0],
                   output_ms=(first["output_us"]-start)/1000 if i else None,
                   visible_ms=(display["present_us"]-start)/1000 if i else None,
                   stable_s=stable, fps=len(visible)/7, max_gap_ms=max(gaps)/1000,
                   freeze_ms=sum(max(0, gap-100000) for gap in gaps)/1000,
                   **transport(tx, rx, start, stop))
    if any(not (before > low < after) for before, low, after in zip(*steady)):
        raise ValueError("NVENC target and measured bytes must both drop and recover")


def load_samples(path):
    with path.open(encoding="utf-8-sig") as stream:
        samples = [list(map(int, row)) for row in csv.reader(stream) if row]
    if len(samples) < 100 or any(len(row) != 5 for row in samples):
        raise ValueError("Missing GPU measurements")
    memory, temp, busy, enc, dec = zip(*samples, strict=True)
    return dict(gpu_samples=len(memory), vram_mib=max(memory), peak_c=max(temp),
                gpu_pct=mean(busy), encoder_pct=mean(enc), decoder_pct=mean(dec))


def trial(folder, fps, mode, repeat):
    from . import data

    def read(name):
        return records(folder / (name+".csv"))

    run, m = (data.read(folder / name) for name in ("run.json", "metrics.json"))
    start, end = run["start_us"], run["end_us"]
    order = (MODES.index(mode)-repeat+1) % 3 + 1 if mode in MODES else 4
    if ((run["fps"], run["ai"], run["repeat"], run["order"]) != (fps, mode, repeat, order)
            or start-run["warm_us"] < 30000000 or end-start != 120000000
            or m["target_fps"] != fps or m["seconds"] != 120 or m["cpu_frame_readbacks"]
            or data.read(folder / "nvenc.json")["qp_map"] != (mode in ("apply", "slow"))):
        raise ValueError(f"Invalid trial {folder.name}")
    tx, rx = read("host-stats"), read("stats")
    encoded = read("encoded")
    shown = [r for r in read("timeline") if not r["duplicate"]]
    commands = read("host-commands")
    budget = 2000000 if fps == 30 else 8000000
    switched = fps == 60 and mode == "apply"
    if (commands[0]["event"] != "start" or commands[0]["budget_bps"] != 8000000
            or len(commands) != (3 if switched else 2 if fps == 30 else 1)
            or (fps == 30 and (commands[1]["event"] != "budget" or commands[1]["budget_bps"] != budget))):
        raise ValueError("Unexpected commands during the benchmark")
    sent = [r for r in encoded if start <= r["output_us"] < end]
    visible = [r for r in shown if start <= r["present_us"] < end]
    if (len(visible) != m["distinct"] or len(sent) != m["encoded"] or not visible
            or any(r["budget_bps"] != budget for r in sent)
            or abs(sum(r["bytes"] for r in sent)*8/120 - m["effective_bps"]) > .51):
        raise ValueError("Invalid frame join or bandwidth window")
    steps = list(budget_steps(commands, encoded, shown, tx, rx, end)) if switched else []
    ai = inference(read("ai") if (folder/"ai.csv").is_file() else [], encoded, mode, start, end)
    info = {k: m[k] for k in ("fps", "encoded", "distinct", "duplicates", "effective_bps", "peak_second_bps",
                              "missing_fraction", "max_gap_ms", "frozen_fraction", "jitter_ms")}
    for name, key in (("source", "source_to_present"), ("capture", "capture_to_present"), ("age", "frame_age")):
        info.update({f"{name}_{k}": v for k, v in m[key+"_ms"].items()})
    info.update({k+"_p95": m[k+"_ms"]["p95"] for k in SEGMENTS})
    for role in ("host", "viewer"):
        info[role+"_cpu"] = 100*run[role]["cpu_seconds"]/120/run["processors"]
        info[role+"_mib"] = run[role]["working_set"]/2**20
    row = dict(rate=fps, mode=mode, repeat=repeat, order=order, budget=budget, **info,
               **transport(tx, rx, start, end), **load_samples(folder/"gpu.csv"),
               **{"ai_"+k: v for k, v in ai.items()})
    return row, [dict(repeat=repeat, **s) for s in steps]


def summarize(trials):
    """Pair by fps and repeat before taking the median of p95 differences."""
    def select(fps, mode):
        rows = sorted([r for r in trials if (r["rate"], r["mode"]) == (fps, mode)], key=lambda r: r["repeat"])
        if [r["repeat"] for r in rows] != [1, 2, 3]:
            raise ValueError(f"Incomplete triplet for {fps} {mode}")
        return rows

    for fps in (30, 60):
        controls = select(fps, "off")
        for mode in (*MODES, "slow"):
            if mode == "slow" and not any(r["rate"] == fps and r["mode"] == mode for r in trials):
                continue
            rows = select(fps, mode)
            for r, control in zip(rows, controls, strict=True):
                a, b = r["effective_bps"], control["effective_bps"]
                r["rate_gap"] = abs(a-b)/min(a, b)
                for name in ("source", "capture"):
                    key = name+"_p95"
                    r[name+"_delta"] = round(r[key]-control[key], 6)
            values = {k: median(r[k] for r in rows) for k in rows[0]
                      if k not in ("rate", "order", "repeat") and all(type(r[k]) in (int, float) for r in rows)}
            yield dict(rate=fps, mode=mode, matched=all(r["rate_gap"] <= .03 for r in rows), **values)


def trace(root, row):
    """One-second buckets retain outages. Do not substitute zero for absent latency."""
    from . import data

    folder = root/"live"/f"{row['rate']}-{row['mode']}-{row['repeat']}"
    start = data.read(folder/"run.json")["start_us"]
    delays = [[] for _ in range(120)]
    bits = [0]*120
    for frame in records(folder/"timeline.csv"):
        sec = (frame["present_us"]-start)//1000000
        if 0 <= sec < 120 and not frame["duplicate"]:
            delays[sec].append(frame["capture_to_present_us"]/1000)
    for frame in records(folder/"encoded.csv"):
        sec = (frame["output_us"]-start)//1000000
        if 0 <= sec < 120:
            bits[sec] += frame["bytes"]*8
    if sum(map(len, delays)) != row["distinct"] or max(bits) != row["peak_second_bps"]:
        raise ValueError("Per-second trace disagrees with trial")
    for sec, values in enumerate(delays):
        yield dict(rate=row["rate"], mode=row["mode"], repeat=row["repeat"], second=sec,
                   fps=len(values), actual_bps=bits[sec], capture_p50=percentile(values, 50),
                   capture_p95=percentile(values))


def incomplete_runs(folder):
    """Keep startup failures visible even when a retry completes the triplet."""
    from . import data

    for path in sorted(folder.glob("*-failed-*")):
        entry = dict(trial=path.name.split("-failed-")[0])
        for role in ("host", "viewer"):
            report = path/f"{role}.json"
            if report.exists():
                status = data.read(report)
                entry[role] = {k: status.get(k) for k in ("reason", "frames", "presented")}
        yield entry


def check_follow_up(trials):
    for row in trials:
        if (row["mode"] == "apply" and max(row["capture_delta"], row["source_delta"]) > 3
                and not any(s["rate"] == row["rate"] and s["mode"] == "slow" for s in trials)):
            raise ValueError("Missing 5 Hz follow-up")


def measure(root):
    trials, changes = [], []
    for fps in (30, 60):
        for mode in (*MODES, "slow"):
            if mode == "slow" and not (root/"live"/f"{fps}-{mode}-1").exists():
                continue
            for repeat in range(1, 4):
                row, steps = trial(root/"live"/f"{fps}-{mode}-{repeat}", fps, mode, repeat)
                trials.append(row)
                changes.extend(steps)
    summary = list(summarize(trials))
    check_follow_up(trials)
    baseline = [r for r in trials if r["rate"] == 60 and r["mode"] == "off"]
    return dict(summary=summary, trials=trials, steps=changes, incomplete=list(incomplete_runs(root/"live")),
                video_passed=all(r["fps"] >= 57 and r["capture_p50"] <= 35 and r["capture_p95"] <= 50
                                 for r in baseline))
