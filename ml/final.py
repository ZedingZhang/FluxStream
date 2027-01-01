"""W11 frozen 1080p30 quality experiment. Do not use this split for selection."""
import argparse
from collections import Counter, defaultdict
from contextlib import ExitStack
from itertools import batched, groupby
from pathlib import Path
import platform
import shutil

import cv2
import numpy as np
import onnxruntime
import PIL
import torch

from . import data
from .final_metrics import evaluate, examples, rate_pairs, score_stream, summarize
from .model import normalize, select
from .motion import signature
from .render import Document, H, TOP, W
from .train import read_result
from .tune import FFMPEG, HOST, MODEL, load_preset, media, metrics, sample_truth, scoring

PLAN = data.ROOT / "out/models/text-roi-v1/text-roi.plan"
BUNDLE = data.ROOT / "ml/weights/text-roi-v1"
POLICY = dict(threshold=.90, cap=1200, delta=-5)
METHODS = dict(plain=("plain", 0), aq=("aq", 0), sobel=("sobel", -5),
               oracle=("oracle", -5), ai=("roi", -5), reuse=("roi", -5))
MAPPED = ("sobel", "oracle", "ai", "reuse")
# 2 Mbps has a discontinuity around 2.2 Mbps requested on the calibration
# tape. Aim slightly below budget, still inside the original 3% pairing gate.
CALIBRATION = dict(aim_bps={"2000000": 1_960_000}, tolerance=.01, attempts=8)


def timeline(config):
    """One 30 s epoch per category. Replay the last epoch first as warm-up."""
    groups = defaultdict(list)
    for spec in data.documents(config, "test"):
        groups[spec["category"]].append(spec)
    if len(groups) != 4 or any(Counter(d["kind"] for d in group) != {"still": 75, "clip": 1}
                               for group in groups.values()):
        raise ValueError("Expected 300 frozen layouts and four clips")
    categories = list(groups)
    frame = still = scroll = 0
    for epoch, category in enumerate([categories[-1], *categories]):
        for spec in groups[category]:
            fixed = spec["kind"] == "still"
            for i in range(8 if fixed else 300):
                frame += 1
                # Rotate within each document or 15-frame window, including IDRs.
                pick = i == (7*still+5) % 8 if fixed else i % 15 == (7*(scroll//15)+5) % 15
                yield spec, dict(frame=frame, epoch=epoch, category=category, document=spec["id"],
                                 motion="still" if fixed else "scroll", offset=0 if fixed else i,
                                 second=(frame-901)//30, sample=int(bool(epoch) and pick))
                if epoch and not fixed:
                    scroll += 1
            if epoch and fixed:
                still += 1


def independent_map(density):
    """Sobel and true boxes share the cap, without consulting any model output."""
    n = min(POLICY["cap"], np.count_nonzero(density))
    return metrics.choose_blocks(density, n) if n else np.zeros_like(density, np.int8)


def render(rows, preset, tape, refs, samples):
    uv = np.full((H//2, W), 128, np.uint8)
    for _, group in groupby(rows, lambda r: r[1]["document"]):
        doc = None
        for offset, copies in groupby(group, lambda r: r[1]["offset"]):
            copies = list(copies)
            if doc is None:
                doc = Document(copies[0][0])
            y, alpha, labels = doc.frame(offset)
            boxes = [r[:4] for r in labels]
            # Keep labels and the frame ID out of inference and edge detection.
            image = data.thumbnail(y)
            masks = dict(sobel=independent_map(metrics.sobel_density(y, TOP)),
                         oracle=independent_map(metrics.density(metrics.text_mask(y.shape, boxes))))
            for _, info in copies:
                metrics.stamp(y, info["frame"], info["epoch"])
                tape.write(y)
                tape.write(uv)
                if info["sample"]:
                    lines = sample_truth(labels, preset, len(samples), top=TOP, bottom=H)
                    samples.append(dict(**info, boxes=boxes, lines=lines))
                    media.save_y(media.frame_path(refs, info["frame"]), y)
            yield image, [r[1] for r in copies], signature(y), data.ink_counts(alpha), masks


def selections(images, predict):
    """Replay W10 at 10 Hz, assuming a completion on the next frame (33–100 ms old)."""
    pending = None
    for batch in batched(images, 128):
        inputs = normalize(torch.from_numpy(np.stack([r[0] for r in batch])))
        for (_, copies, view, ink, controls), prob in zip(batch, predict(inputs), strict=True):
            ai = select(prob, POLICY["threshold"], POLICY["cap"])
            labels = ink >= 6
            labels[-1] = ink[-1] >= 3
            for info in copies:
                frame = info["frame"]
                reason = "warming"
                source = correct = lost = 0
                reuse = np.zeros_like(ai)
                if pending is not None:
                    prev, old_view, old_mask, matched = pending
                    if info["document"] != prev["document"]:
                        reason = "layout"
                    elif np.count_nonzero(np.abs(view - old_view) > 16) * 100 > view.size * 5:
                        reason = "motion"
                    else:
                        reason = "applied"
                        source, reuse = prev["frame"], old_mask
                        correct = int(matched.sum())
                        lost = int((matched & ~labels).sum())
                    if reason != "applied":
                        pending = None  # Never revive a rejected map if motion stops.
                masks = dict(controls, ai=ai, reuse=reuse)
                row = dict(frame=frame, source=source, reason=reason, ink=int(ink.sum()),
                           age_us=round((frame-source)*1e6/30) if source else 0,
                           correct=correct, lost=lost)
                for method, mask in masks.items():
                    row[method + "_blocks"] = int(mask.sum())
                    row[method + "_ink"] = int((ink*mask).sum())
                yield info, masks, row
                if (frame-1) % 3 == 0:
                    pending = info, view, ai, labels & (ai != 0)


def coverage(frames, counts):
    groups = defaultdict(list)
    for f, row in zip(frames, counts, strict=True):
        if f["frame"] != row["frame"] or not row["ink"]:
            raise ValueError("Unmatched or empty coverage frame")
        if f["epoch"]:
            groups["all", "all"].append(row)
            groups[f["category"], f["motion"]].append(row)
    for (category, motion), group in groups.items():
        n = len(group)
        reasons = Counter(r["reason"] for r in group)
        correct, lost = (sum(r[k] for r in group) for k in ("correct", "lost"))
        for method in MAPPED:
            reuse = method == "reuse"
            applied = reasons["applied"] if reuse else n
            yield dict(category=category, motion=motion, method=method, frames=n,
                       mean_blocks=sum(r[method+"_blocks"] for r in group)/n,
                       ink=sum(r[method+"_ink"]/r["ink"] for r in group)/n,
                       applied=applied, adoption=applied/n,
                       motion_fallback=reasons["motion"] if reuse else 0,
                       layout_fallback=reasons["layout"] if reuse else 0,
                       warming=reasons["warming"] if reuse else 0,
                       lost_fraction=lost/correct if reuse and correct else None)


def prepare(run, rows, preset, predict):
    root, refs = run / "streams", run / "reference"
    root.mkdir(exist_ok=True)
    refs.mkdir(exist_ok=True)
    frames, samples, counts = [], [], []
    with ExitStack() as stack:
        tape = stack.enter_context((root / "source.nv12").open("wb"))
        files = {m: stack.enter_context((root / f"{m}.mask").open("wb")) for m in MAPPED}
        images = render(rows, preset, tape, refs, samples)
        for info, masks, row in selections(images, predict):
            frames.append(info)
            counts.append(row)
            for name, stream in files.items():
                stream.write(masks[name])
            if len(frames) % 900 == 0:
                print(f"  source {len(frames)}/4500", flush=True)
    media.write_csv(run / "frames.csv", frames)
    media.write_csv(run / "blocks.csv", counts)
    stats = list(coverage(frames, counts))
    media.write_csv(run / "coverage.csv", stats)
    data.write(run / "coverage.json", stats)
    data.write(refs / "truth.json", samples)
    return frames, samples


def manifest(config, preset, plan):
    training, _ = read_result(BUNDLE, config)
    export = data.read(plan.with_name("metrics.json"))
    hashes = {"weights.npz": training["weights"], "selection.json": data.digest(BUNDLE / "selection.json"),
              "text-roi.plan": data.digest(plan)}
    if (not export["passed"] or export["policy"] != POLICY or export["dataset"] != training["dataset"]
            or any(export["sha256"][k] != v for k, v in hashes.items())):
        raise ValueError("Expected the validated W10 TensorRT export and frozen W09 policy")
    if data.digest(MODEL) != preset["model_sha256"]:
        raise ValueError("Unexpected OCR model")
    scripts = [f"ml/{m}.py" for m in ("data", "export", "final", "final_metrics", "formats",
                                      "model", "motion", "render", "train", "tune")]
    scripts += [f"tools/quality/{m}.py" for m in ("media", "metrics", "ocr", "scenes", "scoring", "gallery")]
    versions = dict(python=platform.python_version(), opencv=cv2.__version__, numpy=np.__version__,
                    pillow=PIL.__version__, torch=str(torch.__version__), tensorrt=export["tensorrt"]["version"],
                    onnxruntime=onnxruntime.__version__)
    return dict(split="test", seed=config["seed"], **training["inputs"], **hashes, policy=POLICY,
                host=data.digest(HOST), ffmpeg=data.digest(FFMPEG), quality_preset=data.digest(data.W08),
                targets_bps=preset["targets_bps"], methods=list(METHODS), decision=preset["decision"],
                calibration=CALIBRATION,
                warmup_seconds=30, seconds=120, fps=30, trials=3, still_frames=8, clip_frames=300,
                sampling=dict(still="(7*i+5) % 8", scroll="(7*i+5) % 15", lines=8, padding=preset["crop_padding"]),
                reuse=dict(fps=10, ready_after_frames=1, max_age_ms=150, change=16, motion_percent=5),
                ocr=preset["model_sha256"], versions=versions,
                scripts={s: data.digest(data.ROOT / s) for s in scripts})


def inputs(quality, config, preset, plan, create):
    rows = list(timeline(config))
    index = quality / "inputs.json"
    if not index.exists() and create and not (quality / "attempts.csv").exists():
        from .export import run_engine

        if shutil.disk_usage(quality).free < 36*1024**3:
            raise OSError("Reserve 36 GiB for the source, encoded streams and offline samples")
        engine = plan.read_bytes()
        frames, samples = prepare(quality, rows, preset, lambda x: run_engine(engine, x)[0])
        files = ["frames.csv", "blocks.csv", "coverage.json", "reference/truth.json", "streams/source.nv12"]
        files += [f"streams/{name}.mask" for name in MAPPED]
        files += [f"reference/{s['frame']:05}.png" for s in samples]
        tmp = index.with_suffix(".tmp")
        data.write(tmp, {f: data.digest(quality / f) for f in files})
        tmp.replace(index)
    else:
        for name, digest in data.read(index).items():
            if data.digest(quality / name) != digest:
                raise ValueError(f"Quality input changed: {name}")
        frames = [r[1] for r in rows]
        samples = data.read(quality / "reference/truth.json")
    if (len(frames) != 4500 or len(samples) != 380 or len({s["document"] for s in samples}) != 304
            or [r["frame"] for r in frames if r["sample"]] != [s["frame"] for s in samples]):
        raise ValueError("Incomplete test document coverage")
    return frames, samples


def diagnostic_report(quality, run, trials, scores, preset):
    main = data.read(quality.parent / "quality.json")
    current = [t for t in main["trials"] if t["target"] == 2_000_000 and t["method"] == "ai"]
    checks = list(rate_pairs(current + trials, 2_000_000, ("ai", "ai-3"), 3, preset["decision"]["max_rate_gap"]))
    media.write_csv(run / "bitrate-pairs.csv", checks)
    row = dict(target=2_000_000, method="ai-3", delta=-3, actual_bps=sum(t["actual_bps"] for t in trials)/3,
               comparable=all(p["comparable"] for p in checks),
               **scoring.aggregate([r for t in trials for r in scores[t["scores_from"]]]))
    media.write_csv(run / "summary.csv", [row])
    data.write(run / "diagnostic.json", dict(summary=row, pairs=checks, trials=trials))


def main(root, stage, plan, resume, diagnostic):
    if data.read(root / "manifest.json")["case"] != "quality-final":
        raise ValueError("Expected the lab quality-final directory")
    cv2.setNumThreads(1)
    torch.set_num_threads(3)
    config = data.checked_preset()
    preset = load_preset(data.W08)
    if (preset["warmup_seconds"], preset["trials"], preset["lines_per_sample"]) != (30, 3, 8):
        raise ValueError("Unexpected W08 timing or sampling parameters")
    preset["targets_bps"] = [2_000_000, 4_000_000, 8_000_000]
    preset["calibration"] = CALIBRATION
    quality = root / "quality"
    record = manifest(config, preset, plan)
    if quality.exists():
        if not (resume or diagnostic or stage == "score"):
            raise FileExistsError("Use --resume to recheck and continue this run")
        if data.read(quality / "manifest.json") != record:
            raise ValueError("Quality environment changed. Start a separate run")
    else:
        if diagnostic or stage == "score":
            raise ValueError("Run the main quality encode stage first")
        quality.mkdir()
        data.write(quality / "manifest.json", record)
    frames, samples = inputs(quality, config, preset, plan, not diagnostic and stage != "score")
    run, methods = quality, METHODS
    if diagnostic:
        # Fixed follow-up only. Never merge this arm into the primary ranking.
        if not (root / "quality.json").is_file():
            raise ValueError("Complete the primary analysis before the diagnostic arm")
        run, methods = quality / "diagnostic", {"ai-3": ("roi", -3)}
        preset["targets_bps"] = [2_000_000]
        if stage != "score":
            (run / "streams").mkdir(parents=True, exist_ok=resume)
            for name in ("source.nv12", "ai.mask"):
                dest, src = run / "streams" / name, quality / "streams" / name
                if not dest.exists():
                    dest.hardlink_to(src)
                if not dest.samefile(src):
                    raise ValueError("Diagnostic source differs from the primary run")
    if stage != "score":
        media.encode_trials(HOST, run, preset, frames, methods=methods, rotation=2, resume=resume)
        if stage == "encode":
            return
    trials = data.read(run / "trials.json")
    reference, scores = evaluate(quality, run, preset, frames, samples, trials)
    if diagnostic:
        diagnostic_report(quality, run, trials, scores, preset)
        return
    result = summarize(reference, trials, scores, preset, methods)
    result.update(coverage=data.read(quality / "coverage.json"), documents=304,
                  frames=len(frames), warmup_frames=900, samples=len(samples))
    for key, name in (("pairs", "bitrate-pairs"), ("summary", "summary"), ("scenes", "scenes")):
        media.write_csv(quality / f"{name}.csv", result[key])
    examples(quality, samples, result)
    media.write_csv(root / "quality.csv", trials)
    data.write(root / "quality.json", result)
    print("Source CER", result["source"]["overall"]["cer"], "checks", result["comparisons"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--stage", choices=("encode", "score", "all"), default="all")
    parser.add_argument("--plan", type=Path, default=PLAN)
    parser.add_argument("--resume", action="store_true")
    parser.add_argument("--diagnostic", action="store_true", help="Separate 2 Mbps AI -3 follow-up only")
    args = parser.parse_args()
    main(args.run.resolve(), args.stage, args.plan.resolve(), args.resume, args.diagnostic)
