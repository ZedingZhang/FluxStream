"""Frame and ink contracts using only training and validation documents."""
import numpy as np
import pytest

from ml.data import PRESET, read
from ml.render import Document

CONFIG = read(PRESET)
GROUPS = CONFIG["train"]["groups"] + CONFIG["validation"]["groups"]


@pytest.mark.parametrize("category,template,document,font", GROUPS)
def test_visible_ink(category, template, document, font):
    spec = dict(category=category, template=template, document=document, font=font, seed=38)
    y, alpha, lines = Document(spec).frame(0)
    for image in (y, alpha):
        assert image.shape == (1080, 1920)
        assert image.dtype == np.uint8 and image.flags.c_contiguous
    assert y.min() >= 16 and y.max() <= 235
    assert not alpha[:16].any() and np.ptp(y[:16]) == 0
    assert len({line[-1] for line in lines}) > 16

    boxes = np.zeros_like(alpha, dtype=bool)
    for l, t, r, b, text in lines:
        assert text and 0 <= l < r <= 1920 and 16 <= t < b <= 1080
        patch = alpha[t:b, l:r]
        assert patch.any() and not boxes[t:b, l:r].any()
        if t > 16 and b < 1080:
            assert all(edge.any() for edge in (patch[0], patch[-1], patch[:, 0], patch[:, -1]))
            assert patch.min() == 0 and patch.max() >= 128  # Glyphs, not solid rectangles
        boxes[t:b, l:r] = True
    assert not alpha[~boxes].any()
    ink = alpha >= 240
    assert ink.any() and np.all(np.abs(y[ink].astype(int) - int(y[0, 0])) > 100)
    assert np.ptp(y[~boxes]) > 150  # High-contrast graphics remain unlabelled


def test_scroll_and_random_access():
    spec = dict(category="code", template="diff", font="trebuc.ttf", seed=38)
    doc = Document(spec)
    y, mask, lines = doc.frame(0)
    next_y, next_mask, _ = doc.frame(1)
    assert any(b == 1080 for _, _, _, b, _ in lines)
    assert any(np.array_equal(mask[16+dy:], next_mask[16:-dy]) for dy in range(1, 20))
    assert not np.array_equal(y, next_y)
    doc.frame(299)
    # Later rows must not change an earlier viewport, including clipped glyphs.
    for replay in (doc, Document(spec)):
        image, alpha, truth = replay.frame(0)
        assert truth == lines
        np.testing.assert_array_equal(image, y)
        np.testing.assert_array_equal(alpha, mask)
    assert Document(dict(spec, seed=39)).frame(0)[2] != lines
    for invalid in (-1, 300, 1.5):
        with pytest.raises(ValueError):
            doc.frame(invalid)
