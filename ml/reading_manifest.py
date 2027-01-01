"""Freeze v2 once, without OCR. Subsequent checks only read the sealed CSV and hashes."""
import argparse
import csv
from hashlib import sha256
import json
from pathlib import Path
import platform
import sys

import cv2
import numpy as np
import PIL

from . import data, reading
from .render import Document, H, TOP

sys.path.insert(0, str(data.ROOT / "tools/quality"))
from scenes import sample_truth

SPLITS = ("dev", "sealed")
LOCK = "reading-v2-lock.json"
FILES = {split: f"reading-v2-{split}.csv" for split in SPLITS}
HASHES = ("text_sha256", "image_sha256", "truth_sha256")


def packed(value):
    return json.dumps(value, separators=(",", ":"), ensure_ascii=False, allow_nan=False).encode()


def identity(items):
    return sha256(b"".join(sorted(items))).hexdigest()


def validate_groups(parts, old):
    ids, seeds, templates, names = set(), {data.read(data.W08)["seed"]}, set(), set()
    fonts = set()
    for doc in [*old, *data.read(data.W08)["development"]]:
        ids.add(doc.get("id", doc["document"]).casefold())
        seeds.add(doc.get("seed"))
        templates.add(doc["template"].casefold())
        names.add(doc["document"].casefold())
        fonts.add(data.family(doc["font"]))

    previous, reused = set(), {}
    for split in SPLITS:
        current = parts[split]
        expected = [(category, "still") for _ in range(75) for category in reading.CATEGORIES]
        expected += [(category, motion) for motion in reading.CLIPS for category in reading.CATEGORIES]
        if [(d["category"], d["motion"]) for d in current] != expected:
            raise ValueError(f"Incorrect coverage or document order in {split}")
        for doc in current:
            key = doc["id"].casefold()
            if key in ids:
                raise ValueError("Duplicate document ID")
            ids.add(key)
            for seed in (doc["seed"], *doc["page_seeds"]):
                if seed in seeds:
                    raise ValueError("Duplicate document or page seed")
                seeds.add(seed)
        for field, seen in (("template", templates), ("document", names)):
            values = {d[field].casefold() for d in current}
            if values & seen or len(values) != len(reading.CATEGORIES):
                raise ValueError(f"Overlapping {field} groups in {split}")
            seen.update(values)
        families = {data.family(d["font"]) for d in current}
        if previous & families:
            raise ValueError("Overlapping font families between dev and sealed")
        previous.update(families)
        reused[split] = sorted(fonts & families)
    return reused


def inputs():
    config, old = data.read(reading.PRESET), data.checked_preset()
    if (config["version"], config["fps"], config["clip_seconds"], config["lines_per_sample"]) != (2, 30, 10, 8):
        raise ValueError("Expected v2, 1080p30, 10 s, eight OCR lines")
    prior = [d for split in data.SPLITS for d in data.documents(old, split)]
    parts = {s: list(reading.documents(config, s)) for s in SPLITS}
    reused = validate_groups(parts, prior)
    fonts = {d["font"] for group in [prior, *parts.values()] for d in group}
    sources = [data.PRESET, data.HOLDOUT, data.W08, reading.PRESET, Path(__file__),
               data.ROOT / "ml/data.py", data.ROOT / "ml/render.py", data.ROOT / "ml/reading.py",
               data.ROOT / "tools/quality/scenes.py"]
    fingerprint = dict(
        python=platform.python_version(), numpy=np.__version__, opencv=cv2.__version__, pillow=PIL.__version__,
        sources={p.relative_to(data.ROOT).as_posix(): data.digest(p) for p in sources},
        fonts={f: dict(family=data.family(f), sha256=data.digest(data.FONTS / f)) for f in sorted(fonts)},
        reused_from_v1=reused)
    return config, parts, prior, fingerprint


def legacy_hashes(prior):
    """Hash the W09 train/validation samples and W11 regression pictures before stamping."""
    texts = {sha256(s.encode()).digest() for g in data.read(data.W08)["development"] for s in g["lines"]}
    images = set()
    for doc in prior:
        page = Document(doc)
        times = range(0, 300, 10) if doc["kind"] == "clip" else [0]
        if doc["kind"] == "clip" and doc["id"].startswith("test-"):
            times = reading.sample_times(dict(doc, motion="scroll"))
        for t in times:
            y, _, labels = page.frame(t)
            images.add(sha256(y).digest())
            texts.update(sha256(line[-1].encode()).digest() for line in labels)
    return texts, images


def extend_unique(seen, texts, images):
    # Repeated stopped frames within one clip are intentional.
    for prior, current, field in zip(seen, (texts, images), ("line text", "pixels"), strict=True):
        if prior & current:
            raise ValueError(f"Duplicate {field} across documents")
        prior.update(current)


def scan(config, docs, seen, collect=None):
    """Digest whole sampled frames and every visible label, including lines outside OCR."""
    px, py = config["selection_margin"]
    selection = dict(crop_padding=(px, py), lines_per_sample=config["lines_per_sample"])
    ordinal = 0
    rows = []
    for doc in docs:
        if collect is not None and not doc["id"].startswith("dev-"):
            raise ValueError("Only development samples can be collected")
        seq = reading.Sequence(doc)
        texts, images = set(), set()
        pixels, truth = sha256(), sha256()
        times = reading.sample_times(doc)
        for t in times:
            y, alpha, labels = seq.frame(t)
            padded = sample_truth(labels, selection, ordinal, top=TOP, bottom=H)
            lines = [(l+px, u+py, r-px, b-py, s) for l, u, r, b, s in padded]
            signature = sha256(y).digest()
            images.add(signature)
            texts.update(sha256(line[-1].encode()).digest() for line in labels)
            pixels.update(signature)
            truth.update(sha256(alpha).digest())
            truth.update(packed([t, labels, lines]))
            if collect is not None:
                collect(doc, t, y, lines)
            ordinal += 1
        extend_unique(seen, texts, images)
        rows.append(dict(**doc, samples=len(times), text_sha256=identity(texts),
                         image_sha256=pixels.hexdigest(), truth_sha256=truth.hexdigest()))
    return rows


def freeze(out):
    config, parts, prior, fingerprint = inputs()
    out.mkdir(parents=True, exist_ok=False)
    print("Auditing v1 inputs, including the W11 regression manifest", flush=True)
    seen = legacy_hashes(prior)
    audit = {"v1": dict(unique_lines=len(seen[0]), unique_images=len(seen[1]))}
    for split, docs in parts.items():
        print(f"Hashing {split} without recognition", flush=True)
        before = [len(s) for s in seen]
        rows = scan(config, docs, seen)
        path = out / FILES[split]
        with path.open("x", encoding="utf-8", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=list(rows[0]), lineterminator="\n")
            writer.writeheader()
            writer.writerows(rows)
        audit[split] = dict(sha256=data.digest(path), documents=len(rows), samples=sum(r["samples"] for r in rows),
                            unique_lines=len(seen[0])-before[0], unique_images=len(seen[1])-before[1])
    data.write(out / LOCK, dict(inputs=fingerprint, audit=audit))


def checked_manifest(root, expected_digest):
    """Verify the frozen inputs before serving any development documents."""
    if data.digest(root / LOCK) != expected_digest:
        raise ValueError("Corpus lock changed")
    lock = data.read(root / LOCK)
    config, parts, _, fingerprint = inputs()
    if lock["inputs"] != fingerprint:
        raise ValueError("Renderer, corpus preset, fonts or environment changed")
    seen = {k: set() for k in HASHES}
    for split, docs in parts.items():
        path = root / FILES[split]
        if data.digest(path) != lock["audit"][split]["sha256"]:
            raise ValueError(f"Changed manifest for {split}")
        with path.open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream))
        for row, doc in zip(rows, docs, strict=True):
            if any(row[k] != str(v) for k, v in doc.items()) or int(row["samples"]) != len(reading.sample_times(doc)):
                raise ValueError(f"Document mismatch for {split}")
            for key in HASHES:
                if len(bytes.fromhex(row[key])) != 32 or row[key] in seen[key]:
                    raise ValueError(f"Invalid or duplicate {key}")
                seen[key].add(row[key])
        if split == "dev":
            expected = rows
    return config, parts["dev"], expected


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("new_directory", type=Path)
    cv2.setNumThreads(1)
    freeze(parser.parse_args().new_directory)
