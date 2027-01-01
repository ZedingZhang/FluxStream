"""CPU-only W15 reference quality check. No holdout scoring or split selector."""
import argparse
from collections import defaultdict
from hashlib import sha256
from pathlib import Path

import cv2
import onnxruntime as ort

from . import data, reading, reference_report
from .reading_manifest import checked_manifest, packed, scan

from media import save_y, write_csv
from ocr import Recognizer
from scoring import reference_crops, reference_errors

ROOT = reading.PRESET.parent
RULES = ROOT / "reading-ocr-v2.json"
MODEL = data.ROOT / "out/tools/quality/python/recognizer.onnx"


def prepare(root, lock_digest):
    """Verify all inputs twice before handing development crops to the recognizer."""
    config, docs, expected = checked_manifest(root, lock_digest)
    margin = config["selection_margin"]
    truth, crops = [], []

    def collect(doc, t, y, lines):
        for i, (line, crop) in enumerate(zip(lines, reference_crops(y, lines, margin), strict=True)):
            truth.append(dict(document=doc["id"], category=doc["category"], motion=doc["motion"],
                              frame=t, line=i, box=list(line[:4]), truth=line[-1]))
            crops.append(crop.copy())

    passes = []
    for i in range(2):
        rows = scan(config, docs, (set(), set()), collect if i == 0 else None)
        for actual, frozen in zip(rows, expected, strict=True):
            if {k: str(v) for k, v in actual.items()} != frozen:
                raise ValueError(f"Sample or annotation mismatch at {actual['id']}")
        passes.append({k: sha256(packed([r[k] for r in rows])).hexdigest()
                       for k in ("image_sha256", "truth_sha256")})
        print(f"Dev render {i+1}: {len(rows)} documents, {sum(r['samples'] for r in rows)} frames", flush=True)
    return truth, crops, margin, passes


def recognize(reader, crops, margin, padding, width_percent, split_words=False):
    dx, dy = (a-b for a, b in zip(margin, padding, strict=True))
    if min(dx, dy, *padding) < 0:
        raise ValueError("Crop outside frozen selection margin")
    views = [c[dy:c.shape[0]-dy, dx:c.shape[1]-dx] for c in crops]
    return reader.read_reference(views, padding=padding, width_percent=width_percent, split_words=split_words)


def scores(truth, predictions):
    """Compute CER from integer edit counts. No averaging line or category rates."""
    groups = defaultdict(lambda: defaultdict(int))
    errors = []
    for i, (item, text) in enumerate(zip(truth, predictions, strict=True)):
        values = reference_errors(item["truth"], text)
        category, motion = item["category"], item["motion"]
        if values["errors"]:
            errors.append(dict(index=i, **item, prediction=text, **values))
        section = "main" if motion in ("still", "scroll") else "events"
        for key in (("all", "all"), (category, "all"), ("all", section), (category, section),
                    ("all", motion), (category, motion)):
            group = groups[key]
            group["lines"] += 1
            for name, value in values.items():
                group[name] += value
    rows = []
    for (category, motion), counts in groups.items():
        rows.append(dict(category=category, motion=motion, **counts,
                         cer=counts["errors"]/counts["characters"],
                         no_space_cer=counts["no_space_errors"]/counts["no_space_characters"]))
    return rows, errors


def gate(rows, scope="all"):
    """Use only strict, character-weighted counts. W11 limits are inclusive."""
    totals = {r["category"]: r for r in rows if r["motion"] == scope}
    if set(totals) != {"all", *reading.CATEGORIES}:
        raise ValueError("Missing reference category")
    for key in ("lines", "characters", "errors"):
        if sum(totals[c][key] for c in reading.CATEGORIES) != totals["all"][key]:
            raise ValueError("Inconsistent reference totals")
    failed = []
    for category, row in totals.items():
        if row["lines"] <= 0 or row["characters"] <= 0 or row["errors"] < 0:
            raise ValueError("Invalid reference counts")
        if 100*row["errors"] > (3 if category == "all" else 6)*row["characters"]:
            failed.append(category)
    return dict(passed=not failed, failed=failed)


def verify_profiles(rules):
    """The control is fixed. Change one input dimension at a time on the same lines."""
    control = dict(padding=[4, 3], width_percent=100)
    trials = rules["profiles"]
    if (rules["version"] != 2 or trials.get("control") != control or rules["selected"] not in trials
            or rules["limits_percent"] != dict(total=3, category=6)):
        raise ValueError("Unrecognized reference rules or limits")
    for name, profile in trials.items():
        padding = profile["padding"]
        width = profile["width_percent"]
        if (len(padding) != 2 or any(type(v) is not int or v < 0 for v in padding)
                or type(width) is not int or not 50 <= width <= 200):
            raise ValueError("Invalid OCR geometry")
        split = profile.get("split_words", False)
        changes = sum(a != b for a, b in zip([*padding, width, split], [4, 3, 100, False], strict=True))
        if type(split) is not bool or (name != "control" and changes != 1):
            raise ValueError("Each OCR trial must change one variable")


def scoring_inputs():
    files = ["ml/reference.py", "ml/reference_report.py", "tools/quality/ocr.py",
             "tools/quality/scoring.py", "tools/quality/metrics.py", "tools/quality/media.py"]
    return dict(rules_sha256=data.digest(RULES), model_sha256=data.digest(MODEL),
                scoring={p: data.digest(data.ROOT / p) for p in files})


def run(directory, *, compare=False):
    if not directory.is_dir() or any(directory.iterdir()):
        raise ValueError("Expected an empty run directory")
    cv2.setNumThreads(1)
    initial = scoring_inputs()
    rules = data.read(RULES)
    verify_profiles(rules)
    selected = rules["selected"]
    if (initial["model_sha256"] != data.read(data.W08)["model_sha256"]
            or ort.__version__ != rules["onnxruntime"]):
        raise ValueError("Unexpected PP-OCR model or runtime")
    truth, crops, margin, passes = prepare(ROOT, rules["corpus_sha256"])
    data.write(directory / "truth.json", truth)
    reader = Recognizer(MODEL)
    if reader.digest != initial["model_sha256"]:
        raise ValueError("OCR model changed during rendering")
    results, mistakes, predictions, checks = [], {}, {}, {}
    for name, profile in rules["profiles"].items():
        if not compare and name != selected:
            continue
        print(f"Recognizing {len(crops)} lines with {name}", flush=True)
        predictions[name] = recognize(reader, crops, margin, **profile)
        rows, errors = scores(truth, predictions[name])
        mistakes[name] = errors
        results.extend(dict(profile=name, **r) for r in rows)
        checks[name] = dict(all=gate(rows), main=gate(rows, "main"))
        print(f"  CER {rows[0]['cer']:.3%}, {len(errors)} incorrect lines", flush=True)
    # Preserve raw predictions, including all failed profiles. One original per
    # sampled line, even when it failed under more than one setting.
    originals = directory / "originals"
    originals.mkdir()
    for i in sorted({e["index"] for group in mistakes.values() for e in group}):
        save_y(originals / f"{i:04}.png", crops[i])
    data.write(directory / "predictions.json", predictions)
    data.write(directory / "errors.json", mistakes)
    write_csv(directory / "scores.csv", results, lineterminator="\n")
    reference_report.review_sheet(directory, truth, crops, predictions, mistakes[selected], selected)
    # Recheck the loaded inputs after the long OCR pass. Keep evidence on drift,
    # but never publish a successful manifest for multiple input versions.
    if scoring_inputs() != initial:
        raise ValueError("Scoring inputs changed during recognition")
    checked_manifest(ROOT, rules["corpus_sha256"])
    passed = all(g["passed"] for g in checks[selected].values())
    summary = dict(selected=selected, source_passed=passed, quality_decision=None, checks=checks,
                   frames=len(truth)//8, lines=len(truth), renders=passes)
    reference_report.markdown(directory, summary, results)
    data.write(directory / "manifest.json", dict(
        case="reference-check", split="dev", onnxruntime=ort.__version__, rules=rules, **initial,
        artifacts={p.name: data.digest(p) for p in sorted(directory.iterdir()) if p.is_file()},
        **summary))
    if not passed:
        raise ValueError("Reference CER over limit. Raw results retained, quality decision withheld")
    print(f"Reference gate passed: {directory / 'report.md'}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path)
    parser.add_argument("--compare", action="store_true", help="Also reproduce the frozen controls")
    args = parser.parse_args()
    args.run_dir.mkdir(parents=True, exist_ok=True)
    run(args.run_dir, compare=args.compare)
