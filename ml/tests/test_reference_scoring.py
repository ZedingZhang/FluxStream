"""W15 reference scoring and OCR preprocessing without model inference."""
from hashlib import sha256
from unittest.mock import Mock

import cv2
import numpy as np
import pytest

from ml.tune import Recognizer, metrics, scoring


def test_strict_case_sign_and_decimal():
    row = scoring.reference_errors(" A -1.2 ", " a +1,2 ")
    assert row == dict(errors=3, characters=8, critical_errors=2, critical=3,
                       no_space_errors=3, no_space_characters=5, space_only_lines=0, missing_space_lines=0)
    assert all(type(value) is int for value in row.values())
    assert scoring.reference_errors("-1.25", "125")["critical_errors"] == 2
    # The existing substitution-first tie break determines the critical count.
    assert scoring.reference_errors("O0Il1", "0O1I1")["critical_errors"] == 2


@pytest.mark.parametrize("truth,prediction,errors,no_space_errors,space_only,missing", [
    (" 甲 乙 ", "甲乙", 3, 0, 1, 1),
    ("甲  乙", "甲 乙", 1, 0, 1, 1),
    ("甲乙", " 甲 乙 ", 3, 0, 1, 0),
    ("甲 乙", "甲乙 ", 2, 0, 1, 0),
    ("甲  乙", "甲乙 ", 2, 0, 1, 0),
    (" 甲 乙 ", " 甲 乙 ", 0, 0, 0, 0),
    ("甲 乙", "甲丙", 2, 1, 0, 0),
])
def test_space_diagnostics(truth, prediction, errors, no_space_errors, space_only, missing):
    row = scoring.reference_errors(truth, prediction)
    assert (row["errors"], row["characters"]) == (errors, len(truth))
    assert (row["space_only_lines"], row["missing_space_lines"]) == (space_only, missing)
    assert (row["no_space_errors"], row["no_space_characters"]) == (no_space_errors, 2)


def test_only_ascii_spaces_are_removed_and_legacy_edits_trim():
    row = scoring.reference_errors("甲\t乙\u3000", "甲乙")
    assert (row["no_space_errors"], row["no_space_characters"]) == (2, 4)
    assert row["space_only_lines"] == 0
    assert metrics.edits(" 甲 乙 ", "甲 乙") == (0, 3, 0)
    assert metrics.edits(" 甲 乙 ", "甲 乙", trim=False) == (2, 5, 0)


def test_ocr_scaling_and_raw_cache():
    reader = Recognizer.__new__(Recognizer)
    reader.cache = {}
    reader.symbols = ["", "A", " "]
    reader.session = Mock()
    scores = np.eye(3, dtype=np.float32)[[2, 2, 0, 1, 1, 2, 2]]
    reader.session.run.return_value = (scores[None],)
    crop = np.arange(15 * 97, dtype=np.uint8).reshape(15, 97)

    assert reader.read([crop, crop.copy()]) == ["A", "A"]
    assert reader.read([crop], trim=False) == [" A "]
    assert reader.read([crop], width_percent=115, trim=False) == [" A "]
    assert reader.read([crop], width_percent=115) == ["A"]
    assert reader.session.run.call_count == 2
    # Round up only after scaling. Rounding 310.4 to 311 first would give 358.
    for call, width, padded in zip(reader.session.run.call_args_list, (311, 357), (320, 384), strict=True):
        data = call.args[1]["x"]
        assert data.shape == (1, 3, 48, padded)
        expected = cv2.resize(crop, (width, 48), interpolation=cv2.INTER_LINEAR)
        np.testing.assert_array_equal(data[0, 0, :, :width], expected.astype(np.float32) / 127.5 - 1)
        assert not data[:, :, :, width:].any()

    other = crop.copy()
    other[0, 0] = 255
    reader.cache[other.shape, sha256(other.tobytes()).digest()] = "legacy"
    assert reader.read([other, crop]) == ["legacy", "A"]
    assert reader.session.run.call_count == 2
    for invalid in (0, -1, 1.5, True):
        with pytest.raises(ValueError):
            reader.read([crop], width_percent=invalid)


def test_reference_crops_keep_original_pixels_and_order():
    y = np.arange(80, dtype=np.uint8).reshape(8, 10)
    crops = scoring.reference_crops(y, [(5, 4, 8, 7, "B"), (2, 1, 4, 3, "A")], [2, 1])
    np.testing.assert_array_equal(crops[0], y[3:8, 3:10])
    np.testing.assert_array_equal(crops[1], y[:4, :6])
    assert all(np.shares_memory(y, crop) for crop in crops)
    full, = scoring.reference_crops(y, [(0, 0, 10, 8, "边界")], [0, 0])
    np.testing.assert_array_equal(full, y)


@pytest.mark.parametrize("box", [
    (0, 1, 4, 4), (1, 0, 4, 4), (1, 1, 5, 4), (1, 1, 4, 5),
    (2, 1, 2, 4), (1, 3, 4, 2), (1, 1, 3.5, 4),
])
def test_reference_crops_reject_invalid_ink_or_padding_overflow(box):
    y = np.zeros((5, 5), np.uint8)
    with pytest.raises(ValueError):
        scoring.reference_crops(y, [(*box, "A")], [1, 1])


def test_reference_crops_validate_plane_and_padding():
    y = np.zeros((5, 5), np.uint8)
    lines = [(1, 1, 4, 4, "A")]
    for invalid in (y.astype(np.float32), y[:, :, None]):
        with pytest.raises(ValueError):
            scoring.reference_crops(invalid, lines, [0, 0])
    for padding in (None, [], [1], [-1, 0], [0, -1], [1.5, 0], [0, True]):
        with pytest.raises(ValueError):
            scoring.reference_crops(y, lines, padding)


@pytest.mark.parametrize("inverted", [False, True])
def test_pixel_gap_crops_are_label_free_and_keep_raw_predictions(inverted):
    from ocr import word_crops

    image = np.full((16, 46), 25, dtype=np.uint8)
    for left in (4, 11, 26, 33, 40):
        image[3:13, left:left+4] = 224
    if inverted:
        image = 251-image
    first, second = word_crops(image, [4, 3])
    np.testing.assert_array_equal(first, image[:, :19])
    np.testing.assert_array_equal(second, image[:, 22:])
    assert np.shares_memory(image, first) and np.shares_memory(image, second)

    reader = Recognizer.__new__(Recognizer)
    reader.read = Mock(return_value=["X", "-1.2 ", "A"])
    plain = np.zeros((16, 46), np.uint8)
    lines = reader.read_reference([image, plain], padding=[4, 3], width_percent=100, split_words=True)
    assert lines == ["X -1.2 ", "A"]  # Never trim or replace the recognized suffix.
    assert reader.read.call_args.kwargs == dict(width_percent=100, trim=False)
    assert len(reader.read.call_args.args[0]) == 3


def test_even_spacing_remains_a_single_line():
    from ocr import word_crops

    image = np.full((20, 48), 22, dtype=np.uint8)
    for left in (4, 14, 24, 34):
        image[3:17, left:left+4] = 218
    whole, = word_crops(image, [4, 3])
    np.testing.assert_array_equal(whole, image)
