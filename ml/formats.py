"""Plain 60 fps NVENC comparisons at the same times as the frozen 30 fps OCR set."""
from contextlib import ExitStack
from itertools import groupby
from math import sin
import shutil

import cv2
import numpy as np

from . import data
from .final import CALIBRATION, timeline
from .final_metrics import evaluate, rate_pairs, saved_scores
from .render import Document, H, TOP, W
from .tune import HOST, load_preset, media, metrics, scoring

HEIGHTS = {"1080p60": 1080, "720p60": 720}
TARGETS = [2_000_000, 4_000_000]


def midpoint(doc, index):
    """Render a new half tick without changing the W09 renderer or its fingerprint."""
    t = index + .5
    offset = doc.start + round(t*doc.speed + 24*(1+sin(t*.12+doc.phase)))
    bottom = offset + H-TOP
    doc._rows(bottom)
    y = np.full((H, W), doc.bg, np.uint8)
    y[TOP:, doc.left:doc.left+doc.width] = np.asarray(doc.page.crop((0, offset, doc.width, bottom)))
    doc._motion(y[TOP:, :doc.left] if doc.left else y[TOP:, doc.width:], t)
    if doc.invert:
        np.subtract(251, y, out=y)
    return y


def expand(rows):
    """Use the first subframe for each original truth sample. Keep media time fixed."""
    for _, r in rows:
        for half in (0, 1):
            yield dict(r, frame=2*r["frame"]-1+half, half=half, sample=r["sample"]*(1-half))


def prepare(source, streams, rows):
    chroma = {name: np.full((h//2, h*16//9), 128, np.uint8) for name, h in HEIGHTS.items()}
    with ExitStack() as stack:
        tape = stack.enter_context(source.open("rb"))
        writers = {}
        for name in HEIGHTS:
            folder = streams / name
            folder.mkdir(parents=True, exist_ok=True)
            writers[name] = stack.enter_context((folder/"source.nv12").open("wb"))
        for _, group in groupby(rows, key=lambda pair: pair[1]["document"]):
            doc = None
            for spec, info in group:
                y = np.fromfile(tape, np.uint8, W*H).reshape(H, W)
                tape.seek(W*H//2, 1)
                if info["motion"] == "scroll" and doc is None:
                    doc = Document(spec)
                for half in (0, 1):
                    if half and doc:
                        y = midpoint(doc, info["offset"])
                    number = 2*info["frame"]-1+half
                    # The native marker always occupies the excluded top band.
                    y[:8, :288] = y[0, -1]
                    small = cv2.resize(y, (1280, 720), interpolation=cv2.INTER_AREA)
                    for name, image in (("1080p60", y), ("720p60", small)):
                        metrics.stamp(image, number, info["epoch"])
                        writers[name].write(image)
                        writers[name].write(chroma[name])
                if info["frame"] % 900 == 0:
                    print(f"  formats source {number}/9000", flush=True)


def run(root):
    quality = root/"quality"
    folder = root/"formats"
    streams = folder/"streams"
    folder.mkdir(exist_ok=True)
    rows = list(timeline(data.checked_preset()))
    samples = data.read(quality/"reference/truth.json")
    frames = list(expand(rows))
    picks = [f for f in frames if f["sample"]]
    if [f["frame"] for f in picks] != [2*s["frame"]-1 for s in samples]:
        raise ValueError("Mismatched OCR timestamps")
    inputs = folder/"inputs.json"
    if not inputs.exists():
        if shutil.disk_usage(folder).free < 46*1024**3:
            raise OSError("Reserve 46 GiB for the two 60 fps tapes and samples")
        prepare(quality/"streams/source.nv12", streams, rows)
        media.write_csv(folder/"frames.csv", frames)
        data.write(inputs, {name: data.digest(streams/name/"source.nv12") for name in HEIGHTS})
    else:
        saved = data.read(inputs)
        for name in HEIGHTS:
            if saved[name] != data.digest(streams/name/"source.nv12"):
                raise ValueError("60 fps tape changed")
    preset = dict(load_preset(data.W08), targets_bps=TARGETS, fps=60, calibration=CALIBRATION)
    trials = media.encode_trials(HOST, folder, preset, frames, rotation=1, resume=True, heights=HEIGHTS,
                                 methods={name: ("plain", 0) for name in HEIGHTS})
    _, scores = evaluate(quality, folder, preset, frames, samples, trials, heights=HEIGHTS, picks=picks)
    baseline = [dict(t, method="1080p30") for t in data.read(root/"quality.json")["trials"]
                if t["target"] in TARGETS and t["method"] == "plain"]
    all_trials = baseline + trials
    pairs, summary = [], []
    for target in TARGETS:
        methods = ["1080p30", *HEIGHTS]
        checks = list(rate_pairs(all_trials, target, methods, 3, .03))
        pairs.extend(checks)
        for method in methods:
            group = [r for r in all_trials if r["method"] == method and r["target"] == target]
            if method == "1080p30":
                stats = scoring.aggregate([r for t in group for r in
                                           saved_scores(quality/"streams"/t["scores_from"])])
            else:
                stats = scoring.aggregate([r for t in group for r in scores[t["scores_from"]]])
            summary.append(dict(target=target, method=method, actual_bps=sum(r["actual_bps"] for r in group)/3,
                                peak_bps=max(r["peak_bps"] for r in group),
                                comparable=all(p["comparable"] for p in checks), **stats))
    media.write_csv(root/"formats.csv", all_trials)
    media.write_csv(folder/"bitrate-pairs.csv", pairs)
    data.write(root/"formats.json", dict(trials=all_trials, pairs=pairs, summary=summary))
    return summary
