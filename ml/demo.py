"""Render the W12 demo from two new sessions and the published W11 holdout."""
import argparse
from bisect import bisect_right
import csv
from hashlib import sha256
import json
from pathlib import Path
import subprocess

import cv2
import numpy as np
from PIL import Image

from . import demo_frames as art
from . import soak as stability

ROOT = Path(__file__).resolve().parents[1]
FPS = 30
SECONDS = 90
US = 1_000_000


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def rows(path):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        return list(csv.DictReader(stream))


def response(viewer, frames, event):
    """Require the first decoded response marker, not a DataChannel ack."""
    try:
        trigger = next(r for r in viewer if r["event"] == event)
        seq = trigger["seq"]
        shown = next(r for r in frames if r["pixel_response"] == seq)
        visible = next(r for r in viewer if r["event"] == "visible" and r["seq"] == seq)
    except StopIteration as exc:
        raise ValueError(f"No decoded response to {event}") from exc
    dt = int(shown["present_us"]) - int(trigger["time_us"])
    if (shown["pixel_frame"] != visible["pixel_frame"] or shown["present_us"] != visible["time_us"]
            or not 0 < dt < US):
        raise ValueError("Missing first visible response")
    return f"#{int(seq):06d}   /   {dt/1000:.1f} ms"


def verify_actions(host, commands, decisions, start):
    events = [r["event"] for r in host]
    if (not events or events[0] != "grant" or events[-2:] != ["revoke", "close"] or events.count("grant") != 1
            or events.count("revoke") != 1 or events.count("down") != 2 or events.count("up") != 2
            or events.count("text") != len("FluxStream 183.50 mm") or events.count("wheel") != 1
            or not any(r["event"] == "move" and r["buttons"] == "1" for r in host)):
        raise ValueError("Incomplete canvas interaction or input after revocation")
    expected = ["start", "toggle_ai", "budget", "toggle_ai", "toggle_ai", "toggle_ai"]
    if ([r["event"] for r in commands] != expected or commands[0]["budget_bps"] != "8000000"
            or commands[2]["budget_bps"] != "2000000"):
        raise ValueError("Expected 8 to 2 Mbps and four AI transitions")
    for r, target in zip(commands[2:], (35.4, 39.5, 43.5, 45)):
        if abs((int(r["time_us"]) - start) / US - target) > .5:
            raise ValueError("Command out of sync with captions")
    for revision, reason in enumerate(("disabled", "applied", "disabled", "applied"), 1):
        if not any(int(r["revision"]) == revision and r["reason"] == reason and
                   (reason == "disabled" or int(r["blocks"]) > 0) for r in decisions):
            raise ValueError(f"Missing AI evidence for revision {revision}")


def holdout():
    """The annotations and Y pixels both come from the same frozen W11 export."""
    html = (ROOT/"docs/samples/quality-final.html").read_text(encoding="utf-8")
    metrics = json.loads(html.split('id="data">', 1)[1].split("</script>", 1)[0])
    path = ROOT/"docs/images/quality-final.png"
    # Guard against pairing a new selection or a different column layout with these labels.
    if sha256(path.read_bytes()).hexdigest() != "5d677e607486f33b731c061c6e43b163a37022cb0db5ed841affbdf382eb597a":
        raise ValueError("Recheck the W11 contact sheet and example order")
    with Image.open(path) as sheet:
        crops = []
        for index, frame in ((6, 2329), (3, 1644), (22, 4402)):
            sample = metrics["examples"][index]
            if sample["frame"] != frame or sample["text"]["reference"] != sample["truth"]:
                raise ValueError("The W11 examples changed")
            # tools/quality/gallery.py centers the original pixels inside a padded cell.
            images = []
            for column in (0, 1, 5, 6):
                x, y = 158 + 357*column, 54 + 37*index
                images.append(sheet.crop((x+8, y+5, x+349, y+32)))
            crops.append((sample, images))
    return metrics, crops


def playback(decisions, viewer, summary):
    """Map five seconds of QPC time to 15 s at 30 fps. Use actual Viewer timestamps."""
    decisions_us = [int(r["decision_us"]) for r in decisions]
    fresh = {}
    for row in viewer:
        fresh.setdefault(int(row["pixel_frame"]), int(row["present_us"]))
    times = sorted(fresh.values())
    stalls = summary["fresh_frames_per_stall"]
    if (summary["mode"] != "overload" or len(decisions) != summary["frames"]
            or len(times) != summary["displayed"] or summary["delayed_completions"] != len(stalls)
            or len(stalls) < 3 or min(stalls) < 2 or decisions_us != sorted(decisions_us)
            or not any(r["reason"] == "expired" for r in decisions)):
        raise ValueError("Missing timeout or playback evidence")
    delay = next((int(r["decision_us"]) for r in decisions if r["phase"] == "delay"), None)
    if not times or delay is None:
        raise ValueError("No displayed frames or delay injection")
    begin = max(times[0]+US, delay-500_000)
    if begin >= delay or min(decisions_us[-1], times[-1]) < begin + 5*US:
        raise ValueError("Missing a full playback or trailing fps window")
    counts = []
    total = 0
    for row in decisions:
        if row["reason"] != "applied":
            if int(row["blocks"]) or int(row["source"]):
                raise ValueError("Nonempty fallback map")
            total += 1
        counts.append(total)
    for frame in range(15*FPS):
        t = begin + frame*US//(3*FPS)
        index = bisect_right(decisions_us, t) - 1
        fps = bisect_right(times, t) - bisect_right(times, t-US)
        yield index, decisions[index], counts[index], fps


def decode(path):
    cap = cv2.VideoCapture(str(path), cv2.CAP_FFMPEG)
    try:
        while True:
            ok, frame = cap.read()
            if not ok:
                return
            yield cv2.cvtColor(frame, cv2.COLOR_BGR2RGB)
    finally:
        cap.release()


def panels(folder, start):
    live = folder/"live"
    verify_actions(rows(live/"host-input.csv"), rows(live/"host-commands.csv"), rows(live/"ai.csv"), start)
    rx, video = rows(live/"viewer-input.csv"), rows(live/"viewer.csv")
    shots = decode(folder/"panels.mp4")
    previous = None
    click = response(rx, video, "down")
    wheel = response(rx, video, "wheel")
    for frame in range(47*FPS):
        cue = art.cue_at(frame/FPS, click, wheel)
        if cue != previous:
            template = np.array(art.panels(cue))
            previous = cue
        picture = next(shots, None)
        if picture is None or picture.shape != (632, 1792, 3):
            raise ValueError("Unexpected shape of RTC recording")
        template[198:830, 64:1856] = picture
        yield template


def overload(folder):
    source = folder/"overload"
    summary = read(folder/"overload.json")
    decisions = rows(source/"ai.csv")
    timeline = playback(decisions, rows(source/"viewer.csv"), summary)
    bitstream = decode(source/"ai.h264")
    current = -1
    for index, row, count, fps in timeline:
        while current < index:
            rgb = next(bitstream, None)
            if rgb is None or rgb.shape != (1080, 1920, 3):
                raise ValueError("Expected a 1080p H.264 picture")
            current += 1
            picture = cv2.resize(rgb, (1120, 630), interpolation=cv2.INTER_AREA)
        slate = np.array(art.overload(row, count, fps, summary))
        slate[198:828, 64:1184] = picture
        yield slate
    if current + 1 + sum(1 for _ in bitstream) != len(decisions):
        raise ValueError("Encoder log and H.264 frame counts differ")


def verified_report(root):
    """Reject stale or swapped summaries before capture and again on offline rerenders."""
    measured, _ = stability.measure(root)
    if measured["passed"] is not True or measured != read(root/"soak.json"):
        raise ValueError("Expected a passing 30-minute report matching the raw logs")
    return measured


def frames(folder, soak):
    recording = read(folder/"recording.json")
    metrics, crops = holdout()
    digest = sha256((soak/"manifest.json").read_bytes()).hexdigest()
    if recording["soak"] != soak.name or digest != recording["manifest_sha256"].lower():
        raise ValueError("Expected the same completed soak used to record these windows")
    report = verified_report(soak)
    yield from panels(folder, recording["start_us"])
    for example, images in crops:
        slate = np.array(art.comparison(example, images))
        for _ in range(6*FPS):
            yield slate
    yield from overload(folder)
    slate = np.array(art.results(metrics, report))
    for _ in range(10*FPS):
        yield slate


def render(folder, soak):
    cv2.setNumThreads(1)
    version = read(ROOT/"deps.lock.json")["ffmpeg"]["version"]
    tools = ROOT/f"out/tools/ffmpeg-{version}-essentials_build/bin"
    movie = folder/"fluxstream-demo.mp4"
    temp = folder/"rendering.mp4"
    command = [tools/"ffmpeg.exe", "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgb24",
               "-s", "1920x1080", "-framerate", str(FPS), "-i", "pipe:0", "-an", "-c:v", "libx264",
               "-threads", "5", "-preset", "veryfast", "-crf", "17", "-maxrate", "3M", "-bufsize", "6M",
               "-movflags", "+faststart", "-pix_fmt", "yuv420p", temp]
    with subprocess.Popen(command, stdin=subprocess.PIPE) as proc:
        with proc.stdin:
            for index, picture in enumerate(frames(folder, soak)):
                # Modify only the filled part of the timeline. The canvas may be reused.
                picture[1054:1060, 64:64+1792*(index+1)//(FPS*SECONDS)] = (85, 225, 205)
                proc.stdin.write(picture)
        if proc.wait():
            raise RuntimeError("FFmpeg failed to encode the silent demo")
    probe = subprocess.check_output([tools/"ffprobe.exe", "-v", "error", "-count_frames",
                                     "-show_streams", "-of", "json", temp])
    stream, = json.loads(probe)["streams"]
    if (stream["codec_name"] != "h264" or stream["pix_fmt"] != "yuv420p"
            or (stream["width"], stream["height"]) != (1920, 1080) or stream["r_frame_rate"] != f"{FPS}/1"
            or int(stream["nb_read_frames"]) != FPS*SECONDS or float(stream["duration"]) != SECONDS):
        raise ValueError("Unexpected MP4 format, duration, or frame count")
    temp.replace(movie)
    print(f"Verified {movie} ({movie.stat().st_size:,} bytes)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recording", type=Path)
    parser.add_argument("soak", type=Path)
    args = parser.parse_args()
    render(args.recording, args.soak)
