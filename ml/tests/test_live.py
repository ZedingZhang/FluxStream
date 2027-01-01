from copy import deepcopy

import pytest

from ml import data, live


def traces():
    default = dict(reason="applied", phase="live", capture_us=33000, decision_us=34000, layout=0,
                   signature=1, width=1920, height=1080, revision=0, frame=2, age_us=34000, source=1,
                   start=0, accepted=1, completed=1, pending=0, blocks=711, slot=1, total_us=3100,
                   map_us=103, gpu_us=2100, unmap_us=230)
    rows = [dict(default, reason="warming", frame=1, capture_us=0, decision_us=1000, start=1,
                 accepted=0, completed=0, pending=1, age_us=0, blocks=0, source=0), default]
    frames = [dict(frame=r["frame"], capture_us=r["capture_us"], submit_us=r["decision_us"]+500)
              for r in rows]
    return rows, frames


def test_one_job_crossing_the_warmup_end():
    rows, frames = traces()
    measured = live.inference(rows, frames, "apply", 30000, 70000)
    assert measured["starts"] == 0 and measured["completed"] == measured["accepted"] == 1
    assert measured["blocks"] == 711 and measured["adoption"] == 1
    assert measured["total_ms"] == 3.1 and measured["gpu_ms"] == 2.1
    rows[1].update(reason="observed", blocks=0)
    observe = live.inference(rows, frames, "observe", 30000, 70000)
    assert observe["adoption"] == 0 and observe["observed"] == 1 and observe["accepted"] == 1
    rows[1].update(blocks=1)
    with pytest.raises(ValueError, match="QP"):
        live.inference(rows, frames, "observe", 30000, 70000)


def test_one_pass_trace_preserves_controls_and_warmup():
    rows, frames = traces()
    assert (live.inference(iter(rows), iter(frames), "apply", 30000, 70000) ==
            live.inference(rows, frames, "apply", 30000, 70000))
    assert live.inference(iter(()), iter(frames), "off", 0, 70000)["starts"] == 0
    with pytest.raises(ValueError, match="disabled"):
        live.inference(iter(rows), iter(frames), "off", 0, 70000)
    with pytest.raises(ValueError, match="shorter"):
        live.inference(iter(rows), iter(frames[:1]), "apply", 0, 70000)
    loading = dict(rows[0], frame=0, phase="startup", reason="loading", start=0, pending=0)
    rows.insert(0, loading)
    frames.insert(0, dict(frames[0], frame=0))
    with pytest.raises(ValueError, match="TensorRT"):
        live.inference(iter(rows), iter(frames), "apply", 0, 70000)
    result = live.inference(iter(rows), iter(frames), "apply", 0, 70000, allow_loading=True)
    assert result["adoption"] == 1/3 and result["reasons"]["loading"] == 1


@pytest.mark.parametrize("change", [dict(source=2), dict(age_us=150001), dict(layout=1),
                                    dict(completed=0), dict(pending=1), dict(blocks=1201)])
def test_no_stale_or_unmatched_decisions(change):
    rows, frames = traces()
    rows[1].update(change)
    with pytest.raises(ValueError):
        live.inference(rows, frames, "apply", 0, 70000)


def stream(n):
    return [dict(time_us=i*1000000, bytes=1000*i, header_bytes=50*i, retransmitted_bytes=15*i,
                 retransmitted_packets=i, packets_lost=0, rtt_us=512, nack_count=i, pli_count=0)
            for i in range(n)]


def test_whole_intervals_only():
    stats = stream(7)
    measured = live.transport(stats, stats, 1, 5000000)
    assert measured["rtp_seconds"] == 3 and measured["payload_bps"] == 8000
    assert measured["header_bps"] == 400 and measured["retransmit_bytes"] == 45
    assert measured["nacks"] == 3 and measured["rtt_ms"] == .512
    with pytest.raises(ValueError, match="Missing"):
        live.transport(stats, stats, 0, 1000000)


def test_rate_steps_require_actual_presentation():
    commands = [dict(time_us=i*8000000, event="budget" if i else "start", budget_bps=bps)
                for i, bps in enumerate((8000000, 2000000, 4000000))]
    frames = [dict(output_us=i*100000+6000, budget_bps=commands[i//80]["budget_bps"],
                   frame=i, bytes=commands[i//80]["budget_bps"]//80) for i in range(240)]
    for r in frames:
        r.update(target_bps=r["budget_bps"], allocation_bps=8000000, submit_us=r["output_us"]-3000,
                 reconfigured=int(r["frame"] in (80, 160)))
    shown = [dict(present_us=f["output_us"]+13000, content=f["frame"]) for f in frames]
    stats = stream(24)
    steps = list(live.budget_steps(commands, frames, shown, stats, stats, 8000000))
    assert [s["actual_bps"] for s in steps] == [8000000, 2000000, 4000000]
    assert [s["visible_ms"] for s in steps] == [None, 19, 19]
    assert [s["stable_s"] for s in steps] == [2]*3
    delayed = deepcopy(frames)
    delayed[160].update(allocation_bps=2000000, target_bps=2000000, reconfigured=0)
    delayed[161]["reconfigured"] = 1
    assert list(live.budget_steps(commands, delayed, shown, stats, stats, 8000000))[2]["visible_ms"] == 119
    for f in delayed[160:]:
        f.update(allocation_bps=2000000, target_bps=2000000, reconfigured=0)
    with pytest.raises(ValueError, match="reconfiguration"):
        list(live.budget_steps(commands, delayed, shown, stats, stats, 8000000))
    flat = [dict(r, bytes=25000) for r in frames]
    with pytest.raises(ValueError, match="recover"):
        list(live.budget_steps(commands, flat, shown, stats, stats, 8000000))
    with pytest.raises(ValueError, match="Viewer"):
        list(live.budget_steps(commands, frames, shown[:160], stats, stats, 8000000))


def test_incomplete_attempt_is_not_excluded_silently(tmp_path):
    path = tmp_path/"60-observe-2-failed-abc"
    path.mkdir()
    data.write(path/"viewer.json", dict(reason="peer_disconnected", frames=0, presented=0, selected_pair="ignored"))
    assert list(live.incomplete_runs(tmp_path)) == [
        dict(trial="60-observe-2", viewer=dict(reason="peer_disconnected", frames=0, presented=0))]


def test_compare_by_repeat_not_difference_of_medians():
    rows = [dict(rate=fps, mode=mode, repeat=r, effective_bps=2000000, source_p95=val, capture_p95=val-2)
            for fps in (30, 60) for mode in live.MODES
            for r, val in enumerate([12, 32, 14] if mode == "off" else [19, 23, 17], 1)]
    summary = list(live.summarize(rows))
    with pytest.raises(ValueError, match="5 Hz"):
        live.check_follow_up(rows)
    assert [s["capture_delta"] for s in summary] == [0, 3, 3, 0, 3, 3]
    with pytest.raises(ValueError, match="triplet"):
        list(live.summarize(rows[:-1]))
