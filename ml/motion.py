"""Measure stale text blocks when reusing W09 maps during validation scrolls."""
import argparse
from pathlib import Path

import numpy as np
import torch

from . import data
from .model import load_weights, normalize, select
from .render import Document


def signature(y):
    # Approximate the live BT.709 full-range signature from limited-range Y.
    limited = y[30::60, 30::60].astype(np.float32)
    return np.rint((limited - 16) * (255 / 219)).clip(0, 255).astype(np.int16)


@torch.inference_mode()
def sample():
    torch.set_num_threads(2)
    bundle = data.ROOT / "ml/weights/text-roi-v1"
    model = load_weights(bundle / "weights.npz")
    policy = data.read(bundle / "selection.json")
    for spec in data.documents(data.checked_preset(), "validation"):
        if spec["kind"] != "clip":
            continue
        doc = Document(spec)
        for t in range(0, 300, 30):
            y, alpha, _ = doc.frame(t)
            ref = signature(y)
            scores = model(normalize(torch.from_numpy(data.thumbnail(y)[None])))[0, 0].numpy()
            selected = select(scores, policy["threshold"], policy["cap"]).astype(bool)
            correct = selected & data.targets(alpha).astype(bool)
            peak = 0
            for shift in range(1, 5):  # 33 to 133 ms at 30 fps
                next_y, next_alpha, _ = doc.frame(t + shift)
                changes = np.count_nonzero(np.abs(signature(next_y) - ref) > 16)
                # A rejected result cannot become valid again during its lifetime.
                peak = max(peak, int(changes))
                lost = correct & ~data.targets(next_alpha).astype(bool)
                yield peak, int(correct.sum()), int(lost.sum())


def evaluate(rows, percent):
    kept = [r for r in rows if r[0] * 100 <= 576 * percent]
    correct = sum(r[1] for r in kept)
    lost = sum(r[2] for r in kept)
    return dict(limit_percent=percent, kept=len(kept), candidates=len(rows),
                originally_correct=correct, lost=lost, lost_fraction=lost / correct if correct else None)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    rows = list(sample())
    data.write(args.output, [evaluate(rows, p) for p in (5, 8, 10, 12, 15, 20, 100)])
