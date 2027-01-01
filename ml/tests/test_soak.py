"""Small deterministic logs exercise the verifier without launching host or viewer."""
import csv
import json

import pytest

from ml import soak
from ml.soak import MIB, US


def save(path, value):
    if path.suffix == ".json":
        path.write_text(json.dumps(value), encoding="utf-8")
    else:
        with path.open("w", encoding="utf-8", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=value[0])
            writer.writeheader()
            writer.writerows(value)


def session(folder, seconds, start, local):
    folder.mkdir()
    save(folder/"run.json", dict(mode="rtc", ai="apply", fps=60, seconds=seconds,
                                warm_us=start-30*US if local == "viewer" else start, start_us=start,
                                end_us=start+seconds*US, closed=local, peer_reason="peer_close"))
    save(folder/"nvenc.json", dict(h264=True, input_format="NV12", bitrate=8000000, fps=60,
                                  requested_level=42, slots=4, qp_map=True))
    frames, visible, ai = [], [], []
    # One warmup picture and a pair of pictures per second. Deliberately
    # sparse to exercise freezes and the independent W12 stability verdict.
    for i in range(2*seconds+1):
        t = start + ((i-1)//2)*US + ((i-1) % 2)*100000 + 10000
        begin = i % 2
        done = int(i > 0 and not begin)
        frames.append(dict(frame=i+1, draw_us=t-1000, capture_us=t, source_us=t+1000, submit_us=t+3000,
                           output_us=t+4000, bytes=850, budget_bps=8000000, allocation_bps=6000000,
                           target_bps=6000000, in_use=1+begin, idr=int(i == 0), rtp=i+10))
        visible.append(dict(pixel_frame=i+1, pixel_epoch=0, slice=2, array_size=20, rtp=i+20,
                            received_us=t+5000, decoded_us=t+6000, converted_us=t+7000, sink_us=t+8000,
                            pull_us=t+9000, draw_us=t+9500, present_us=t+10000, returned_us=t+11000))
        ai.append(dict(frame=i+1, phase="live", reason="applied" if done else "warming",
                       capture_us=t, decision_us=t+2000, start=begin, pending=begin, accepted=done, completed=done,
                       slot=1, map_us=101*done, unmap_us=102*done, total_us=3000*done, gpu_us=2000*done,
                       age_us=102000*done, blocks=800*done, source=i*done, layout=0, signature=1,
                       revision=0, width=1920, height=1080))
    stats = [dict(time_us=start+i*US, jitter_emitted=2*i, jitter_buffer_delay_us=4000*i, bytes=1700*i,
                  header_bytes=20*i, retransmitted_bytes=0, retransmitted_packets=0, rtt_us=320,
                  packets_lost=0, nack_count=0, pli_count=0) for i in range(seconds)]
    for key, rows in (("encoded", frames), ("ai", ai), ("viewer", visible), ("stats", stats), ("host-stats", stats)):
        save(folder/(key+".csv"), rows)
    for role in ("host", "viewer"):
        host = role == "host"
        pair = dict(state="succeeded", protocol="udp", local_type="host", remote_type="host",
                    local_ip="127.0.0.1", remote_ip="127.0.0.1", local_port=61723 if host else 61724,
                    remote_port=61724 if host else 61723)
        n = len(frames)
        save(folder/(role+".json"), dict(
            role=role, transport="webrtc", state="disconnected", reason="local_close" if local == role else "peer_close",
            codec="H264", width=1920, height=1080, target_fps=60, profile_level_id="64002a", packetization_mode=1,
            implementation="NVENC" if host else "D3D11VA", format="NV12" if host else "AV_PIX_FMT_D3D11",
            dtls_srtp=True, channel_open=True, control_ok=True, motion_open=True, messages_sent=1, messages_received=1,
            to_i420=0, scaled=0, cpu_frame_readbacks=0, cpu_frame_bytes=0, leased=0, frames=n, pixel_frame=n,
            ice_in=1, ice_out=1, rtp_frames=n, rtp_bytes=850*n, codec_frames=n, idrs=1, markers=n,
            marker_bytes=n*288*8*4, presented=0 if host else n, connected_ms=100, first_frame_ms=200, verified_ms=300,
            pool_drops=0, stale_surfaces=1, set_rates_calls=1, selected_pair=pair, pid=987654321, token="private"))


def sample(root, seconds=60):
    save(root/"manifest.json", dict(case="soak", seconds=seconds, warmup_seconds=30,
                                   live=dict(fps=60, ai="apply", budget_mbps=8, reconnect_seconds=8),
                                   gpu_id="NVIDIA GeForce RTX 3060", gpu=dict(adapter_name="NVIDIA GeForce RTX 3060"),
                                   driver="610.88", cpu="private",
                                   path=r"D:\private", session="private"))
    start = 40*US
    session(root/"live", seconds, start, "viewer")
    session(root/"reconnect", 8, start+(seconds+3)*US, "host")
    rows = [dict(second=i, time_us=start+i*US+250000, host_private_bytes=450*MIB, viewer_private_bytes=144*MIB,
                 host_handles=611, viewer_handles=483, gpu_mib=1000+i, temperature_c=40, gpu_percent=34,
                 encoder_percent=23, decoder_percent=11) for i in range(seconds)]
    save(root/"live"/"resources.csv", rows)
    return rows


def test_diagnostic_and_privacy(tmp_path):
    sample(tmp_path)
    result = soak.write(tmp_path)
    assert result["passed"] is None and result["failed_checks"] == []
    assert result["resources"]["private_mib"]["total"]["delta"] is None
    assert result["resources"]["vram_mib"] == dict(min=1000, peak=1059)
    primary = result["live"]
    assert primary["distinct"] == 120 and primary["fps"] == 2
    assert primary["capture_to_present_ms"] == dict(p50=10, p95=10, p99=10)
    assert primary["source_to_present_ms"]["p95"] == 11
    assert primary["age_samples"] == 3600 and primary["frozen_fraction"] > .5
    assert primary["transport"]["jitter_ms"] == 2 and primary["queue"]["peak_pending"] == 1
    assert primary["ai"]["starts"] == 60 and primary["ai"]["nonempty"] == 60
    assert primary["ai"]["adoption"] == .5 and primary["ai"]["max_age_ms"] == 102
    assert result["reconnect"]["session"]["closed"] == "host"
    assert result["reconnect"]["session"]["selected_pair"]["state"] == "succeeded"
    text = "".join((tmp_path/name).read_text("utf-8") for name in ("soak.json", "report.html", "per-second.csv"))
    for key in ("__SOAK_DATA__", "127.0.0.1", "61723", "61724", "987654321", "token", "pid", "D:\\", '"private"'):
        assert key not in text
    assert soak.read(tmp_path/"soak.json") == result
    assert len((tmp_path/"per-second.csv").read_text("utf-8").splitlines()) == 61


def test_memory_exact_limit_per_process_and_sum(tmp_path):
    rows = sample(tmp_path, 1800)
    for row in rows[300:-300]:
        row["host_private_bytes"] += 80*MIB
    for row in rows[-300:]:
        row["host_private_bytes"] += 45*MIB
        row["viewer_private_bytes"] += 5*MIB
    path = tmp_path/"live"/"resources.csv"
    save(path, rows)
    run = soak.write(tmp_path)
    assert run["passed"] is False and run["failed_checks"] == ["total_private"]
    usage = run["resources"]["private_mib"]
    assert usage["host"] == dict(first=450, last=495, delta=45, peak=530, passed=True)
    assert usage["total"]["delta"] == 50
    rows[-1]["viewer_private_bytes"] -= 1
    save(path, rows)
    assert soak.measure(tmp_path)[0]["passed"] is True
    for row in rows[-300:]:
        row["host_private_bytes"] += 5*MIB
        row["viewer_private_bytes"] -= 10*MIB
    save(path, rows)
    assert soak.measure(tmp_path)[0]["failed_checks"] == ["host_private"]


@pytest.mark.parametrize(("file", "field", "value"), [
    ("manifest.json", "gpu.adapter_name", "Another GPU"),
    ("reconnect/run.json", "start_us", 0), ("live/run.json", "warm_us", 20*US),
    ("live/nvenc.json", "qp_map", False), ("live/viewer.json", "implementation", "software"),
    ("live/host.json", "leased", 1), ("reconnect/host.json", "reason", "peer_close"),
    ("live/host.json", "cpu_frame_readbacks", 1), ("reconnect/viewer.json", "selected_pair.remote_port", 12345),
    ("live/viewer.json", "selected_pair.local_ip", "192.0.2.1"), ("live/host.json", "target_fps", 30),
    ("live/stats.csv", "jitter_emitted", 0), ("live/host-stats.csv", "time_us", 40*US),
    ("live/resources.csv", "time_us", 100*US), ("live/resources.csv", "gpu_percent", 110),
    ("live/resources.csv", "second", 58), ("live/encoded.csv", "in_use", 5),
    ("live/encoded.csv", "capture_us", 0), ("live/viewer.csv", "pixel_frame", 777),
    ("live/viewer.csv", "sink_us", 1), ("live/ai.csv", "age_us", 151000),
    ("live/ai.csv", "reason", "runtime"), ("live/ai.csv", "pending", 1), ("live/ai.csv", "gpu_us", 0),
])
def test_invalid_evidence_cannot_pass(tmp_path, file, field, value):
    sample(tmp_path)
    path = tmp_path/file
    record = soak.read(path) if path.suffix == ".json" else soak.live.records(path)
    row = record if isinstance(record, dict) else record[-1]
    if "." in field:
        key, field = field.split(".")
        row = row[key]
    row[field] = value
    save(path, record)
    with pytest.raises(ValueError):
        soak.write(tmp_path)
    assert not (tmp_path/"report.html").exists()


@pytest.mark.parametrize("name", ["resources", "viewer", "ai"])
def test_truncated_trace(tmp_path, name):
    sample(tmp_path)
    path = tmp_path/"live"/(name+".csv")
    save(path, soak.live.records(path)[:-1])
    with pytest.raises(ValueError):
        soak.measure(tmp_path)


@pytest.mark.parametrize("name", ["host-stats", "stats"])
@pytest.mark.parametrize("section", ["start", "middle", "end"])
def test_rtc_covers_whole_window(tmp_path, name, section):
    sample(tmp_path)
    path = tmp_path/"live"/(name+".csv")
    rows = soak.live.records(path)
    save(path, {"start": rows[2:], "middle": rows[:7]+rows[8:], "end": rows[:2]}[section])
    with pytest.raises(ValueError, match="RTC"):
        soak.measure(tmp_path)


def test_demo_rejects_mismatched_passing_summary(tmp_path):
    from ml.demo import verified_report

    sample(tmp_path, 1800)
    actual = soak.write(tmp_path)
    assert verified_report(tmp_path) == actual
    actual["live"]["fps"] += 1
    save(tmp_path/"soak.json", actual)
    with pytest.raises(ValueError, match="matching the raw logs"):
        verified_report(tmp_path)


def test_failed_recheck_invalidates_previous_pass(tmp_path):
    sample(tmp_path, 1800)
    assert soak.write(tmp_path)["passed"] is True
    path = tmp_path/"live"/"host-stats.csv"
    save(path, soak.live.records(path)[:2])
    with pytest.raises(ValueError, match="Truncated"):
        soak.write(tmp_path)
    for name in ("soak.json", "report.html", "per-second.csv"):
        assert not (tmp_path/name).exists()


def test_pool_exhaustion_and_no_active_map_are_visible(tmp_path):
    sample(tmp_path)
    path = tmp_path/"live"/"host.json"
    save(path, dict(soak.read(path), pool_drops=1))
    path = tmp_path/"reconnect"/"ai.csv"
    save(path, [dict(row, blocks=0) for row in soak.live.records(path)])
    result = soak.measure(tmp_path)[0]
    assert result["failed_checks"] == ["live.pool_drops", "reconnect.ai_activity"]


def test_repeated_picture_does_not_reset_freeze_clock(tmp_path):
    sample(tmp_path)
    folder = tmp_path/"live"
    visible = soak.live.records(folder/"viewer.csv")
    report = soak.read(folder/"viewer.json")

    def change_visible(rows):
        save(folder/"viewer.csv", rows)
        save(folder/"viewer.json", dict(report, presented=len(rows), markers=len(rows),
                                        marker_bytes=len(rows)*288*8*4))
        return soak.measure(tmp_path)

    before, _ = change_visible(visible)
    duplicate = dict(visible[2], present_us=visible[2]["present_us"]+400000,
                     returned_us=visible[2]["returned_us"]+400000)
    after, _ = change_visible(visible[:3]+[duplicate]+visible[3:])
    assert after["live"]["duplicates"] == 1
    for key in ("fps", "frame_age_ms", "capture_to_present_ms", "frozen_fraction", "max_gap_ms"):
        assert before["live"][key] == after["live"][key]
    stalled, seconds = change_visible(visible[:3]+[duplicate]+visible[11:])
    assert stalled["failed_checks"] == ["live.stall"] and stalled["live"]["not_presented"] == 8
    assert seconds[1]["fps"] == 0 and seconds[1]["capture_p95_ms"] is None


def test_gpu_receipt_must_be_in_current_second(tmp_path):
    sample(tmp_path)
    manifest = tmp_path/"manifest.json"
    save(manifest, dict(soak.read(manifest), gpu_sample_clock="receipt_qpc"))
    path = tmp_path/"live"/"resources.csv"
    with pytest.raises(ValueError, match="stale GPU sample"):
        soak.measure(tmp_path)
    rows = list(soak.live.iter_records(path))
    for row in rows:
        row["gpu_time_us"] = row["time_us"] - 250000
    save(path, rows)
    result, _ = soak.measure(tmp_path)
    assert result["passed"] is None and result["failed_checks"] == []
    for offset in (-1, 250001):
        rows[1]["gpu_time_us"] = rows[1]["time_us"] - 250000 + offset
        save(path, rows)
        with pytest.raises(ValueError, match="stale GPU sample at second 1"):
            soak.measure(tmp_path)


def test_strict_shutdown_rejects_unacknowledged_or_incomplete_reconnect(tmp_path):
    sample(tmp_path)
    manifest = tmp_path/"manifest.json"
    save(manifest, dict(soak.read(manifest), session_report=2))
    for run in ("live", "reconnect"):
        for role in ("host", "viewer"):
            path = tmp_path/run/f"{role}.json"
            report = soak.read(path)
            report.update(exit_kind=report["reason"], drained=True, ai_pending_at_close=False, ai_pending=False,
                          ai_selected=False, input_authorized=False, input_keys=0, input_dragging=False, input_pending=0)
            save(path, report)
    result, _ = soak.measure(tmp_path)
    assert result["failed_checks"] == []
    report = tmp_path/"reconnect"/"viewer.json"
    clean = soak.read(report)
    for field, value in (("input_pending", 1), ("input_dragging", True), ("exit_kind", "unexpected_disconnect")):
        save(report, dict(clean, **{field: value}))
        with pytest.raises(ValueError):
            soak.measure(tmp_path)
