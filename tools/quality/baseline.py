"""Run the W08 offline experiment once, in a fresh lab directory."""
import argparse
import json
from pathlib import Path
import shutil
import sys

import cv2
import numpy as np
import onnxruntime as ort
import PIL

# The isolated embedded interpreter intentionally doesn't add the script directory.
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import decision
import media
from ocr import Recognizer
import scenes
import scoring


def record_inputs(run, ffmpeg, recognizer):
    path = run / "manifest.json"
    manifest = json.loads(path.read_text(encoding="utf-8"))
    frozen = run / "preset.json"
    shutil.copyfile(HERE.parents[1] / "presets/quality-baseline.json", frozen)
    preset = scenes.load_preset(frozen)
    if (manifest["case"] != "quality-baseline" or manifest["seed"] != preset["seed"]
            or manifest["seconds"] != len(preset["development"]) * preset["document_seconds"]
            or manifest["trials"] != preset["trials"] or recognizer.digest != preset["model_sha256"]):
        raise ValueError("Manifest or OCR model differs from the fixed quality preset")
    manifest["quality"] = dict(
        preset_sha256=media.digest(frozen), model_sha256=recognizer.digest,
        ffmpeg_sha256=media.digest(ffmpeg), fonts=scenes.typography(preset),
        scripts={p.name: media.digest(p) for p in sorted(HERE.glob("*.py"))
                 if p.name not in {"report.py", "gallery.py"}},
        versions=dict(python=sys.version.split()[0], numpy=np.__version__, opencv=cv2.__version__,
                      pillow=PIL.__version__, onnxruntime=ort.__version__))
    media.write_json(path, manifest)
    return preset


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("run", "host", "ffmpeg"):
        parser.add_argument("--" + arg, type=Path, required=True)
    args = parser.parse_args()
    run = args.run.resolve()
    if (run / "preset.json").exists() or (run / "streams").exists():
        raise ValueError("Please use a fresh run directory")
    cv2.setNumThreads(1)
    recognizer = Recognizer()
    preset = record_inputs(run, args.ffmpeg, recognizer)
    try:
        frames, samples = media.prepare(run, preset)
        reference = scoring.measure(run, run / "reference", samples, recognizer)
        original = scoring.aggregate(reference)
        print(f"  source CER {original['cer']:.3%} on {original['characters']} characters")
        trials = media.encode_trials(args.host, run, preset, frames)
    finally:
        # Keep bitstreams, source hashes and diagnostics, including on failed trials.
        for name in ("source.nv12", "sobel.mask", "oracle.mask", "sobel.qp", "oracle.qp"):
            (run / "streams" / name).unlink(missing_ok=True)
    scores = scoring.evaluate(run, args.ffmpeg, preset, frames, samples, trials, recognizer)
    result, _ = decision.decide(run, preset, reference, trials, scores)
    if result["route"] == "receiver_restoration":
        result["receiver"] = decision.receiver_pairs(run, result, samples, trials, recognizer)
    media.write_json(run / "metrics.json", result)
    print("  route", result["route"])


if __name__ == "__main__":
    main()
