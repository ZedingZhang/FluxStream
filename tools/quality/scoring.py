"""Measure recognized text and background fidelity on exactly the sampled frames."""
from collections import defaultdict

import cv2
import numpy as np

from media import decode, digest, frame_path, save_y, write_csv, write_json
from metrics import CRITICAL, background_ssim, cer, edits, text_mask
from scenes import W, H, TOP


def load_y(path):
    y = cv2.imdecode(np.fromfile(path, np.uint8), cv2.IMREAD_GRAYSCALE)
    if y is None or y.shape != (H, W):
        raise ValueError(f"Bad luma plane {path}")
    return y


def sharpen(y):
    blur = cv2.GaussianBlur(y, (0, 0), 1.0)
    return np.clip(cv2.addWeighted(y, 1.5, blur, -0.5, 0), 16, 235)


def reference_errors(truth, prediction):
    """Score every character, removing ASCII spaces only for the diagnostic counts."""
    errors, count, critical_errors = edits(truth, prediction, trim=False)
    no_space_errors, no_space_count, _ = edits(truth.replace(" ", ""), prediction.replace(" ", ""), trim=False)
    space_only = errors > 0 and no_space_errors == 0
    return dict(errors=errors, characters=count, critical_errors=critical_errors,
                critical=sum(c in CRITICAL for c in truth),
                no_space_errors=no_space_errors, no_space_characters=no_space_count,
                space_only_lines=int(space_only),
                missing_space_lines=int(space_only and count - len(prediction) == errors))


def reference_crops(y, lines, padding):
    """Pad half-open ink bounds without clipping or wrapping at image edges."""
    if not isinstance(y, np.ndarray) or y.ndim != 2 or y.dtype != np.uint8:
        raise ValueError("Expected a uint8 luma plane")
    if (not isinstance(padding, (tuple, list)) or len(padding) != 2
            or any(type(v) is not int or v < 0 for v in padding)):
        raise ValueError("Expected two nonnegative integers for crop padding")
    px, py = padding
    h, w = y.shape
    crops = []
    for x0, y0, x1, y1, _ in lines:
        if (any(type(v) is not int for v in (x0, y0, x1, y1))
                or not (px <= x0 < x1 <= w - px and py <= y0 < y1 <= h - py)):
            raise ValueError("Invalid or out-of-bounds reference crop")
        crops.append(y[y0-py:y1+py, x0-px:x1+px])
    return crops


def measure(run, folder, samples, recognizer, *, stream=None, decoded=None, top=TOP):
    """Ground truth comes from the renderer, including the uncompressed control."""
    refs = run / "reference"
    frames, details = [], []
    for sample in samples:
        frame = sample["frame"]
        original = load_y(frame_path(refs, frame))
        if folder == refs:
            y = original
            ssim, mse = 1., 0.
        else:
            if stream is not None:
                y = np.fromfile(stream, np.uint8, count=H*W).reshape(H, W)
            else:
                y = sharpen(load_y(frame_path(decoded, frame)))
            save_y(frame_path(folder, frame), y)
            boxes = sample["boxes"]
            ssim = background_ssim(original, y, boxes, top)
            pixels = text_mask(original.shape, boxes)
            mse = cv2.norm(original, y, cv2.NORM_L2SQR, mask=pixels) / cv2.countNonZero(pixels)
        crops = [y[top:bottom, left:right] for left, top, right, bottom, _ in sample["lines"]]
        stats = dict(frame=frame, category=sample["category"], motion=sample["motion"],
                     errors=0, characters=0, critical_errors=0, critical=0, ssim=ssim, text_mse=mse)
        for i, (line, text) in enumerate(zip(sample["lines"], recognizer.read(crops), strict=True)):
            ref = line[-1]
            errors, count, critical = edits(ref, text)
            stats["errors"] += errors
            stats["characters"] += count
            stats["critical_errors"] += critical
            stats["critical"] += sum(c in CRITICAL for c in ref)
            details.append(dict(frame=frame, line=i, truth=ref, prediction=text,
                                errors=errors, critical_errors=critical))
        frames.append(stats)
    write_csv(folder / "scores.csv", frames)
    write_json(folder / "ocr.json", details)
    return frames


def aggregate(rows):
    if not rows:
        raise ValueError("Missing quality samples")
    total = {k: sum(r[k] for r in rows) for k in ("errors", "characters", "critical_errors", "critical")}
    total["cer"] = cer(total["errors"], total["characters"])
    if total["cer"] is None:
        raise ValueError("No ground-truth characters")
    total["ssim"] = sum(r["ssim"] for r in rows) / len(rows)
    total["text_mse"] = sum(r["text_mse"] for r in rows) / len(rows)
    total["samples"] = len(rows)
    return total


def by_scene(rows):
    groups = defaultdict(list)
    for row in rows:
        groups[row["category"], row["motion"]].append(row)
    return [dict(category=key[0], motion=key[1], **aggregate(group)) for key, group in groups.items()]


def evaluate(run, ffmpeg, preset, frames, samples, trials, recognizer, *, top=TOP):
    """Decode every trial. Only reuse OCR and SSIM for byte-identical sampled Y."""
    cache = {}
    for trial in trials:
        folder = run / "streams" / trial["trial"]
        if digest(folder / "video.h264") != trial["video_sha256"]:
            raise ValueError(f"Bitstream changed since encoding: {folder}")
        path, info = decode(ffmpeg, folder, preset, frames, samples)
        signature = info["sample_sha256"]
        if signature not in cache:
            with path.open("rb") as raw:
                rows = measure(run, folder, samples, recognizer, stream=raw, top=top)
            cache[signature] = (trial["trial"], rows)
        score_id, rows = cache[signature]
        trial.update(info, scores_from=score_id, **aggregate(rows))
        path.unlink()
        print(f"  {trial['trial']}: {info['decoded']} IDs, CER {trial['cer']:.3%}, "
              f"background SSIM {trial['ssim']:.5f}", flush=True)
        write_csv(run / "scores.csv", [r for r in trials if "cer" in r])
    return {name: rows for name, rows in cache.values()}
