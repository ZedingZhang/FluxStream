"""Verify rate conversion, native pixel IDs and OCR time alignment on validation data."""
import csv
import subprocess

import cv2
import numpy as np
import pytest

from ml import data, final, formats
from ml.render import Document, H, TOP, W
from ml.tune import FFMPEG, media, metrics


def test_distinct_motion_and_common_times(tmp_path):
    doc = next(d for d in data.documents(data.checked_preset(), "validation") if d["kind"] == "clip")
    canvas = Document(doc)
    tape = tmp_path/"original.nv12"
    rows = []
    with tape.open("wb") as output:
        for i in range(2):
            y, _, _ = canvas.frame(i)
            metrics.stamp(y, i+1, 1)
            output.write(y)
            output.write(bytes(W*H//2))
            rows.append((doc, dict(frame=i+1, epoch=1, document=doc["id"], offset=i, sample=1, motion="scroll")))
    assert [r["frame"] for r in formats.expand(rows) if r["sample"]] == [1, 3]
    formats.prepare(tape, tmp_path, rows)
    original = np.fromfile(tape, np.uint8).reshape(2, -1, W)[:, :H, :]
    for method, height in formats.HEIGHTS.items():
        width = height*16//9
        frames = np.fromfile(tmp_path/method/"source.nv12", np.uint8).reshape(4, -1, width)
        metrics.verify_frames(frames[:, :8, :288], [1]*4)
        assert not np.array_equal(frames[0, TOP:height], frames[1, TOP:height])
        for i in (0, 1):
            expected = cv2.resize(original[i], (width, height), interpolation=cv2.INTER_AREA)
            assert np.array_equal(frames[2*i, TOP:height], expected[TOP:])


def test_full_format_schedule():
    rows = list(final.timeline(data.checked_preset()))
    full = list(formats.expand(rows))
    assert (len(full), sum(f["epoch"] == 0 for f in full)) == (9000, 1800)
    assert [(f["frame"]-1)*1000 for f in full if f["sample"]] == [
        (f["frame"]-1)*2000 for _, f in rows if f["sample"]]


@pytest.mark.skipif(not FFMPEG.is_file(), reason="Run tools/setup-video.ps1 for the pinned FFmpeg")
@pytest.mark.parametrize("fps", [30, 60])
def test_ffmpeg_selects_all_380_exact_indices(fps):
    rows = list(final.timeline(data.checked_preset()))
    frames = [r for _, r in rows] if fps == 30 else list(formats.expand(rows))
    samples = [f for f in frames if f["sample"]]
    # A 2x2 gray plane can carry one 32-bit frame ID. No test images needed.
    ids = np.arange(1, len(frames)+1, dtype="<u4")
    output = subprocess.run([FFMPEG, "-v", "error", "-xerror", "-f", "rawvideo", "-pix_fmt", "gray",
                             "-s", "2x2", "-framerate", str(fps), "-i", "pipe:0", "-vf",
                             f"select='gte(n,{30*fps})*({media.sample_selector(samples)})'",
                             "-fps_mode", "passthrough", "-f", "rawvideo", "pipe:1"],
                            input=ids.tobytes(), stdout=subprocess.PIPE, check=True, timeout=30)
    assert len(samples) == 380
    assert np.frombuffer(output.stdout, dtype="<u4").tolist() == [f["frame"] for f in samples]


def test_format_resample_checks_native_ids_first(monkeypatch, tmp_path):
    markers = np.full((2, 8, 288), 50, np.uint8)
    for i, strip in enumerate(markers):
        metrics.stamp(strip, i+1, 1)
    plane = np.full((720, 1280), 71, np.uint8)
    plane[:8, :288] = markers[1]

    def fake_decode(*args, **kwargs):
        markers.tofile(tmp_path/"markers.y")
        plane.tofile(tmp_path/"sample.y")

    monkeypatch.setattr(media.subprocess, "run", fake_decode)
    params = [None, tmp_path, dict(warmup_seconds=0, fps=60), [dict(epoch=1)]*2, [dict(frame=2)]]
    path, result = media.decode(*params, explicit=True, height=720)
    assert result["decoded"] == 2 and path.stat().st_size == W*H
    assert np.fromfile(path, np.uint8).reshape(H, W)[100, 100] == 71
    plane[:8, :288] = markers[0]
    with pytest.raises(ValueError, match="Sample"):
        media.decode(*params, explicit=True, height=720)


def test_60fps_accounting_counts_only_measured_frames(tmp_path):
    folder = tmp_path/"trial"
    folder.mkdir()
    frames = [dict(frame=i+1, epoch=int(i >= 120), second=i//60-2,
                   category="code", motion="scroll") for i in range(180)]
    with (tmp_path/"source.nv12").open("wb") as stream:
        stream.truncate(180*1280*720*3//2)
    with (folder/"video.csv").open("w", newline="", encoding="utf-8") as stream:
        out = csv.writer(stream)
        out.writerow(["frame", "bytes", "average_qp", "idr"])
        for i in range(180):
            out.writerow([i+1, 2 if i < 120 else 1, 18, int(i % 120 == 0)])
    encoder = dict(bitrate=2_000_000, input_format="NV12", fps=60, gop=120, spatial_aq=False,
                   aq_strength=0, qp_map=False, h264=True, high=True, p3=True, vbv_bits=66_666)
    data.write(folder/"video.json", dict(encoder=encoder, submitted=180, emitted=180,
               cpu_frame_readbacks=0, overwritten=0, bytes=300))
    (folder/"video.h264").write_bytes(bytes(300))
    assert media.inspect_encoded(folder, "plain", 2_000_000, frames, fps=60, height=720)["actual_bps"] == 480
    with pytest.raises(ValueError, match="source size"):
        media.inspect_encoded(folder, "plain", 2_000_000, frames, fps=60, height=1080)
