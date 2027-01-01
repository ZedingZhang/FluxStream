import json

import pytest

from ml import final_report


def test_count_only_pure_space_deletions():
    lines = [dict(frame=1, truth="Tap M12 x 1.5", prediction="TapM12x1.5", errors=3),
             dict(frame=1, truth="Tap M12 x 1.5", prediction="TapM12x1.6", errors=4),
             dict(frame=2, truth="x y", prediction="y x", errors=2)]
    assert final_report.missing_spaces(lines, {1: "cad", 2: "code"}) == dict(cad=3, code=0)


def test_replay_must_share_the_source_plan_and_sample_count():
    playback = dict(plan_sha256="ABC", source_sha256="input")
    trials = [dict(mode=m, repeat=r, samples=373) for m in ("off", "apply") for r in range(1, 4)]
    result = dict(trials=trials, common_samples=373, samples=380)
    args = (result, playback, {"text-roi.plan": "abc"}, {"streams/source.nv12": "input"})
    final_report.check_replay(*args)
    for obj, key, value in [(playback, "source_sha256", "changed"), (playback, "plan_sha256", "def"),
                            (trials[2], "repeat", 1), (trials[0], "samples", 380)]:
        before, obj[key] = obj[key], value
        with pytest.raises(ValueError, match="inconsistent"):
            final_report.check_replay(*args)
        obj[key] = before


def test_empty_second_is_preserved():
    rows = [dict(rate=60, mode="off", repeat=2, second=i, fps=60 if i else 0,
                 capture_p95=10.2 if i else None, actual_bps=7_500_000) for i in range(120)]
    saved = final_report.compact_timeline(rows)
    assert saved["60-off-2"][0] == [None, 0, 7_500_000]
    assert saved["60-off-2"][-1] == [10.2, 60, 7_500_000]
    with pytest.raises(ValueError, match="Incomplete"):
        final_report.compact_timeline(rows[:-1])
    with pytest.raises(ValueError, match="Non-contiguous"):
        final_report.compact_timeline(rows[1:])


def test_embedded_ocr_cannot_end_script(tmp_path, monkeypatch):
    value = {"text": "</script><script>test</script>，测量 < 0.01"}
    monkeypatch.setattr(final_report, "payload", lambda _: value)
    (tmp_path/"quality").mkdir()
    (tmp_path/"quality/crops.png").write_bytes(b"PNG")
    final_report.generate(tmp_path)
    html = (tmp_path/"report.html").read_text(encoding="utf-8")
    assert "<script>test" not in html
    assert json.loads(html.split('id="data">', 1)[1].split("</script>", 1)[0]) == value
    assert "data:image/png;base64,UE5H" in html and "__DATA__" not in html
