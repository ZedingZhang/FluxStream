"""W16 online development experiment. No OCR results enter cap calibration."""
import argparse
from pathlib import Path
from statistics import mean

import numpy as np

from . import data, live, rate_steps, reading_tape, replay, soak
from .replay import AFTER, FIRST, FRAMES, LEAD, MODES, TARGET, WARM, media

SECONDS = FRAMES // 30
REPEATS = range(1, 4)
LIMIT = 8  # Four byte observations per arm, including each arm's first fixed run.
BUILD = data.ROOT / "out/build/win-release"


def check_build(root):
    manifest = data.read(root/"manifest.json")
    if (manifest["case"] != "reading-replay" or manifest["run_id"] != root.name
            or manifest["trials"] != 3 or manifest["seconds"] != SECONDS or manifest["warmup_seconds"] != 30
            or manifest["live"] != dict(fps=60, ai="apply", baseline_seconds=120, step_mbps=[8, 2, 4],
                                        step_seconds=8, vbv_frames=[2, 1])
            or manifest["reading"] != dict(split="dev", fps=30, lead=LEAD, warm=WARM, frames=FRAMES,
                                           samples=380, budget_bps=TARGET, modes=list(MODES), calibration_limit=LIMIT)):
        raise ValueError("Unexpected run or reading protocol")
    for name, path in (("host", BUILD/"Host.exe"), ("viewer", BUILD/"Viewer.exe"),
                       ("bridge", BUILD/"flux_rtc.dll"), ("replay", BUILD/"quality_replay.exe"),
                       ("plugin", BUILD/"ai/flux_ai.dll"),
                       ("plan", data.ROOT/"out/models/text-roi-v1/text-roi.plan")):
        if data.digest(path) != manifest[name+"_sha256"].lower():
            raise ValueError(f"{name} changed during the experiment")
    return manifest


def session(folder, fps, vbv):
    health = data.read(folder/"health.json")
    children = data.read(folder/"children.json")
    if (health["device_error"] is not False or health["driver_events"]
            or any(children[k]["killed"] or children[k]["exit_code"] != 0 for k in ("host", "viewer"))):
        raise ValueError(f"Device incident or abnormal shutdown: {folder}")
    if data.read(folder/"host.json").get("ai_failure"):
        raise ValueError("AI runtime reported a failure")
    caps = data.read(folder/"nvenc.json")
    if caps["vbv_bits"] != vbv*8_000_000//fps or not caps["dynamic_bitrate"]:
        raise ValueError("Unexpected NVENC buffer or dynamic rate control")
    _, _, sent, shown = soak.evidence(folder, {"peer_reason": "peer_close"}, "viewer", 3, fps=fps)
    return sent, shown


def surface_counts(root, settings):
    """Whole-session counters, including warm-up. Never assign these drops to a particular second."""
    trials = [f"steps/vbv{vbv}-{n}" for n in REPEATS for vbv in (2, 1)]
    trials.extend(f"{group}/{mode}-{n}" for group in ("fixed", "matched") for n in REPEATS for mode in MODES)
    trials.extend(p["trial"] for p in settings["attempts"] if p["trial"].startswith("calibration/"))
    counts = {}
    for name in trials:
        host, viewer = (data.read(root/name/f"{role}.json") for role in ("host", "viewer"))
        item = dict(host_pool_drops=host["pool_drops"], viewer_pool_drops=viewer["pool_drops"],
                    stale_surfaces=viewer["stale_surfaces"])
        if any(type(v) is not int or v < 0 for v in item.values()):
            raise ValueError(f"Invalid surface counters for {name}")
        counts[name] = item
    return counts


def check_units(folder, encoded, snapshot, last_scored):
    """NVENC emits an Annex B AUD per picture. Check every reported AU boundary."""
    # As in soak.joined_frames, a final callback can follow the last codec snapshot.
    # It may only add data beyond the scoring window. Still verify every byte.
    if not 0 < snapshot <= len(encoded) or encoded[snapshot-1]["frame"] < last_scored:
        raise ValueError("Codec snapshot and measured frames disagree")
    aud = b"\0\0\0\1\x09"
    with (folder/"ai.h264").open("rb") as stream:
        for r in encoded:
            unit = stream.read(r["bytes"])
            if len(unit) != r["bytes"] or not unit.startswith(aud) or aud in unit[len(aud):]:
                raise ValueError(f"Wrong access unit at frame {r['frame']}")
        if stream.read(1):
            raise ValueError("Unreported bytes at end of recording")


def steps(root):
    rows = []
    for repeat in REPEATS:
        for vbv in (2, 1):
            folder = root/"steps"/f"vbv{vbv}-{repeat}"
            sent, shown = session(folder, 60, vbv)
            result = rate_steps.analyze(folder)
            if result[1]["start_us"] - data.read(folder/"run.json")["warm_us"] < 150*rate_steps.US:
                raise ValueError("Incomplete W11 warm-up and baseline window")
            encoded = live.records(folder/"encoded.csv")
            end = result[-1]["start_us"] + 7*rate_steps.US
            check_units(folder, encoded, sent, max(r["frame"] for r in encoded if r["output_us"] < end))
            if ((result[0]["repeat"], result[0]["vbv_frames"]) != (repeat, vbv)
                    or len(live.records(folder/"viewer.csv")) != shown):
                raise ValueError(f"Unmatched WGC trial at {folder.name}")
            rows.extend(result)
    return rows


def calibration(root, frames):
    """Rebuild the only allowed probe sequence from bytes, even on final verification."""
    attempts, budgets = [], {}
    for mode in MODES:
        cap = TARGET
        history = []
        for n in range(1, LIMIT//len(MODES)+1):
            trial = f"fixed/{mode}-1" if n == 1 else f"calibration/{mode}-{n}"
            if n > 1 and not (root/trial).exists():
                return dict(locked=False, trial=trial, mode=mode, budget_bps=cap, attempts=attempts)
            _, _, _, sent, _ = verified_window(root/trial, mode, cap, frames)
            size = sum(r["bytes"] for r in sent)
            actual = 8*size/SECONDS
            attempts.append(dict(mode=mode, trial=trial, budget_bps=cap, bytes=size, actual_bps=actual))
            history.append((cap, actual))
            if abs(actual-TARGET) <= TARGET//100:
                break
            cap = media.next_bitrate(TARGET, history)
            if any(cap == b for b, _ in history):
                break
        budgets[mode] = min(history, key=lambda pair: abs(pair[1]-TARGET))[0]
    expected = {r["trial"] for r in attempts if r["trial"].startswith("calibration/")}
    if {f"calibration/{f.name}" for f in (root/"calibration").glob("*")} != expected:
        raise ValueError("Unexpected calibration attempt")
    return dict(locked=True, budgets=budgets, attempts=attempts,
                inputs_sha256=data.digest(root/"quality/inputs.json"), manifest_sha256=data.digest(root/"manifest.json"))


def calibrate(root, frames):
    if (root/"matched").exists() or (root/"settings.json").exists():
        raise ValueError("Settings already locked or measured trials present")
    decision = calibration(root, frames)
    if decision["locked"]:
        data.write(root/"settings.json", decision)
        print("Locked online caps (bps)", decision["budgets"])
    data.write(root/"decision.json", decision)
    media.write_csv(root/"calibration.csv", decision["attempts"], lineterminator="\n")


def verified_window(folder, mode, cap, frames):
    """The same controls, tape, maps and encoder checks admit probes and measured runs."""
    count, presented = session(folder, 30, 2)
    source, shown, duplicates, encoded, sent, ai, maps = replay.traces(folder, mode, cap)
    live.validate_targets(encoded)
    check_units(folder, encoded, count, sent[-1]["frame"])
    commands = live.records(folder/"host-commands.csv")
    finished = data.read(folder/"finished.json")
    expected = [("start", 8_000_000), ("budget", cap)]
    if mode == "off":
        expected.append(("toggle_ai", cap))
    if ([(c["event"], c["budget_bps"]) for c in commands] != expected
            or commands[-1]["time_us"] >= source[LEAD+1]
            or finished["budget_bps"] != cap
            or finished["presented"] != presented
            or any(r["budget_bps"] != cap for r in encoded if LEAD < r["frame"] < AFTER)):
        raise ValueError(f"Unmatched replay control or count: {folder.name}")
    # The live inference ticket checks and all-zero off control are in replay.traces.
    for row, qp in zip(ai, maps, strict=True):
        key = row["frame"]
        if (np.any((qp != -5) & (qp != 0)) or np.count_nonzero(qp) != row["blocks"]
                or (row["blocks"] and row["reason"] != "applied")
                or (LEAD < key < AFTER and row["layout"] != frames[key-LEAD-1]["layout"])):
            raise ValueError(f"Invalid map or layout at content {key}")
    blocks = sum(r["blocks"] > 0 for r in ai if FIRST <= r["frame"] < AFTER)
    if (blocks > 0) != (mode == "apply"):
        raise ValueError("Expected real, nonempty maps in the AI arm only")
    return source, shown, duplicates, sent, blocks


def document(folder, mode, repeat, cap, frames, picks):
    source, shown, duplicates, sent, blocks = verified_window(folder, mode, cap, frames)
    visible = {i-LEAD for i in shown if FIRST <= i < AFTER}
    size = sum(r["bytes"] for r in sent)
    elapsed = (source[AFTER]-source[FIRST])/1e6
    seconds = [[] for _ in range(SECONDS)]
    for r in sent:
        seconds[(r["frame"]-FIRST)//30].append(r)
    rates = [8*sum(r["bytes"] for r in batch) for batch in seconds]
    actual = 8*size/SECONDS
    result = dict(mode=mode, repeat=repeat, budget_bps=cap, encoded=len(sent), nonempty_maps=blocks,
                  visible=len(visible), duplicates=duplicates, visible_samples=len(picks & visible),
                  missing_samples=sorted(picks-visible), allocation_bps=mean(r["allocation_bps"] for r in sent),
                  target_bps=mean(r["target_bps"] for r in sent), bytes=size, actual_bps=actual,
                  wall_seconds=elapsed, wall_bps=8*size/elapsed, rates=rates, peak_bps=max(rates),
                  **soak.transport(folder, source[FIRST], source[AFTER]))
    return result, visible


def summarize(trials, common, picks):
    checks = list(replay.pairs(trials))
    for p in checks:
        p["within_gap"] = p["gap"] <= .03 + 1e-12
    missing = sorted(picks-common)
    coverage = 1-len(missing)/len(picks)
    reasons = []
    for p in checks:
        if not p["on_target"]:
            reasons.append(f"r{p['repeat']}:outside_target")
        if not p["within_gap"]:
            reasons.append(f"r{p['repeat']}:pair_gap")
    if coverage < .98:
        reasons.append("common_samples_below_98pct")
    return dict(trials=trials, pairs=checks, common_frames=len(common), common_samples=len(picks)-len(missing),
                missing_samples=missing, sample_coverage=coverage, comparable=not reasons, reasons=reasons)


def collect(root, series, budgets, frames):
    picks = {r["frame"] for r in frames if r["sample"]}
    common = set(range(WARM+1, WARM+FRAMES+1))
    trials = []
    for repeat in REPEATS:
        for mode in MODES if repeat != 2 else reversed(MODES):
            folder = root/series/f"{mode}-{repeat}"
            result, visible = document(folder, mode, repeat, budgets[mode], frames, picks)
            trials.append(result)
            common.intersection_update(visible)
    evidence = [dict(frame=i, content=i+LEAD, sample=int(i in picks)) for i in sorted(common)]
    if evidence:
        media.write_csv(root/series/"common.csv", evidence, lineterminator="\n")
    return summarize(trials, common, picks)


def report(root, manifest):
    from . import reading_report

    frames = reading_tape.load(root, verify_source=True)
    settings = data.read(root/"settings.json")
    if not settings["locked"] or settings != calibration(root, frames):
        raise ValueError("Calibration evidence or locked parameters changed")
    result = dict(version=1, run_id=root.name, git=manifest["git"], driver=manifest["driver"], gpu=manifest["gpu_id"],
                  fingerprints={k: v for k, v in manifest.items() if k.endswith("_sha256")},
                  inputs=data.read(root/"quality/inputs.json"), settings=settings, surfaces=surface_counts(root, settings),
                  fixed=collect(root, "fixed", dict.fromkeys(MODES, TARGET), frames),
                  matched=collect(root, "matched", settings["budgets"], frames), steps=steps(root))
    if result["steps"] != data.read(root/"steps.json"):
        raise ValueError("Recomputed steps differ from the original evidence")
    reading_report.check_pictures(root, result, frames)
    check_build(root)
    reading_report.write(root, result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path)
    parser.add_argument("action", choices=["prepare", "steps", "calibrate", "report"])
    args = parser.parse_args()
    root = args.run_dir.resolve()
    manifest = check_build(root)
    if args.action == "prepare":
        print("Freezing the 4500-frame W15 development tape", flush=True)
        reading_tape.prepare(root)
    elif args.action == "steps":
        rows = steps(root)
        data.write(root/"steps.json", rows)
        for row in rows:
            print(f"VBV {row['vbv_frames']} R{row['repeat']} {row['budget_bps']} bps  {row['status']}")
    elif args.action == "calibrate":
        calibrate(root, reading_tape.load(root))
    else:
        report(root, manifest)


if __name__ == "__main__":
    main()
