"""Choose a sender QP map using only the five W09 validation clips."""
import argparse
from collections import defaultdict
from contextlib import ExitStack
from pathlib import Path
import shutil
import sys

import cv2
import numpy as np
import torch

from . import data
from .model import load_weights, select
from .render import Document, TOP, H, W
from .train import CAPS, predict, read_result

# Same NVENC byte accounting, pixel ID join, OCR and SSIM as the W08 control.
sys.path.insert(0, str(data.ROOT / "tools/quality"))
import gallery
import media
import metrics
from ocr import Recognizer
from scenes import load_preset, sample_schedule, sample_truth
import scoring

TARGET = 2_000_000
HOST = data.ROOT / "out/build/win-release/Host.exe"
FFMPEG = data.ROOT / "out/tools/ffmpeg-9.1-essentials_build/bin/ffmpeg.exe"
MODEL = data.ROOT / "out/tools/quality/python/recognizer.onnx"


def clips(config):
    return [d for d in data.documents(config, "validation") if d["kind"] == "clip"]


def timing(config, preset):
    """Play the first clip once for warm-up, then all five in manifest order."""
    still = preset["still_seconds"] * preset["fps"]
    duration = still + config["clip_seconds"] * config["fps"]
    if preset["warmup_seconds"] * preset["fps"] != duration:
        raise ValueError("Expected one clip of warm-up")
    for offset in range(duration):
        yield max(0, offset-still), "still" if offset < still else "scroll"


def match_blocks(scores, edges, threshold, cap):
    chosen = select(scores, threshold, cap)
    n = int(chosen.sum())
    return chosen, metrics.choose_blocks(edges, n) if n else np.zeros_like(chosen)


def coverage(frames, counts):
    """Mean fraction of ink covered per frame, with no weighting by text density."""
    groups = defaultdict(list)
    for info, row in zip(frames, counts, strict=True):
        if info["frame"] != row["frame"]:
            raise ValueError("Unmatched coverage frame")
        if info["epoch"]:
            groups["all", "all"].append(row)
            groups[info["category"], info["motion"]].append(row)
    for (category, motion), group in groups.items():
        n = len(group)
        for cap in CAPS:
            result = dict(category=category, motion=motion, cap=cap, frames=n,
                          mean_blocks=sum(row[str(cap)] for row in group)/n)
            for mode in ("roi", "sobel"):
                result[mode] = sum(row[f"{mode}_{cap}"]/row["ink"] for row in group)/n
            yield result


def prepare(run, config, preset, net, device, threshold):
    """Encode the same lossless tape for every candidate. Neither label nor marker enters the network."""
    root, refs = run / "streams", run / "reference"
    root.mkdir()
    refs.mkdir()
    warm = preset["warmup_seconds"] * preset["fps"]
    period, positions = sample_schedule(preset)
    frames, samples, images, ink = [], [], [], []
    chroma = np.full((H//2, W), 128, np.uint8)
    documents = clips(config)
    with (root / "source.nv12").open("xb") as tape:
        for epoch, spec in enumerate([documents[0], *documents]):
            page = Document(spec)
            for t, motion in timing(config, preset):
                frame = len(frames) + 1
                y, alpha, labels = page.frame(t)
                images.append(data.thumbnail(y))
                ink.append(data.ink_counts(alpha))
                metrics.stamp(y, frame, epoch)
                tape.write(y)
                tape.write(chroma)
                index = frame - 1 - warm
                info = dict(frame=frame, epoch=epoch, category=spec["category"], motion=motion,
                            second=index//preset["fps"], document=spec["id"], offset=t)
                frames.append(info)
                if epoch and index % period in positions:
                    lines = sample_truth(labels, preset, len(samples), top=TOP, bottom=H)
                    samples.append(dict(**info, boxes=[r[:4] for r in labels], lines=lines))
                    media.save_y(media.frame_path(refs, frame), y)
    if len(frames) != warm * (1+len(documents)) or len(samples)*preset["sample_stride"] != len(frames)-warm:
        raise ValueError("Incomplete validation tape or sampling schedule")
    media.write_csv(run / "frames.csv", frames)
    data.write(refs / "truth.json", samples)
    prob = predict(net, torch.from_numpy(np.stack(images)).to(device))
    del images
    counts = []
    with ExitStack() as stack:
        tape = stack.enter_context((root / "source.nv12").open("rb"))
        masks = {(m, c): stack.enter_context((root / f"{m}-{c}.mask").open("xb"))
                 for m in ("roi", "sobel") for c in CAPS}
        for i, scores in enumerate(prob):
            y = np.fromfile(tape, np.uint8, count=H*W).reshape(H, W)
            tape.seek(chroma.nbytes, 1)
            edges = metrics.sobel_density(y, TOP)
            row = dict(frame=i+1, ink=int(ink[i].sum()))
            for cap in CAPS:
                chosen, baseline = match_blocks(scores, edges, threshold, cap)
                masks["roi", cap].write(chosen)
                masks["sobel", cap].write(baseline)
                row[str(cap)] = int(chosen.sum())
                row[f"roi_{cap}"] = int((ink[i]*chosen).sum())
                row[f"sobel_{cap}"] = int((ink[i]*baseline).sum())
            counts.append(row)
    media.write_csv(run / "blocks.csv", counts)
    media.write_csv(run / "coverage.csv", list(coverage(frames, counts)))
    data.write(run / "inputs.json", {p.name: data.digest(p) for p in sorted(root.iterdir())})
    return frames, samples


def methods(deltas):
    if sorted(deltas) != [-5, -3, -2]:
        raise ValueError("W09 requires exactly the three QP deltas -2, -3, -5")
    result = dict(plain=("plain", 0), aq=("aq", 0))
    for cap in CAPS:
        for delta in deltas:
            for mode in ("sobel", "roi"):
                result[f"{mode}-{cap}{delta}"] = (mode, delta)
    return result


def choose(trials, policy):
    """All methods must match in bitrate. Constrain background and critical errors vs plain."""
    rates = [r["actual_bps"] for r in trials]
    limit = policy["max_rate_gap"] + 1e-12
    gap = metrics.rate_gap(rates)
    if gap > limit or any(abs(r/TARGET-1) > limit for r in rates):
        raise ValueError("Validation bitrates are not matched")
    plain = next(t for t in trials if t["mode"] == "plain")
    allowed = [t for t in trials if t["mode"] == "roi"
               and plain["ssim"] - t["ssim"] <= policy["max_background_ssim_drop"] + 1e-12
               and t["critical_errors"] <= plain["critical_errors"]]
    if not allowed:
        raise ValueError("No admissible ROI policy on validation clips")
    best = min(allowed, key=lambda t: (t["cer"], t["critical_errors"], -t["ssim"], t["cap"], abs(t["delta"])))
    controls = [t for t in trials if t["mode"] in ("plain", "aq")
                or (t["mode"] == "sobel" and t["cap"] == best["cap"])]
    baseline = min(controls, key=lambda t: (t["cer"], -t["ssim"]))
    return dict(cap=best["cap"], delta=best["delta"], method=best["method"], baseline=baseline["method"],
                max_rate_gap=gap, admissible=[t["method"] for t in allowed])


def symbol_lines(samples, padding_y):
    """Select by ground truth alone, before reading any OCR predictions."""
    for sample in samples:
        for line, (_, top, _, bottom, text) in enumerate(sample["lines"]):
            height = bottom-top-2*padding_y
            if height <= 16 and any(c in text for c in ".-±;"):
                yield dict(document=sample["document"], offset=sample["offset"], motion=sample["motion"],
                           frame=sample["frame"], line=line, ink_height=height, truth=text)


def comparisons(run, chosen, trials, preset):
    """Keep both OCR improvements and regressions, with matched-area controls."""
    controls = [t for t in trials if t["mode"] == "sobel" and t["cap"] == chosen["cap"]]
    primary = dict(target=TARGET, baseline=chosen["baseline"], oracle=chosen["method"])
    gallery.generate(run, primary, controls, trials, receiver=False)
    cases = list(symbol_lines(data.read(run / "reference/truth.json"), preset["crop_padding"][1]))
    folders = {t["method"]: run / "streams" / t["scores_from"] for t in trials}
    for label, method in (("plain", "plain"), ("matched", chosen["baseline"]), ("roi", chosen["method"])):
        lines = {(r["frame"], r["line"]): r for r in data.read(folders[method] / "ocr.json")}
        for case in cases:
            row = lines[case["frame"], case["line"]]
            if row["truth"] != case["truth"]:
                raise ValueError("Symbol sample and OCR text do not match")
            case[label + "_errors"] = row["errors"]
            case[label + "_critical"] = row["critical_errors"]
    if cases:
        media.write_csv(run / "symbols.csv", cases)


def tune(training, run, device):
    config = data.checked_preset()
    preset = load_preset(data.W08)
    variants = methods(preset["qp_deltas"])
    # Development sweep only. Final three-run measurement belongs to W11.
    preset.update(trials=1, targets_bps=[TARGET], warmup_seconds=12, still_seconds=2)
    result, weights = read_result(training, config)
    if not (HOST.is_file() and FFMPEG.is_file() and MODEL.is_file()):
        raise FileNotFoundError("Build win-release and run setup-video.ps1 and setup-quality.ps1 first")
    if data.digest(MODEL) != preset["model_sha256"]:
        raise ValueError("Unrecognized OCR model")
    run.mkdir(parents=True, exist_ok=False)
    if shutil.disk_usage(run).free < 12 * 1024**3:
        raise OSError("Reserve 12 GiB for the validation sweep")
    cv2.setNumThreads(1)
    torch.set_num_threads(4)
    torch.backends.cudnn.allow_tf32 = False
    torch.use_deterministic_algorithms(True)
    threshold = result["threshold"]
    recognizer = Recognizer(MODEL)
    record = dict(split="validation", clips=clips(config), threshold=threshold, caps=CAPS,
                  deltas=preset["qp_deltas"], weights=result["weights"], policy=preset["decision"],
                  target=TARGET, warmup_seconds=preset["warmup_seconds"], still_seconds=preset["still_seconds"],
                  quality_preset=data.digest(data.W08), host=data.digest(HOST),
                  ffmpeg=data.digest(FFMPEG), ocr=recognizer.digest, **data.fingerprints(config))
    data.write(run / "manifest.json", record)
    try:
        frames, samples = prepare(run, config, preset, load_weights(weights).to(device), device, threshold)
        reference = scoring.measure(run, run / "reference", samples, recognizer)
        original = scoring.aggregate(reference)
        categories = [dict(category=k, **scoring.aggregate([r for r in reference if r["category"] == k]))
                      for k in sorted({r["category"] for r in reference})]
        data.write(run / "source.json", dict(overall=original, categories=categories))
        print(f"Uncompressed CER {original['cer']:.3%}, {len(samples)} frames", flush=True)
        if (original["cer"] > preset["decision"]["max_source_cer"] or
                any(c["cer"] > preset["decision"]["max_category_source_cer"] for c in categories)):
            raise ValueError("Source OCR exceeded the W08 tolerances")
        trials = media.encode_trials(HOST, run, preset, frames, methods=variants)
    finally:
        root = run / "streams"
        for filename in ["source.nv12", "roi.qp", "sobel.qp",
                         *(f"{mode}-{c}.mask" for c in CAPS for mode in ("sobel", "roi"))]:
            (root / filename).unlink(missing_ok=True)
    for trial in trials:
        trial["cap"] = int(trial["method"].split("-")[1]) if trial["delta"] else 0
    scores = scoring.evaluate(run, FFMPEG, preset, frames, samples, trials, recognizer, top=TOP)
    media.write_csv(run / "categories.csv",
                    [dict(method=t["method"], **s) for t in trials for s in scoring.by_scene(scores[t["scores_from"]])])
    chosen = choose(trials, preset["decision"])
    comparisons(run, chosen, trials, preset)
    data.write(run / "selection.json", dict(threshold=threshold, weights=result["weights"], **chosen))
    print("Validation selection", chosen)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("training", type=Path)
    parser.add_argument("run", type=Path)
    parser.add_argument("--device", choices=("cuda", "cpu"), default="cuda")
    args = parser.parse_args()
    tune(args.training, args.run, args.device)
