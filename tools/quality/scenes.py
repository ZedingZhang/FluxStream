"""Deterministic engineering documents and a synthetic sensor display for W08."""
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path

import cv2
import numpy as np
from PIL import Image, ImageDraw, ImageFont

from metrics import stamp

W, H, TOP = 1920, 1080, 88
LEFT, PAGE_W, PAGE_H = 32, 1200, 960
FIELD_X, FIELD_W = 1264, 624
FONTS = Path(os.environ.get("WINDIR", "C:/Windows")) / "Fonts"


def load_preset(path):
    preset = json.loads(path.read_text(encoding="utf-8"))
    dev, reserved = preset["development"], preset["holdout"]
    for key in ("template", "font", "document"):
        used = {s[key].casefold() for s in dev}
        if used.intersection(s[key].casefold() for s in reserved):
            raise ValueError("Development and holdout overlap: " + key)
    if (preset["width"], preset["height"], preset["fps"]) != (W, H, 30):
        raise ValueError("The encoder requires 1080p30")
    for group in (dev, reserved):
        if [s["category"] for s in group] != ["zh", "code", "cad", "mixed"]:
            raise ValueError("Missing or rearranged development or holdout documents")
    deltas = preset["qp_deltas"]
    if (not deltas or any(type(d) is not int or not -51 <= d < 0 for d in deltas)
            or len(set(deltas)) != len(deltas)):
        raise ValueError("QP deltas must be unique integers between -51 and -1")
    if sorted(preset["targets_bps"]) != [2_000_000, 4_000_000]:
        raise ValueError("The benchmark requires both the 2 and 4 Mbps budgets")
    sample_schedule(preset)
    return preset


def sample_schedule(preset):
    """Sample each GOP position once per document, including exactly one IDR."""
    stride, offsets = preset["sample_stride"], preset["sample_offsets"]
    period = stride * len(offsets)
    length = preset["fps"] * preset["document_seconds"]
    gop = 2 * preset["fps"]
    if (period <= 0 or length % period or any(not 0 <= p < stride for p in offsets)
            or preset["warmup_seconds"] * preset["fps"] % gop):
        raise ValueError("Invalid sample period, offsets or warm-up")
    positions = [i * stride + offset for i, offset in enumerate(offsets)]
    phases = [(base + p) % gop for base in range(0, length, period) for p in positions]
    if sorted(phases) != list(range(gop)):
        raise ValueError("Sampling must cover each GOP phase once per document")
    return period, positions


def typography(preset):
    result = {}
    for spec in preset["development"]:
        name = spec["font"]
        face = font(name, 16)
        result[name] = {"family": face.getname()[0], "sha256": hashlib.sha256((FONTS / name).read_bytes()).hexdigest()}
    return result


@lru_cache
def font(filename, size):
    return ImageFont.truetype(str(FONTS / filename), size)


def nv12(rgb):
    """BT.709 studio range. Average chroma over each aligned 2x2 footprint."""
    matrix = np.array([[.182586, .614231, .062007, 16],
                       [-.100644, -.338572, .439216, 128],
                       [.439216, -.398942, -.040274, 128]], np.float32)
    yuv = cv2.transform(np.asarray(rgb), matrix)
    h, w = yuv.shape[:2]
    uv = cv2.resize(yuv, (w // 2, h // 2), interpolation=cv2.INTER_AREA)
    return np.ascontiguousarray(yuv[:, :, 0]), np.ascontiguousarray(uv[:, :, 1:]).reshape(h // 2, w)


def header(spec):
    image = Image.new("RGB", (W, H), "#0e1725")
    d = ImageDraw.Draw(image)
    for i, h in enumerate((18, 30, 24, 14)):
        x = LEFT + 9 * i
        d.rectangle((x, 44 - h/2, x + 4, 44 + h/2), fill="#61e2c1")
    face = spec["font"]
    title = {"zh": "装配检查记录", "code": "filter.cpp", "cad": "Shaft tolerances",
             "mixed": "Telemetry log"}[spec["category"]]
    for x, text, size, ink in [(84, "FluxStream", 26, "#ecf6fe"), (355, title, 21, "#c4d4e6"),
                               (FIELD_X, "Sensor field", 21, "#c4d4e6"), (1700, "CH   01 / 04", 18, "#61e2c1")]:
        d.text((x, 44), text, font=font(face, size), anchor="lm", fill=ink)
    return nv12(image)


def draw_sheet(spec, seed):
    """One repeating sheet per document. Use the renderer's real text bounds."""
    category = spec["category"]
    period = 4 * PAGE_H
    sheet = Image.new("RGB", (PAGE_W, period), "#142539")
    pen = ImageDraw.Draw(sheet)
    rng = np.random.default_rng(seed)
    labels = []

    def label(x, y, index, ink):
        size = spec["sizes"][(index // 5) % len(spec["sizes"])]
        face = font(spec["font"], size)
        value = spec["lines"][index % len(spec["lines"])]
        rect = pen.textbbox((x, y), value, font=face, anchor="lm")
        if category == "cad":
            # A standard dimension mask leaves the grid visible outside the callout.
            pen.rectangle((rect[0]-5, rect[1]-4, rect[2]+5, rect[3]+4), "#142539")
        pen.text((x, y), value, font=face, anchor="lm", fill=ink)
        labels.append((*rect, value))

    if category == "cad":
        for y in range(0, period, 12):
            pen.line((0, y, PAGE_W, y), "#1b3548")
        for x in range(0, PAGE_W, 12):
            pen.line((x, 0, x, period), "#1b3548")
        for row in range(period // 120):
            for col in range(4):
                x, y = col * 300, row * 120
                pen.rectangle((x, y, x+299, y+119), outline="#395568")
                cy = y + 60
                radius = int(rng.integers(27, 43))
                for r in (radius, radius - 6, 14):
                    pen.ellipse((x+58-r, cy-r, x+58+r, cy+r), outline="#b7d3e2", width=1)
                pen.line((x+9, cy, x+109, cy), "#60879d")
                pen.line((x+58, cy-48, x+58, cy+48), "#60879d")
                for i, color in enumerate(("#ffc376", "#c6e6ed", "#82ccb6")):
                    yy = y + 24 + 35*i
                    pen.line((x+85, cy, x+112, yy, x+128, yy), "#80a2b8")
                    label(x+138, yy, 12*row + 3*col + i, color)
    else:
        for row in range(period // 32):
            for col in range(3):
                x, y = 400*col, 32*row
                index = row * 3 + col
                if category == "zh":
                    color = ("#edf3f7", "#ffffff")[row % 2]
                    pen.rectangle((x, y, x+399, y+31), fill=color, outline="#dbe4eb")
                    pen.rectangle((x+15, y+13, x+21, y+19), fill="#478f93")
                    ink = ("#24354b", "#364e62", "#47667c")[index % 3]
                elif category == "code":
                    pen.rectangle((x, y, x+399, y+31), fill="#1a364a" if row % 11 == 2 else "#101d2e")
                    pen.line((x+22, y, x+22, y+31), "#33465b")
                    ink = ("#b4dbef", "#ebc590", "#9cdac2", "#d1d8f1")[index % 4]
                else:
                    color = tuple(int(c) for c in rng.integers([20, 37, 52], [45, 74, 98]))
                    pen.rectangle((x, y, x+399, y+31), fill=color)
                    for j in range(18):
                        pen.line((x+285+5*j, y+26, x+285+5*j, y+int(rng.integers(5, 25))), "#6db9b8", 3)
                    ink = ("#d5e4f2", "#bdedcc", "#edd093")[index % 3]
                label(x+36, y+16, index, ink)
    y, uv = nv12(sheet)
    return np.vstack((y, y[:PAGE_H])), np.vstack((uv, uv[:PAGE_H//2])), labels


@lru_cache(maxsize=1)
def field_basis():
    """Oscillating intensity field with contours, readout curves and grid lines."""
    y, x = np.mgrid[0:PAGE_H, 0:FIELD_W].astype(np.float32)
    a = np.hypot(x-105, y-165)
    b = np.hypot(x-505, y-475)
    return a, b, np.sin((x + y) * .13).astype(np.float32)


@lru_cache(maxsize=90)
def sensor_frame(phase):
    a, b, stripe = field_basis()
    t = np.float32(phase * np.pi * 2 / 90)
    v = 0.46 * np.sin(a*.044 - 2*t) + 0.32 * np.cos(b*.061 + 3*t)
    v += 0.18 * np.sin((a-b)*.23 + 4*t) * stripe
    levels = np.clip((v+1)*125, 0, 255).astype(np.uint8)
    rgb = cv2.applyColorMap(levels, cv2.COLORMAP_VIRIDIS)[:, :, ::-1].copy()
    rgb[levels % 24 == 0] = [188, 232, 217]
    rgb[::48] //= 2
    rgb[:, ::48] //= 2
    rgb[638:] = [21, 38, 55]
    rgb[650::24] = [35, 57, 76]
    rgb[640:, ::24] = [35, 57, 76]
    x = np.arange(FIELD_W)
    for i, color in enumerate(((120, 222, 202), (254, 185, 113), (138, 189, 250))):
        y = 711 + 93*i + 24*np.sin(x*.04 + (i+1)*t) + 12*np.sin(x*.29 + 7*t)
        cv2.polylines(rgb, [np.column_stack((x, y)).astype(np.int32)], False, color, 2, cv2.LINE_AA)
    return nv12(rgb)


class Document:
    def __init__(self, spec, seed):
        self.base, self.chroma = header(spec)
        self.y, self.uv, self.labels = draw_sheet(spec, seed)
        self.period = len(self.y) - PAGE_H

    def render(self, step):
        # Scroll in multiples of two pixels, keeping the 4:2:0 grids aligned.
        offset = (step * 10 + 2 * round(24 * np.sin(step / 10))) % self.period
        y, uv = self.base.copy(), self.chroma.copy()
        field_y, field_uv = sensor_frame(step % 90)
        for dst, sheet, field, f in ((y, self.y, field_y, 1), (uv, self.uv, field_uv, 2)):
            panel = dst[TOP//f:(TOP+PAGE_H)//f]
            panel[:, LEFT:LEFT+PAGE_W] = sheet[offset//f:(offset+PAGE_H)//f]
            panel[:, FIELD_X:FIELD_X+FIELD_W] = field
        labels = []
        for x0, y0, x1, y1, text in self.labels:
            start = (y0 - offset + 32) % self.period - 32
            end = start + y1 - y0
            if start < PAGE_H and end > 0:
                labels.append((x0+LEFT, TOP+max(0, start), x1+LEFT, TOP+min(end, PAGE_H), text))
        return y, uv, sorted(labels, key=lambda row: (row[1], row[0]))


def sample_truth(labels, config, ordinal, *, top=TOP, bottom=TOP+PAGE_H):
    """Pick lines by position alone, before OCR or encoding. Exclude clipped edges."""
    px, py = config["crop_padding"]
    count = config["lines_per_sample"]
    complete = [(x0-px, y0-py, x1+px, y1+py, text) for x0, y0, x1, y1, text in labels
                if y0 >= top+py and y1+py <= bottom]
    if len(complete) < count:
        raise ValueError("Too few complete lines")
    phase = ((ordinal * 7) % 13 + .5) / 13
    return [complete[int((i+phase) * len(complete) / count)] for i in range(count)]


def playback(config):
    fps = config["fps"]
    docs = config["development"]
    warmup = config["warmup_seconds"] * fps
    length = config["document_seconds"] * fps
    still = config["still_seconds"] * fps
    frame = 0
    for epoch, spec in enumerate([docs[-1], *docs]):
        document = Document(spec, config["seed"])
        frozen = document.render(0)
        for i in range(length if epoch else warmup):
            frame += 1
            if i < still:
                y, uv, labels = frozen
            else:
                y, uv, labels = document.render(i - still + 1)
            stamp(y, frame, epoch)
            yield frame, epoch, i, spec["category"], y, uv, labels
