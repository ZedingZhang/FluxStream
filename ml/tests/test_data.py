"""Protect the held-out set, frame grouping and the encoder's 120 x 68 grid."""
from copy import deepcopy
from itertools import combinations

import numpy as np
import pytest

from ml import data


def test_split_before_expansion():
    config = data.checked_preset()
    assert data.digest(data.HOLDOUT) == "6115431850309be10c8bcf218cd9830e2091e51f59cfe0a9d27eca67931429de"
    parts = {k: list(data.documents(config, k)) for k in data.SPLITS}
    assert [(sum(d["kind"] == "still" for d in rows), sum(d["kind"] == "clip" for d in rows))
            for rows in parts.values()] == [(1400, 21), (300, 5), (300, 4)]
    for a, b in combinations(parts.values(), 2):
        for key in ("template", "document", "seed", "id", "font"):
            assert {d[key] for d in a}.isdisjoint(d[key] for d in b)
    for part, size in (("train", 2030), ("validation", 450)):
        samples = list(data.sample_index(config, part))
        assert len(samples) == size
        for clip in (d for d in parts[part] if d["kind"] == "clip"):
            assert [t for d, t in samples if clip == d] == list(range(0, 300, 10))
    with pytest.raises(ValueError, match="Only train"):
        list(data.sample_index(config, "test"))


def test_leakage_including_font_variants():
    config = data.checked_preset()
    prior = data.read(data.W08)
    for field in ("document", "template", "font"):
        bad = deepcopy(prior)
        bad["development"][0][field] = prior["holdout"][1][field].upper()
        with pytest.raises(ValueError, match="overlap"):
            data.validate_groups(config, bad)
    config["validation"]["groups"][0][-1] = "courbd.ttf"
    with pytest.raises(ValueError, match="overlap"):
        data.validate_groups(config, prior)


def test_pixels_to_visible_macroblocks():
    y = np.full((1080, 1920), 16, np.uint8)
    y[:2, :2] = [[235, 16], [235, 16]]
    y[-2:, -2:] = 235
    half = data.thumbnail(y)
    assert half.shape == (544, 960)
    assert half[0, 0] == 126 and half[539, -1] == 235 and np.all(half[540:] == 16)
    # 2% of 256 is 5.12, but only 2.56 in the 8-line bottom row.
    alpha = np.zeros_like(y)
    alpha[0, :5] = alpha[0, -6:] = 128
    alpha[-1, :2] = alpha[-1, -3:] = 255
    alpha[16:32, 16:32] = 127
    np.testing.assert_array_equal(np.flatnonzero(data.targets(alpha)), [119, 8159])
    alpha[0, 5] = alpha[-1, 2] = 128
    np.testing.assert_array_equal(np.flatnonzero(data.targets(alpha)), [0, 119, 8040, 8159])
    for fn in data.thumbnail, data.targets:
        with pytest.raises(ValueError):
            fn(y[:-1])
