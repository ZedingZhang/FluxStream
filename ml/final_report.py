"""Assemble a portable offline report with only synthetic crops and measured quantities."""
import argparse
import base64
import csv
import json
from pathlib import Path

from . import data


def compact_timeline(rows):
    series = {}
    for row in rows:
        key = f"{row['rate']}-{row['mode']}-{row['repeat']}"
        values = series.setdefault(key, [])
        if row["second"] != len(values):
            raise ValueError("Non-contiguous presentation trace")
        values.append([row["capture_p95"], row["fps"], row["actual_bps"]])
    if not series or any(len(trace) != 120 for trace in series.values()):
        raise ValueError("Incomplete presentation trace")
    return series


def missing_spaces(lines, categories):
    """Attribute only pure ASCII space omissions. Leave the original CER untouched."""
    counts = dict.fromkeys(categories.values(), 0)
    for line in lines:
        truth = line["truth"].strip(" ")
        text = line["prediction"].strip(" ")
        if (line["errors"] and len(truth)-len(text) == line["errors"]
                and truth.replace(" ", "") == text.replace(" ", "")):
            counts[categories[line["frame"]]] += line["errors"]
    return counts


def check_replay(result, playback, run, inputs):
    expected = {(mode, repeat) for mode in ("off", "apply") for repeat in range(1, 4)}
    trials = result["trials"]
    if (playback["plan_sha256"].lower() != run["text-roi.plan"]
            or playback["source_sha256"] != inputs["streams/source.nv12"]
            or len(trials) != 6 or {(r["mode"], r["repeat"]) for r in trials} != expected
            or not 0 < result["common_samples"] <= result["samples"]
            or any(r["samples"] != result["common_samples"] for r in trials)):
        raise ValueError("Incomplete or inconsistent WebRTC sample comparison")


def payload(root):
    env = data.read(root/"manifest.json")
    run = data.read(root/"quality/manifest.json")
    if env["plan_sha256"].lower() != run["text-roi.plan"]:
        raise ValueError("Live and quality TensorRT plans differ")
    live = data.read(root/"live.json")
    live["timeline"] = compact_timeline(live["timeline"])
    quality = data.read(root/"quality.json")
    refs = root/"quality/reference"
    categories = {r["frame"]: r["category"] for r in data.read(refs/"truth.json")}
    quality["source"]["missing_spaces"] = missing_spaces(data.read(refs/"ocr.json"), categories)
    formats = data.read(root/"formats.json")
    playback = data.read(root/"replay/manifest.json")
    replay = data.read(root/"replay.json")
    check_replay(replay, playback, run, data.read(root/"quality/inputs.json"))
    diagnostic = root/"quality/diagnostic/diagnostic.json"
    with (root/"paths.csv").open(encoding="utf-8", newline="") as stream:
        paths = list(csv.DictReader(stream))
    methods = {"plain", "aq", "sobel", "oracle", "ai", "reuse"}
    expected = {(target, method, repeat) for target in (2000000, 4000000, 8000000)
                for method in methods for repeat in (1, 2, 3)}
    if (len(paths) != 9 or len(formats["trials"]) != 18 or len(quality["trials"]) != len(expected)
            or {(t["target"], t["method"], t["repeat"]) for t in quality["trials"]} != expected
            or len(live["steps"]) != 9 or len(live["trials"]) != len(live["timeline"])
            or len(quality["pairs"]) != 135 or len(formats["pairs"]) != 18):
        raise ValueError("Incomplete final matrix")
    hardware = {k: env[k] for k in ("gpu_id", "driver", "cpu", "preset", "seed", "host_sha256",
                                     "viewer_sha256", "bridge_sha256", "plugin_sha256", "plan_sha256")}
    hardware.update(os=env["os"]["Caption"]+" "+env["os"]["Version"],
                    versions=run["versions"], holdout=run["holdout"], weights=run["weights.npz"],
                    replay_sha256=playback["replay_sha256"], source_sha256=playback["source_sha256"],
                    ocr=run["ocr"], ffmpeg=run["ffmpeg"])
    examples = []
    for row in data.read(root/"quality/crops.json"):
        examples.append(dict(frame=row["frame"], category=row["category"], motion=row["motion"],
                             truth=row["truth"], baseline=row["baseline"],
                             text={k: v["prediction"] for k, v in row["ocr"].items()},
                             errors={k: v["errors"] for k, v in row["ocr"].items()}))
    if not examples:
        raise ValueError("No same-frame examples")
    return dict(machine=hardware, quality=quality, live=live, paths=paths, formats=formats, replay=replay,
                follow_up=data.read(diagnostic)["summary"] if diagnostic.exists() else None, examples=examples)


def generate(root):
    template = Path(__file__).with_suffix(".html").read_text(encoding="utf-8")
    body = json.dumps(payload(root), ensure_ascii=False, allow_nan=False, separators=(",", ":"))
    crops = base64.b64encode((root/"quality/crops.png").read_bytes()).decode("ascii")
    page = template.replace("__CROPS__", crops).replace("__DATA__", body.replace("<", r"\u003c"))
    (root/"report.html").write_text(page, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    generate(parser.parse_args().run)
