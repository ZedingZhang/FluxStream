"""Expand the frozen groups before sampling frames. W09 never renders the test split."""
import argparse
import csv
from functools import lru_cache
from hashlib import file_digest, sha256
from io import StringIO
import json
import os
from pathlib import Path

import cv2
import numpy as np
from PIL import ImageFont

ROOT = Path(__file__).resolve().parents[1]
PRESET = ROOT / "presets/text-roi.json"
W08 = ROOT / "presets/quality-baseline.json"
HOLDOUT = ROOT / "presets/text-roi-test.csv"
FONTS = Path(os.environ["WINDIR"]) / "Fonts"
SPLITS = ("train", "validation", "test")
COLUMNS = ("category", "template", "document", "font")


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write(path, data):
    path.write_text(json.dumps(data, indent=2, ensure_ascii=False, allow_nan=False) + "\n",
                    encoding="utf-8", newline="\n")


@lru_cache
def family(name):
    return ImageFont.truetype(str(FONTS / name), 16).getname()[0].casefold()


def validate_groups(config, prior):
    def groups(part):
        return [dict(zip(COLUMNS, row, strict=True)) for row in config[part]["groups"]]

    def keys(row):
        return (row["template"].casefold(), row["document"].casefold(), family(row["font"]))

    for i, split in enumerate(SPLITS):
        current = groups(split)
        if {r["category"] for r in current} != {"zh", "code", "cad", "mixed"}:
            raise ValueError(f"Missing category in {split}")
        earlier = [r for previous in SPLITS[:i] for r in groups(previous)]
        if split == "test":
            earlier += prior["development"]
        for a in current:
            for b in earlier:
                if any(x == y for x, y in zip(keys(a), keys(b))):
                    raise ValueError(f"Template, document or font family overlap in {split}")
    if groups("test") != prior["holdout"]:
        raise ValueError("W08 reserved groups changed")
    if (config["fps"], config["clip_seconds"], config["sample_step"]) != (30, 10, 10):
        raise ValueError("Expected 10 s clips at 30 Hz, sampled every 10 frames")


def documents(config, split):
    group = config[split]
    for kind, count in (("still", group["layouts"]), ("clip", group["clips"])):
        for i in range(count):
            row = dict(zip(COLUMNS, group["groups"][i % len(group["groups"])], strict=True))
            name = f"{split}-{kind}-{i:04}"
            seed = int(sha256(f"{config['seed']}:{name}".encode()).hexdigest()[:8], 16)
            yield dict(id=name, kind=kind, seed=seed, **row)


def manifest(config, split):
    output = StringIO()
    writer = csv.DictWriter(output, fieldnames=("id", "kind", "seed", *COLUMNS), lineterminator="\n")
    writer.writeheader()
    writer.writerows(documents(config, split))
    return output.getvalue()


def checked_preset():
    config = read(PRESET)
    validate_groups(config, read(W08))
    if manifest(config, "test") != HOLDOUT.read_text(encoding="utf-8"):
        raise ValueError("Held-out manifest changed")
    seeds = [r["seed"] for split in SPLITS for r in documents(config, split)]
    if len(seeds) != len(set(seeds)):
        raise ValueError("Repeated document seed")
    return config


def thumbnail(y):
    """2x2 box average in limited range, then pad four rows with video black."""
    if y.shape != (1080, 1920) or y.dtype != np.uint8:
        raise ValueError("Expected a 1080p uint8 luma plane")
    half = cv2.resize(y, (960, 540), interpolation=cv2.INTER_AREA)
    return cv2.copyMakeBorder(half, 0, 4, 0, 0, cv2.BORDER_CONSTANT, value=16)


def ink_counts(alpha):
    """Count real glyph pixels in each visible block, excluding bottom padding."""
    if alpha.shape != (1080, 1920) or alpha.dtype != np.uint8:
        raise ValueError("Expected a 1080p glyph alpha plane")
    ink = np.pad(alpha >= 128, ((0, 8), (0, 0)))
    return ink.reshape(68, 16, 120, 16).sum((1, 3), dtype=np.int32)


def targets(alpha):
    """At least 2% glyph ink (alpha >= 128) in each block's visible area."""
    counts = ink_counts(alpha)
    counts[-1] *= 2  # The bottom block row has only 8 real scanlines.
    return (counts * 100 >= 2 * 256).astype(np.uint8)


def sample_index(config, split):
    if split not in ("train", "validation"):
        raise ValueError("Only train and validation may be rendered during development")
    for doc in documents(config, split):
        stop = config["clip_seconds"] * config["fps"] if doc["kind"] == "clip" else 1
        for t in range(0, stop, config["sample_step"]):
            yield doc, t


def build(out):
    from .render import Document
    config = checked_preset()
    out.mkdir(parents=True, exist_ok=False)
    meta = fingerprints(config)
    meta["samples"] = {}
    seen = set()
    for part in ("train", "validation"):
        index = list(sample_index(config, part))
        print(f"Generating {len(index)} {part} samples", flush=True)
        n = len(index)
        images = np.lib.format.open_memmap(out / f"{part}-y.npy", "w+", np.uint8, (n, 544, 960))
        labels = np.lib.format.open_memmap(out / f"{part}-mask.npy", "w+", np.uint8, (n, 68, 120))
        with (out / f"{part}.csv").open("w", newline="", encoding="utf-8") as stream:
            writer = csv.writer(stream)
            writer.writerow(("id", "frame", "category", "positive_blocks", "thumbnail_sha256"))
            for i, (spec, t) in enumerate(index):
                if t == 0:
                    doc = Document(spec)
                y, alpha, _ = doc.frame(t)
                images[i], labels[i] = thumbnail(y), targets(alpha)
                signature = sha256(images[i]).hexdigest()
                if signature in seen:
                    raise ValueError(f"Duplicate image at {spec['id']} frame {t}")
                seen.add(signature)
                writer.writerow((spec["id"], t, spec["category"], labels[i].sum(), signature))
                if (i+1) % 250 == 0:
                    print(f"  {part} {i+1}/{n}", flush=True)
        images.flush()
        labels.flush()
        meta["samples"][part] = n
    meta["files"] = {p.name: digest(p) for p in sorted(out.iterdir()) if p.is_file()}
    write(out / "manifest.json", meta)


def fingerprints(config):
    return dict(preset=digest(PRESET), holdout=digest(HOLDOUT), renderer=digest(ROOT / "ml/render.py"),
                fonts={row[-1]: digest(FONTS / row[-1]) for split in SPLITS for row in config[split]["groups"]})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    cv2.setNumThreads(1)
    build(parser.parse_args().out)
