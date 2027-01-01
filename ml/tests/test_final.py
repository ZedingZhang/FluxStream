"""Exercise the final harness without loading a GPU or rendering any test document."""
from collections import Counter
from copy import deepcopy

import numpy as np
import pytest
import torch

from ml import data, final, final_metrics
from ml.model import normalize
from ml.render import Document, H, W


def test_frozen_schedule():
    config = data.checked_preset()
    rows = [info for spec, info in final.timeline(config)]
    assert [r["frame"] for r in rows] == list(range(1, 4501))
    assert not any(r["sample"] or r["epoch"] for r in rows[:900])
    measured = rows[900:]
    assert Counter(r["second"] for r in measured) == {i: 30 for i in range(120)}
    samples = [r for r in measured if r["sample"]]
    assert len(samples) == 380 and sum((r["frame"]-1) % 60 == 0 for r in samples) == 6
    assert Counter(r["document"] for r in samples) == {
        d["id"]: 1 if d["kind"] == "still" else 20 for d in data.documents(config, "test")}
    for epoch in range(1, 5):
        group = [r for r in measured if r["epoch"] == epoch]
        assert len(group) == 900 and len({r["category"] for r in group}) == 1
        assert [r["offset"] for r in group] == [0] * 600 + list(range(300))
    config["test"]["layouts"] -= 1
    with pytest.raises(ValueError, match="300"):
        list(final.timeline(config))


def test_deployable_baseline_has_its_own_budget():
    density = np.zeros((68, 120), np.float32)
    assert not final.independent_map(density).any()
    density.flat[:750] = .25
    assert final.independent_map(density).sum() == 750
    density.flat[750:1950] = .75
    assert np.flatnonzero(final.independent_map(density)).tolist() == list(range(750, 1950))


def test_10hz_motion_rejection_is_permanent():
    def images():
        for frame, changes in enumerate((0, 0, 28, 29, 29, 29, 29, 29), 1):
            view = np.zeros((18, 32), np.int16)
            view.flat[:changes] = 17
            ink = np.zeros((68, 120), np.int32)
            ink.flat[int(frame == 2)] = 6
            info = dict(frame=frame, document="new" if frame == 6 else "old",
                        epoch=1, category="code", motion="scroll")
            yield np.zeros((544, 960), np.uint8), [info], view, ink, dict(sobel=ink > 0, oracle=ink > 0)

    def predict(x):
        prob = np.zeros((len(x), 68, 120), np.float32)
        prob[:, 0, 0] = .9
        return prob

    frames, masks, counts = zip(*final.selections(images(), predict))
    assert [r["source"] for r in counts] == [0, 1, 1, 0, 4, 0, 0, 7]
    assert [r["reason"] for r in counts] == [
        "warming", "applied", "applied", "motion", "applied", "layout", "warming", "applied"]
    assert all(r["age_us"] <= 100000 and m["reuse"].sum() == bool(r["source"])
               for r, m in zip(counts, masks))
    summary = next(s for s in final.coverage(frames, counts) if s["method"] == "reuse")
    assert summary["adoption"] == .5 and summary["ink"] == 3/8 and summary["lost_fraction"] == .25


def test_validation_layout_preserves_markers_and_inference_input(tmp_path):
    spec = next(data.documents(data.checked_preset(), "validation"))
    y, _, _ = Document(spec).frame(0)
    rows = [(spec, dict(frame=i, document=spec["id"], category=spec["category"], epoch=1,
                        offset=0, sample=int(i == 2), motion="still")) for i in range(1, 4)]

    def predict(images):
        torch.testing.assert_close(images, normalize(torch.from_numpy(data.thumbnail(y)[None])))
        return np.ones((1, 68, 120), np.float32)

    frames, samples = final.prepare(tmp_path, rows, data.read(data.W08), predict)
    root = tmp_path / "streams"
    tape = np.fromfile(root / "source.nv12", np.uint8).reshape(-1, H*3//2, W)
    final.metrics.verify_frames(tape[:, :8, :288], [1, 1, 1])
    assert np.all(tape[:, H:] == 128) and np.all(tape[:, 8:H] == y[8:])
    assert len(frames) == 3 and len(samples) == 1 and len(samples[0]["lines"]) == 8
    raw = np.fromfile(root / "reuse.mask", np.int8).reshape(3, -1)
    assert raw.sum(axis=1).tolist() == [0, 1200, 1200]
    assert np.array_equal(final.scoring.load_y(tmp_path / "reference/00002.png"), tape[1, :H])


def test_pair_checks_do_not_average_away_bad_repeats():
    rows = [dict(target=100, repeat=i, method=m, actual_bps=b)
            for i, bps in enumerate((103, 97, 100), 1) for m, b in (("a", bps), ("b", 100))]
    pairs = list(final.rate_pairs(rows, 100, ("a", "b"), 3, .03))
    assert [p["comparable"] for p in pairs] == [True, False, True]
    rows[0]["actual_bps"] = rows[1]["actual_bps"] = 104
    assert not next(final.rate_pairs(rows, 100, ("a", "b"), 3, .03))["on_target"]
    with pytest.raises(ValueError, match="Missing"):
        list(final.rate_pairs(rows + rows[:1], 100, ("a", "b"), 3, .03))


def test_oracle_cannot_be_a_control_and_source_gates_are_independent():
    preset = data.read(data.W08)
    preset["targets_bps"] = [2_000_000]
    trials = [dict(target=2_000_000, repeat=i, method=m, scores_from=m, video_sha256=m,
                   actual_bps=2_000_000, peak_bps=2_010_000) for i in range(1, 4) for m in final.METHODS]
    source = [dict(category="zh", motion="still", errors=0, characters=100, critical=12,
                   critical_errors=0, ssim=1., text_mse=0)]
    errors = dict(plain=10, aq=10, sobel=13, ai=9, reuse=11, oracle=0)
    scores = {m: [dict(source[0], errors=n, ssim=.98 if m == "aq" else .97)] for m, n in errors.items()}
    result = final.summarize(source, trials, scores, preset, final.METHODS)
    ai, reuse = result["comparisons"]
    assert ai["baseline"] == reuse["baseline"] == "aq" and ai["passed"] and not reuse["passed"]
    assert len(result["pairs"]) == 45 and all(r["characters"] == 300 for r in result["summary"])
    scores["ai"][0]["critical_errors"] = 1
    assert not final.summarize(source, trials, scores, preset, final.METHODS)["comparisons"][0]["passed"]
    scores["aq"][0]["errors"] = 0
    ai = final.summarize(source, trials, scores, preset, final.METHODS)["comparisons"][0]
    assert ai["relative_gain"] is None and ai["absolute_gain"] == -.09 and ai["passed"] is None
    source[0]["errors"] = 4
    scores["aq"][0]["errors"] = 10
    result = final.summarize(source, trials, scores, preset, final.METHODS)
    assert not result["source"]["ok"] and result["comparisons"][0]["passed"] is None


def test_resume_verifies_attempts_and_preserves_rotation(tmp_path, monkeypatch):
    streams = tmp_path / "streams"
    streams.mkdir()
    for m in final.MAPPED:
        (streams / f"{m}.mask").write_bytes(b"\1" * 8160)
    preset = dict(targets_bps=[2_000_000], trials=3)
    history = []

    def encode(host, folder, mode, bps, frames):
        folder.mkdir()
        if len(history) == 2 and not folder.name.endswith("-retry"):
            raise TimeoutError()
        history.append(folder.name)
        return dict(actual_bps=bps, video_sha256=folder.name)

    def check(folder, mode, bps, frames):
        return dict(actual_bps=bps, video_sha256=folder.name)

    monkeypatch.setattr(final.media, "encode", encode)
    monkeypatch.setattr(final.media, "inspect_encoded", check)
    kwargs = dict(methods=final.METHODS, rotation=2)
    with pytest.raises(TimeoutError):
        final.media.encode_trials(None, tmp_path, preset, [], **kwargs)
    trials = final.media.encode_trials(None, tmp_path, preset, [], resume=True, **kwargs)
    assert [r["trial"] for r in trials] == history
    assert [t["method"] for t in trials[::6]] == ["plain", "sobel", "ai"]
    monkeypatch.setattr(final.media, "inspect_encoded", lambda *a: {"video_sha256": "changed"})
    with pytest.raises(ValueError, match="changed"):
        final.media.encode_trials(None, tmp_path, preset, [], resume=True, **kwargs)


def test_byte_calibration_brackets_the_jump_and_freezes_best(tmp_path, monkeypatch):
    media = final.media
    assert media.next_bitrate(2_000_000, [(2_140_000, 1_930_000), (2_220_000, 2_060_000)]) == 2_180_000
    (tmp_path/"streams").mkdir()
    log = []

    def encode(host, folder, mode, bps, frames):
        log.append(bps)
        folder.mkdir()
        return dict(encoder_bps=bps, actual_bps=1_940_000 if bps == 2_000_000 else 2_055_000)

    preset = dict(targets_bps=[2_000_000], trials=3, calibration=dict(final.CALIBRATION, attempts=3))
    monkeypatch.setattr(media, "encode", encode)
    trials = media.encode_trials(None, tmp_path, preset, [], methods={"plain": ("plain", 0)})
    assert len(log) == 5 and log[0] < log[2] < log[1]
    assert log[-2:] == [log[0]]*2
    assert [t["encoder_bps"] for t in trials] == [2_000_000]*3
    assert all("selected" not in t for t in trials)


def test_identical_streams_and_decoded_planes_share_work(tmp_path, monkeypatch):
    media = final.media
    preset = data.read(data.W08)
    refs = tmp_path / "reference"
    refs.mkdir()
    y = np.full((H, W), 60, np.uint8)
    media.save_y(media.frame_path(refs, 1), y)
    samples = [dict(frame=1, category="zh", motion="still", boxes=[[20, 24, 40, 44]],
                    lines=[(16, 21, 44, 47, "字")])]
    trials = [dict(trial=f"r{i}", mode="plain", encoder_bps=2_000_000, video_sha256=v)
              for i, v in enumerate(("same", "same", "other"))]
    calls = []

    class Reader:
        digest = preset["model_sha256"]

        def read(self, crops):
            calls.append("ocr")
            return ["字"]

    def decode(ffmpeg, folder, *args, explicit, height):
        assert explicit
        calls.append("decode")
        folder.mkdir(parents=True)
        path = folder / "sample.y"
        y.tofile(path)
        info = dict(decoded=1, sample_sha256=data.digest(path))
        data.write(folder / "decode.json", info)
        return path, info

    monkeypatch.setattr(final_metrics, "Recognizer", lambda _: Reader())
    monkeypatch.setattr(media, "decode", decode)
    monkeypatch.setattr(media, "inspect_encoded", lambda *a: {})
    current = deepcopy(trials)
    _, scores = final.evaluate(tmp_path, tmp_path, preset, samples, samples, current)
    assert calls.count("decode") == 2 and calls.count("ocr") == 2  # source + one distinct Y
    assert list(scores) == ["r0"] and [r["decoded_from"] for r in current] == ["r0", "r0", "r2"]
    path = tmp_path / "streams/r0/ocr.json"
    path.write_text("[]", encoding="utf-8")
    with pytest.raises(ValueError, match="checkpoint"):
        final.evaluate(tmp_path, tmp_path, preset, samples, samples, trials)
