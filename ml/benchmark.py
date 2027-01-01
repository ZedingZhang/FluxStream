"""Finish a tools/lab.ps1 -Case quality-final run after the live windows close."""
import argparse
import csv
import json
from pathlib import Path
from uuid import uuid4

from . import data, live


def tabulate(path, rows):
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        for row in rows:
            writer.writerow({k: json.dumps(v) if isinstance(v, (list, dict)) else v for k, v in row.items()})


def path_trials(root):
    from . import paths

    results = root/"paths.csv"
    folder = root/"paths"
    rows = []
    if results.exists():
        with results.open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream))
    if len(rows) == 9:
        saved = data.read(folder/"manifest.json")
        if saved["host"] != data.digest(paths.HOST) or saved["ffmpeg"] != data.digest(paths.FFMPEG):
            raise ValueError("Path experiment binaries have changed")
        for index, row in enumerate(rows):
            repeat, order = divmod(index, 3)
            mode = paths.MODES[(repeat+order) % 3]
            if (row["mode"] != mode or int(row["repeat"]) != repeat+1 or int(row["order"]) != order+1
                    or data.digest(folder/f"r{repeat+1}-{mode}"/"video.h264") != row["video_sha256"]):
                raise ValueError("Corrupt path experiment")
        return
    if folder.exists():
        # A timing run should never splice together fragments of a failed rotation.
        saved = root/f"paths-incomplete-{uuid4().hex}"
        folder.rename(saved)
        if results.exists():
            results.rename(saved/results.name)
    paths.run(root)


def preflight():
    """Fail before the 18 live windows if a frozen input or runtime is missing."""
    from . import final
    from .export import tensorrt
    final.manifest(data.checked_preset(), final.load_preset(data.W08), final.PLAN)
    tensorrt()


def main(root, stage):
    from . import final

    manifest = data.read(root/"manifest.json")
    if manifest["case"] != "quality-final" or manifest["run_id"] != root.name:
        raise ValueError("Expected the quality-final run directory")
    for filename, key in [("Host.exe", "host"), ("Viewer.exe", "viewer"), ("flux_rtc.dll", "bridge"),
                          ("ai/flux_ai.dll", "plugin")]:
        if data.digest(data.ROOT/"out/build"/manifest["preset"]/filename) != manifest[key+"_sha256"].lower():
            raise ValueError("Live and offline sessions must use the same build")
    if data.digest(final.PLAN) != manifest["plan_sha256"].lower():
        raise ValueError("TensorRT engine changed after the live trials")
    if stage == "score":
        score(root)
        return
    print("Checking the WebRTC measurement windows", flush=True)
    result = live.measure(root)
    result["timeline"] = [s for t in result["trials"] for s in live.trace(root, t)]
    data.write(root/"live.json", result)
    tabulate(root/"live-timeline.csv", result["timeline"])
    tabulate(root/"live.csv", result["trials"])
    tabulate(root/"steps.csv", result["steps"])
    print("Measuring serial GPU paths", flush=True)
    path_trials(root)
    print("Encoding the frozen test documents", flush=True)
    final.main(root, "encode", final.PLAN, resume=True, diagnostic=False)


def score(root):
    from . import final, formats, replay
    print("Scoring offline and visible frames", flush=True)
    final.main(root, "score", final.PLAN, resume=True, diagnostic=False)
    primary = data.read(root/"quality.json")
    follow_up = next(c for c in primary["comparisons"] if c["method"] == "ai" and c["target"] == 2_000_000)
    if follow_up["passed"] is not True:
        print("Separate predeclared 2 Mbps diagnostic, AI delta -3", flush=True)
        final.main(root, "all", final.PLAN, resume=True, diagnostic=True)
    print("Replaying 1080p60 and 720p60 at common OCR timestamps", flush=True)
    formats.run(root)
    print("Matching visible WebRTC samples", flush=True)
    replay.run(root)
    from . import final_report
    final_report.generate(root)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path)
    parser.add_argument("stage", choices=("prepare", "score"))
    args = parser.parse_args()
    main(args.run_dir.resolve(), args.stage)
