"""CPU-only decode, line recognition, matched-rate comparison and evidence for W11."""
from concurrent.futures import ThreadPoolExecutor
import csv
from itertools import combinations

from . import data
from .render import H, TOP, W
from .tune import FFMPEG, MODEL, Recognizer, gallery, media, metrics, scoring


def score_stream(quality, folder, samples, path, recognizer):
    """Score verified 1080p luma samples in truth order, before scaling or overlays."""
    if path.stat().st_size != W * H * len(samples):
        raise ValueError("Incomplete 1080p luma samples")
    with path.open("rb") as raw:
        return scoring.measure(quality, folder, samples, recognizer, stream=raw, top=TOP)


def saved_scores(folder):
    record = data.read(folder / "score.json")
    if (record["scores"] != data.digest(folder / "scores.csv")
            or record["ocr"] != data.digest(folder / "ocr.json")
            or record["sample_sha256"] != data.read(folder / "decode.json")["sample_sha256"]):
        raise ValueError(f"Scoring checkpoint changed: {folder.name}")
    with (folder / "scores.csv").open(encoding="utf-8", newline="") as stream:
        return [{k: (v if k in ("category", "motion") else float(v) if k in ("ssim", "text_mse") else int(v))
                 for k, v in row.items()} for row in csv.DictReader(stream)]


def evaluate(quality, run, preset, frames, samples, trials, *, heights=None, picks=None):
    """Recheck each AU log. Equal bitstreams share decoding, equal sampled Y shares OCR."""
    recognizer = Recognizer(MODEL)
    if recognizer.digest != preset["model_sha256"]:
        raise ValueError("Unexpected OCR model")

    def measure(folder, path, signature):
        rows = score_stream(quality, folder, samples, path, recognizer)
        record = dict(sample_sha256=signature, ocr=data.digest(folder / "ocr.json"),
                      scores=data.digest(folder / "scores.csv"))
        tmp = folder / "score.tmp"
        data.write(tmp, record)
        tmp.replace(folder / "score.json")
        path.unlink()
        print(f"  scored {folder.name}: CER {scoring.aggregate(rows)['cer']:.3%}", flush=True)
        return rows

    streams, images, pending, scores = {}, {}, {}, {}
    refs = quality / "reference"
    with ThreadPoolExecutor(max_workers=3) as pool:
        # The separate diagnostic arm must not write to the primary experiment.
        source = pool.submit(scoring.measure, quality, refs, samples, recognizer, top=TOP) if run == quality else None
        for trial in trials:
            name, video = trial["trial"], trial["video_sha256"]
            folder = run / "streams" / name
            profile = dict(fps=preset["fps"], height=heights[trial["method"]]) if heights else {}
            checked = media.inspect_encoded(folder, trial["mode"], trial["encoder_bps"], frames, **profile)
            if any(trial[k] != v for k, v in checked.items()):
                raise ValueError(f"Encoded trial changed: {name}")
            if video not in streams:
                checkpoint = folder / "score.json"
                if checkpoint.exists():
                    info = data.read(folder / "decode.json")
                    signature = info["sample_sha256"]
                    images[signature] = name
                    scores[name] = saved_scores(folder)
                else:
                    # A luma sample file is 752 MiB. Keep at most three outstanding.
                    if len(pending) == 3:
                        oldest = next(iter(pending))
                        scores[oldest] = pending.pop(oldest).result()
                    # An interrupted decode has no reusable score. Retry its two scratch files.
                    for scratch in ("markers.y", "sample.y"):
                        (folder / scratch).unlink(missing_ok=True)
                    path, info = media.decode(FFMPEG, folder, preset, frames, picks or samples,
                                              explicit=True, height=profile.get("height", H))
                    signature = info["sample_sha256"]
                    if signature in images:
                        path.unlink()
                    else:
                        images[signature] = name
                        pending[name] = pool.submit(measure, folder, path, signature)
                streams[video] = name, info
            leader, info = streams[video]
            trial.update(**info, decoded_from=leader, scores_from=images[info["sample_sha256"]])
        reference = source.result() if source else []
        scores.update({name: job.result() for name, job in pending.items()})
    for trial in trials:
        rows = scores[trial["scores_from"]]
        if [r["frame"] for r in rows] != [s["frame"] for s in samples] or trial["decoded"] != len(frames):
            raise ValueError("Incomplete frame coverage")
        trial.update(scoring.aggregate(rows))
    media.write_csv(run / "scores.csv", trials)
    return reference, scores


def rate_pairs(trials, target, methods, repeats, tolerance):
    """Check the actual measured bits of each repeat, never the mean across repeats."""
    for repeat in range(1, repeats+1):
        group = [t for t in trials if t["target"] == target and t["repeat"] == repeat]
        rates = {t["method"]: t["actual_bps"] for t in group}
        if len(rates) != len(group) or rates.keys() != set(methods):
            raise ValueError(f"Missing or repeated method at {target}, repeat {repeat}")
        for a, b in combinations(methods, 2):
            x, y = rates[a], rates[b]
            gap = metrics.rate_gap([x, y])
            on_target = max(abs(x-target), abs(y-target)) / target <= tolerance + 1e-12
            yield dict(target=target, repeat=repeat, left=a, right=b, left_bps=x, right_bps=y,
                       gap=gap, on_target=on_target, comparable=on_target and gap <= tolerance + 1e-12)


def compare(baseline, candidate, checks, source_ok, policy):
    """A zero control CER has no relative improvement. Keep absolute changes in every case."""
    gain = 1-candidate["cer"]/baseline["cer"] if baseline["cer"] else None
    drop = baseline["ssim"]-candidate["ssim"]
    critical = candidate["critical_errors"]-baseline["critical_errors"]
    comparable = all(p["comparable"] for p in checks)
    passed = None
    if comparable and source_ok and gain is not None:
        passed = (gain >= policy["min_relative_cer_gain"]-1e-12
                  and drop <= policy["max_background_ssim_drop"]+1e-12 and critical <= 0)
    return dict(target=candidate["target"], method=candidate["method"], baseline=baseline["method"],
                max_gap=max(p["gap"] for p in checks), comparable=comparable, relative_gain=gain,
                absolute_gain=baseline["cer"]-candidate["cer"], background_drop=drop,
                critical_delta=critical, passed=passed)


def summarize(reference, trials, scores, preset, methods):
    policy = preset["decision"]
    original = scoring.aggregate(reference)
    categories = {k: scoring.aggregate([r for r in reference if r["category"] == k])
                  for k in sorted({r["category"] for r in reference})}
    ok = original["cer"] <= policy["max_source_cer"] and all(
        row["cer"] <= policy["max_category_source_cer"] for row in categories.values())
    source = dict(overall=original, categories=categories, ok=ok)
    summary, comparisons, pairs = [], [], []
    scenes = [dict(target=0, method="reference", **s) for s in scoring.by_scene(reference)]
    if len(trials) != len(preset["targets_bps"]) * len(methods) * preset["trials"]:
        raise ValueError("Incomplete quality matrix")
    for target in preset["targets_bps"]:
        checks = list(rate_pairs(trials, target, methods, preset["trials"], policy["max_rate_gap"]))
        pairs.extend(checks)
        entries = {}
        for method, (_, delta) in methods.items():
            group = [t for t in trials if t["target"] == target and t["method"] == method]
            rows = [row for t in group for row in scores[t["scores_from"]]]
            entries[method] = dict(target=target, method=method, delta=delta,
                                   actual_bps=sum(t["actual_bps"] for t in group)/len(group),
                                   peak_bps=max(t["peak_bps"] for t in group),
                                   unique_streams=len({t["video_sha256"] for t in group}),
                                   comparable=all(p["comparable"] for p in checks), **scoring.aggregate(rows))
            scenes.extend(dict(target=target, method=method, **s) for s in scoring.by_scene(rows))
        summary.extend(entries.values())
        controls = [entries[m] for m in ("plain", "aq", "sobel")]
        baseline = min(controls, key=lambda r: (r["cer"], -r["ssim"]))
        for method in ("ai", "reuse"):
            comparisons.append(compare(baseline, entries[method], checks, ok, policy))
    return dict(source=source, trials=trials, summary=summary, comparisons=comparisons, pairs=pairs, scenes=scenes)


def examples(quality, samples, result):
    """Include original, oracle and both AI modes at the exact same line coordinates."""
    folders = dict(reference=quality / "reference")
    for trial in result["trials"]:
        if trial["repeat"] == 1 and trial["target"] == 2_000_000:
            folders[trial["method"]] = quality / "streams" / trial["scores_from"]
    ocr = {m: {(r["frame"], r["line"]): r for r in data.read(f / "ocr.json")} for m, f in folders.items()}
    baseline = result["comparisons"][0]["baseline"]
    rows = gallery.examples(samples, ocr, baseline, "ai")
    truth = {r["frame"]: r for r in samples}
    for r in rows:
        sample = truth[r["frame"]]
        r.update(document=sample["document"], offset=sample["offset"], baseline=baseline)
    data.write(quality / "crops.json", rows)
    failures = [r for r in rows if any(r["ocr"][m]["errors"] > r["ocr"][baseline]["errors"]
                                       for m in ("ai", "reuse"))]
    data.write(quality / "failures.json", failures)
    labels = {"ai": "AI 当帧", "reuse": "AI 复用"}
    gallery.contact_sheet(quality / "crops.png", {labels.get(m, m): f for m, f in folders.items()}, rows)
