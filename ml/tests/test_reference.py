"""Adversarial W15 gates on tiny synthetic inputs, without running the OCR model."""
import csv
from copy import deepcopy

import pytest

from ml import data, reading, reference


def examples():
    return [dict(category=category, motion="still", truth="X -10.5") for category in reading.CATEGORIES]


def test_main_cer_keeps_spaces_sign_and_decimal():
    truth = examples()
    clean = [item["truth"] for item in truth]
    rows, errors = reference.scores(truth, clean)
    assert reference.gate(rows)["passed"] and not errors
    for bad in ("X-10.5", "X +10.5", "X -105"):
        rows, errors = reference.scores(truth, [bad, *clean[1:]])
        assert reference.gate(rows) == dict(passed=False, failed=["all", "zh"])
        assert errors[0]["errors"] == 1
        assert errors[0]["no_space_errors"] == int(bad != "X-10.5")
    with pytest.raises(ValueError):
        reference.scores(truth, clean[:-1])
    with pytest.raises(ValueError, match="Missing"):
        reference.gate(reference.scores(truth[:-1], clean[:-1])[0])


def test_single_category_and_exact_limits():
    truth = [dict(d, truth="a"*100) for d in examples()]

    def evaluate(counts):
        rows, _ = reference.scores(truth, ["a"*(100-n) for n in counts])
        return reference.gate(rows)

    assert evaluate([6, 2, 2, 2])["passed"]  # exactly 3% total, 6% in one category
    assert evaluate([0, 0, 7, 0]) == dict(passed=False, failed=["cad"])
    assert evaluate([4, 4, 4, 4]) == dict(passed=False, failed=["all"])


def test_no_masking_by_repeated_holds():
    truth = [dict(d, truth="a"*100) for d in examples()]
    truth += [dict(d, motion="turn") for d in truth]
    rows, _ = reference.scores(truth, ["a"*93, *(["a"*100]*7)])
    assert reference.gate(rows)["passed"]
    assert not reference.gate(rows, "main")["passed"]
    tampered = deepcopy(rows)
    tampered[0]["errors"] = 0
    with pytest.raises(ValueError, match="Inconsistent"):
        reference.gate(tampered)


def test_single_variable_profiles_and_limits():
    rules = data.read(reference.RULES)
    reference.verify_profiles(rules)
    bad = deepcopy(rules)
    bad["limits_percent"]["total"] = 4
    with pytest.raises(ValueError, match="rules"):
        reference.verify_profiles(bad)
    for field, new in (("width_percent", 112), ("padding", [4, 2]), ("split_words", "yes")):
        bad = deepcopy(rules)
        bad["profiles"]["words"][field] = new
        with pytest.raises(ValueError, match="variable"):
            reference.verify_profiles(bad)


def test_recheck_rejects_changed_frozen_label_before_ocr(monkeypatch):
    config = data.read(reading.PRESET)
    docs = list(reading.documents(config, "dev"))[:1]
    frozen = reference.scan(config, docs, (set(), set()))
    expected = [{key: str(value) for key, value in row.items()} for row in frozen]
    monkeypatch.setattr(reference, "checked_manifest", lambda *_: (config, docs, expected))
    frame = reading.Sequence.frame

    def corrupted(self, t):
        y, ink, labels = frame(self, t)
        labels[0] = (*labels[0][:-1], labels[0][-1]+" ")
        return y, ink, labels

    monkeypatch.setattr(reading.Sequence, "frame", corrupted)
    with pytest.raises(ValueError, match="annotation mismatch"):
        reference.prepare(None, None)


@pytest.mark.parametrize("fault", ["errors", "model", "rules"])
def test_failed_reference_run_retains_raw_lines_and_withholds_decision(tmp_path, monkeypatch, fault):
    import numpy as np

    model = tmp_path / "model"
    model.write_bytes(b"test")
    preset = tmp_path / "model.json"
    data.write(preset, dict(model_sha256=data.digest(model)))
    monkeypatch.setattr(reference, "MODEL", model)
    monkeypatch.setattr(data, "W08", preset)

    local = tmp_path / "rules.json"
    local.write_bytes(reference.RULES.read_bytes())
    monkeypatch.setattr(reference, "RULES", local)
    monkeypatch.setattr(reference, "checked_manifest", lambda *_: None)

    class BrokenReader:
        def __init__(self, path):
            self.digest = "changed" if fault == "model" else data.digest(path)

        def read_reference(self, crops, **options):
            if fault == "rules":
                local.write_bytes(local.read_bytes()+b" ")
            # Missing space on CAD only. 1 / 7 in CAD, 1 / 28 overall.
            return ["X-10.5" if t["category"] == "cad" else t["truth"] for t in truth]

    truth = [dict(item, document=f"dev-{i}", line=i, frame=0)
             for i in range(24) for item in examples()]
    crops = [np.zeros((28, 96), np.uint8)]*len(truth)
    monkeypatch.setattr(reference, "Recognizer", BrokenReader)
    monkeypatch.setattr(reference, "prepare", lambda *_: (truth, crops, [8, 5], [{}, {}]))
    run = tmp_path / "run"
    run.mkdir()
    if fault != "errors":
        with pytest.raises(ValueError, match="changed during"):
            reference.run(run)
        assert not (run / "manifest.json").exists()
        return
    with pytest.raises(ValueError, match="quality decision withheld"):
        reference.run(run, compare=True)
    record = data.read(run / "manifest.json")
    assert b"\r" not in (run / "scores.csv").read_bytes()
    assert record["artifacts"]["scores.csv"] == data.digest(run / "scores.csv")
    assert set(record["checks"]) == set(record["rules"]["profiles"])
    assert not record["source_passed"] and record["quality_decision"] is None
    assert record["checks"][record["selected"]]["all"]["failed"] == ["all", "cad"]
    assert len(list((run / "originals").glob("*.png"))) == 24
    assert "X-10.5" in data.read(run / "predictions.json")[record["selected"]]
    with pytest.raises(ValueError, match="empty run"):
        reference.run(run)


def test_published_reference_samples():
    docs = data.ROOT / "docs"
    run = data.read(docs / "samples/reference-check.json")
    assert run["source_passed"] and run["quality_decision"] is None and run["split"] == "dev"
    assert run["rules_sha256"] == data.digest(reference.RULES)
    assert run["renders"][0] == run["renders"][1]
    for original, published in (("scores.csv", "samples/reference-check.csv"),
                                ("blind.png", "images/reference-blind.png"),
                                ("key.json", "samples/reference-key.json")):
        assert data.digest(docs / published) == run["artifacts"][original]
    with (docs / "samples/reference-check.csv").open(encoding="utf-8", newline="") as stream:
        rows = list(csv.DictReader(stream))
    assert len(rows) == 40
    for row in rows:
        assert row["profile"] == run["selected"]
        assert float(row["cer"]) == int(row["errors"])/int(row["characters"])
    assert sum(int(r["lines"]) for r in rows if r["category"] != "all" and r["motion"] == "all") == 4960
    key = data.read(docs / "samples/reference-key.json")
    assert [r["number"] for r in key] == list(range(1, 13))
    assert all(row["document"].startswith("dev-") for row in key)


def test_published_comparison_blocks_bad_cad_despite_good_overall_score():
    samples = data.ROOT / "docs/samples"
    with (samples / "reference-comparison.csv").open(encoding="utf-8", newline="") as stream:
        rows = list(csv.DictReader(stream))
    with (samples / "reference-check.csv").open(encoding="utf-8", newline="") as stream:
        selected = list(csv.DictReader(stream))
    rules = data.read(reference.RULES)
    assert {r["profile"] for r in rows} == set(rules["profiles"])
    assert [r for r in rows if r["profile"] == rules["selected"]] == selected
    for name in rules["profiles"]:
        group = [r for r in rows if r["profile"] == name]
        assert len(group) == 40
        for row in group:
            for key in ("lines", "errors", "characters"):
                row[key] = int(row[key])
            assert float(row["cer"]) == row["errors"]/row["characters"]
        result = reference.gate(group)
        assert result["passed"] == (name == rules["selected"])
        if name == "narrow":
            assert result["failed"] == ["cad"]
