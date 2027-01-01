"""W11 path diagnostics can be validated without NVENC or a desktop."""
import csv

import numpy as np
import pytest

from ml import paths


def test_measurement_window():
    units = []
    for i in range(paths.WARM + paths.FRAMES):
        t = i - paths.WARM
        size = 9 if t < 0 else 2000 if t < 60 else 1000
        delay = 4000 if t < 0 else 1000 if t < 6840 else 2000
        units.append(dict(frame=i+1, idr=int(i % 120 == 0), bytes=size,
                          received_us=i*5000, output_us=i*5000 + delay))
    size = sum(row["bytes"] for row in units)
    assert paths.timing(units, size) == dict(actual_bps=484000, peak_bps=960000,
                                             p50_ms=1, p95_ms=1, p99_ms=2)
    with pytest.raises(ValueError, match="Bitstream"):
        paths.timing(units, size+1)
    for bad in (dict(frame=1800), dict(idr=0), dict(received_us=0), dict(bytes=0)):
        broken = units.copy()
        broken[1800] = units[1800] | bad
        with pytest.raises(ValueError, match="frame 1801"):
            paths.timing(broken, size)


def test_color_errors_are_signed_before_absolute_value():
    rgb = np.array([[list(bytes.fromhex(color)) for color in paths.SWATCHES]], np.uint8)
    assert paths.color_errors(rgb) == dict(rgb_mae=0, rgb_max_error=0, gray_order_errors=0)
    rgb[0, 5, 0] = 0
    rgb[0, 8, 1] = 0
    assert paths.color_errors(rgb) == dict(rgb_mae=271/48, rgb_max_error=255, gray_order_errors=1)


@pytest.mark.parametrize("mode", paths.MODES)
def test_transfer_counts_and_cpu_load(mode, tmp_path, monkeypatch):
    monkeypatch.setattr(paths.media, "gpu_status", lambda: {})
    monkeypatch.setattr(paths.subprocess, "run", lambda *a, **k: None)
    monkeypatch.setattr(paths, "decode", lambda folder: {})
    monkeypatch.setattr(paths, "timing", lambda units, size: {})
    (tmp_path / "video.csv").touch()
    (tmp_path / "video.h264").write_bytes(b"x")
    encoder = dict(bitrate=8_000_000, fps=60, gop=120, h264=True, high=True, p3=True, slots=1,
                   input_format="NV12" if mode == "nv12" else "ARGB", spatial_aq=False, qp_map=False)
    reads = 9000 if mode == "cpu" else 0
    paths.data.write(tmp_path / "video.json", dict(encoder=encoder, submitted=9000, emitted=9000,
                     overwritten=0, bytes=1, elapsed_us=36_000_000, cpu_frame_readbacks=reads,
                     cpu_frame_bytes=reads*8_294_400))
    count = 7200 if mode == "cpu" else 0
    record = dict(mode=mode, seed=1337, frames=7200, warmup_frames=1800, cpu_us=18_000_000,
                  logical_cpus=8, readbacks=count, readback_bytes=count*8_294_400, upload_bytes=count*8_294_400)
    paths.data.write(tmp_path / "path.json", record)
    stats = paths.measure(tmp_path, mode)
    assert (stats["throughput_fps"], stats["cpu_percent"], stats["cpu_ms_per_frame"]) == (200, 6.25, 2.5)
    paths.data.write(tmp_path / "path.json", record | dict(upload_bytes=1234))
    with pytest.raises(ValueError, match="transfer"):
        paths.measure(tmp_path, mode)


def test_rotation_and_bitrate_pairing(tmp_path, monkeypatch):
    def measure(folder, mode):
        rate = 1_000_000
        if mode == "bgra":
            rate += 30_001 if folder.name.startswith("r2-") else 30_000
        return dict(mode=mode, actual_bps=rate)

    monkeypatch.setattr(paths, "measure", measure)
    monkeypatch.setattr(paths.data, "digest", lambda path: "hash")
    paths.run(tmp_path)
    with (tmp_path / "paths.csv").open(encoding="utf-8") as f:
        rows = list(csv.DictReader(f))
    assert [r["mode"] for r in rows] == ["cpu", "bgra", "nv12", "bgra", "nv12", "cpu", "nv12", "cpu", "bgra"]
    assert [r["rate_matched"] for r in rows] == ["True"]*3 + ["False"]*3 + ["True"]*3
    with pytest.raises(FileExistsError):
        paths.run(tmp_path)
