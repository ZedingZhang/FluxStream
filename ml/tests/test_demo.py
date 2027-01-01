import pytest

from ml import demo, demo_frames


def test_caption_uses_first_present_of_actual_pixel_response():
    viewer = [dict(event="down", seq="2", time_us="1000"),
              dict(event="visible", seq="2", time_us="16900", pixel_frame="20")]
    frames = [dict(pixel_response="0", pixel_frame="19", present_us="2200"),
              dict(pixel_response="2", pixel_frame="20", present_us="16900"),
              dict(pixel_response="2", pixel_frame="21", present_us="21000")]
    assert demo.response(viewer, frames, "down") == "#000002   /   15.9 ms"
    with pytest.raises(ValueError, match="No decoded response"):
        demo.response(viewer, frames[:1], "down")
    with pytest.raises(ValueError, match="first visible"):
        demo.response(viewer, frames[2:], "down")


def test_require_grant_drag_revoke_and_actual_ai_usage():
    host = [dict(event=e, buttons="1") for e in (
        "grant", "down", "up", "down", "move", "up", *(["text"] * 20), "wheel", "revoke", "close")]
    commands = [dict(event=e, budget_bps=b, time_us=int(t*1e6)) for e, b, t in [
        ("start", "8000000", 0), ("toggle_ai", "8000000", .01), ("budget", "2000000", 35.4),
        ("toggle_ai", "2000000", 39.5), ("toggle_ai", "2000000", 43.5), ("toggle_ai", "2000000", 45)]]
    decisions = [dict(revision=str(i), reason="applied" if i % 2 == 0 else "disabled",
                      blocks="13" if i % 2 == 0 else "0") for i in range(1, 5)]
    demo.verify_actions(host, commands, decisions, 0)
    for invalid in (host[1:], host[:-1]+[dict(event="text"), host[-1]], host[:4]+host[5:]):
        with pytest.raises(ValueError, match="canvas interaction"):
            demo.verify_actions(invalid, commands, decisions, 0)
    with pytest.raises(ValueError, match="Missing AI"):
        demo.verify_actions(host, commands, decisions[:-1], 0)
    with pytest.raises(ValueError, match="out of sync"):
        demo.verify_actions(host, commands, decisions, 1_000_000)


def test_replay_counts_unique_markers_in_trailing_second_and_zero_maps():
    decisions = [dict(decision_us=str(100_000*i), phase="delay" if 15 <= i < 30 else "normal",
                      reason="expired" if i == 17 else "applied", source="0", blocks="0")
                 for i in range(65)]
    viewer = [dict(pixel_frame=str(i), present_us=str(100_000*i)) for i in range(65)]
    viewer.insert(10, dict(pixel_frame="9", present_us="995000"))
    summary = dict(mode="overload", frames=65, displayed=65, fresh_frames_per_stall=[6, 7, 6],
                   delayed_completions=3)
    playback = list(demo.playback(decisions, viewer, summary))
    assert len(playback) == 15*demo.FPS
    assert {p[3] for p in playback} == {10}
    assert playback[0][0] == 10 and playback[-1][0] == 59
    assert playback[62][2] == 0 and playback[63][2] == 1
    with pytest.raises(ValueError, match="timeout"):
        list(demo.playback(decisions, viewer, {**summary, "delayed_completions": 0}))
    with pytest.raises(ValueError, match="full playback"):
        list(demo.playback(decisions, viewer[:-6], {**summary, "displayed": 59}))
    decisions[17]["blocks"] = "1"
    with pytest.raises(ValueError, match="Nonempty fallback"):
        list(demo.playback(decisions, viewer, summary))


def test_w11_frozen_gallery_includes_success_and_failures():
    _, crops = demo.holdout()
    for _, pictures in crops:
        assert len(pictures) == 4 and all(p.size == (341, 27) for p in pictures)
        assert pictures[0].tobytes() != pictures[1].tobytes()
    win, mistake, reuse = [sample["text"] for sample, _ in crops]
    assert win["ai"] == win["reuse"] == win["reference"] != win["plain"]
    assert "55T3" in mistake["ai"] and "5573" in mistake["plain"]
    assert reuse["reference"] == reuse["ai"] == "Bay 883" and reuse["reuse"] == "Bay 888"


def test_panel_timeline_covers_47_seconds_before_the_three_six_second_comparisons():
    assert [demo_frames.cue_at(t, "", "")[0] for t in range(47)] == [1]*15 + [2]*20 + [3]*12
    assert demo_frames.cue_at(46.99, "", "")[0] == 3
    assert 47 + 3*6 + 15 + 10 == demo.SECONDS
