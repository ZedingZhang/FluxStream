"""Exercise byte-only calibration and fail-closed document comparisons without GPU work."""
import csv

import numpy as np
import pytest

from ml import data, reading_report, reading_replay as lab, replay
from ml.replay import TARGET


def fixture(root):
    (root/"quality").mkdir()
    data.write(root/"quality/inputs.json", {})
    data.write(root/"manifest.json", {})


@pytest.mark.parametrize("complete", (False, True))
def test_software_markers_and_missing_sample_stage(tmp_path, monkeypatch, complete):
    folder = tmp_path/"fixed/off-1"
    folder.mkdir(parents=True)
    # The RTP origin is session-specific and can wrap. Join by marker even
    # when a presentation is missing or one timestamp is an outlier.
    (folder/"encoded.csv").write_text("frame,rtp\n1080,4294967294\n1081,2\n1082,3\n1084,5\n")
    (folder/"viewer.csv").write_text("pixel_frame,rtp\n1080,3\n1081,7\n1084,11\n")
    strips = np.zeros((4, 8, 288), np.uint8)
    for strip, i in zip(strips, [1080, 1081, 1082, 1084]):
        replay.metrics.stamp(strip, i, 0)

    def decode(args, **kwargs):
        assert args[args.index("-i")+1] == folder/"ai.h264"
        assert args[args.index("-hwaccel")+1] == "none"
        return strips.tobytes()

    monkeypatch.setattr(replay.subprocess, "check_output", decode)
    frames = [dict(frame=i, document="dev-a", motion="still", category="zh",
                   sample=not complete or i in (901, 904)) for i in range(901, 905)]
    trial = dict(mode="off", repeat=1, encoded=3, visible=2, missing_samples=[] if complete else [902, 903])
    result = dict(fixed=dict(trials=[trial]), matched=dict(trials=[]))
    reading_report.check_pictures(tmp_path, result, frames)
    with (tmp_path/"missing-samples.csv").open() as f:
        missing = csv.DictReader(f)
        assert "encoded" in missing.fieldnames
        assert [(r["frame"], r["encoded"]) for r in missing] == ([] if complete else [("902", "1"), ("903", "0")])
    with (tmp_path/"marker-check.csv").open() as f:
        check, = csv.DictReader(f)
        assert check["verified_markers"] == "4" and check["rtp_offset_outliers"] == "1"
        assert check["encoded_not_presented"] == "1" and int(check["missing_not_encoded"]) == int(not complete)
    # Check warm-up too. A valid CRC with the wrong content ID must fail.
    replay.metrics.stamp(strips[0], 1079, 0)
    with pytest.raises(ValueError, match="Wrong pixel ID"):
        reading_report.check_pictures(tmp_path, result, frames)


def test_surface_counts_include_probes_once_and_keep_stale_separate(tmp_path):
    modes = ("off", "apply")
    names = [f"{group}/{mode}-{i}" for group in ("matched", "fixed", "steps")
             for mode in (("vbv1", "vbv2") if group == "steps" else modes) for i in range(1, 4)]
    names.append("calibration/apply-2")
    for name in names:
        folder = tmp_path/name
        folder.mkdir(parents=True)
        data.write(folder/"host.json", dict(pool_drops=3))
        data.write(folder/"viewer.json", dict(pool_drops=int(name == names[-1]), stale_surfaces=4))
    settings = dict(attempts=[dict(trial=t) for t in ["fixed/off-1", "fixed/apply-1", names[-1]]])
    counts = lab.surface_counts(tmp_path, settings)
    assert set(counts) == set(names)
    assert counts[names[-1]] == dict(host_pool_drops=3, viewer_pool_drops=1, stale_surfaces=4)
    assert sum(v["viewer_pool_drops"] for v in counts.values()) == 1
    data.write(tmp_path/names[-1]/"viewer.json", dict(pool_drops=-1, stale_surfaces=0))
    with pytest.raises(ValueError, match="surface counters"):
        lab.surface_counts(tmp_path, settings)


def test_calibrate_from_measured_bytes_then_forbid_reselection(tmp_path, monkeypatch):
    fixture(tmp_path)
    observed = []

    def measure(path, mode, cap, frames):
        observed.append((path.relative_to(tmp_path).as_posix(), mode, cap))
        # Changing the measured byte count is the only feedback to next_bitrate.
        size = {("off", 2000000): 27_000_000, ("off", 2222222): 30_000_000,
                ("apply", 2000000): 30_200_000}[mode, cap]
        return {}, {}, 0, [dict(bytes=size)], 0

    monkeypatch.setattr(lab, "verified_window", measure)
    lab.calibrate(tmp_path, [])
    first = data.read(tmp_path/"decision.json")
    assert not first["locked"] and first["trial"] == "calibration/off-2"
    assert first["budget_bps"] == 2222222 and first["mode"] == "off"
    assert observed == [("fixed/off-1", "off", TARGET)]
    (tmp_path/first["trial"]).mkdir(parents=True)
    lab.calibrate(tmp_path, [])
    settings = data.read(tmp_path/"settings.json")
    assert settings["locked"] and settings["budgets"] == {"off": 2222222, "apply": TARGET}
    assert settings["attempts"][-1]["trial"] == "fixed/apply-1"
    assert settings == lab.calibration(tmp_path, [])
    with pytest.raises(ValueError, match="locked"):
        lab.calibrate(tmp_path, [])


def test_calibration_retains_failed_probes_and_returns_closest_at_limit(tmp_path, monkeypatch):
    fixture(tmp_path)
    measured = [1_800_000, 2_100_000, 1_950_000, 1_900_000]

    def probe(path, mode, cap, frames):
        i = int(path.name.split("-")[-1])-1
        return {}, {}, 0, [dict(bytes=measured[i]*15)], 0

    monkeypatch.setattr(lab, "verified_window", probe)
    for _ in range(6):
        attempt = lab.calibration(tmp_path, [])
        assert not attempt["locked"]
        (tmp_path/attempt["trial"]).mkdir(parents=True)
    result = lab.calibration(tmp_path, [])
    assert result["locked"] and len(result["attempts"]) == lab.LIMIT == 8
    for mode in lab.MODES:
        rows = [r for r in result["attempts"] if r["mode"] == mode]
        assert [r["actual_bps"] for r in rows] == measured
        assert rows[2]["budget_bps"] == (rows[0]["budget_bps"]+rows[1]["budget_bps"])//2
        assert result["budgets"][mode] == rows[2]["budget_bps"]
    (tmp_path/"calibration/off-5").mkdir()
    with pytest.raises(ValueError, match="Unexpected calibration"):
        lab.calibration(tmp_path, [])


def test_supplemental_calibration_cannot_use_a_failed_ai_arm(tmp_path, monkeypatch):
    fixture(tmp_path)
    folder = tmp_path/"calibration/apply-2"
    folder.mkdir(parents=True)
    data.write(folder/"health.json", dict(device_error=False, driver_events=[]))
    child = dict(killed=False, exit_code=0)
    data.write(folder/"children.json", dict(host=child, viewer=child))
    data.write(folder/"host.json", dict(ai_failure="load_timeout"))
    data.write(folder/"finished.json", dict(mode="apply", budget_bps=2222222))
    validate = lab.verified_window

    def verify(path, mode, cap, frames):
        if path == folder:
            return validate(path, mode, cap, frames)
        return {}, {}, 0, [dict(bytes=30_000_000 if mode == "off" else 27_000_000)], 0

    monkeypatch.setattr(lab, "verified_window", verify)
    with pytest.raises(ValueError, match="AI runtime"):
        lab.calibrate(tmp_path, [])
    assert not (tmp_path/"settings.json").exists()


def test_same_total_bytes_cannot_hide_swapped_au_sizes(tmp_path):
    head = bytes.fromhex("0000000109")
    a, b = head + b"abcdef", head + b"01234"
    (tmp_path/"ai.h264").write_bytes(a+b)
    encoded = [dict(frame=1, bytes=len(a)), dict(frame=2, bytes=len(b))]
    lab.check_units(tmp_path, encoded, 2, 2)
    lab.check_units(tmp_path, encoded, 1, 1)
    with pytest.raises(ValueError, match="snapshot"):
        lab.check_units(tmp_path, encoded, 1, 2)
    with pytest.raises(ValueError, match="snapshot"):
        lab.check_units(tmp_path, encoded, 3, 2)
    with pytest.raises(ValueError, match="access unit"):
        lab.check_units(tmp_path, [dict(frame=1, bytes=len(b)), dict(frame=2, bytes=len(a))], 2, 2)
    with pytest.raises(ValueError, match="Unreported"):
        lab.check_units(tmp_path, encoded[:1], 1, 1)


def test_coverage_uses_the_intersection_of_six_runs(tmp_path, monkeypatch):
    frames = [dict(frame=i, sample=True) for i in range(901, 1281)]
    (tmp_path/"matched").mkdir()
    seen = []

    def document(path, mode, repeat, cap, frames, picks):
        seen.append(mode)
        assert cap == (2222222 if mode == "off" else 2100000)
        # No single run misses more than two samples. Their intersection loses twelve.
        i = 901 + 2*(len(seen)-1)
        return dict(mode=mode, repeat=repeat, actual_bps=TARGET), set(range(901, 4501)) - {i, i+1}

    monkeypatch.setattr(lab, "document", document)
    result = lab.collect(tmp_path, "matched", dict(off=2222222, apply=2100000), frames)
    assert seen == ["off", "apply", "apply", "off", "off", "apply"]
    assert result["missing_samples"] == list(range(901, 913))
    assert result["common_frames"] == 3588 and result["common_samples"] == 368
    assert all(p["comparable"] for p in result["pairs"]) and not result["comparable"]
    assert result["reasons"] == ["common_samples_below_98pct"]
