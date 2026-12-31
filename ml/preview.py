"""Inspect saved encoder decisions on decoded frames from the synthetic RTC canvas."""
import argparse
import csv
from pathlib import Path

import cv2
import numpy as np


def overlay(image, qp):
    if image.shape != (1080, 1920, 3) or qp.shape != (68, 120) or not np.isin(qp, [-5, 0]).all():
        raise ValueError("Expected a 1080p canvas and a signed W10 QP map")
    active = np.repeat(np.repeat(qp == -5, 16, axis=0), 16, axis=1)[:1080]
    view = image.copy()
    view[active] = .65 * image[active] + .35 * np.array([20, 185, 255])
    return view


def preview(directory, frames):
    with (directory / "ai.csv").open(encoding="utf8") as file:
        rows = list(csv.DictReader(file))
    raw = np.memmap(directory / "ai.qp", dtype=np.int8, mode="r")
    maps = raw.reshape(len(rows), 68, 120)
    if not frames:
        first = next((row for row in rows if int(row["blocks"])), None)
        if not first:
            raise ValueError("No active selection. Pass a frame ID to inspect a fallback.")
        frames = {int(first["frame"])}
    if not frames <= {int(row["frame"]) for row in rows}:
        raise ValueError("Pick encoded frame IDs from ai.csv")
    video = cv2.VideoCapture(str(directory / "ai.h264"), cv2.CAP_FFMPEG)
    try:
        for row, qp in zip(rows, maps):
            number = int(row["frame"])
            ok, image = video.read()
            if not ok:
                raise ValueError(f"Missing picture for {number}")
            if number not in frames:
                continue
            # The canvas carries its frame ID in 32 six-pixel cells, LSB first.
            marker = sum(int(g > 127) << i for i, g in enumerate(image[4, 3:192:6, 1]))
            if marker != number or np.count_nonzero(qp) != int(row["blocks"]):
                raise ValueError(f"Unmatched picture or QP data at {number}")
            path = directory / f"roi-{number}-{row['reason']}.png"
            if not cv2.imwrite(str(path), overlay(image, qp)):
                raise OSError(path)
            print(f"{path}  source={row['source']}  age={row['age_us']} us  blocks={row['blocks']}")
            frames.remove(number)
            if not frames:
                return
    finally:
        video.release()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("frames", nargs="*", type=int, help="frame IDs in ai.csv (default first active map)")
    args = parser.parse_args()
    preview(args.directory, set(args.frames))
