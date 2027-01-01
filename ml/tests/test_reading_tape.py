"""Check the complete W16 schedule using tiny NV12 planes in place of a 14 GB file."""
from hashlib import sha256
from unittest.mock import Mock

import pytest

from ml import data, reading, reading_tape as tape


def test_locked_development_schedule():
    _, main, frames = tape._schedule()
    assert len(main) == 304 and all(key.startswith("dev-") for key in main)
    assert len(frames) == 4500 and not any(r["sample"] for r in frames[:900])
    for i, row in enumerate(frames):
        assert row["frame"] == i+1
        assert row["layout"] == i//900*76 + min(i%900//8, 75) + 1  # quality_replay.cpp
        assert row["category"] == ("mixed", "zh", "code", "cad", "mixed")[i//900]
        assert row["offset"] == max(0, i%900 - 600)
    samples = [r for r in frames if r["sample"]]
    assert len(samples) == 380
    still = [r for r in samples if r["motion"] == "still"]
    assert [r["document"] for r in still] == [f"dev-still-{i:04}" for c in range(4) for i in range(c, 300, 4)]
    assert [r["frame"] for r in still] == [
        901+900*(i//75)+8*(i%75)+(7*i+5)%8 for i in range(300)]
    scroll = [r for r in samples if r["motion"] == "scroll"]
    assert [r["document"] for r in scroll] == [f"dev-clip-{i//20:04}" for i in range(80)]
    assert [r["offset"] for r in scroll] == [15*(i%20)+(7*i+5)%15 for i in range(80)]


@pytest.fixture
def tiny(monkeypatch):
    config = data.read(reading.PRESET)
    docs = list(reading.documents(config, "dev"))

    class TinySequence:
        def __init__(self, doc):
            assert doc["id"].startswith("dev-") and doc["motion"] in ("still", "scroll")
            self.seed = doc["seed"]

        def frame(self, t):
            return ((self.seed+t).to_bytes(4, "little"), None, None)

    frozen = []
    for doc in docs:
        pixels = sha256()
        if doc["motion"] in ("still", "scroll"):
            for t in reading.sample_times(doc):
                pixels.update(sha256(TinySequence(doc).frame(t)[0]).digest())
        frozen.append(dict(image_sha256=pixels.hexdigest()))
    monkeypatch.setattr(tape, "checked_manifest", lambda *_: (config, docs, frozen))
    monkeypatch.setattr(reading, "Sequence", TinySequence)
    monkeypatch.setattr(tape, "W", 2)
    monkeypatch.setattr(tape, "H", 2)
    return config, docs, frozen


def test_prepare_once_and_validate_source(tmp_path, tiny):
    rows = tape.prepare(tmp_path)
    quality = tmp_path / "quality"
    source = quality / "streams/source.nv12"
    raw = source.read_bytes()
    assert len(raw) == 4500*6 and raw[:900*6] == raw[-900*6:]
    assert raw[4::6] == raw[5::6] == b"\x80"*4500
    assert tape.load(tmp_path, verify_source=True) == rows
    with pytest.raises(FileExistsError):
        tape.prepare(tmp_path)
    source.write_bytes(bytes([raw[0] ^ 1])+raw[1:])
    assert tape.load(tmp_path) == rows
    with pytest.raises(ValueError, match="tape changed"):
        tape.load(tmp_path, verify_source=True)
    source.write_bytes(raw[:-1])
    with pytest.raises(ValueError, match="tape changed"):
        tape.load(tmp_path)


def test_reject_reordered_frames_even_with_updated_hash(tmp_path, tiny):
    tape.prepare(tmp_path)
    quality = tmp_path / "quality"
    frames = quality / "frames.csv"
    lines = frames.read_bytes().splitlines(keepends=True)
    lines[1], lines[2] = lines[2], lines[1]
    frames.write_bytes(b"".join(lines))
    index = quality / "inputs.json"
    inputs = data.read(index)
    inputs["frames.csv"] = data.digest(frames)
    data.write(index, inputs)
    with pytest.raises(ValueError, match="schedule changed"):
        tape.load(tmp_path)
    inputs["corpus_sha256"] = "f"*64
    data.write(index, inputs)
    with pytest.raises(ValueError, match="lock changed"):
        tape.load(tmp_path)


@pytest.mark.parametrize("index", [0, 300])
def test_reject_changed_w15_sample_pixels(tmp_path, tiny, index):
    _, _, frozen = tiny
    frozen[index]["image_sha256"] = "f"*64
    with pytest.raises(ValueError, match="pixels changed"):
        tape.prepare(tmp_path)
    assert not (tmp_path / "quality/inputs.json").exists()


def test_reject_non_dev_before_render(tmp_path, tiny):
    _, docs, _ = tiny
    docs[0]["id"] = "other-still-0000"
    with pytest.raises(ValueError, match="development documents"):
        tape.prepare(tmp_path)
    assert not (tmp_path / "quality").exists()


def test_recheck_lock_before_publishing(tmp_path, tiny, monkeypatch):
    monkeypatch.setattr(tape, "checked_manifest", Mock(side_effect=[tiny, ValueError("Corpus lock changed")]))
    with pytest.raises(ValueError, match="lock changed"):
        tape.prepare(tmp_path)
    assert not (tmp_path / "quality/inputs.json").exists()
