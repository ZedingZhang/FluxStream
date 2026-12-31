"""CPU-only regression checks for the network and validation policy."""
import numpy as np
import pytest
import torch

from ml import data
from ml.model import TextROI, counts, load_weights, normalize, save_weights, select
from ml.train import loss, threshold_search
from ml.tune import choose, clips, methods


def test_grid_loss_and_weight_roundtrip(tmp_path):
    torch.set_num_threads(2)
    torch.manual_seed(18)
    net = TextROI()
    planes = torch.full((2, 544, 960), 16, dtype=torch.uint8)
    planes[0, :540, 3:12] = 235
    planes[1, :540, -1] = 112
    x = normalize(planes)
    assert x.shape == (2, 1, 544, 960)
    assert x.min() == 0 and x.max() == 1 and torch.all(x[:, :, 540:] == 0)
    logits = net.logits(x)
    assert logits.shape == (2, 1, 68, 120)
    value = loss(logits, torch.zeros_like(logits), torch.tensor(2.))
    value.backward()
    assert all(p.grad is not None and torch.isfinite(p.grad).all() for p in net.parameters())
    net.eval()
    with torch.no_grad():
        before = net(x)
        assert torch.all((before >= 0) & (before <= 1))
        path = tmp_path / "weights.npz"
        save_weights(net, path)
        reload = load_weights(path)
        torch.testing.assert_close(before, reload(x), rtol=0, atol=0)
        assert reload(x[:1]).shape == (1, 1, 68, 120)
        np.savez(path, invalid=np.zeros((1,)))
        with pytest.raises(ValueError, match="Invalid model tensor"):
            load_weights(path)


def test_roi_order_budget_and_empty():
    grid = np.zeros((68, 120), np.float32)
    assert not select(grid, .5, 2040).any()
    grid[0, 0] = grid[0, -1] = grid[-1, 0] = .5
    grid[-1, -1] = .9
    selected = select(grid, .5, 3)
    assert selected.dtype == np.int8
    qp = selected * -5
    assert qp.nbytes == 8160
    assert np.flatnonzero(qp).tolist() == [0, 119, 8159]
    assert qp[-1, -1] == -5
    assert select(grid, .5, 2040).sum() == 4
    for cap in (0, -1, 2041):
        with pytest.raises(ValueError):
            select(grid, .5, cap)
    for bad in (np.full_like(grid, np.nan), grid[:-1]):
        with pytest.raises(ValueError):
            select(bad, .5, 720)


def test_precision_and_threshold():
    truth = np.array([1, 1, 0, 0])
    actual = counts(np.array([1, 0, 1, 0]), truth)
    assert actual == dict(tp=1, fp=1, fn=1, precision=.5, recall=.5, f1=.5)
    scores, threshold = threshold_search(np.array([.9, .66, .64, .11]), truth)
    assert threshold == .65 and max(r["f1"] for r in scores) == 1.
    assert threshold_search(truth, truth)[1] == .5


def test_validation_sweep_and_constraints():
    config = data.checked_preset()
    assert len(clips(config)) == 5
    assert all(doc["id"].startswith("validation-clip-") for doc in clips(config))
    baseline = data.read(data.W08)
    settings = methods(baseline["qp_deltas"])
    assert len(settings) == 26 and settings["roi-720-3"] == ("roi", -3)
    for invalid in ([-3, -3, -5], [-3, -5], [-2, -3, -4]):
        with pytest.raises(ValueError, match="QP deltas"):
            methods(invalid)
    policy = baseline["decision"]

    def trial(mode, cap, delta, cer, ssim=.92, critical=5):
        return dict(mode=mode, method=f"{mode}-{cap}{delta}", cap=cap, delta=delta, cer=cer,
                    actual_bps=2_000_000, critical_errors=critical, ssim=ssim)

    rows = [trial("plain", 0, 0, .21), trial("sobel", 720, -2, .19),
            trial("sobel", 480, -5, .17), trial("roi", 720, -5, .11, .90),
            trial("roi", 720, -3, .12, .92, 7)]
    with pytest.raises(ValueError, match="admissible"):
        choose(rows, policy)
    rows.append(trial("roi", 720, -2, .14, .91))
    result = choose(rows, policy)
    assert result["method"] == "roi-720-2" and result["baseline"] == "sobel-720-2"
    rows[-1]["actual_bps"] = 2_060_000
    assert choose(rows, policy)["max_rate_gap"] == .03
    rows[-1]["actual_bps"] += 1
    with pytest.raises(ValueError, match="bitrates"):
        choose(rows, policy)
    for row in rows:
        row["actual_bps"] = 1_500_000
    with pytest.raises(ValueError, match="bitrates"):
        choose(rows, policy)
