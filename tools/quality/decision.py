"""Predeclared rate gates, deployment baseline and sender/receiver decision."""
from itertools import combinations

from media import frame_path, variants, write_csv
from metrics import rate_gap
from scoring import aggregate, by_scene, measure


def assess_rates(rows, target, preset):
    """Compare the same repetitions. Do not pair dissimilar rates by averaging."""
    pairs = []
    gaps = []
    # Converting integer byte totals to bps can put exact ties just above 3%.
    # This margin is much smaller than one byte over the measurement window.
    tolerance = preset["decision"]["max_rate_gap"] + 1e-12
    for repeat in range(1, preset["trials"] + 1):
        group = [t for t in rows if t["target"] == target and t["repeat"] == repeat]
        methods = {t["method"]: t["actual_bps"] for t in group}
        if len(group) != len(methods) or methods.keys() != variants(preset).keys():
            raise ValueError(f"Missing or duplicate method at {target} repeat {repeat}")
        gaps.append(rate_gap(list(methods.values())))
        for a, b in combinations(methods, 2):
            one, two = methods[a], methods[b]
            gap = rate_gap([one, two])
            on_target = max(abs(one - target), abs(two - target)) / target <= tolerance
            pairs.append(dict(target=target, repeat=repeat, left=a, right=b, left_bps=one, right_bps=two,
                              gap=gap, on_target=on_target, comparable=gap <= tolerance and on_target))
    return pairs, max(gaps)


def choose(rows, policy):
    def rank(item):
        return item["cer"], -item["ssim"]

    baseline = min((r for r in rows if r["mode"] != "oracle"), key=rank)
    candidates = []
    for item in rows:
        if item["mode"] != "oracle":
            continue
        gain = (1 - item["cer"] / baseline["cer"]) if baseline["cer"] else None
        drop = baseline["ssim"] - item["ssim"]
        passed = (gain is not None and gain >= policy["min_relative_cer_gain"] - 1e-12
                  and drop <= policy["max_background_ssim_drop"] + 1e-12
                  and item["critical_errors"] <= baseline["critical_errors"])
        candidates.append(dict(method=item["method"], relative_gain=gain, background_drop=drop,
                               critical_delta=item["critical_errors"] - baseline["critical_errors"],
                               passed=passed))
    passed = {c["method"] for c in candidates if c["passed"]}
    # Give every oracle setting the same chance to clear all three gates.
    oracle = min((r for r in rows if r["mode"] == "oracle" and (not passed or r["method"] in passed)), key=rank)
    return dict(baseline=baseline["method"], oracle=oracle["method"], passed=bool(passed), comparisons=candidates)


def primary_budget(result):
    return next(b for b in result["budgets"] if b["target"] == 2_000_000)


def decide(run, preset, reference, trials, scores):
    policy = preset["decision"]
    original = aggregate(reference)
    categories = {category: aggregate([r for r in reference if r["category"] == category])
                  for category in sorted({r["category"] for r in reference})}
    reliable = original["cer"] <= policy["max_source_cer"] and all(
        row["cer"] <= policy["max_category_source_cer"] for row in categories.values())
    result = dict(reference=original, source_by_category=categories, source_ok=reliable, budgets=[])
    pairs, summary = [], []
    scenes = [dict(target=0, method="reference", **s) for s in by_scene(reference)]
    for target in preset["targets_bps"]:
        checks, gap = assess_rates(trials, target, preset)
        pairs.extend(checks)
        comparable = all(c["comparable"] for c in checks)
        rows = []
        for name, (mode, delta) in variants(preset).items():
            group = [t for t in trials if t["target"] == target and t["method"] == name]
            data = [s for t in group for s in scores[t["scores_from"]]]
            rows.append(dict(target=target, method=name, mode=mode, delta=delta, comparable=comparable,
                             actual_bps=sum(r["actual_bps"] for r in group) / len(group),
                             peak_bps=max(r["peak_bps"] for r in group),
                             unique_streams=len({r["video_sha256"] for r in group}), **aggregate(data)))
            scenes.extend(dict(target=target, method=name, **s) for s in by_scene(data))
        summary.extend(rows)
        decision = dict(target=target, max_gap=gap, comparable=comparable)
        if reliable and comparable:
            decision.update(choose(rows, policy))
        result["budgets"].append(decision)
    write_csv(run / "bitrate-pairs.csv", pairs)
    write_csv(run / "summary.csv", summary)
    write_csv(run / "scenes.csv", scenes)
    allowed = reliable and all(b["comparable"] for b in result["budgets"])
    primary = primary_budget(result)
    result["route"] = ("sender_roi" if primary.get("passed") else "receiver_restoration") if allowed else "inconclusive"
    return result, summary


def receiver_pairs(run, result, samples, trials, recognizer):
    """If the oracle falls short, save a development-only pair index and unsharp control."""
    pairs, controls = [], []
    for budget in result["budgets"]:
        target = budget["target"]
        trial = next(t for t in trials if t["method"] == budget["baseline"] and
                     t["target"] == target and t["repeat"] == 1)
        folder = run / "streams" / trial["scores_from"]
        sharpened = run / f"sharpen-{target//1000}k"
        sharpened.mkdir()
        rows = measure(run, sharpened, samples, recognizer, decoded=folder)
        controls.append(dict(target=target, method=budget["baseline"], trial=trial["trial"],
                             raw_cer=trial["cer"], raw_ssim=trial["ssim"], **aggregate(rows)))
        for s in samples:
            frame = s["frame"]
            pairs.append(dict(split="development", target=target, epoch=s["epoch"], frame=frame,
                              source=frame_path(run / "reference", frame).relative_to(run).as_posix(),
                              decoded=frame_path(folder, frame).relative_to(run).as_posix(),
                              sharpened=frame_path(sharpened, frame).relative_to(run).as_posix()))
    write_csv(run / "pairs.csv", pairs)
    write_csv(run / "receiver.csv", controls)
    return controls
