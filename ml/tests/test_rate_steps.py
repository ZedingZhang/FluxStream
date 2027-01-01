"""Synthetic QPC traces. No GPU, engine, source pictures or timeline required."""
import csv
import json

import pytest

from ml.live import validate_targets
from ml.rate_steps import analyze

M = 1_000_000
START = 32*M + 123_456
DOWN, UP = START + 7*M, START + 15*M
W11 = [1869976, 2286440, 1765888, 2251680, 1683488, 2295776, 1625944]


def trial(folder, low=W11, *, cap=6*M, missing=None):
    run = dict(fps=60, ai="apply", repeat=1, vbv_frames=2, warm_us=START-30*M, end_us=UP+8*M)
    commands = [dict(event=event, time_us=t, budget_bps=budget) for event, t, budget in
                (("start", M, 8*M), ("budget", DOWN, 2*M), ("budget", UP, 4*M))]
    stats = [dict(time_us=START+s*M, bytes=s*300000, header_bytes=s*10, retransmitted_packets=0,
                  retransmitted_bytes=0, rtt_us=300, packets_lost=0, nack_count=0, pli_count=0,
                  jitter_emitted=60*s, jitter_buffer_delay_us=1000*s) for s in range(24)]
    encoded, viewer, ai = [], [], []
    previous = 8*M
    # The eighth seconds are deliberately far outside tolerance.
    for s, rate in enumerate([8*M]*7 + low + [M, 3200000] + [4*M]*6 + [M]):
        if s == missing:
            continue
        size, extra = divmod(rate//8, 60)
        for i in range(60):
            key = 60*s+i+1
            t = START + s*M + i*M//60
            budget = 8*M if t < DOWN else 2*M if t < UP else 4*M
            allocation = 8*M if t < DOWN else 6*M if t < UP else 2*M if t == UP else cap
            target = min(budget, allocation)
            encoded.append(dict(frame=key, bytes=size+int(i < extra), capture_us=t, submit_us=t+2000,
                                output_us=t+4000, budget_bps=budget, allocation_bps=allocation,
                                target_bps=target, reconfigured=int(previous != target)))
            previous = target
            viewer.append(dict(pixel_frame=key, pixel_epoch=0, received_us=t+5000,
                               present_us=t+7000, returned_us=t+8000))
            begin, done = int(i % 6 == 0), int(i % 6 == 1)
            ai.append(dict(frame=key, capture_us=t, decision_us=t+1000, phase="live",
                           reason="applied" if done else "warming", source=(key-1)*done,
                           age_us=17666*done, blocks=600*done, layout=0, signature=1, revision=0,
                           start=begin, pending=begin, accepted=done, completed=done, slot=1,
                           gpu_us=2000*done, total_us=3000*done, map_us=100*done, unmap_us=100*done,
                           width=1920, height=1080))
    logs = {"host-commands": commands, "encoded": encoded, "viewer": viewer,
            "ai": ai, "host-stats": stats, "stats": [dict(r, bytes=r["bytes"]-i) for i, r in enumerate(stats)]}

    def measure():
        (folder/"run.json").write_text(json.dumps(run), encoding="utf-8")
        for name, rows in logs.items():
            with (folder/f"{name}.csv").open("w", newline="", encoding="utf-8") as stream:
                writer = csv.DictWriter(stream, fieldnames=rows[0])
                writer.writeheader()
                writer.writerows(rows)
        return analyze(folder)

    return run, logs, measure


def test_command_anchored_rates_and_first_effective_pixel(tmp_path):
    run, logs, measure = trial(tmp_path)
    run.update(vbv_frames=1, repeat=3)
    # A new budget reaches the encoder one frame before the allocation rises.
    # The first higher-target frame is dropped, then the next is shown twice.
    viewer = logs["viewer"]
    del viewer[901]
    viewer.insert(902, dict(viewer[901], present_us=UP+43000, returned_us=UP+44000))
    baseline, low, high = measure()
    assert [r["start_us"] for r in (baseline, low, high)] == [START, DOWN, UP]
    assert baseline["status"] == "baseline" and baseline["output_frame"] is baseline["visible_ms"] is None
    assert low["rates"] == W11 and low["actual_bps"] == sum(W11)/7
    assert low["peak_bps"] == max(W11) and low["max_delta_bps"] == 2295776-1625944
    assert low["stable_s"] is None and low["status"] == "oscillating" and low["oscillating"]
    assert low["output_ms"] == 4 and low["visible_ms"] == 7
    assert low["allocations"] == [6*M]*7 and low["targets"] == [2*M]*7
    assert low["allocation_bps"] == 6*M and low["target_bps"] == 2*M
    assert low["payload_bps"] == 2400000 and low["rtp_seconds"] == 6
    assert high["repeat"] == 3 and high["vbv_frames"] == 1
    assert high["budget_frame"] == 901 and high["output_frame"] == 902 and high["visible_frame"] == 903
    assert high["output_ms"] == 20.666 and high["visible_ms"] == 40.333
    assert high["presented"] == 419 and high["frame_counts"] == [60]*7
    assert high["stable_s"] == 3 and high["status"] == "stable" and not high["oscillating"]
    assert high["targets"][0] == (2*M+59*4*M)/60 and high["allocations"][0] == (2*M+59*6*M)/60


@pytest.mark.parametrize("rates,status,stable", [
    ([1800000, 2200000] + [2*M]*5, "stable", 2),
    ([M]*2 + [2*M]*5, "stable", 4),
    ([M]*3 + [2*M]*4, "late", 5),
    ([2*M]*2 + [2300000, 1850000]*2 + [2*M], "oscillating", 2),
    ([3*M]*7, "unstable", None),
    ([M]*7, "unstable", None),
])
def test_pair_end_and_oscillations_after_an_early_pair(tmp_path, rates, status, stable):
    _, _, measure = trial(tmp_path, rates)
    low = measure()[1]
    assert low["stable_s"] == stable and low["status"] == status
    assert low["underfill_candidate"] == (rates == [M]*7)
    assert low["mean_in_band"] == (1.8*M <= sum(rates)/7 <= 2.2*M)
    if status == "oscillating":
        assert low["outside_after_pair"] == [3, 5]


def test_one_sided_repeated_crossings_must_be_yellow(tmp_path):
    # Half the 4 Mbps VBV=1 R1 output of the first W16 step run, scaled to a 2 Mbps test.
    rates = [2201616, 2121672, 2264600, 2072040, 2222920, 2103000, 2205880]
    _, _, measure = trial(tmp_path, rates)
    row = measure()[1]
    assert row["mean_in_band"] and row["stable_s"] is None
    assert row["oscillating"] and row["status"] == "oscillating"


def test_sparse_presentation_does_not_erase_measured_pair_time(tmp_path):
    _, logs, measure = trial(tmp_path, [2*M]*7)
    del logs["viewer"][425:480]
    row = measure()[1]
    assert row["stable_s"] == 2 and row["sparse_seconds"] == [1]
    assert row["frame_counts"][0] == 60 and row["presented_counts"][0] == 5


def test_missing_output_and_capped_increase_are_distinct(tmp_path):
    _, _, measure = trial(tmp_path, [M]*7, cap=2*M, missing=10)
    _, low, high = measure()
    assert low["status"] == "insufficient" and not low["underfill_candidate"]
    assert low["rates"][3] == 0 and low["targets"][3] is None
    assert high["status"] == "allocation_limited" and not high["underfill_candidate"]
    assert high["budget_frame"] == 901 and high["output_frame"] is high["visible_frame"] is None


def test_truncated_viewer_preserves_measured_output(tmp_path):
    _, logs, measure = trial(tmp_path)
    del logs["viewer"][-120:]
    high = measure()[2]
    assert high["status"] == "insufficient" and high["stable_s"] == 3
    assert high["presented_counts"] == [60]*6 + [0] and high["frame_counts"] == [60]*7


def test_nonempty_ai_selections_required_per_segment(tmp_path):
    _, logs, measure = trial(tmp_path)
    for row in logs["ai"]:
        if DOWN <= row["decision_us"] < UP:
            row["blocks"] = 0
    with pytest.raises(ValueError, match="nonempty"):
        measure()


@pytest.mark.parametrize("change", [dict(fps=30), dict(ai="off"), dict(repeat=4),
                                    dict(vbv_frames=True), dict(vbv_frames=3)])
def test_reject_wrong_trial_metadata(tmp_path, change):
    run, _, measure = trial(tmp_path)
    run.update(change)
    with pytest.raises(ValueError, match="trial"):
        measure()


@pytest.mark.parametrize("file,index,field,value", [
    ("host-commands", 0, "budget_bps", 4*M),
    ("host-commands", 1, "time_us", DOWN-1),
    ("host-commands", 2, "time_us", UP-1),
    ("host-commands", 2, "time_us", UP+1),
    ("encoded", 2, "frame", 2),
    ("viewer", 421, "pixel_epoch", 1),
    ("viewer", 421, "received_us", DOWN),
    ("ai", 421, "phase", "startup"),
    ("stats", 9, "jitter_emitted", 0),
])
def test_corrupt_evidence(tmp_path, file, index, field, value):
    _, logs, measure = trial(tmp_path)
    logs[file][index][field] = value
    with pytest.raises(ValueError):
        measure()


def test_target_follows_allocation_even_before_first_command():
    rows = [dict(budget_bps=8*M, allocation_bps=t, target_bps=t, reconfigured=change)
            for t, change in ((3*M, 1), (3*M, 0), (4*M, 1))]
    validate_targets(rows)
    for index, change in [(0, dict(reconfigured=0)), (1, dict(reconfigured=1)),
                          (2, dict(target_bps=5*M)), (2, dict(target_bps=0, allocation_bps=0))]:
        with pytest.raises(ValueError, match="NVENC"):
            validate_targets([dict(row, **change) if i == index else row for i, row in enumerate(rows)])
