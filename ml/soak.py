"""Offline W12 soak verification. No GPU access or third-party dependencies."""
import argparse
import csv
from itertools import pairwise
import json
from math import ceil
from pathlib import Path
import re
from statistics import mean

from . import live

US = 1_000_000
MIB = 2**20
DURATION = 30*60
WINDOW = 5*60
FPS = 60
BUDGET = 8_000_000


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def require(row, **values):
    for key, expected in values.items():
        if type(row[key]) is not type(expected) or row[key] != expected:
            raise ValueError(f"Unexpected {key} in soak evidence")


def evidence(folder, run, local, version, *, fps=FPS):
    """Check both final reports. Do not copy endpoints or arbitrary run metadata."""
    tx, rx, caps = (read(folder/name) for name in ("host.json", "viewer.json", "nvenc.json"))
    require(caps, h264=True, input_format="NV12", bitrate=BUDGET, fps=fps, requested_level=42 if fps == 60 else 40,
            slots=4, qp_map=True)
    if run["peer_reason"] not in ("peer_close", "signaling_closed", "peer_disconnected"):
        raise ValueError("Unclean peer shutdown")
    for report, role, codec, fmt in ((tx, "host", "NVENC", "NV12"), (rx, "viewer", "D3D11VA", "AV_PIX_FMT_D3D11")):
        require(report, role=role, transport="webrtc", state="disconnected",
                reason="local_close" if local == role else run["peer_reason"],
                codec="H264", width=1920, height=1080, target_fps=fps, profile_level_id="64002a" if fps == 60 else "640028",
                packetization_mode=1, implementation=codec, format=fmt, dtls_srtp=True,
                channel_open=True, control_ok=True, motion_open=True, messages_sent=1, messages_received=1,
                to_i420=0, scaled=0, cpu_frame_readbacks=0, cpu_frame_bytes=0, leased=0)
        if version >= 2 or "exit_kind" in report:
            require(report, exit_kind="local_close" if local == role else "peer_close")
            if report["reason"] != report["exit_kind"] or not live.drained(report, version):
                raise ValueError("Unclean session shutdown")
        if (any(report[k] <= 0 for k in ("frames", "pixel_frame", "ice_in", "ice_out", "rtp_frames",
                                          "rtp_bytes", "codec_frames", "idrs", "markers"))
                or report["marker_bytes"] != report["markers"]*288*8*4
                or not 0 < report["connected_ms"] <= report["verified_ms"]
                or not 0 < report["first_frame_ms"] <= report["verified_ms"]):
            raise ValueError("Incomplete GPU video or control handshake")
        pair = report["selected_pair"]
        require(pair, state="succeeded", protocol="udp", local_type="host", remote_type="host",
                local_ip="127.0.0.1", remote_ip="127.0.0.1")
        if not (1 <= pair["local_port"] <= 65535 and 1 <= pair["remote_port"] <= 65535):
            raise ValueError("Invalid candidate endpoint")
    a, b = tx["selected_pair"], rx["selected_pair"]
    if (a["local_port"] == a["remote_port"] or a["local_port"] != b["remote_port"]
            or a["remote_port"] != b["local_port"]):
        raise ValueError("Non-reciprocal ICE candidates")
    if (tx["set_rates_calls"] <= 0 or not 0 < rx["presented"] <= rx["markers"]
            or min(tx["pool_drops"], rx["stale_surfaces"]) < 0):
        raise ValueError("Invalid hardware frame counters")
    session = dict(closed=local, peer_reason=run["peer_reason"], dtls_srtp=tx["dtls_srtp"],
                   encoder=tx["implementation"], decoder=rx["implementation"], qp_map=caps["qp_map"],
                   cpu_frame_readbacks=tx["cpu_frame_readbacks"] + rx["cpu_frame_readbacks"],
                   host_verified_ms=tx["verified_ms"], viewer_verified_ms=rx["verified_ms"],
                   selected_pair={k: a[k] for k in ("state", "protocol", "local_type", "remote_type")},
                   loopback=True, reciprocal=True)
    queue = dict(slots=caps["slots"], host_leased=tx["leased"], viewer_leased=rx["leased"],
                 pool_drops=tx["pool_drops"], stale_surfaces=rx["stale_surfaces"])
    return session, queue, tx["codec_frames"], rx["presented"]


def transport(folder, start, end):
    tx, rx = ([r for r in live.iter_records(folder/name) if start <= r["time_us"] < end]
              for name in ("host-stats.csv", "stats.csv"))
    # ReceiverTrace emits once per second. Allow a half second of
    # scheduling slack, including both edges of the measurement window.
    limit = 3*US//2
    for stream in tx, rx:
        if len(stream) < 2 or stream[0]["time_us"]-start > limit or end-stream[-1]["time_us"] > limit:
            raise ValueError("Truncated RTC statistics")
        for a, b in pairwise(stream):
            if not 0 < b["time_us"]-a["time_us"] <= limit:
                raise ValueError("Invalid RTC sampling interval")
            if any(b[k] < a[k] for k in (
                    "bytes", "header_bytes", "jitter_emitted", "jitter_buffer_delay_us")):
                raise ValueError("RTC cumulative counters regressed")
    rtc = live.transport(tx, rx, start, end)
    emitted = rx[-1]["jitter_emitted"] - rx[0]["jitter_emitted"]
    if not emitted or rtc["payload_bps"] <= 0:
        raise ValueError("No RTP media during the measurement")
    rtc["jitter_ms"] = (rx[-1]["jitter_buffer_delay_us"] - rx[0]["jitter_buffer_delay_us"])/emitted/1000
    return rtc


def percentiles(values):
    ordered = sorted(values)
    return {f"p{p}": ordered[ceil(p*len(values)/100)-1]/1000 for p in (50, 95, 99)}


def joined_frames(folder, start, end, seconds, result, codec_frames, presented, after):
    """Merge monotone pixel IDs, including warmup and drain, without indexing 108k rows."""
    visible = live.iter_records(folder/"viewer.csv")
    view = next(visible, None)
    previous = output = last_present = sent = shown = 0
    last = start
    gaps = []
    capture, source, age = [], [], []
    latest = None
    frozen = duplicates = missing = 0

    def sample_until(limit):
        # Same fixed 60 Hz grid as W06. A repeat must not reset the age.
        nonlocal frozen
        while (tick := start + len(age)*US//FPS) < limit:
            if latest is None:
                raise ValueError("No picture at measurement start")
            age.append(tick-latest[0])
            frozen += tick-latest[1] > 100_000

    for frame in live.iter_records(folder/"encoded.csv"):
        number, encoded = frame["frame"], frame["output_us"]
        if (number <= previous or encoded <= output or not 1 <= frame["in_use"] <= 4
                or frame["bytes"] <= 0 or (not sent and frame["idr"] != 1)
                or frame["budget_bps"] != BUDGET or not 0 < frame["target_bps"] == min(BUDGET, frame["allocation_bps"])
                or not after < frame["draw_us"] <= frame["capture_us"] <= frame["source_us"]
                <= frame["submit_us"] <= encoded):
            raise ValueError("Invalid capture, encoder rate, slot count or timestamp")
        previous, output = number, encoded
        sent += 1
        first = True
        while view and view["pixel_frame"] <= number:
            p = view["present_us"]
            if (view["pixel_frame"] != number or view["pixel_epoch"] != 0 or p <= last_present
                    or not 0 <= view["slice"] < view["array_size"]
                    or not encoded <= view["received_us"] <= view["decoded_us"] <= view["converted_us"]
                    <= view["sink_us"] <= view["pull_us"] <= view["draw_us"] <= p <= view["returned_us"]):
                raise ValueError("Invalid pixel join, decode surface or display timestamp")
            last_present = p
            shown += 1
            if first:
                sample_until(min(p, end))
                latest = (frame["draw_us"], p)
                if start <= p < end:
                    gaps.append(p-last)
                    last = p
                    capture.append(p-frame["capture_us"])
                    source.append(p-frame["draw_us"])
                    seconds[(p-start)//US]["capture"].append(capture[-1])
            elif start <= p < end:
                duplicates += 1
            first = False
            view = next(visible, None)
        if start <= encoded < end:
            bucket = seconds[(encoded-start)//US]
            bucket["encoded"] += 1
            bucket["actual_bps"] += 8*frame["bytes"]
            bucket["in_use"] = max(bucket["in_use"], frame["in_use"])
            missing += first
        yield frame
    # The final callback may finish after the last snapshot of the codec count.
    if view or sent < codec_frames or shown != presented:
        raise ValueError("Incomplete or unmatched pixel timeline")
    encoded = sum(s["encoded"] for s in seconds)
    if not capture or encoded <= missing:
        raise ValueError("No matching live video")
    sample_until(end)
    gaps.append(end-last)
    for bucket in seconds:
        samples = bucket.pop("capture")
        bucket["fps"] = len(samples)
        bucket["capture_p95_ms"] = live.percentile(samples)/1000 if samples else None
    result.update(fps=len(capture)/len(seconds), distinct=len(capture), encoded=encoded, duplicates=duplicates,
                  not_presented=missing, missing_fraction=missing/encoded,
                  effective_bps=mean(s["actual_bps"] for s in seconds),
                  peak_second_bps=max(s["actual_bps"] for s in seconds),
                  min_second_frames=min(s["fps"] for s in seconds),
                  max_gap_ms=max(gaps)/1000, gaps_over_100ms=sum(g > 100_000 for g in gaps),
                  frozen_fraction=frozen/len(age), age_samples=len(age), frame_age_ms=percentiles(age),
                  source_to_present_ms=percentiles(source), capture_to_present_ms=percentiles(capture))


def decisions(folder, start, end, seconds, metrics):
    started = False
    last = start
    max_gap = 0
    previous = 0
    for row in live.iter_records(folder/"ai.csv"):
        decision = row["decision_us"]
        loading = row["phase"] == "startup" and row["reason"] == "loading" and not started
        if not loading:
            started = True
            if row["phase"] != "live" or row["reason"] not in (
                    "pending", "warming", "applied", "layout", "motion", "no_signature", "expired"):
                raise ValueError("Unexpected AI fallback or injected fault")
        if (decision <= previous or any(row[k] not in (0, 1) for k in (
                "start", "completed", "accepted", "signature", "pending"))
                or (loading and (row["start"] or row["completed"]))
                or (row["completed"] and (row["gpu_us"] <= 0 or min(row["map_us"], row["unmap_us"]) < 0))):
            raise ValueError("Invalid TensorRT trace")
        previous = decision
        if start <= decision < end:
            bucket = seconds[(decision-start)//US]
            bucket["ai_starts"] += row["start"]
            bucket["ai_completed"] += row["completed"]
            bucket["ai_applied"] += row["reason"] == "applied"
            bucket["ai_nonempty"] += row["blocks"] > 0
            bucket["pending"] = max(bucket["pending"], row["pending"])
            if row["completed"]:
                max_gap = max(max_gap, decision-last)
                last = decision
        yield row
    metrics["max_completion_gap_ms"] = max(max_gap, end-last)/1000


def measure_session(folder, duration, after=0, *, version=1):
    reconnect = folder.name == "reconnect"
    local = "host" if reconnect else "viewer"
    run = read(folder/"run.json")
    require(run, mode="rtc", ai="apply", fps=FPS, seconds=duration, closed=local)
    warm, start, end = run["warm_us"], run["start_us"], run["end_us"]
    if (any(type(t) is not int for t in (start, end, warm)) or warm < after or warm <= 0
            or end-start != duration*US or (start != warm if reconnect else start-warm < 30*US)):
        raise ValueError("Invalid run window or reconnect order")
    session, queue, codec_frames, presented = evidence(folder, run, local, version)
    result = dict(seconds=duration, target_fps=FPS, session=session, queue=queue,
                  transport=transport(folder, start, end))
    seconds = [dict(second=i, capture=[], encoded=0, actual_bps=0, in_use=0, pending=0,
                    ai_starts=0, ai_completed=0, ai_applied=0, ai_nonempty=0) for i in range(duration)]
    # One strict zip drives all three streams. Live.inference also checks the
    # warmup ticket, source/layout match, 100 ms cadence and 150 ms lifetime.
    ai = {}
    rows = decisions(folder, start, end, seconds, ai)
    encoded = joined_frames(folder, start, end, seconds, result, codec_frames, presented, after)
    ai.update(live.inference(rows, encoded, "apply", start, end, allow_loading=reconnect))
    windows = [seconds[i:i+60] for i in range(0, duration, 60)]
    active = sum(any(s["ai_completed"] for s in window) and any(s["ai_nonempty"] for s in window)
                 for window in windows)
    ai.update(starts_hz=ai["starts"]/duration, nonempty=sum(s["ai_nonempty"] for s in seconds),
              windows=len(windows), active_windows=active)
    queue.update(peak_in_use=max(s["in_use"] for s in seconds),
                 peak_pending=max(s["pending"] for s in seconds))
    result["ai"] = ai
    return result, seconds, start


def resources(path, seconds, start, *, require_receipt=False):
    memory = {"host": [], "viewer": [], "total": []}
    for bucket, row in zip(seconds, live.iter_records(path), strict=True):
        i = bucket["second"]
        if require_receipt or "gpu_time_us" in row:
            if not start + i*US <= row.get("gpu_time_us", -1) <= row["time_us"]:
                raise ValueError(f"Missing or stale GPU sample at second {i}")
        if (row["second"] != i or (row["time_us"]-start)//US != i
                or min(row["host_private_bytes"], row["viewer_private_bytes"], row["host_handles"],
                       row["viewer_handles"], row["gpu_mib"]) <= 0 or row["temperature_c"] < 0
                or any(not 0 <= row[k] <= 100 for k in ("gpu_percent", "encoder_percent", "decoder_percent"))):
            raise ValueError(f"Invalid resource sample at second {i}")
        for key in ("host_handles", "viewer_handles", "gpu_mib", "temperature_c",
                    "gpu_percent", "encoder_percent", "decoder_percent"):
            bucket[key] = row[key]
        for role in ("host", "viewer"):
            value = row[role+"_private_bytes"]
            memory[role].append(value)
            bucket[role+"_private_bytes"] = value
        memory["total"].append(memory["host"][-1]+memory["viewer"][-1])

    def compare(values):
        # Compare integer byte sums to keep the exact 50 MiB boundary strict.
        info = dict(first=None, last=None, delta=None, peak=max(values)/MIB, passed=None)
        if len(values) >= 2*WINDOW:
            a, b = sum(values[:WINDOW]), sum(values[-WINDOW:])
            info.update(first=a/WINDOW/MIB, last=b/WINDOW/MIB, delta=(b-a)/WINDOW/MIB)
            if len(values) == DURATION:
                info["passed"] = b-a < 50*MIB*WINDOW
        return info

    return dict(samples=len(seconds), window_seconds=WINDOW, private_limit_mib=50,
                private_mib={role: compare(values) for role, values in memory.items()},
                peak={k: max(s[k] for s in seconds) for k in ("host_handles", "viewer_handles", "temperature_c")},
                vram_mib=dict(min=min(s["gpu_mib"] for s in seconds), peak=max(s["gpu_mib"] for s in seconds)),
                average_percent={k: mean(s[k+"_percent"] for s in seconds) for k in ("gpu", "encoder", "decoder")})


def failures(result):
    for role, usage in result["resources"]["private_mib"].items():
        if usage["passed"] is False:
            yield role+"_private"
    for name in ("live", "reconnect"):
        session = result[name]
        if session["queue"]["pool_drops"]:
            yield name+".pool_drops"
        if session["max_gap_ms"] > 3000:  # src/session/video_progress.h
            yield name+".stall"
        ai = session["ai"]
        if not ai["starts"] or ai["active_windows"] != ai["windows"]:
            yield name+".ai_activity"


def measure(root):
    manifest = read(root/"manifest.json")
    require(manifest, case="soak", warmup_seconds=30)
    require(manifest["live"], fps=FPS, ai="apply", budget_mbps=8, reconnect_seconds=8)
    duration = manifest["seconds"]
    if type(duration) is not int or not 60 <= duration <= DURATION or duration % 60:
        raise ValueError("Expected a whole number of minutes in [1, 30]")
    gpu = manifest["gpu_id"]
    driver = manifest["driver"]
    if not isinstance(gpu, str) or not gpu.startswith("NVIDIA ") or manifest["gpu"]["adapter_name"] != gpu:
        raise ValueError("GPU sampler and Host adapter disagree")
    version = manifest.get("session_report", 1)
    primary, seconds, start = measure_session(root/"live", duration, version=version)
    resource = resources(root/"live"/"resources.csv", seconds, start,
                         require_receipt=version >= 3 or manifest.get("gpu_sample_clock") == "receipt_qpc")
    reconnect, _, _ = measure_session(root/"reconnect", 8, start+duration*US, version=version)
    # Allow only device model and driver syntax in portable artifacts.
    if not re.fullmatch(r"NVIDIA (?:GeForce |Quadro |Tesla )?(?:RTX |GTX |RTX PRO )?[A-Z]?[0-9]{3,4}"
                        r"(?: Ti| SUPER| Laptop GPU| Ada Generation| Blackwell)*", gpu):
        gpu = "NVIDIA"
    if not re.fullmatch(r"[0-9]{3}\.[0-9]{1,3}", driver):
        driver = None
    result = dict(case="soak", seconds=duration, warmup_seconds=30, gpu_id=gpu, driver=driver,
                  live=primary, reconnect=reconnect, resources=resource)
    failed = list(failures(result))
    result.update(passed=not failed if duration == DURATION else None, failed_checks=failed)
    return result, seconds


def write(root):
    # Invalidate this scorer's outputs before a recheck. A truncated trace
    # must never leave a previous successful verdict in the run folder.
    if (root/"soak.json").is_file() and read(root/"manifest.json")["case"] == "soak":
        for name in ("soak.json", "report.html", "per-second.csv"):
            (root/name).unlink(missing_ok=True)
    result, seconds = measure(root)
    template = Path(__file__).with_name("soak.html").read_text(encoding="utf-8")
    keys = ("fps", "encoded", "host_private_bytes", "viewer_private_bytes", "gpu_mib")
    data = dict(result=result, series={k: [s[k] for s in seconds] for k in keys})
    payload = json.dumps(data, separators=(",", ":"), allow_nan=False).replace("<", r"\u003c")
    page = template.replace("__SOAK_DATA__", payload)
    with (root/"per-second.csv").open("w", encoding="utf-8", newline="") as out:
        writer = csv.DictWriter(out, fieldnames=seconds[0].keys(), lineterminator="\n")
        writer.writeheader()
        writer.writerows(seconds)
    (root/"soak.json").write_text(json.dumps(result, indent=2, allow_nan=False)+"\n", encoding="utf-8")
    (root/"report.html").write_text(page, encoding="utf-8")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    try:
        result = write(args.root)
    except (OSError, UnicodeError, json.JSONDecodeError, csv.Error, TypeError, KeyError):
        parser.error("Unreadable or incomplete soak files")
    except ValueError as exc:
        detail = str(exc)
        if detail.startswith("invalid literal"):
            detail = "Expected numeric trace columns"
        parser.error(f"Invalid soak evidence ({detail})")
    if result["failed_checks"]:
        print("Failed soak checks:", ", ".join(result["failed_checks"]))
        return 1
    print("30-minute soak passed" if result["passed"] else "Diagnostic run only, 30-minute verdict withheld")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
