"""Check the actual validation timeline, the shared W08 harness and case attribution."""
import numpy as np
import pytest

from ml import data
from ml.report import crop, mistakes, validation
from ml.tune import coverage, match_blocks, media, methods, sample_schedule, timing


def test_validation_tape():
    config = data.checked_preset()
    preset = data.read(data.W08)
    preset.update(warmup_seconds=12, still_seconds=2)
    offsets = list(timing(config, preset))
    assert offsets == [(0, "still")]*60 + [(t, "scroll") for t in range(300)]
    period, positions = sample_schedule(preset)
    ids = [i for i in range(len(offsets)*5) if i % period in positions]
    assert len(ids) == len(set(ids)) == 120
    assert np.bincount(np.array(ids) % 60).tolist() == [2]*60
    assert sum(offsets[i % 360][1] == "still" for i in ids) == 20
    preset["warmup_seconds"] = 2
    with pytest.raises(ValueError, match="warm-up"):
        list(timing(config, preset))


def test_matched_budgets():
    scores = np.zeros((68, 120), np.float32)
    edges = np.linspace(.1, 1., scores.size).reshape(scores.shape)
    scores.flat[:500] = .95
    for cap in (480, 720, 1200, 2040):
        roi, sobel = match_blocks(scores, edges, .9, cap)
        assert roi.sum() == sobel.sum() == min(cap, 500)
        assert (roi & sobel).sum() == 0
    roi, sobel = match_blocks(scores, edges, .99, 1200)
    assert not roi.any() and not sobel.any()


def test_coverage_weights_frames_equally():
    info = [dict(frame=i, epoch=int(i > 1), category="code", motion="scroll") for i in (1, 2, 3)]
    counts = []
    for frame, pixels, hits in ((1, 10, 0), (2, 100, 100), (3, 10, 5)):
        row = dict(frame=frame, ink=pixels)
        for cap in (480, 720, 1200, 2040):
            row.update({str(cap): 2, f"roi_{cap}": hits, f"sobel_{cap}": pixels//2})
        counts.append(row)
    rows = list(coverage(info, counts))
    assert len(rows) == 8
    assert all(r["roi"] == .75 and r["sobel"] == .5 and r["frames"] == 2 for r in rows)
    with pytest.raises(ValueError, match="Unmatched"):
        list(coverage(info, counts[::-1]))


@pytest.mark.parametrize("learned", [False, True])
def test_masks_reach_encoder_in_order(learned, tmp_path, monkeypatch):
    root = tmp_path / "streams"
    root.mkdir()
    preset = data.read(data.W08)
    preset.update(targets_bps=[2000000], trials=1)
    cases = methods(preset["qp_deltas"]) if learned else media.variants(preset)
    names = (["sobel", "oracle"] if not learned else
             [f"{mode}-{cap}" for mode in ("roi", "sobel") for cap in (480, 720, 1200, 2040)])
    for i, name in enumerate(names):
        mask = np.zeros((2, 8160), np.int8)
        mask[0, i] = mask[1, -1-i] = 1
        mask.tofile(root / (name + ".mask"))

    def encode(host, folder, mode, bps, frames):
        if mode not in ("plain", "aq"):
            name = folder.name.split("k-")[1].split("-r")[0]
            delta = cases[name][1]
            i = names.index(name[:-len(str(delta))])
            qp = np.fromfile(root / (mode + ".qp"), np.int8)
            assert qp.size == 16320 and np.flatnonzero(qp).tolist() == [i, 16319-i]
            assert qp[i] == qp[-1-i] == delta
        return dict(actual_bps=bps)

    monkeypatch.setattr(media, "encode", encode)
    trials = media.encode_trials(None, tmp_path, preset, [1, 2], methods=cases if learned else None)
    assert [r["method"] for r in trials] == list(cases)


def test_mistakes_before_budget_and_bottom_clip():
    prob = np.zeros((4, 68, 120), np.float32)
    truth = np.zeros_like(prob, dtype=np.uint8)
    categories = np.array(["zh", "code", "cad", "mixed"])
    prob[:, 0:5] = .98
    truth[:, 0:5] = 1
    prob[0, 10, 19] = .99
    truth[-1, -1, -1] = 1
    cases = list(mistakes(prob, truth, categories, .9))
    assert cases == [("FP", 0, 19, 10), ("FN", 3, 119, 67)]
    rows = validation(prob, truth, categories, .9)
    for row in rows:
        if row["category"] == "all":
            assert row["fn"] - row["budget_fn"] == 1
            assert row["budget_fn"] == (481 if row["cap"] == 480 else 0)
    plane = np.zeros((1080, 1920), np.uint8)
    plane[-8:, -16:] = 255
    patch, (x, y, right, bottom) = crop(plane, 119, 67)
    assert (x, y, right, bottom) == (256, 80, 287, 95)
    assert np.all(np.asarray(patch)[y:, x:] == 255)
