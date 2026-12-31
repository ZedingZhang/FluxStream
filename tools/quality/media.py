"""Generate, encode and validate the fixed offline quality trials."""
import csv
import hashlib
import json
import shutil
import subprocess

import cv2
import numpy as np

from metrics import maps, verify_frames
from scenes import H, TOP, W, playback, sample_schedule, sample_truth


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def write_csv(path, rows):
    with path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def save_y(path, y):
    # imencode + Path.write_bytes also works with non-ASCII Windows paths.
    ok, png = cv2.imencode(".png", y, [cv2.IMWRITE_PNG_COMPRESSION, 3])
    if not ok:
        raise OSError("Could not write benchmark frame")
    path.write_bytes(png.tobytes())


def frame_path(folder, frame):
    return folder / f"{frame:05}.png"


def prepare(run, preset):
    """Write one lossless tape. All methods, rates, trials and retunes share its bytes."""
    root = run / "streams"
    root.mkdir()
    refs = run / "reference"
    refs.mkdir()
    fps = preset["fps"]
    warm = fps * preset["warmup_seconds"]
    still = fps * preset["still_seconds"]
    period, positions = sample_schedule(preset)
    frames, samples = [], []
    total = warm + fps * preset["document_seconds"] * len(preset["development"])
    if shutil.disk_usage(run).free < W * H * total * 3 // 2 + 10 * 1024**3:
        raise OSError("Insufficient free space for the temporary NV12 tape and compressed trials")
    with ((root / "source.nv12").open("xb") as tape,
          (root / "sobel.mask").open("xb") as edges,
          (root / "oracle.mask").open("xb") as oracle):
        for frame, epoch, i, category, y, uv, labels in playback(preset):
            tape.write(y)
            tape.write(uv)
            if i == 0 or i >= still:  # Static image except the excluded pixel ID.
                boxes = [row[:4] for row in labels]
                a, b, edge_coverage, oracle_coverage = maps(y, boxes, preset["blocks"], TOP)
            edges.write(a)
            oracle.write(b)
            motion = "still" if i < still else "scroll"
            index = frame - warm - 1
            second = index // fps
            sample = index >= 0 and index % period in positions
            frames.append(dict(frame=frame, epoch=epoch, category=category, motion=motion,
                               second=second, sample=int(sample), blocks=int(a.sum()),
                               sobel_coverage=edge_coverage, oracle_coverage=oracle_coverage))
            if sample:
                lines = sample_truth(labels, preset, len(samples))
                samples.append(dict(frame=frame, epoch=epoch, category=category, motion=motion,
                                    boxes=boxes, lines=lines))
                save_y(frame_path(refs, frame), y)
            if frame % 900 == 0:
                print(f"  source {frame}/{total}", flush=True)
    if len(samples) != (total - warm) // preset["sample_stride"] or len(frames) != total:
        raise ValueError("Incomplete source")
    write_csv(run / "frames.csv", frames)
    write_json(refs / "truth.json", samples)
    write_json(run / "inputs.json", {name: digest(root / name)
                                   for name in ("source.nv12", "sobel.mask", "oracle.mask")})
    return frames, samples


def variants(preset):
    values = {"plain": ("plain", 0), "aq": ("aq", 0)}
    for delta in preset["qp_deltas"]:
        for mode in ("sobel", "oracle"):
            values[f"{mode}{delta}"] = (mode, delta)
    return values


def gpu_status():
    tool = shutil.which("nvidia-smi.exe")
    if not tool:
        return {}
    keys = ["temperature.gpu", "utilization.gpu", "utilization.encoder", "memory.used"]
    try:
        result = subprocess.run([tool, "--query-gpu=" + ",".join(keys), "--format=csv,noheader,nounits"],
                                check=True, timeout=10, capture_output=True, text=True)
        return [dict(zip(keys, line.split(", "), strict=True)) for line in result.stdout.splitlines()]
    except (OSError, ValueError, subprocess.SubprocessError):
        return {}


def encode(host, folder, mode, bps, frames):
    folder.mkdir()
    before = gpu_status()
    subprocess.run([host, "--quality-encode", folder, mode, str(bps), str(len(frames))],
                   check=True, timeout=300)
    write_json(folder / "load.json", {"before": before, "after": gpu_status()})
    output = json.loads((folder / "video.json").read_text(encoding="utf-8"))
    config = output["encoder"]
    stream = folder / "video.h264"
    expected = {"bitrate": bps, "input_format": "NV12", "fps": 30, "gop": 60,
                "spatial_aq": mode == "aq", "aq_strength": 8 if mode == "aq" else 0,
                "qp_map": mode in ("sobel", "oracle", "roi"), "h264": True, "high": True, "p3": True,
                "vbv_bits": 2 * bps // 30}
    if (any(config[k] != v for k, v in expected.items()) or output["cpu_frame_readbacks"]
            or output["submitted"] != len(frames) or output["emitted"] != len(frames)
            or output["overwritten"] or output["bytes"] != stream.stat().st_size):
        raise ValueError(f"Incorrect encoding configuration or incomplete output in {folder}")

    with (folder / "video.csv").open(encoding="utf-8") as log:
        units = list(csv.DictReader(log))
    seconds, measured = [], []
    for info, unit in zip(frames, units, strict=True):
        frame = info["frame"]
        if (int(unit["frame"]) != frame or int(unit["bytes"]) <= 0
                or int(unit["idr"]) != int((frame - 1) % 60 == 0)):
            raise ValueError(f"Invalid access unit at {frame} in {folder}")
        if info["epoch"] == 0:
            continue
        second = info["second"]
        if second == len(seconds):
            seconds.append(dict(second=second, category=info["category"], motion=info["motion"], bps=0))
        seconds[second]["bps"] += 8 * int(unit["bytes"])
        measured.append(int(unit["average_qp"]))
    if sum(int(u["bytes"]) for u in units) != output["bytes"] or len(measured) != 30 * len(seconds):
        raise ValueError("Inconsistent NVENC byte totals or incomplete measurement window")
    write_csv(folder / "rates.csv", seconds)
    rates = [s["bps"] for s in seconds]
    return dict(encoder_bps=bps, actual_bps=sum(rates) / len(rates), peak_bps=max(rates),
                mean_qp=sum(measured) / len(measured), video_sha256=digest(stream))


def encode_trials(host, run, preset, frames, *, methods=None):
    """Feedback depends only on byte counts. Freeze each setting after its first trial."""
    root = run / "streams"
    names = variants(preset) if methods is None else methods
    trials, attempts = [], []
    for target in preset["targets_bps"]:
        settings = {}
        for repeat in range(1, preset["trials"] + 1):
            order = list(names)
            start = (repeat - 1) * 3 % len(order)
            for name in order[start:] + order[:start]:
                mode, delta = names[name]
                if delta:
                    # A learned method can have several area caps, e.g. roi-720-3.
                    mask_name = name.removesuffix(str(delta))
                    mask = np.fromfile(root / f"{mask_name}.mask", dtype=np.int8)
                    (mask * delta).tofile(root / f"{mode}.qp")
                bps = settings.get(name, target)
                # Retain unsuccessful calibration streams, never select on OCR.
                for attempt in range(1, 5):
                    trial = f"{target//1000}k-{name}-r{repeat}-a{attempt}"
                    print(f"  encode {trial} at {bps} bps", flush=True)
                    metrics = encode(host, root / trial, mode, bps, frames)
                    actual = metrics["actual_bps"]
                    adjusted = min(8_000_000, max(500_000, round(bps * target / actual)))
                    keep = (repeat > 1 or abs(actual/target - 1) <= .012
                            or attempt == 4 or bps == adjusted)
                    entry = dict(trial=trial, target=target, repeat=repeat, method=name, mode=mode,
                                 delta=delta, **metrics)
                    attempts.append(dict(**entry, selected=int(keep)))
                    write_csv(run / "attempts.csv", attempts)
                    print(f"    {actual/1e6:.4f} Mbps" + ("" if keep else " (retune)"), flush=True)
                    if keep:
                        settings[name] = bps
                        trials.append(entry)
                        break
                    bps = adjusted
    write_json(run / "trials.json", trials)
    return trials


def decode(ffmpeg, folder, preset, frames, samples):
    """Decode every frame. Save only pixel IDs plus the predetermined full-size Y samples."""
    period, positions = sample_schedule(preset)
    fps = preset["fps"]
    warm = preset["warmup_seconds"] * fps
    pos = f"mod(n-{warm},{period})"
    select = "+".join(f"eq({pos},{p})" for p in positions)
    graph = ("[0:v]extractplanes=y,split=2[all][pick];[all]crop=288:8:0:0[markers];"
             f"[pick]select='gte(n,{warm})*({select})'[sample]")
    strips, planes = folder / "markers.y", folder / "sample.y"
    subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-xerror", "-threads", "4",
                    "-framerate", str(fps), "-i", folder / "video.h264", "-filter_complex", graph,
                    "-map", "[markers]", "-fps_mode", "passthrough", "-f", "rawvideo", strips,
                    "-map", "[sample]", "-fps_mode", "passthrough", "-f", "rawvideo", planes],
                   check=True, timeout=300)
    markers = np.fromfile(strips, np.uint8).reshape(-1, 8, 288)
    verify_frames(markers, [row["epoch"] for row in frames])
    if planes.stat().st_size != W * H * len(samples):
        raise ValueError(f"Incomplete sampled frames in {folder}")
    ids = []
    with planes.open("rb") as stream:
        for info in samples:
            y = np.fromfile(stream, np.uint8, count=W*H).reshape(H, W)
            if not np.array_equal(y[:8, :288], markers[info["frame"] - 1]):
                raise ValueError(f"Sample does not match decoded frame {info['frame']}")
            ids.append(info["frame"])
    result = dict(decoded=len(markers), samples=len(ids), marker_sha256=digest(strips),
                  sample_sha256=digest(planes))
    write_json(folder / "decode.json", result)
    strips.unlink()
    return planes, result
