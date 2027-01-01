"""Tiny synthetic QPC timelines. No programs or hardware needed."""
import csv
import json
from pathlib import Path
import sys

import pytest

from ml import startup, startup_compare

LUID = "0x000000001234abcd"


def save(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def trial(root, index, *, outcome="ok", present=None, ai_result="roi"):
    mode = {41: "init_failure", 42: "early_exit"}.get(index, "normal")
    folder = root/(mode if index > 40 else f"{index:02}")
    folder.mkdir()
    if index > 40:
        outcome = "early_exit"
    cell = (index-1 + (index-1)//4) % 4 if index <= 40 else 0
    first = "host" if index % 2 else "viewer"
    start = index*10_000_000
    shown = present or 100+index
    data = dict(index=index, mode=mode, fps=30 if cell < 2 else 60, ai=bool(cell % 2), first=first,
                boot_sample="first_observed" if index == 1 else "reopen", start_us=start, end_us=start+9_000_000,
                outcome=outcome, driver_query="ok", driver_events=[], path="private")
    for role in ("host", "viewer"):
        host = role == "host"
        ok = outcome == "ok"
        data[role] = dict(launch_us=start+int(role != first)*500, pid=987654321, exit_code=0 if ok else 1, killed=False)
        events = dict(process_enter=2, device_created=20 if host else 5, pipe_connected=10)
        details = dict(device_created=LUID)
        if ok:
            reason = "peer_close" if host else "local_close"
            (folder/f"{role}.ready").touch()
            if host:
                events.update(nvenc_device=21, ice_connected=25, first_capture=30, first_encode=31, verified=40)
                details["nvenc_device"] = LUID
                if data["ai"]:
                    events["ai_load_start"] = 21
                    if ai_result == "failed":
                        events["ai_failed"] = 500
                        details["ai_failed"] = "plugin"
                    else:
                        events.update(cuda_mapping=490, ai_loaded=500)
                        details["cuda_mapping"] = "0|"+LUID
                        if ai_result == "roi":
                            events["roi_nonempty"] = 700
            else:
                # ICE status can arrive after the first decoded texture. Host can verify first.
                events.update(first_decode=35, texture_pulled=41, ice_connected=42,
                              present_call=50, present_return=shown, verified=shown+1)
                (folder/"viewer.csv").write_text(
                    f"present_us,returned_us\n{start+50000},{start+round(shown*1000)}\n", encoding="utf-8")
        elif host and mode == "init_failure":
            reason = "test_init_failure"
            del events["device_created"]
            events["failure"] = 11
            details["failure"] = "test_device_init|0x80004005|na"
        elif not host and mode == "early_exit":
            reason = "test_early_exit"
        else:
            reason = "signaling_closed"
        events["exit"] = 8000
        details["exit"] = reason
        report = dict(role=role, state="disconnected" if ok else "failed", reason=reason,
                      first_frame_ms=39, first_present_ms=shown-2 if ok else None, selected_pair="private")
        save(folder/f"{role}.json", report)
        csv = "event,time_us,detail\n" + "".join(
            f"{k},{start+round(t*1000)},{details.get(k, '')}\n" for k, t in events.items())
        (folder/f"{role}-startup.csv").write_text(csv, encoding="utf-8")
    save(folder/"attempt.json", data)
    return folder


def test_full_matrix_failures_ai_privacy_and_repeat_check(tmp_path, monkeypatch):
    save(tmp_path/"manifest.json", dict(case="startup-matrix", trials=40, path="private"))
    first = trial(tmp_path, 1)
    save(first/"attempt.json", dict(startup.read(first/"attempt.json"), boot_sample="reopen"))
    trial(tmp_path, 2, ai_result="failed")
    failed = trial(tmp_path, 3, outcome="timeout")
    trial(tmp_path, 4, ai_result="loaded")
    for i in range(5, 43):
        trial(tmp_path, i, present=5000.001 if i == 40 else None)
    (failed/"viewer.json").unlink()
    (failed/"viewer-startup.csv").unlink()
    data = startup.read(failed/"attempt.json")
    data["viewer"].update(killed=True, exit_code=-1)
    data["driver_events"] = [dict(provider="nvlddmkm", id=153, offset_ms=812.5, message="private")]
    save(failed/"attempt.json", data)
    path = failed/"host-startup.csv"
    path.write_text(path.read_text().replace("exit,", "failure,30030000,roi_texture|0x80004005|0x887A0005\n"
        "failure_canvas_end_draw,30031000,canvas_end_draw|0x8899000C|na\nexit,"), encoding="utf-8")

    monkeypatch.setattr(sys, "argv", ["ml.startup", str(tmp_path)])
    assert startup.main() == 0  # A slow trial and a documented timeout are data.
    result = startup.read(tmp_path/"startup.json")
    assert result["complete"] and (result["successes"], result["trials"]) == (39, 40)
    off, on, fast, fast_on = result["groups"]
    assert off["p50_ms"] == 117 and off["p95_ms"] == off["max_ms"] == 5000.001
    assert off["target_met"] is False and on["target_met"] is True and off["slowest_index"] == 40
    assert on["ai_loaded"] == on["roi_nonempty"] == 9 and on["successes"] == 10
    assert on["ai_failed"] == 1
    assert fast_on["ai_loaded"] == 10 and fast_on["roi_nonempty"] == 9
    assert (fast["trials"], fast["successes"], fast["failures"], fast["invalid"]) == (10, 9, 1, 0)
    rows = result["attempts"]
    assert rows[0]["present_ms"] == 101 and rows[0]["viewer"]["events_ms"]["present_call"] == 50
    assert rows[1]["host"]["details"]["ai_failed"] == "plugin"
    assert rows[2]["viewer"]["killed"] and not rows[2]["viewer"]["report"]
    assert rows[2]["present_ms"] is None and rows[2]["driver_events"][0]["id"] == 153
    assert rows[3]["ai_loaded_ms"] == 500 and rows[4]["roi_nonempty_ms"] == 700
    assert rows[40]["host"]["reason"] == "test_init_failure" and rows[41]["viewer"]["reason"] == "test_early_exit"
    report = (tmp_path/"report.md").read_text(encoding="utf-8")
    assert "第 3 次 · timeout" in report and "缺少端点报告，启动器强制终止" in report
    assert "| 30 / 关 | 40 | 10.000 | 25.000 | 30.000 | 31.000 | 35.000 | 41.000 | 50.000 | 5000.001 |" in report
    assert "nvlddmkm #153" in report and "0x887A0005" in report and "canvas_end_draw" in report
    for private in ("private", "987654321", "selected_pair", "pid"):
        assert private not in report+json.dumps(result)

    (first/"viewer.json").unlink()
    assert startup.main() == 1
    changed = startup.read(tmp_path/"startup.json")
    assert not changed["complete"] and changed["successes"] == 38
    assert changed["groups"][0]["invalid"] == 1 and changed["groups"][0]["target_met"] is None


def test_interruption_preserves_attempts_and_no_retry_can_fill_a_slot(tmp_path):
    save(tmp_path/"manifest.json", dict(case="startup-matrix", trials=40))
    folder = trial(tmp_path, 1, outcome="running")
    data = startup.read(folder/"attempt.json")
    save(folder/"attempt.json", dict(data, end_us=None, driver_query="unavailable"))
    (tmp_path/"retry").mkdir()
    save(tmp_path/"retry"/"attempt.json", dict(data, outcome="ok"))
    result = startup.write(tmp_path)
    assert not result["complete"] and result["trials"] == 1 and result["successes"] == 0
    assert len(result["missing"]) == 41 and "unexpected additional attempt" in result["errors"]
    assert result["groups"][0]["p95_ms"] is None
    assert result["attempts"][0]["viewer"]["reason"] == "signaling_closed"
    assert result["attempts"][0]["driver_query"] == "unavailable"


@pytest.mark.parametrize("index, name, before, after", [
    (1, "attempt.json", '"first": "host"', '"first": "viewer"'),
    (1, "attempt.json", '"fps": 30', '"fps": 60'),
    (1, "attempt.json", '"start_us": 10000000', '"start_us": 9999999'),
    (1, "viewer.json", '"first_present_ms": 99', '"first_present_ms": 100'),
    (1, "viewer.json", '"role": "viewer"', '"role": "host"'),
    (1, "viewer.csv", "10050000,10101000", "10050000,10101001"),
    (1, "viewer-startup.csv", "present_return,10101000", "present_return,9999999"),
    (1, "viewer-startup.csv", "first_decode,10035000", "first_decode,10030000"),
    (1, "viewer-startup.csv", "present_call,10050000", "present_call,10102000"),
    (1, "host-startup.csv", "first_encode,10031000,", "first_capture,10031000,"),
    (1, "host-startup.csv", "first_capture,10030000,\n", ""),
    (2, "host-startup.csv", "ai_load_start,20021000,\n", ""),
    (2, "host-startup.csv", "0|"+LUID, "0|0x0000000000000001"),
    (2, "host-startup.csv", "roi_nonempty,20700000", "roi_nonempty,20200000"),
    (41, "host-startup.csv", "0x80004005", "0x80000001"),
    (41, "viewer.json", "failed", "disconnected"),
    (42, "viewer-startup.csv", "test_early_exit", "peer_close"),
    (42, "attempt.json", '"exit_code": 1', '"exit_code": 0'),
])
def test_reject_bad_evidence(tmp_path, index, name, before, after):
    folder = trial(tmp_path, index)
    path = folder/name
    text = path.read_text(encoding="utf-8")
    assert before in text
    path.write_text(text.replace(before, after), encoding="utf-8")
    row, _ = startup.measure_attempt(folder, index, 0)
    assert row["errors"]


def test_injection_that_reached_ready_is_invalid(tmp_path):
    folder = trial(tmp_path, 42)
    (folder/"host.ready").touch()
    row, _ = startup.measure_attempt(folder, 42, 0)
    assert row["errors"]


def test_ai_result_required_but_later_fallback_is_independent_of_display(tmp_path):
    folder = trial(tmp_path, 2, ai_result="loaded")
    path = folder/"host-startup.csv"
    text = path.read_text(encoding="utf-8")
    path.write_text(text.replace("ai_loaded,20500000,\n", ""), encoding="utf-8")
    row, _ = startup.measure_attempt(folder, 2, 0)
    assert "inconsistent AI timeline" in row["errors"]
    path.write_text(text.replace("exit,", "ai_failed,20520000,poll\nexit,"), encoding="utf-8")
    row, _ = startup.measure_attempt(folder, 2, 0)
    group = startup.group([row], 30, True)
    assert group["successes"] == group["ai_failed"] == group["ai_loaded"] == 1
    assert group["roi_nonempty"] == 0


def test_invalid_event_does_not_disclose_details_or_hide_valid_events(tmp_path):
    folder = trial(tmp_path, 1)
    path = folder/"viewer-startup.csv"
    text = path.read_text(encoding="utf-8")
    path.write_text(text.replace("first_decode,", "failure,10032000,D:/private\nfirst_decode,"), encoding="utf-8")
    row, _ = startup.measure_attempt(folder, 1, 0)
    assert row["errors"] and row["present_ms"] == 101
    assert row["viewer"]["details"]["exit"] == "local_close" and "private" not in json.dumps(row)


def test_device_incident_stops_partial_batch_without_losing_the_failed_slot(tmp_path):
    save(tmp_path/"manifest.json", dict(case="startup-matrix", trials=40))
    for index in (1, 2, 3):
        trial(tmp_path, index)
    folder = trial(tmp_path, 4, outcome="early_exit")
    record = startup.read(folder/"attempt.json")
    record["driver_events"] = [dict(provider="nvlddmkm", id=153, offset_ms=428.041)]
    save(folder/"attempt.json", record)
    path = folder/"host-startup.csv"
    failure = "canvas_end_draw|0x8899000C|0x887A0006"
    path.write_text(path.read_text().replace("exit,", f"failure,40445016,{failure}\nexit,"), encoding="utf-8")
    result = startup.write(tmp_path)
    assert not result["complete"] and not result["errors"] and len(result["missing"]) == 38
    assert result["trials"] == 4 and result["successes"] == 3
    cell = result["groups"][3]
    assert cell["failures"] == 1 and cell["p95_ms"] is None and cell["target_met"] is None
    report = (tmp_path/"report.md").read_text(encoding="utf-8")
    assert "failure @ 445.016 ms" in report and "nvlddmkm #153 +428.041 ms" in report
    assert result["attempts"][3]["host"]["details"]["failure"] == failure


def test_cleanup_and_peer_creation_are_required_for_current_reports(tmp_path):
    save(tmp_path/"manifest.json", dict(case="startup-matrix", trials=40, session_report=2))
    folder = trial(tmp_path, 2)
    assert startup.measure(tmp_path)["errors"]
    for role in ("host", "viewer"):
        path = folder/f"{role}.json"
        report = startup.read(path)
        report.update(exit_kind=report["reason"], drained=True, leased=0, input_keys=0, input_pending=0,
                      input_dragging=False, input_authorized=False, ai_selected=False, ai_pending=False,
                      ai_pending_at_close=True)
        save(path, report)
        path = folder/f"{role}-startup.csv"
        if role == "host":
            path.write_text(path.read_text().replace("ai_load_start,20021000", "ai_load_start,20032000"))
        with path.open("a", encoding="utf-8") as stream:
            stream.write("peer_create,20022000,\npeer_created,20023000,\n")
            if role == "host":
                stream.write(f"canvas_device,20026000,{LUID}\nai_plugin_loaded,20040000,\n")
    result = startup.measure(tmp_path)
    assert not result["errors"] and result["successes"] == 1
    assert result["groups"][1]["load_p95_ms"] == 500
    assert result["groups"][1]["roi_p50_ms"] == 700
    path = folder/"host.json"
    clean = startup.read(path)
    save(tmp_path/"manifest.json", dict(case="startup-matrix", trials=40, session_report=3))
    assert startup.measure(tmp_path)["successes"] == 0
    viewer = folder/"viewer.json"
    save(viewer, dict(startup.read(viewer), ai_selected_at_close=False))
    assert startup.measure(tmp_path)["successes"] == 0
    clean.update(ai_selected_at_close=True)
    save(path, clean)
    assert startup.measure(tmp_path)["successes"] == 1
    for key, bad in (("ai_selected_at_close", 0), ("input_keys", 1), ("input_authorized", True), ("ai_selected", True), ("leased", False),
                     ("exit_kind", "unexpected_disconnect"), ("ai_pending", True), ("drained", False)):
        save(path, dict(clean, **{key: bad}))
        assert startup.measure(tmp_path)["successes"] == 0
    save(path, clean)
    path = folder/"host-startup.csv"
    events = path.read_text()
    for old, new in (("peer_created,20023000", "peer_created,20026000"),
                     ("ai_load_start,20032000", "ai_load_start,20029000"),
                     (f"canvas_device,20026000,{LUID}", "canvas_device,20026000,na")):
        path.write_text(events.replace(old, new), encoding="utf-8")
        assert startup.measure(tmp_path)["errors"]


def test_comparison_preserves_incomplete_attempts_and_rejects_mismatches(tmp_path):
    save(tmp_path/"manifest.json", dict(case="startup-matrix", trials=40))
    trial(tmp_path, 1)
    trial(tmp_path, 2, ai_result="failed")
    trial(tmp_path, 3, outcome="timeout")
    baseline = Path(__file__).resolve().parents[2]/"docs/samples/startup.csv"
    startup_compare.write(tmp_path, baseline)
    path = tmp_path/"comparison.csv"
    assert "private" not in path.read_text(encoding="utf-8")
    with path.open(encoding="utf-8", newline="") as stream:
        rows = list(csv.DictReader(stream))
    assert len(rows) == 42 and rows[0]["delta_viewer_present_return_ms"] == "-490.024"
    assert rows[1]["outcome"] == "ok" and rows[1]["host_ai_failed"] == "plugin"
    assert rows[1]["delta_host_ai_loaded_ms"] == rows[1]["host_roi_nonempty_ms"] == ""
    assert rows[2]["outcome"] == "timeout" and rows[2]["delta_viewer_present_return_ms"] == ""
    assert rows[3]["outcome"] == "not_run" and rows[3]["viewer_present_return_ms"] == ""
    bad = tmp_path/"other.csv"
    bad.write_text(baseline.read_text().replace("1,normal,30,False,host", "1,normal,30,False,viewer"), encoding="utf-8")
    with pytest.raises(ValueError, match="baseline"):
        startup_compare.write(tmp_path, bad)
