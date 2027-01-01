"""RTC replay. Measure sender bytes on the tape, score only pictures actually presented."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from statistics import median
import subprocess
from tempfile import TemporaryDirectory
from typing import NamedTuple

import cv2
import numpy as np

from . import data, live
from .final import timeline
from .final_metrics import rate_pairs, score_stream
from .render import Document, H, W
from .tune import FFMPEG, MODEL, Recognizer, media, metrics, scoring

LEAD, WARM, FRAMES = 180, 900, 3600
FIRST = LEAD + WARM + 1
AFTER = FIRST + FRAMES
TARGET = 2_000_000
MODES = ("off", "apply")


def join(tape, encoded, viewer):
    """Join pixel IDs, never RTP timestamps. A duplicate cannot reset the freeze clock."""
    source = {}
    for i, r in enumerate(tape, 1):
        expected = i-LEAD if LEAD < i < AFTER else 0
        if r["content"] != i or r["frame"] != expected or r["source_us"] <= source.get(i-1, 0):
            raise ValueError(f"Bad playback order at content {i}")
        source[i] = r["source_us"]
    if AFTER not in source:
        raise ValueError("Missing playback end")
    sent = {}
    last = 0
    for r in encoded:
        key = r["frame"]
        if (key <= last or source.get(key) != r["draw_us"] or r["bytes"] <= 0
                or not r["draw_us"] <= r["capture_us"] <= r["submit_us"] <= r["output_us"]):
            raise ValueError(f"Invalid encoded picture {key}")
        sent[key] = r["output_us"]
        last = key
    shown = {}
    duplicates = last = time = 0
    for r in viewer:
        key, now = r["pixel_frame"], r["present_us"]
        if (r["pixel_epoch"] or key < last or now <= time or key not in sent
                or not sent[key] <= r["received_us"] <= now <= r["returned_us"]):
            raise ValueError(f"Unmatched or out-of-order presentation {key}")
        if key == last and FIRST <= key < AFTER:
            duplicates += 1
        shown.setdefault(key, now)
        last, time = key, now
    return source, shown, duplicates


def display_grid(source, shown):
    """Use the W06 fixed 30 Hz grid, including the last warm-up picture at the boundary."""
    ids = np.array(list(shown), np.int64)
    times = np.array(list(shown.values()), np.int64)
    ticks = source[FIRST] + np.arange(FRAMES, dtype=np.int64)*1_000_000//30
    latest = np.searchsorted(times, ticks, side="right")-1
    if latest[0] < 0:
        raise ValueError("Missing warm-up picture at measurement start")
    ages = ticks - np.array([source[i] for i in ids[latest]])
    frozen = np.count_nonzero(ticks - times[latest] > 100_000)
    return live.percentile(ages.tolist())/1000, frozen/FRAMES, Counter(ids[latest].tolist())


class TapeFrame(NamedTuple):
    layout: int
    motion: str
    mask: np.ndarray


def glyphs(config):
    """Build labels and the expected layout sequence from the same frozen document schedule."""
    labels = {}
    previous, layout = None, 0
    for spec, info in timeline(config):
        frame = info["frame"]
        if spec["id"] != previous:
            doc = Document(spec)
            layout += 1
            previous = spec["id"]
        elif info["motion"] == "still":
            labels[frame] = labels[frame-1]
            continue
        _, alpha, _ = doc.frame(info["offset"])
        labels[frame] = TapeFrame(layout, info["motion"], data.targets(alpha))
    return labels


COUNTS = ("encoded", "applied", "correct", "lost", "ticks", "applied_ticks", "correct_ticks", "lost_ticks")


def alignment(rows, maps, labels, exposure):
    """Count ROI alignment per encoded picture and per 30 Hz tick showing that picture."""
    counts = {kind: dict.fromkeys(COUNTS, 0) for kind in ("still", "scroll")}
    for r, qp in zip(rows, maps, strict=True):
        if (np.any((qp != -5) & (qp != 0)) or np.count_nonzero(qp) != r["blocks"]
                or (r["reason"] != "applied" and (r["blocks"] or r["source"]))):
            raise ValueError(f"QP map disagrees with decision {r['frame']}")
        if not LEAD < r["frame"] < AFTER:
            continue
        current = labels[r["frame"]-LEAD]
        if current.layout != r["layout"]:
            raise ValueError(f"Replay layout differs from frozen document at {r['frame']}")
        if r["frame"] < FIRST:
            continue  # Warm-up pictures can still be visible on the first tick.
        group = counts[current.motion]
        ticks = exposure[r["frame"]]
        group["encoded"] += 1
        group["ticks"] += ticks
        if r["reason"] == "applied":
            if not LEAD < r["source"] < r["frame"]:
                raise ValueError("ROI source is not an earlier tape frame")
            origin = labels[r["source"]-LEAD]
            if origin.layout != current.layout:
                raise ValueError("ROI source layout differs from the current document")
            matches = (qp < 0) & origin.mask
            correct = np.count_nonzero(matches)
            lost = np.count_nonzero(matches & ~current.mask)
            group["applied"] += 1
            group["correct"] += correct
            group["lost"] += lost
            group["applied_ticks"] += ticks
            group["correct_ticks"] += correct*ticks
            group["lost_ticks"] += lost*ticks
    return counts


def roi_stats(rows, prefix=""):
    totals = {k: sum(r[prefix+k] for r in rows) for k in COUNTS}

    def ratio(a, b):
        return totals[a]/totals[b] if totals[b] else None

    return dict(**totals, adoption=ratio("applied", "encoded"), lost_fraction=ratio("lost", "correct"),
                tick_adoption=ratio("applied_ticks", "ticks"), tick_lost_fraction=ratio("lost_ticks", "correct_ticks"))


def measured_units(folder, encoded, budget):
    """All AUs in the nominal 120 s window, including pictures the Viewer missed."""
    if sum(r["bytes"] for r in encoded) != (folder/"ai.h264").stat().st_size:
        raise ValueError("Bitstream length disagrees with encoded.csv")
    sent = [r for r in encoded if FIRST <= r["frame"] < AFTER]
    if not sent or any(r["budget_bps"] != budget for r in sent):
        raise ValueError("Replay budget changed during measurement")
    return sent


def traces(folder, mode, budget):
    tape, encoded, viewer, rows = [live.records(folder / f"{name}.csv")
                                   for name in ("tape", "encoded", "viewer", "ai")]
    finished = data.read(folder / "finished.json")
    if finished["mode"] != mode or finished["presented"] != len(viewer):
        raise ValueError(f"Replay mode or presentation count differs from Viewer shutdown: {folder.name}")
    source, shown, duplicates = join(tape, encoded, viewer)
    sent = measured_units(folder, encoded, budget)
    if [r["frame"] for r in rows] != [r["frame"] for r in encoded]:
        raise ValueError("Unmatched AI log")
    window = [r for r in rows if FIRST <= r["frame"] < AFTER]
    if mode == "apply":
        live.inference(rows, encoded, mode, window[0]["decision_us"], window[-1]["decision_us"]+1)
    elif any(r["reason"] != "disabled" or not r["revision"] % 2 or r["start"] or r["pending"] for r in window):
        raise ValueError("Expected F7-disabled control throughout measurement")
    maps = np.memmap(folder/"ai.qp", dtype=np.int8, mode="r").reshape(len(rows), 68, 120)
    return source, shown, duplicates, encoded, sent, rows, maps


def inspect(folder, mode, repeat, picks, labels):
    source, shown, duplicates, encoded, sent, rows, maps = traces(folder, mode, TARGET)
    p95, frozen, exposure = display_grid(source, shown)
    counts = alignment(rows, maps, labels, exposure)
    visible = {i-LEAD for i in shown if FIRST <= i < AFTER}
    sampled = len(visible & picks)
    bits = sum(r["bytes"] for r in sent)*8
    elapsed = (source[AFTER]-source[FIRST])/1e6
    result = dict(mode=mode, repeat=repeat, visible=len(visible), duplicates=duplicates,
                  coverage=len(visible)/FRAMES, visible_samples=sampled, sample_coverage=sampled/len(picks),
                  actual_bps=bits/120, wall_seconds=elapsed, wall_bps=bits/elapsed,
                  age_p95_ms=p95, frozen_fraction=frozen, **roi_stats(counts.values()))
    for kind, group in counts.items():
        result.update({f"{kind}_{k}": v for k, v in roi_stats([group]).items()})
    return result, [r["frame"] for r in encoded], visible


def verify_markers(strips, ids):
    """Verify the complete 48-bit word including epoch and CRC, allowing gaps in content."""
    if strips.shape != (len(ids), 8, 288):
        raise ValueError("Incomplete decoded marker stream")
    words = (strips[:, 4, 3::6] > 127).astype(np.int64) @ (1 << np.arange(48, dtype=np.int64))
    bad = np.flatnonzero(words != [metrics.marker(i, 0) for i in ids])
    if len(bad):
        raise ValueError(f"Wrong pixel ID, epoch or CRC at content {ids[bad[0]]}")


def verify_recording(path, ids):
    """Read only the marker strips from a software decode of the recorded synthetic tape."""
    raw = subprocess.check_output([
        FFMPEG, "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
        "-hwaccel", "none", "-threads", "3", "-framerate", "30", "-i", path,
        "-vf", "extractplanes=y,crop=288:8:0:0", "-fps_mode", "passthrough",
        "-frames:v", str(len(ids)+1), "-pix_fmt", "gray", "-f", "rawvideo", "-"
    ], timeout=300)
    verify_markers(np.frombuffer(raw, np.uint8).reshape(-1, 8, 288), ids)


def score(quality, folder, ids, samples, recognizer):
    # FFmpeg's n is the zero-based AU index. It is neither the content ID nor the source frame.
    positions = {content: i for i, content in enumerate(ids)}
    indices = [positions[s["frame"]+LEAD] for s in samples]
    select = media.sample_selector([dict(frame=i+1) for i in indices])
    graph = ("[0:v]extractplanes=y,split=2[all][pick];[all]crop=288:8:0:0[markers];"
             f"[pick]select='{select}'[sample]")
    out = folder/"score"
    out.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=out) as work:
        strips, planes = Path(work)/"markers.y", Path(work)/"sample.y"
        subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-xerror", "-threads", "3",
                        "-framerate", "30", "-i", folder/"ai.h264", "-filter_complex", graph,
                        "-map", "[markers]", "-fps_mode", "passthrough", "-f", "rawvideo", strips,
                        "-map", "[sample]", "-fps_mode", "passthrough", "-f", "rawvideo", planes],
                       check=True, timeout=300)
        markers = np.fromfile(strips, np.uint8).reshape(-1, 8, 288)
        verify_markers(markers, ids)
        with planes.open("rb") as raw:
            for i in indices:
                y = np.fromfile(raw, np.uint8, W*H).reshape(H, W)
                if not np.array_equal(y[:8, :288], markers[i]):
                    raise ValueError(f"Wrong sampled picture at content {ids[i]}")
        result = score_stream(quality, out, samples, planes, recognizer)
        print(f"  replay {folder.name}: {len(ids)} verified, {len(samples)} scored", flush=True)
        return result


def pairs(trials):
    """Apply both 3% checks to each repeat, independent of the requested cap."""
    methods = [dict(target=TARGET, method=t["mode"], repeat=t["repeat"], actual_bps=t["actual_bps"])
               for t in trials]
    if len(methods) != 6:
        raise ValueError("Expected three off/apply pairs")
    for p in rate_pairs(methods, TARGET, MODES, 3, .03):
        yield dict(repeat=p["repeat"], off_bps=p["left_bps"], apply_bps=p["right_bps"],
                   gap=p["gap"], on_target=p["on_target"], comparable=p["comparable"])


def summarize(trials, scores):
    summary, motion = [], []
    for mode in MODES:
        group = [r for r in trials if r["mode"] == mode]
        if sorted(r["repeat"] for r in group) != [1, 2, 3]:
            raise ValueError(f"Incomplete {mode} replay triplet")
        rows = [s for t in group for s in scores[mode, t["repeat"]]]
        totals = {k: sum(r[k] for r in group) for k in ("visible", "duplicates", "visible_samples")}
        means = {k: sum(r[k] for r in group)/3
                 for k in ("coverage", "sample_coverage", "actual_bps", "frozen_fraction", "wall_seconds")}
        summary.append(dict(mode=mode, **totals, **means, age_p95_ms=median(r["age_p95_ms"] for r in group),
                            wall_bps=means["actual_bps"]*120/means["wall_seconds"],
                            **roi_stats(group), **scoring.aggregate(rows)))
        for kind in ("still", "scroll"):
            subset = [s for s in rows if s["motion"] == kind]
            stats = scoring.aggregate(subset) if subset else dict(
                samples=0, characters=0, errors=0, critical=0, critical_errors=0, cer=None, ssim=None, text_mse=None)
            motion.append(dict(mode=mode, motion=kind, **roi_stats(group, prefix=kind+"_"), **stats))
    checks = list(pairs(trials))
    return dict(trials=trials, summary=summary, motion=motion, pairs=checks, comparable=all(p["comparable"] for p in checks))


def run(root):
    cv2.setNumThreads(1)
    quality = root/"quality"
    config = data.checked_preset()
    manifest = data.read(quality/"manifest.json")
    recognizer = Recognizer(MODEL)
    if recognizer.digest != manifest["ocr"] or any(
            manifest[k] != v for k, v in data.fingerprints(config).items()):
        raise ValueError("Frozen input or OCR version changed")
    truth = quality/"reference/truth.json"
    if data.digest(truth) != data.read(quality/"inputs.json")["reference/truth.json"]:
        raise ValueError("Frozen sample truth changed")
    samples = data.read(truth)
    picks = {s["frame"] for s in samples}
    if len(picks) != 380 or [s["frame"] for s in samples] != [r["frame"] for _, r in timeline(config) if r["sample"]]:
        raise ValueError("Unexpected OCR schedule")
    labels = glyphs(config)
    trials, streams = [], {}
    common = set(range(WARM+1, WARM+FRAMES+1))
    for mode in MODES:
        for repeat in range(1, 4):
            folder = root/"replay"/f"{mode}-{repeat}"
            result, ids, visible = inspect(folder, mode, repeat, picks, labels)
            common.intersection_update(visible)
            trials.append(result)
            streams[mode, repeat] = folder, ids
    shared = [s for s in samples if s["frame"] in common]
    if not shared:
        raise ValueError("No OCR samples were presented in all six trials")
    media.write_csv(root/"replay/common.csv", [dict(frame=i, content=i+LEAD, sample=int(i in picks))
                                              for i in sorted(common)])
    with ThreadPoolExecutor(max_workers=2) as pool:
        jobs = {k: pool.submit(score, quality, folder, ids, shared, recognizer) for k, (folder, ids) in streams.items()}
        scores = {k: job.result() for k, job in jobs.items()}
    for trial in trials:
        trial.update(scoring.aggregate(scores[trial["mode"], trial["repeat"]]))
    result = summarize(trials, scores)
    result.update(frames=FRAMES, samples=len(picks), common_frames=len(common), common_samples=len(shared))
    media.write_csv(root/"replay.csv", trials)
    data.write(root/"replay.json", result)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path)
    run(parser.parse_args().run_dir.resolve())
