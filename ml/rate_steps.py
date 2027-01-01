"""Audit a 60 Hz WGC 8→2→4 Mbps trial from the original Host and Viewer traces."""
from itertools import pairwise
from pathlib import Path
from statistics import mean

from . import live, soak

US = 1_000_000
BUDGETS = (8_000_000, 2_000_000, 4_000_000)


def _presentations(encoded, viewer, commands):
    outputs = {}
    previous = output = stage = 0
    for row in encoded:
        key = row["frame"]
        index = BUDGETS.index(row["budget_bps"])
        if (key <= previous or row["bytes"] <= 0 or row["output_us"] <= output
                or not 0 < row["capture_us"] <= row["submit_us"] <= row["output_us"]
                or not stage <= index <= stage+1
                or (index and row["submit_us"] < commands[index]["time_us"])):
            raise ValueError(f"Invalid encoded frame or premature budget at {key}")
        previous, output, stage = key, row["output_us"], index
        outputs[key] = output
    shown = {}
    previous = present = 0
    for row in viewer:
        key, now = row["pixel_frame"], row["present_us"]
        if (row["pixel_epoch"] or key < previous or now <= present or key not in outputs
                or not outputs[key] <= row["received_us"] <= now <= row["returned_us"]):
            raise ValueError(f"Unmatched or out-of-order presentation {key}")
        shown.setdefault(key, now)
        previous, present = key, now
    return shown


def _step(encoded, shown, start, budget):
    stop = start + 7*US
    frames = [r for r in encoded if start <= r["output_us"] < stop]
    seconds = [[] for _ in range(7)]
    for row in frames:
        seconds[(row["output_us"]-start)//US].append(row)

    def average(rows, key):
        return mean(r[key] for r in rows) if rows else None

    rates = [8*sum(r["bytes"] for r in rows) for rows in seconds]
    actual = mean(rates)
    in_band = [10*abs(rate-budget) <= budget for rate in rates]
    stable = next((i for i, (a, b) in enumerate(pairwise(in_band), 2) if a and b), None)
    deltas = [abs(a-b) for a, b in pairwise(rates)]
    visible = [0]*7
    for t in shown.values():
        if start <= t < stop:
            visible[(t-start)//US] += 1
    complete = all(seconds) and all(visible)
    # A single slow first second on recovery need not indicate oscillation.
    mean_in_band = 10*abs(actual-budget) <= budget
    transitions = sum(a != b for a, b in pairwise(in_band))
    # Warn separately if output or displayed cadence falls below the W12 57 fps reference.
    sparse = [i+1 for i, (rows, n) in enumerate(zip(seconds, visible)) if min(len(rows), n) < 57]
    oscillating = (complete and mean_in_band
                   and (stable is None or transitions >= 3
                        or 10*min(rates) < 9*budget and 10*max(rates) > 11*budget
                        or sum(5*d > budget for d in deltas) >= 2))

    # All output bytes count, including an old frame already in flight at the key.
    # A raised budget takes effect only when NVENC actually exceeds the old cap.
    applied = [r for r in frames if r["budget_bps"] == budget and r["submit_us"] >= start]
    effective = [r for r in applied if budget != BUDGETS[2] or r["target_bps"] > BUDGETS[1]]
    receipt = first = display = None
    if budget != BUDGETS[0] and applied:
        receipt = applied[0]["frame"]
        first = next((r for r in effective if r["reconfigured"]), None)
        if first:
            display = next((r["frame"] for r in effective if r["frame"] >= first["frame"]
                            and shown.get(r["frame"], stop) < stop), None)

    if not complete or not applied:
        status = "insufficient"
    elif budget == BUDGETS[0]:
        status = "baseline"
    elif 10*max(r["target_bps"] for r in applied) < 9*budget:
        status = "allocation_limited"
    elif display is None:
        status = "insufficient"
    elif oscillating:
        status = "oscillating"
    elif stable is None:
        status = "unstable"
    else:
        status = "stable" if stable <= 4 else "late"

    return dict(start_us=start, budget_bps=budget, rates=rates, frame_counts=list(map(len, seconds)),
                presented=sum(visible), presented_counts=visible, sparse_seconds=sparse,
                allocations=[average(rows, "allocation_bps") for rows in seconds],
                targets=[average(rows, "target_bps") for rows in seconds],
                allocation_bps=average(frames, "allocation_bps"), target_bps=average(frames, "target_bps"),
                actual_bps=actual, peak_bps=max(rates), max_delta_bps=max(deltas),
                budget_frame=receipt, output_frame=first["frame"] if first else None,
                output_ms=(first["output_us"]-start)/1000 if first else None, visible_frame=display,
                visible_ms=(shown[display]-start)/1000 if display else None,
                stable_s=stable, status=status, oscillating=oscillating, mean_in_band=mean_in_band,
                outside_after_pair=[i+1 for i in range(stable, 7) if not in_band[i]] if stable else None,
                underfill_candidate=(status in ("unstable", "baseline") and 10*max(rates) < 9*budget
                                     and all(r["target_bps"] == budget for r in frames)))


def analyze(folder: Path) -> list[dict]:
    run = soak.read(folder/"run.json")
    if (any(type(run.get(k)) is not int for k in ("fps", "repeat", "vbv_frames", "warm_us", "end_us"))
            or run["fps"] != 60 or run.get("ai") != "apply" or run["repeat"] not in (1, 2, 3)
            or run["vbv_frames"] not in (1, 2)):
        raise ValueError("Expected a 60 Hz AI rate-step trial")
    commands = live.records(folder/"host-commands.csv")
    if [(r["event"], r["budget_bps"]) for r in commands] != list(zip(("start", "budget", "budget"), BUDGETS)):
        raise ValueError("Expected 8 to 2 to 4 Mbps commands")
    begin, down, up = (r["time_us"] for r in commands)
    start = down - 7*US
    if (not 0 < begin <= run["warm_us"] <= start-30*US
            or up-down < 8*US or run["end_us"]-up < 8*US):
        raise ValueError("Incomplete warmup or budget hold")

    encoded = live.records(folder/"encoded.csv")
    live.validate_targets(encoded)
    shown = _presentations(encoded, live.iter_records(folder/"viewer.csv"), commands)
    decisions = live.records(folder/"ai.csv")
    live.inference(decisions, encoded, "apply", start, up + 7*US)
    result = []
    for t, budget in zip((start, down, up), BUDGETS):
        window = [r for r in decisions if t <= r["decision_us"] < t+7*US]
        if window and (not any(r["completed"] and r["gpu_us"] > 0 for r in window)
                       or not any(r["blocks"] for r in window)):
            raise ValueError("Missing TensorRT work or nonempty selections in step")
        result.append(dict(repeat=run["repeat"], vbv_frames=run["vbv_frames"],
                           **_step(encoded, shown, t, budget), **soak.transport(folder, t, t+7*US)))
    return result
