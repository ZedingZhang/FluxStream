"""The small model in Git must reproduce the documented validation policy on CPU."""
import csv

import numpy as np
import torch

from ml import data, model, train, tune
from ml.render import Document

BUNDLE = data.ROOT / "ml/weights/text-roi-v1"
SAMPLES = data.ROOT / "docs/samples"


def test_published_model():
    torch.set_num_threads(2)
    params = data.read(BUNDLE / "training.json")
    card = data.read(BUNDLE / "selection.json")
    path = BUNDLE / "weights.npz"
    assert data.digest(path) == params["weights"] == card["weights"]
    assert params["dataset"] == data.digest(SAMPLES / "roi-dataset.json")
    assert params["threshold"] == card["threshold"]
    for key, src in (("holdout", data.HOLDOUT), ("preset", data.PRESET), ("renderer", data.ROOT / "ml/render.py")):
        assert params["inputs"][key] == data.digest(src)
    net = model.load_weights(path)
    assert sum(p.numel() for p in net.parameters()) == params["parameters"] == 15257
    frames, truth = [], []
    for doc in tune.clips(data.checked_preset()):
        image, alpha, _ = Document(doc).frame(0)
        frames.append(data.thumbnail(image))
        truth.append(data.targets(alpha))
    prob = train.predict(net, torch.from_numpy(np.stack(frames)))
    assert model.counts(prob >= card["threshold"], np.stack(truth))["f1"] > .85
    qp = np.stack([model.select(p, card["threshold"], card["cap"]) for p in prob]) * card["delta"]
    assert qp.dtype == np.int8 and qp.shape == (5, 68, 120)
    assert set(np.unique(qp)) == {0, card["delta"]}
    assert np.all((qp < 0).sum((1, 2)) <= card["cap"])


def test_replay_selection():
    preset = data.read(data.W08)
    with (SAMPLES / "roi-scores.csv").open(encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream))
    methods = tune.methods(preset["qp_deltas"])
    assert len(rows) == len(methods) and {r["method"] for r in rows} == set(methods)
    for row in rows:
        for key in ("cap", "delta", "critical_errors"):
            row[key] = int(row[key])
        for key in ("actual_bps", "cer", "ssim"):
            row[key] = float(row[key])
        assert methods[row["method"]] == (row["mode"], row["delta"])
        assert row["cer"] == int(row["errors"])/int(row["characters"])
        assert (int(row["decoded"]), int(row["samples"])) == (2160, 120)
    expected = data.read(BUNDLE / "selection.json")
    for k, v in tune.choose(rows, preset["decision"]).items():
        assert expected[k] == v


def test_small_symbol_index():
    with (SAMPLES / "roi-symbols.csv").open(encoding="utf-8") as stream:
        cases = list(csv.DictReader(stream))
    assert len({(r["frame"], r["line"]) for r in cases}) == len(cases) == 428
    assert sum(len(r["truth"]) for r in cases) == 5437
    valid = {doc["id"] for doc in tune.clips(data.checked_preset())}
    assert all(r["document"] in valid and 0 <= int(r["offset"]) < 300 for r in cases)
    assert all(0 < int(r["ink_height"]) <= 16 and set(r["truth"]) & set(".-±;") for r in cases)
    # Crop includes three pixels of vertical padding on both sides.
    sample = dict(document="validation-clip-0001", offset=2, motion="scroll", frame=783,
                  lines=[(8, 8, 80, 30, "-0.1"), (8, 8, 80, 31, "±1"), (8, 8, 80, 30, "test")])
    result = list(tune.symbol_lines([sample], 3))
    assert len(result) == 1 and result[0]["truth"] == "-0.1" and result[0]["ink_height"] == 16
