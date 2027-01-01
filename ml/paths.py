"""W11 serial NVENC diagnostics on the same scrolling W02 canvas, without pacing."""
import argparse
import csv
from pathlib import Path
import subprocess

import numpy as np

from . import data

from .tune import FFMPEG, HOST, media, metrics

MODES = ("cpu", "bgra", "nv12")
FPS, BPS, SEED = 60, 8_000_000, 1337
WARM, FRAMES = 30 * FPS, 120 * FPS
FRAME_BYTES = 1920 * 1080 * 4
SWATCHES = ("FFFFFF FFFF00 00FFFF 00FF00 FF00FF FF0000 0000FF 000000 "
            "101010 303030 505050 707070 909090 B0B0B0 D0D0D0 EBEBEB").split()


def timing(units, total_bytes):
    """Bitrate uses video seconds. Latency pairs both QPC stamps from each access unit."""
    sizes, delays = [], []
    end = 0
    for i, row in zip(range(WARM + FRAMES), units, strict=True):
        size = int(row["bytes"])
        start, finish = int(row["received_us"]), int(row["output_us"])
        if (int(row["frame"]) != i+1 or int(row["idr"]) != int(i % (2*FPS) == 0)
                or size <= 0 or start < end or finish < start):
            raise ValueError(f"Invalid serial access unit at frame {i+1}")
        end = finish
        sizes.append(size)
        if i >= WARM:
            delays.append(finish - start)
    if sum(sizes) != total_bytes:
        raise ValueError("Bitstream size differs from logged bytes")
    rates = np.array(sizes[WARM:]).reshape(-1, FPS).sum(axis=1) * 8
    p50, p95, p99 = np.percentile(delays, [50, 95, 99], method="inverted_cdf") / 1000
    return dict(actual_bps=rates.mean(), peak_bps=rates.max(), p50_ms=p50, p95_ms=p95, p99_ms=p99)


def color_errors(rgb):
    target = np.frombuffer(bytes.fromhex("".join(SWATCHES)), np.uint8).reshape(16, 3)
    errors = np.abs(rgb.astype(np.int16) - target)
    return dict(rgb_mae=errors.mean(), rgb_max_error=errors.max(),
                gray_order_errors=np.count_nonzero(np.diff(rgb[:, 7:, 1].astype(np.int16)) <= 0))


def decode(folder):
    # Canvas::labels draws the W02 bar at (126,681), 30x20 per patch at 1.5x.
    # Crop on even chroma boundaries and inspect one center pixel per patch.
    graph = ("[0:v]split[m][c];[m]crop=288:8:0:0,extractplanes=y[ids];"
             f"[c]trim=start_frame={WARM},crop=720:2:188:1036,"
             "scale=in_color_matrix=bt709:in_range=tv:out_range=full,format=rgb24[bars]")
    ids, bars = folder / "markers.y", folder / "bars.rgb"
    subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-xerror", "-threads", "4",
                    "-framerate", str(FPS), "-i", folder / "video.h264", "-filter_complex", graph,
                    "-map", "[ids]", "-fps_mode", "passthrough", "-f", "rawvideo", ids,
                    "-map", "[bars]", "-fps_mode", "passthrough", "-f", "rawvideo", bars],
                   check=True, timeout=300)
    metrics.verify_frames(np.fromfile(ids, np.uint8).reshape(-1, 8, 288), [0] * (WARM + FRAMES))
    rgb = np.fromfile(bars, np.uint8).reshape(FRAMES, 2, 720, 3)[:, 0, 24::45]
    media.write_csv(folder / "colors.csv", [
        dict(target_rgb=hexcolor, mean_r=r, mean_g=g, mean_b=b)
        for hexcolor, (r, g, b) in zip(SWATCHES, rgb.mean(axis=0), strict=True)])
    ids.unlink()
    bars.unlink()
    return color_errors(rgb)


def measure(folder, mode):
    before = media.gpu_status()
    subprocess.run([HOST, "--path-lab", folder, mode, str(SEED)], check=True, timeout=300)
    data.write(folder / "load.json", dict(before=before, after=media.gpu_status()))
    path, video = data.read(folder / "path.json"), data.read(folder / "video.json")
    expected = dict(bitrate=BPS, fps=FPS, gop=2*FPS, h264=True, high=True, p3=True,
                    slots=1, spatial_aq=False, qp_map=False,
                    input_format="NV12" if mode == "nv12" else "ARGB")
    count = FRAMES if mode == "cpu" else 0
    reads = WARM + FRAMES if mode == "cpu" else 0
    stream = folder / "video.h264"
    if (any(video["encoder"][k] != v for k, v in expected.items())
            or path["mode"] != mode or path["seed"] != SEED or path["warmup_frames"] != WARM
            or path["frames"] != FRAMES or path["readbacks"] != count
            or path["readback_bytes"] != count * FRAME_BYTES or path["upload_bytes"] != count * FRAME_BYTES
            or video["cpu_frame_readbacks"] != reads or video["cpu_frame_bytes"] != reads * FRAME_BYTES
            or video["submitted"] != WARM + FRAMES or video["emitted"] != WARM + FRAMES
            or video["overwritten"] or video["bytes"] != stream.stat().st_size):
        raise ValueError(f"Unexpected encoder, transfer counts or frame totals in {folder}")
    with (folder / "video.csv").open(encoding="utf-8") as log:
        stats = timing(csv.DictReader(log), video["bytes"])
    elapsed = video["elapsed_us"]
    return dict(**path, elapsed_us=elapsed, throughput_fps=FRAMES * 1e6 / elapsed,
                cpu_percent=100 * path["cpu_us"] / elapsed / path["logical_cpus"],
                cpu_ms_per_frame=path["cpu_us"] / FRAMES / 1000, encoder_bps=BPS,
                video_sha256=data.digest(stream), **stats, **decode(folder))


def run(directory):
    root = directory / "paths"
    root.mkdir(parents=True)
    data.write(root / "manifest.json", dict(host=data.digest(HOST), ffmpeg=data.digest(FFMPEG),
               fps=FPS, bps=BPS, seed=SEED, warmup_frames=WARM, frames=FRAMES, modes=MODES))
    rows = []
    for i in range(3):
        group = []
        for order, mode in enumerate(MODES[i:] + MODES[:i], 1):
            folder = root / f"r{i+1}-{mode}"
            print(f"  path {folder.name}", flush=True)
            group.append(dict(repeat=i+1, order=order, **measure(folder, mode)))
        gap = metrics.rate_gap([r["actual_bps"] for r in group])
        rows.extend(dict(**r, rate_gap=gap, rate_matched=gap <= .03) for r in group)
        media.write_csv(directory / "paths.csv", rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path)
    run(parser.parse_args().run_dir)
