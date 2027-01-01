"""Synthetic RTC traces only. No model, GPU or holdout rendering is needed."""
from collections import Counter
import csv

import numpy as np
import pytest

from ml import data, reading_replay, replay
from ml.replay import AFTER, FIRST, FRAMES, LEAD, TARGET, WARM, media, metrics


def traces():
    tape = [dict(content=i, frame=i-LEAD if LEAD < i < AFTER else 0, source_us=i*1_000_000//30)
            for i in range(1, AFTER+1)]
    encoded, shown = [], []
    for i in (FIRST-1, FIRST, FIRST+3, FIRST+4):
        start = tape[i-1]["source_us"]
        encoded.append(dict(frame=i, draw_us=start, capture_us=start+10, submit_us=start+20,
                            output_us=start+30, bytes=100, budget_bps=TARGET))
        shown.append(dict(pixel_frame=i, pixel_epoch=0, received_us=start+40,
                          present_us=start+50, returned_us=start+60))
    shown[2] = dict(shown[1], present_us=shown[2]["present_us"], returned_us=shown[2]["returned_us"])
    return tape, encoded, shown


def test_w11_actual_byte_rates_must_fail_both_independent_checks():
    with (data.ROOT/"docs/samples/quality-final-replay.csv").open(encoding="utf-8-sig") as source:
        trials = [dict(mode=r["mode"], repeat=int(r["repeat"]), actual_bps=float(r["actual_bps"]))
                  for r in csv.DictReader(source)]
    result = reading_replay.summarize(trials, set(range(376)), set(range(380)))
    assert result["sample_coverage"] > .98
    assert not result["comparable"]
    assert all(not p["on_target"] for p in result["pairs"])
    assert result["pairs"][0]["gap"] == pytest.approx(.0308, abs=.00005)
    assert "r1:pair_gap" in result["reasons"]
    assert "r2:outside_target" in result["reasons"]


@pytest.mark.parametrize("off,apply,shared,expected", [
    (1_940_000, 1_998_200, 373, []),  # Inclusive lower boundary and 3% at the lower bitrate.
    (2_060_000, 2_000_000, 380, []),
    (1_939_999, 1_940_000, 380, ["r2:outside_target"]),
    (2_060_001, 2_060_000, 380, ["r2:outside_target"]),
    (1_940_000, 1_998_201, 380, ["r2:pair_gap"]),
    (2_000_000, 2_000_000, 372, ["common_samples_below_98pct"]),
])
def test_pair_gates_are_per_round_and_use_shared_samples(off, apply, shared, expected):
    trials = [dict(mode=m, repeat=i, actual_bps=rate if i == 2 else TARGET)
              for m, rate in (("off", off), ("apply", apply)) for i in (1, 2, 3)]
    result = reading_replay.summarize(trials, set(range(shared)), set(range(380)))
    assert result["reasons"] == expected
    assert result["comparable"] == (not expected)
    assert result["missing_samples"] == list(range(shared, 380))
    with pytest.raises(ValueError):
        list(replay.pairs(trials[:-1]+[trials[0]]))


def test_sender_bytes_include_unpresented_pictures_but_not_warmup(tmp_path):
    tape, encoded, viewer = traces()
    (tmp_path/"ai.h264").write_bytes(bytes(400))
    assert len(replay.join(tape, encoded, viewer)[1]) == 3
    window = replay.measured_units(tmp_path, encoded, TARGET)
    assert [r["frame"] for r in window] == [FIRST, FIRST+3, FIRST+4]
    encoded[-1]["budget_bps"] += 1
    with pytest.raises(ValueError, match="budget"):
        replay.measured_units(tmp_path, encoded, TARGET)
    encoded[-1]["bytes"] -= 1
    with pytest.raises(ValueError, match="length"):
        replay.measured_units(tmp_path, encoded, TARGET)


def test_join_sparse_ids_and_first_presentation():
    tape, encoded, viewer = traces()
    source, shown, duplicates = replay.join(tape, encoded, viewer)
    assert len(shown) == 3 and duplicates == 1
    assert shown[FIRST] == source[FIRST]+50 and FIRST+3 not in shown
    with pytest.raises(ValueError, match="presentation"):
        replay.join(tape, encoded, [dict(viewer[1], pixel_epoch=1)])
    with pytest.raises(ValueError, match="presentation"):
        replay.join(tape, encoded, [dict(viewer[1], pixel_frame=FIRST+1)])
    with pytest.raises(ValueError, match="presentation"):
        replay.join(tape, encoded, viewer[::-1])
    with pytest.raises(ValueError, match="encoded"):
        replay.join(tape, encoded + encoded[-1:], viewer)
    tape[FIRST-1]["frame"] += 1
    with pytest.raises(ValueError, match="playback"):
        replay.join(tape, encoded, viewer)


def test_freeze_uses_fixed_ticks_and_includes_warmup():
    source = {FIRST-1: 966666, FIRST: 1_000_000}
    age, frozen, exposure = replay.display_grid(source, {FIRST-1: source[FIRST]})
    assert exposure == {FIRST-1: FRAMES}
    assert age == (3419*1_000_000//30 + 33334)/1000
    assert frozen == (FRAMES-4)/FRAMES  # exactly 100 ms since Present is not frozen
    with pytest.raises(ValueError, match="warm-up"):
        replay.display_grid(source, {FIRST: 1_000_001})


def test_off_requires_real_disabled_decisions_and_zero_maps(tmp_path):
    tape, encoded, viewer = traces()
    rows = [dict(frame=r["frame"], layout=1, reason="disabled", revision=1, blocks=0, source=0, start=0, pending=0)
            for r in encoded]
    for name, stream in (("tape", tape), ("encoded", encoded), ("viewer", viewer), ("ai", rows)):
        media.write_csv(tmp_path/f"{name}.csv", stream)
    data.write(tmp_path/"finished.json", dict(mode="off", presented=len(viewer)))
    (tmp_path/"ai.h264").write_bytes(bytes(400))
    (tmp_path/"ai.qp").write_bytes(bytes(4*8160))
    picks = {WARM+1, WARM+4}
    labels = {r["frame"]-LEAD: replay.TapeFrame(1, "still", np.zeros((68, 120), bool)) for r in encoded}
    trial, ids, visible = replay.inspect(tmp_path, "off", 1, picks, labels)
    assert ids == [FIRST-1, FIRST, FIRST+3, FIRST+4] and visible == {WARM+1, WARM+5}
    assert trial["coverage"] == 2/3600 and trial["sample_coverage"] == .5 and trial["duplicates"] == 1
    assert trial["actual_bps"] == trial["wall_bps"] == 20 and trial["lost_fraction"] is None
    rows[1]["reason"] = "warming"
    media.write_csv(tmp_path/"ai.csv", rows)
    with pytest.raises(ValueError, match="disabled"):
        replay.inspect(tmp_path, "off", 1, picks, labels)


@pytest.mark.parametrize("mode, missing", [("off", 1), ("apply", 0)])
def test_resume_rejects_missing_viewer_record_or_wrong_mode(tmp_path, mode, missing):
    tape, encoded, viewer = traces()
    data.write(tmp_path/"finished.json", dict(mode=mode, presented=len(viewer)))
    for name, stream in (("tape", tape), ("encoded", encoded), ("viewer", viewer[missing:]), ("ai", [dict(frame=FIRST)])):
        media.write_csv(tmp_path/f"{name}.csv", stream)
    with pytest.raises(ValueError, match="Viewer shutdown"):
        replay.inspect(tmp_path, "off", 1, {WARM+1}, None)


def test_alignment_follows_glyphs_in_actual_qp_blocks():
    labels = {index: replay.TapeFrame(1, "scroll" if index > WARM+3 else "still", np.array(mask, bool))
              for index, mask in [(WARM, [1, 1, 0]), (WARM+1, [1, 0, 1]), (WARM+2, [0, 0, 1]),
                                  (WARM+601, [1, 1, 0]), (WARM+602, [0, 0, 1])]}
    rows = [dict(frame=FIRST, source=FIRST-1, reason="applied", blocks=3),
            dict(frame=FIRST+1, source=0, reason="motion", blocks=0),
            dict(frame=FIRST+601, source=FIRST+600, reason="applied", blocks=2)]
    for r in rows:
        r["layout"] = 1
    exposure = Counter([FIRST, FIRST, FIRST+1])
    qp = np.array([[-5, -5, -5], [0, 0, 0], [-5, -5, 0]], np.int8)
    counts = replay.alignment(rows, qp, labels, exposure)
    assert counts["still"] == dict(encoded=2, applied=1, correct=2, lost=1, ticks=3,
                                    applied_ticks=2, correct_ticks=4, lost_ticks=2)
    assert counts["scroll"] == dict(encoded=1, applied=1, correct=2, lost=2, ticks=0,
                                     applied_ticks=0, correct_ticks=0, lost_ticks=0)
    stats = replay.roi_stats(counts.values())
    assert stats["adoption"] == 2/3 and stats["lost_fraction"] == .75
    assert stats["tick_lost_fraction"] == .5 and stats["tick_adoption"] == 2/3
    rows[1]["layout"] = 3
    with pytest.raises(ValueError, match="layout"):
        replay.alignment(rows, qp, labels, exposure)
    rows[1]["layout"] = 1
    qp[0, 0] = -3
    with pytest.raises(ValueError, match="QP"):
        replay.alignment(rows, qp, labels, exposure)
    qp[0, 0] = -5
    rows[0]["source"] = FIRST
    with pytest.raises(ValueError, match="earlier"):
        replay.alignment(rows, qp, labels, exposure)


def test_decode_uses_au_position_and_original_truth(monkeypatch, tmp_path):
    ids = [2, FIRST, FIRST+7, AFTER+2]
    strips = np.zeros((len(ids), 8, 288), np.uint8)
    for strip, content in zip(strips, ids):
        metrics.stamp(strip, content, 0)
    y = np.full((1080, 1920), 82, np.uint8)
    (tmp_path/"reference").mkdir()
    frame = WARM+8
    samples = [dict(frame=frame, category="code", motion="still", boxes=[[10, 40, 70, 60]],
                    lines=[(6, 37, 74, 63, "a=1")])]
    media.save_y(media.frame_path(tmp_path/"reference", frame), y)

    def decode(args, **kwargs):
        assert "eq(n,2)" in args[args.index("-filter_complex")+1]
        strips.tofile(args[args.index("[markers]")+5])
        y[:8, :288] = strips[2]
        y.tofile(args[-1])

    class Reader:
        def read(self, crops):
            return ["a=1"]

    monkeypatch.setattr(replay.subprocess, "run", decode)
    result = replay.score(tmp_path, tmp_path, ids, samples, Reader())
    assert result[0]["frame"] == frame and result[0]["ssim"] == 1 and result[0]["errors"] == 0
    assert not (tmp_path/"reference/ocr.json").exists()
    # A corrupt CRC on an unscored AU still invalidates the stream.
    strips[0, 4, 40*6+3] ^= 255
    with pytest.raises(ValueError, match="CRC"):
        replay.score(tmp_path, tmp_path, ids, samples, Reader())


def test_all_six_presentations_required_without_biasing_coverage(tmp_path, monkeypatch):
    quality = tmp_path/"quality"
    (quality/"reference").mkdir(parents=True)
    (tmp_path/"replay").mkdir()
    samples = [dict(frame=WARM+i, sample=1, motion="still" if i % 2 else "scroll") for i in range(1, 381)]
    truth = quality/"reference/truth.json"
    data.write(truth, samples)
    data.write(quality/"manifest.json", dict(ocr="model"))
    data.write(quality/"inputs.json", {"reference/truth.json": data.digest(truth)})
    monkeypatch.setattr(data, "checked_preset", lambda: {})
    monkeypatch.setattr(data, "fingerprints", lambda _: {})
    monkeypatch.setattr(replay, "timeline", lambda _: [(None, sample) for sample in samples])
    monkeypatch.setattr(replay, "glyphs", lambda _: None)
    monkeypatch.setattr(replay, "Recognizer", lambda _: type("Reader", (), {"digest": "model"}))

    def inspect(folder, mode, repeat, picks, labels):
        missing = WARM + repeat + (3 if mode == "apply" else 0)
        rate = TARGET if mode == "off" else TARGET + (repeat-2)*70_000
        trial = dict(mode=mode, repeat=repeat, encoded=FRAMES, visible=FRAMES-1, duplicates=0, applied=0,
                     correct=0, lost=0, visible_samples=379, coverage=(FRAMES-1)/FRAMES, sample_coverage=379/380,
                     actual_bps=rate, wall_seconds=120, frozen_fraction=0, age_p95_ms=repeat*10,
                     still_encoded=2400, still_applied=0, still_correct=0, still_lost=0,
                     scroll_encoded=1200, scroll_applied=0, scroll_correct=0, scroll_lost=0)
        for prefix in ("", "still_", "scroll_"):
            trial.update({prefix+k: 0 for k in ("ticks", "applied_ticks", "correct_ticks", "lost_ticks")})
        return trial, [], set(range(WARM+1, WARM+FRAMES+1)) - {missing}

    def score(quality, folder, ids, shared, reader):
        assert shared == samples[6:]
        return [dict(motion=r["motion"], characters=10, errors=1, critical=1, critical_errors=0,
                     ssim=.94, text_mse=1.) for r in shared]

    monkeypatch.setattr(replay, "inspect", inspect)
    monkeypatch.setattr(replay, "score", score)
    result = replay.run(tmp_path)
    assert result["common_frames"] == FRAMES-6 and result["common_samples"] == 374
    assert all(r["samples"] == 374 and r["visible_samples"] == 379 for r in result["trials"])
    assert all(s["age_p95_ms"] == 20 and s["characters"] == 374*30 for s in result["summary"])
    assert len(result["motion"]) == 4 and all(s["samples"] == 187*3 for s in result["motion"])
    assert [r["encoded"] for r in result["motion"]] == [7200, 3600, 7200, 3600]
    assert [p["comparable"] for p in result["pairs"]] == [False, True, False]
    assert not result["comparable"] and result == data.read(tmp_path/"replay.json")
