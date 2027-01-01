"""Check startup evidence offline. Only the first attempt in each planned slot counts."""
import argparse
import csv
import json
from math import isfinite
from pathlib import Path
import re

from .live import drained, percentile

GROUPS = ((30, False), (30, True), (60, False), (60, True))
SLOTS = [f"{i:02}" for i in range(1, 41)] + ["init_failure", "early_exit"]
OUTCOMES = ("ok", "early_exit", "timeout", "launch_error", "close_error", "invalid_report", "running")
PEER_EXIT = ("peer_close", "peer_disconnected", "signaling_closed")
HOST = ("process_enter", "pipe_connected", "device_created", "nvenc_device", "ice_connected",
        "first_capture", "first_encode", "verified", "exit")
VIEWER = ("process_enter", "device_created", "pipe_connected", "first_decode", "texture_pulled",
          "present_call", "present_return", "verified", "exit")
AI = ("ai_load_start", "cuda_mapping", "ai_loaded", "roi_nonempty")
LUID = r"(?:0x[0-9a-fA-F]{16}|na)"
CODE = r"[a-z][a-z0-9_]{0,63}"
HR = r"0x[0-9a-fA-F]{8}"
DETAIL = dict(device_created=LUID, nvenc_device=LUID, canvas_device=LUID, cuda_mapping=rf"(?:[0-9]+\|{LUID}|na)",
              ai_failed=CODE, nvenc_failed=r"[A-Za-z ]{1,48}\|[0-9]+", exit=CODE)


def read(path):
    try:
        value = json.loads(path.read_text(encoding="utf-8-sig"))
        return value if isinstance(value, dict) else {}
    except (OSError, ValueError):
        return {}


def integer(value):
    return value if type(value) is int and -(2**63) <= value < 2**63 else None


def number(value):
    return type(value) in (int, float) and abs(value) < 2**63 and isfinite(value)


def timeline(path, role, start, launch, end, errors):
    # Callback order can differ from timestamp order. Check the causal chains below.
    allowed = (HOST + AI + ("ai_failed", "ai_plugin_loaded", "nvenc_failed", "canvas_device", "canvas_recovered")
               if role == "host" else VIEWER + ("ice_connected", "viewer_recovered", "viewer_init_failed"))
    allowed += ("peer_create", "peer_created", "panel_recovered")
    times, details = {}, {}
    if path.is_file():
        try:
            with path.open(encoding="utf-8-sig", newline="") as stream:
                rows = csv.reader(stream, strict=True)
                if next(rows, None) != ["event", "time_us", "detail"]:
                    raise ValueError
                for event, raw, detail in rows:
                    at = int(raw)
                    if event in allowed or event == "no_eligible_adapter":
                        valid = re.fullmatch(DETAIL.get(event, ""), detail)
                    else:
                        stage = detail.partition("|")[0]
                        valid = (event in ("failure", "failure_"+stage)
                                 and re.fullmatch(rf"{CODE}\|{HR}\|({HR}|na)", detail))
                    if not valid or event in times or not (launch or start) <= at <= (end or 2**63):
                        errors.append(f"{role} invalid event at line {rows.line_num}")
                        continue
                    times[event] = (at-start)/1000
                    if detail:
                        details[event] = detail
        except (OSError, ValueError, csv.Error):
            errors.append(f"{role} malformed or out-of-bounds timeline")
    return times, details


def ordered(times, keys):
    return all(k in times for k in keys) and all(times[a] <= times[b] for a, b in zip(keys, keys[1:]))


def matches_presentation(folder, start, times):
    # Early decoded textures can be skipped. Compare only the first actual
    # Present with the existing frame trace, using both halves of the call.
    try:
        with (folder/"viewer.csv").open(encoding="utf-8-sig", newline="") as stream:
            frame = next(csv.DictReader(stream, strict=True))
        return ((int(frame["present_us"])-start)/1000 == times["present_call"]
                and (int(frame["returned_us"])-start)/1000 == times["present_return"])
    except (OSError, StopIteration, KeyError, TypeError, ValueError, csv.Error):
        return False


def endpoint(folder, role, attempt, start, end, row, version):
    errors = row["errors"]
    proc = attempt.get(role)
    if not isinstance(proc, dict):
        errors.append(f"{role} missing process record")
        proc = {}
    launch, code = integer(proc.get("launch_us")), integer(proc.get("exit_code"))
    killed = proc.get("killed") if type(proc.get("killed")) is bool else None
    if killed is None or launch is not None and not start <= launch <= (end or 2**63):
        errors.append(f"{role} invalid process record")
    times, details = timeline(folder/f"{role}-startup.csv", role, start, launch, end, errors)
    report = read(folder/f"{role}.json")
    reason = report.get("reason")
    if not isinstance(reason, str) or not re.fullmatch(CODE, reason):
        reason = None
    state = report.get("state")
    result = dict(launch_ms=(launch-start)/1000 if launch else None, exit_code=code, killed=killed,
                  cleanup_error=proc.get("cleanup_error") is True,
                  ready=(folder/f"{role}.ready").exists(), report=bool(report),
                  state=state if state in ("failed", "live", "disconnected") else None,
                  reason=reason or details.get("exit"), events_ms=times, details=details)
    if version >= 2 or "exit_kind" in report:
        result["drained"] = drained(report, version) if report else None
    if result["cleanup_error"]:
        errors.append(f"{role} cleanup failed")
    injected = row["mode"] != "normal"
    if not injected and row["outcome"] != "ok":
        return result  # An ordinary failure may leave only a partial trace or no endpoint at all.
    if (not launch or killed or code != int(injected) or report.get("role") != role
            or state != ("failed" if injected else "disconnected")
            or not reason or reason != details.get("exit")):
        errors.append(f"{role} missing or inconsistent exit evidence")
    if version >= 2 or "exit_kind" in report:
        if not result["drained"]:
            errors.append(f"{role} incomplete cleanup")
        if injected:
            expected = "unexpected_disconnect" if reason in PEER_EXIT else "error"
            if reason == "peer_close" or report.get("exit_kind") != expected:
                errors.append(f"{role} incorrect failure classification")
        else:
            expected = "local_close" if role == "viewer" else "peer_close"
            if report.get("exit_kind") != expected or reason != expected:
                errors.append(f"{role} unacknowledged shutdown")
            after = "nvenc_device" if role == "host" else "pipe_connected"
            if not ordered(times, (after, "peer_create", "peer_created", "ice_connected")):
                errors.append(f"{role} missing or unordered peer creation")
            if role == "host" and row["ai"] and "ai_loaded" in times and not ordered(times, (
                    "ice_connected", "canvas_device", "first_capture", "first_encode", "ai_load_start",
                    "ai_plugin_loaded", "cuda_mapping")):
                errors.append("model initialization overlapped first-frame setup or lacks evidence")
    if injected:
        if (result["ready"] or "verified" in times or "present_return" in times
                or not ordered(times, ("process_enter", "exit"))):
            errors.append(f"{role} unexpected injection state")
        return result
    if (not result["ready"] or not ordered(times, HOST if role == "host" else VIEWER)
            or times.get("process_enter") != min(times.values(), default=None)
            or times.get("exit") != max(times.values(), default=None)):
        errors.append(f"{role} missing or unordered startup events")
    if reason not in (PEER_EXIT if role == "host" else ("local_close",)):
        errors.append(f"{role} unexpected shutdown reason")
    if role == "viewer":
        # The viewer may observe ICE after decoding. Pull and return share the
        # report's session origin, distinct from the launcher's QPC origin.
        first, present = report.get("first_frame_ms"), report.get("first_present_ms")
        if (not ordered(times, ("pipe_connected", "ice_connected", "present_call"))
                or not number(first) or not number(present) or not 0 < first <= present
                or not matches_presentation(folder, start, times) or "texture_pulled" not in times
                or abs(present-first-(times["present_return"]-times["texture_pulled"])) > .001):
            errors.append("viewer inconsistent ICE or first Present evidence")
    return result


def valid_ai(times, requested):
    if not requested:
        return not any(k in times for k in AI + ("ai_failed", "ai_plugin_loaded"))
    if not ordered(times, ("device_created", "ai_load_start")):
        return False
    if "ai_loaded" not in times and "ai_failed" not in times:
        return False
    # Loading can complete after QP support failed, or inference can fail later.
    for key in ("ai_failed", "cuda_mapping"):
        if key in times and times[key] < times["ai_load_start"]:
            return False
    if "ai_plugin_loaded" in times:
        if not ordered(times, ("ai_load_start", "ai_plugin_loaded")):
            return False
        if "cuda_mapping" in times and times["cuda_mapping"] < times["ai_plugin_loaded"]:
            return False
    if "ai_loaded" in times and not ordered(times, AI[:3]):
        return False
    return "roi_nonempty" not in times or (ordered(times, AI) and ordered(times, ("first_capture", "roi_nonempty")))


def check_events(row):
    host, viewer = row["host"], row["viewer"]
    tx, rx = host["events_ms"], viewer["events_ms"]
    details = host["details"]
    if row["mode"] == "init_failure":
        if (host["reason"] != "test_init_failure" or viewer["reason"] not in PEER_EXIT
                or details.get("failure") != "test_device_init|0x80004005|na"
                or not ordered(tx, ("process_enter", "pipe_connected", "failure", "exit"))):
            row["errors"].append("missing host initialization fault")
    elif row["mode"] == "early_exit":
        if (viewer["reason"] != "test_early_exit" or host["reason"] not in PEER_EXIT
                or not ordered(rx, ("process_enter", "pipe_connected", "exit"))):
            row["errors"].append("missing viewer early exit")
    elif row["outcome"] == "ok":
        if tx.get("first_encode", 0) > rx.get("first_decode", 0):
            row["errors"].append("decode precedes encode")
        devices = [details.get("device_created"), details.get("nvenc_device"), viewer["details"].get("device_created")]
        if "canvas_device" in details:
            devices.append(details["canvas_device"])
        if "cuda_mapping" in details:
            devices.append(details["cuda_mapping"].split("|")[-1])
        if "na" in devices or len(set(devices)) != 1:
            row["errors"].append("inconsistent adapter LUIDs")
        if not valid_ai(tx, row["ai"]):
            row["errors"].append("inconsistent AI timeline")


def schedule(index):
    cycle, slot = divmod(index-1, 4)
    mode = "normal" if index <= 40 else SLOTS[index-1]
    fps, ai = GROUPS[(slot+cycle) % 4] if mode == "normal" else GROUPS[0]
    return dict(index=index, mode=mode, fps=fps, ai=ai, first="host" if index % 2 else "viewer")


def measure_attempt(folder, index, previous, *, version=1):
    attempt = read(folder/"attempt.json")
    row = schedule(index)
    mode, first = row["mode"], row["first"]
    errors = []
    if any(type(attempt.get(k)) is not type(v) or attempt[k] != v for k, v in row.items()):
        errors.append("missing attempt or incorrect schedule")
    start, end = integer(attempt.get("start_us")) or 0, integer(attempt.get("end_us"))
    outcome, boot = attempt.get("outcome"), attempt.get("boot_sample")
    if start <= 0 or start < previous or not end or end <= start or outcome not in OUTCOMES or outcome == "running":
        errors.append("interrupted, invalid or overlapping attempt")
    if mode != "normal" and outcome != "early_exit":
        errors.append("unexpected injection outcome")
    if boot != "reopen" and (index != 1 or boot not in ("first_observed", "first_after_boot")):
        errors.append("invalid boot sample")
        boot = None
    row.update(outcome=outcome if outcome in OUTCOMES else None, boot_sample=boot, errors=errors)
    for role in ("host", "viewer"):
        row[role] = endpoint(folder, role, attempt, start, end, row, version)
    a, b = row[first]["launch_ms"], row["viewer" if first == "host" else "host"]["launch_ms"]
    if (outcome == "ok" or mode != "normal") and (a != 0 or b is None or b < 0):
        errors.append("wrong launch order")
    check_events(row)
    row["present_ms"] = row["viewer"]["events_ms"].get("present_return")
    for key in ("ai_loaded", "roi_nonempty"):
        row[key+"_ms"] = row["host"]["events_ms"].get(key)
    query, events = attempt.get("driver_query"), attempt.get("driver_events")
    row.update(driver_query=query if query in ("ok", "unavailable") else None, driver_events=[])
    if not row["driver_query"] or not isinstance(events, list):
        errors.append("missing driver query status")
    else:
        for event in events:
            if (not isinstance(event, dict) or event.get("provider") not in ("nvlddmkm", "Display")
                    or integer(event.get("id")) is None or not number(event.get("offset_ms"))):
                errors.append("invalid driver event")
                continue
            row["driver_events"].append({k: event[k] for k in ("provider", "id", "offset_ms")})
    return row, max(previous, end or start)


def group(attempts, fps, ai):
    rows = [r for r in attempts if r["mode"] == "normal" and (r["fps"], r["ai"]) == (fps, ai)]
    valid = [r for r in rows if not r["errors"]]
    ok = [r for r in valid if r["outcome"] == "ok"]
    values = [r["present_ms"] for r in ok]
    p95 = percentile(values)
    loaded = [r["ai_loaded_ms"] for r in ok if r["ai_loaded_ms"] is not None]
    roi = [r["roi_nonempty_ms"] for r in ok if r["roi_nonempty_ms"] is not None]
    return dict(fps=fps, ai=ai, trials=len(rows), successes=len(ok), failures=len(valid)-len(ok),
                invalid=len(rows)-len(valid), p50_ms=percentile(values, 50), p95_ms=p95,
                max_ms=max(values, default=None),
                slowest_index=max(ok, key=lambda r: r["present_ms"])["index"] if ok else None,
                ai_loaded=len(loaded), load_p50_ms=percentile(loaded, 50), load_p95_ms=percentile(loaded),
                ai_failed=sum("ai_failed" in r["host"]["events_ms"] for r in ok),
                roi_nonempty=len(roi), roi_p50_ms=percentile(roi, 50), roi_p95_ms=percentile(roi),
                target_met=len(ok) == 10 and p95 <= 5000 if len(valid) == 10 else None)


def measure(root):
    manifest = read(root/"manifest.json")
    if manifest.get("case") != "startup-matrix":
        raise ValueError("Expected a startup-matrix manifest")
    errors, attempts, missing = [], [], []
    if integer(manifest.get("trials")) != 40:
        errors.append("expected 40 planned trials")
    if any(p.parent.name not in SLOTS for p in root.glob("*/attempt.json")):
        errors.append("unexpected additional attempt")
    previous = 0
    for index, name in enumerate(SLOTS, 1):
        if not (root/name).is_dir():
            missing.append(name)
            continue
        row, previous = measure_attempt(root/name, index, previous, version=manifest.get("session_report", 1))
        if index == 1 and "first_sample" in manifest and row["boot_sample"] != manifest["first_sample"]:
            row["errors"].append("boot label differs from manifest")
        attempts.append(row)
        if row["errors"]:
            errors.append(f"{name} invalid evidence")
    groups = [group(attempts, *g) for g in GROUPS]
    return dict(case="startup-matrix", complete=not errors and not missing, errors=errors, missing=missing,
                trials=sum(g["trials"] for g in groups), successes=sum(g["successes"] for g in groups),
                groups=groups, attempts=attempts)


def markdown(result):
    def ms(value):
        return f"{value:.3f}" if value is not None else "—"

    status = "证据完整" if result["complete"] else "证据不完整"
    lines = [
        "# 首帧启动矩阵", "",
        f"**{status}**。已记录 {result['trials']}/40 次首试，其中 {result['successes']} 次通过双端核验。"
        "故障注入独立列出。", "",
        "从启动器发起第一个进程到 Viewer 首次成功返回 Present，单位为毫秒。"
        "分位数按成功样本的最近秩计算。目标为每组 10 次全部成功且 p95 ≤ 5000 ms。"
        "AI 载入与首次非空选区也只汇总成功样本。", "",
        "| 帧率 | AI | 成功 / 首试 | 失败 | 无效 | p50 | p95 | 最大 | 已载入 | AI 故障 | 非空选区 | 目标 |",
        "|---:|:---|---:|---:|---:|---:|---:|---:|---:|---:|---:|:---|",
    ]
    for g in result["groups"]:
        target = {True: "达到", False: "未达到", None: "待定"}[g["target_met"]]
        ai = f"{g['ai_loaded']} | {g['ai_failed']} | {g['roi_nonempty']}" if g["ai"] else "— | — | —"
        lines.append(f"| {g['fps']} | {'开' if g['ai'] else '关'} | {g['successes']} / {g['trials']} | "
                     f"{g['failures']} | {g['invalid']} | {ms(g['p50_ms'])} | {ms(g['p95_ms'])} | "
                     f"{ms(g['max_ms'])} | {ai} | {target} |")
    lines += ["", "## AI 可用时间", "",
              "与首帧使用相同的启动器起点。只统计记录到对应事件的成功会话，缺失事件不补零。", "",
              "| 帧率 | 载入 / 成功会话 | 载入 p50 / p95 (ms) | 非空选区 / 成功会话 | 非空选区 p50 / p95 (ms) |",
              "|---:|---:|---:|---:|---:|"]
    for g in result["groups"]:
        if g["ai"]:
            lines.append(f"| {g['fps']} | {g['ai_loaded']} / {g['successes']} | "
                         f"{ms(g['load_p50_ms'])} / {ms(g['load_p95_ms'])} | "
                         f"{g['roi_nonempty']} / {g['successes']} | {ms(g['roi_p50_ms'])} / {ms(g['roi_p95_ms'])} |")
    if result["missing"]:
        lines += ["", "缺少记录 " + "、".join(result["missing"])]
    if result["errors"]:
        lines += ["", "、".join(result["errors"])]
    failed = [r for r in result["attempts"] if r["mode"] == "normal" and (r["errors"] or r["outcome"] != "ok")]
    lines += ["", "## 失败或无效的首试", ""]
    if not failed:
        lines.append("已记录的首试中没有失败或无效样本。" if result["trials"] else "还没有首试记录。")
    for row in failed:
        reason = row["outcome"] if row["outcome"] != "ok" else "invalid_evidence"
        lines.append(f"- 第 {row['index']} 次 · {reason or '缺少结果'}")
        for role in ("host", "viewer"):
            ep = row[role]
            events = ep["events_ms"]
            last = max((e for e in events if e != "exit"), key=events.get, default=None)
            note = f"{last} @ {ms(events[last])} ms" if last else "未记录阶段"
            if not ep["report"]:
                note += "，缺少端点报告"
            if ep["killed"]:
                note += "，启动器强制终止"
            lines.append(f"  - {role} · {ep['reason'] or '原因缺失'} · {note}")
    lines += ["", "## 各组最慢的成功首试", "",
              "各列均为从启动器起点到该事件的累计毫秒数。管道至编码取自 Host，解码至返回取自 Viewer。", "",
              "| 帧率 / AI | 编号 | 管道 | ICE | 采集 | 编码 | 解码 | 取纹理 | 调用 Present | 返回 |",
              "|:---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    attempts = {r["index"]: r for r in result["attempts"]}
    for g in result["groups"]:
        if not g["successes"]:
            continue
        slow = attempts[g["slowest_index"]]
        tx, rx = slow["host"]["events_ms"], slow["viewer"]["events_ms"]
        values = [tx[k] for k in ("pipe_connected", "ice_connected", "first_capture", "first_encode")]
        values += [rx[k] for k in ("first_decode", "texture_pulled", "present_call", "present_return")]
        lines.append(f"| {g['fps']} / {'开' if g['ai'] else '关'} | {slow['index']} | "
                     + " | ".join(map(ms, values)) + " |")
    lines += ["", "## 每次尝试", "",
              "缺测记为 —。双端各阶段时间见 [startup.json](startup.json)。"
              "驱动事件只表示时间关联，不能据此判断原因。", "",
              "| 编号 | 模式 | 帧率 / AI | 先启动 | 启动类型 | 结果 | Present | AI 载入 | 非空选区 | Host | Viewer | 诊断 |",
              "|---:|:---|:---|:---|:---|:---|---:|---:|---:|:---|:---|:---|"]
    for row in result["attempts"]:
        notes = list(row["errors"])
        for role in ("host", "viewer"):
            for key, detail in row[role]["details"].items():
                if key.startswith("failure") or key.endswith("_failed"):
                    notes.append(f"{role} {detail.replace('|', ' / ')}")
        if row["driver_query"] == "unavailable":
            notes.append("驱动事件查询不可用")
        for e in row["driver_events"]:
            notes.append(f"{e['provider']} #{e['id']} {e['offset_ms']:+.3f} ms")
        lines.append(f"| {row['index']} | {row['mode']} | {row['fps']} / {'开' if row['ai'] else '关'} | "
                     f"{row['first']} | {row['boot_sample'] or '—'} | {row['outcome'] or '—'} | "
                     f"{ms(row['present_ms'])} | {ms(row['ai_loaded_ms'])} | {ms(row['roi_nonempty_ms'])} | "
                     f"{row['host']['reason'] or '—'} | {row['viewer']['reason'] or '—'} | {'<br>'.join(notes)} |")
    return "\n".join(lines)+"\n"


def write(root):
    result = measure(root)
    (root/"startup.json").write_text(json.dumps(result, indent=2, allow_nan=False)+"\n", encoding="utf-8")
    (root/"report.md").write_text(markdown(result), encoding="utf-8")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    try:
        result = write(args.root)
    except (OSError, ValueError):
        parser.error("Cannot read the startup manifest or write the reports")
    status = "complete" if result["complete"] else "incomplete"
    print(f"Startup evidence {status}. {result['successes']}/{result['trials']} first attempts succeeded. See report.md")
    return 0 if result["complete"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
