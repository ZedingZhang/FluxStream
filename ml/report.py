"""Reproduce the detector's mistakes before applying the encoding budget."""
import argparse
import csv
from pathlib import Path

import cv2
import numpy as np
from PIL import Image, ImageDraw, ImageFont
import torch

from . import data
from .model import counts, load_weights, select
from .render import Document, H, W
from .train import CAPS, load_split, predict, read_result

NAMES = {"zh": "中文", "code": "代码", "cad": "CAD", "mixed": "混合"}


def validation(prob, truth, categories, threshold):
    raw = prob >= threshold
    rows = []
    for cap in (None, *CAPS):
        chosen = raw if cap is None else np.stack([select(p, threshold, cap) for p in prob])
        for category in ("all", *NAMES):
            ids = np.flatnonzero(categories == category) if category != "all" else np.arange(len(raw))
            stats = counts(chosen[ids], truth[ids])
            missed = np.count_nonzero(raw[ids] & truth[ids] & (chosen[ids] == 0))
            rows.append(dict(cap=cap or "uncapped", category=category, frames=len(ids),
                             mean_blocks=chosen[ids].sum()/len(ids), **stats, budget_fn=int(missed)))
    return rows


def mistakes(prob, truth, categories, threshold):
    """Most confident FP and least confident FN per category, with stable raster ties."""
    for category in NAMES:
        frames = np.flatnonzero(categories == category)
        scores, ink = prob[frames], truth[frames].astype(bool)
        for kind, mask in (("FP", (scores >= threshold) & ~ink), ("FN", (scores < threshold) & ink)):
            if not mask.any():
                continue
            rank = scores if kind == "FP" else -scores
            k = np.argmax(np.where(mask, rank, -np.inf))
            i, y, x = np.unravel_index(k, scores.shape)
            yield kind, int(frames[i]), int(x), int(y)


def crop(plane, x, y):
    """Enlarge without interpolation. The final block row is only eight pixels tall."""
    left = min(max(16*x-64, 0), W-144)
    top = min(max(16*y-16, 0), H-48)
    patch = Image.fromarray(plane[top:top+48, left:left+144]).resize((288, 96), Image.Resampling.NEAREST)
    u, v = 2*(16*x-left), 2*(16*y-top)
    return patch, (u, v, u+31, v+2*min(16, H-16*y)-1)


def gallery(out, index, images, truth, prob, categories, threshold):
    canvas = Image.new("RGB", (1320, 894), "#f3f6fa")
    draw = ImageDraw.Draw(canvas)
    body = ImageFont.truetype(str(data.FONTS / "msyh.ttc"), 18)
    title = ImageFont.truetype(str(data.FONTS / "msyhbd.ttc"), 28)
    mono = ImageFont.truetype(str(data.FONTS / "consola.ttf"), 17)
    draw.text((36, 22), "文字块检测   /   验证集错误样例", "#152c44", title)
    draw.text((36, 68), f"阈值 {threshold:.2f}，未限制选区面积。每组左侧为原始亮度，右侧为字形掩码。"
              "彩框标出同一宏块，图像放大 2 倍。", "#455873", body)
    rows = []
    for kind, i, x, y in mistakes(prob, truth, categories, threshold):
        spec, t = index[i]
        plane, alpha, _ = Document(spec).frame(t)
        if not (np.array_equal(data.thumbnail(plane), images[i]) and np.array_equal(data.targets(alpha), truth[i])):
            raise ValueError("Reconstructed image or label does not match validation data")
        pixels = int(data.ink_counts(alpha)[y, x])
        category = spec["category"]
        score = float(prob[i, y, x])
        rows.append(dict(category=category, kind=kind, document=spec["id"], frame=t, x=x, y=y,
                         ink_pixels=pixels, area=128 if y == 67 else 256, target=int(truth[i, y, x]),
                         probability=score, threshold=threshold))
        a = 36 if kind == "FP" else 680
        b = 119 + 192*list(NAMES).index(category)
        color, name = ("#c94b13", "误检") if kind == "FP" else ("#126bb6", "漏检")
        draw.rounded_rectangle((a, b, a+604, b+174), 10, fill="#ffffff")
        draw.text((a+10, b+7), f"{NAMES[category]}   {name}", color, body)
        draw.text((a+153, b+10), f"P = {score:.5f}    ink = {pixels} px    ({x}, {y})", "#233950", mono)
        for j, source in enumerate((plane, (alpha >= 128).astype(np.uint8)*255)):
            patch, box = crop(source, x, y)
            left, top = a+10+296*j, b+40
            canvas.paste(patch, (left, top))
            u, v, right, bottom = box
            draw.rectangle((left+u-2, top+v-2, left+right+2, top+bottom+2), outline=color, width=2)
        draw.text((a+10, b+144), f"{spec['id']}    t = {t}", "#536782", mono)
    canvas.save(out / "errors.png")
    return rows


def report(dataset, training, out, device):
    cv2.setNumThreads(1)
    torch.set_num_threads(4)
    torch.backends.cudnn.allow_tf32 = False
    torch.use_deterministic_algorithms(True)
    config = data.checked_preset()
    result, weights = read_result(training, config)
    if result["dataset"] != data.digest(dataset / "manifest.json"):
        raise ValueError("Different validation dataset")
    images, truth = load_split(dataset, config, "validation", "cpu")
    prob = predict(load_weights(weights).to(device), images.to(device))
    index = list(data.sample_index(config, "validation"))
    categories = np.array([doc["category"] for doc, _ in index])
    threshold = result["threshold"]
    out.mkdir(parents=True, exist_ok=False)
    rows = validation(prob, truth.numpy(), categories, threshold)
    cases = gallery(out, index, images.numpy(), truth.numpy(), prob, categories, threshold)
    for name, entries in (("validation", rows), ("errors", cases)):
        with (out / f"{name}.csv").open("w", encoding="utf-8", newline="") as stream:
            if entries:
                writer = csv.DictWriter(stream, fieldnames=list(entries[0]))
                writer.writeheader()
                writer.writerows(entries)
    print(f"{len(index)} validation frames, {len(cases)} cases, F1 {rows[0]['f1']:.4%}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dataset", type=Path)
    parser.add_argument("training", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--device", choices=("cuda", "cpu"), default="cuda")
    args = parser.parse_args()
    report(args.dataset, args.training, args.out, args.device)
