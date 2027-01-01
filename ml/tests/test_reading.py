"""Check the v2 manifest and event timing. Never render any sealed document."""
from copy import deepcopy
from hashlib import sha256

import numpy as np
import pytest

from ml import data, reading as r, reading_manifest as manifest


@pytest.fixture(scope="module")
def corpus():
    return manifest.inputs()


def test_groups_and_schedule(corpus):
    config, parts, prior, provenance = corpus
    assert data.digest(data.HOLDOUT) == "6115431850309be10c8bcf218cd9830e2091e51f59cfe0a9d27eca67931429de"
    assert len(prior) == 2030
    assert all(provenance["reused_from_v1"].values())
    assert config["fps"] * config["clip_seconds"] == 300
    for docs in parts.values():
        assert len(docs) == 316
        assert sum(len(r.sample_times(d)) for d in docs) == 620
        for category in r.CATEGORIES:
            group = [d for d in docs if d["category"] == category]
            assert [d["motion"] for d in group] == ["still"]*75 + list(r.CLIPS)
            assert sum(len(d["stops"]) for d in group) == 12
            for doc in group:
                times = r.sample_times(doc)
                assert times == sorted(set(times)) and 0 <= min(times) <= max(times) < 300
                assert set(doc["stops"]).issubset(times)


@pytest.mark.parametrize("field", ["id", "seed", "template", "document", "font"])
def test_reject_cross_split_copy(corpus, field):
    _, parts, prior, _ = corpus
    bad = deepcopy(parts)
    bad["sealed"][0][field] = bad["dev"][0][field]
    with pytest.raises(ValueError, match="Duplicate|Overlapping"):
        manifest.validate_groups(bad, prior)


def test_duplicate_document_page_seed_and_face_variant(corpus):
    _, parts, prior, _ = corpus
    bad = deepcopy(parts)
    bad["dev"][1]["id"] = bad["dev"][0]["id"].upper()
    with pytest.raises(ValueError, match="document ID"):
        manifest.validate_groups(bad, prior)
    bad = deepcopy(parts)
    bad["dev"][308]["page_seeds"][1] = prior[-1]["seed"]
    with pytest.raises(ValueError, match="seed"):
        manifest.validate_groups(bad, prior)
    bad = deepcopy(parts)
    bad["sealed"][1]["font"] = "consolab.ttf"
    with pytest.raises(ValueError, match="font families"):
        manifest.validate_groups(bad, prior)


def test_copy_even_under_new_id():
    seen = set(), set()
    manifest.extend_unique(seen, {b"text"}, {b"image"})
    with pytest.raises(ValueError, match="text"):
        manifest.extend_unique(seen, {b"text"}, {b"another image"})
    with pytest.raises(ValueError, match="pixels"):
        manifest.extend_unique(seen, {b"new text"}, {b"image"})


def test_sealed_collection_fails_before_render(corpus, monkeypatch):
    config, parts, _, _ = corpus
    monkeypatch.setattr(r, "Sequence", lambda *_: pytest.fail("accessed holdout"))
    with pytest.raises(ValueError, match="development"):
        manifest.scan(config, parts["sealed"], (set(), set()), collect=lambda *_: None)


@pytest.mark.parametrize("category", r.CATEGORIES)
def test_events_are_real_frames(corpus, category):
    docs = corpus[1]["dev"]
    for doc in (d for d in docs if d["category"] == category and d["stops"]):
        seq = r.Sequence(doc)
        coords = [r.position(doc, t) for t in range(300)]
        assert all(0 <= offset < 300 for _, offset in coords)
        if doc["motion"] == "reverse":
            steps = np.diff([offset for _, offset in coords])
            assert steps.min() < 0 < steps.max()
        if doc["motion"] == "turn":
            assert {page for page, _ in coords} == set(range(5))
        for stop in doc["stops"]:
            before = seq.frame(stop-1)[0]
            frozen, ink, labels = seq.frame(stop)
            assert not np.array_equal(before, frozen)
            assert labels and ink.any() and not ink[:16].any()
            assert frozen.min() >= 16 and frozen.max() <= 235
            assert all(0 <= x0 < x1 <= 1920 and 16 <= y0 < y1 <= 1080 for x0, y0, x1, y1, _ in labels)
            np.testing.assert_array_equal(seq.frame(stop+14)[0], frozen)
        # Random access after a page turn or reverse must reproduce the same image.
        assert sha256(seq.frame(0)[0]).digest() == sha256(r.Sequence(doc).frame(0)[0]).digest()


def test_manifest_and_sealed_hash_only(tmp_path, corpus, monkeypatch):
    from shutil import copyfile
    from ml.reference import ROOT, RULES

    for name in (manifest.LOCK, *manifest.FILES.values()):
        copyfile(ROOT / name, tmp_path / name)
    monkeypatch.setattr(r, "Sequence", lambda *_: pytest.fail("manifest checks must not render"))
    digest = data.read(RULES)["corpus_sha256"]
    _, dev, frozen = manifest.checked_manifest(tmp_path, digest)
    assert dev == corpus[1]["dev"]
    assert all(row["id"].startswith("dev-") for row in frozen)
    with pytest.raises(ValueError, match="lock"):
        manifest.checked_manifest(tmp_path, "f"*64)
    copyfile(tmp_path / manifest.FILES["dev"], tmp_path / manifest.FILES["sealed"])
    with pytest.raises(ValueError, match="Changed manifest for sealed"):
        manifest.checked_manifest(tmp_path, digest)


def test_same_ink_and_boxes_for_repeated_dev_render(corpus):
    config, parts, _, _ = corpus
    docs = parts["dev"][:4]
    first = manifest.scan(config, docs, (set(), set()))
    assert first == manifest.scan(config, docs, (set(), set()))
    for item in first:
        assert all(len(item[name]) == 64 for name in manifest.HASHES)
    # Renaming an exact copy cannot make a new document.
    with pytest.raises(ValueError, match="Duplicate"):
        manifest.scan(config, [*docs, dict(docs[0], id="dev-copy")], (set(), set()))
