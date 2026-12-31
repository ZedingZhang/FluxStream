"""Synthetic desktop documents with the antialiased glyph masks used to draw Y."""
from functools import lru_cache
import math
import os
from pathlib import Path
import random

import cv2
import numpy as np
from PIL import Image, ImageDraw, ImageFont

W, H, TOP = 1920, 1080, 16
FONTS = Path(os.environ.get("WINDIR", "C:/Windows")) / "Fonts"

# Category, columns, minimum row pitch. Each document has its own geometry.
LAYOUTS = {
    "notes": ("zh", 2, 32), "ledger": ("zh", 3, 29),
    "checklist": ("zh", 3, 33), "dispatch-sheet": ("zh", 2, 54),
    "editor": ("code", 2, 28), "terminal": ("code", 3, 30),
    "diff": ("code", 2, 31), "debug-watch": ("code", 2, 44),
    "bearings": ("cad", 4, 121), "sections": ("cad", 3, 108),
    "flanges": ("cad", 3, 136), "housing-section": ("cad", 2, 125),
    "dashboard": ("mixed", 3, 94), "meters": ("mixed", 4, 106),
    "spectrum": ("mixed", 2, 71), "warehouse-map": ("mixed", 4, 88),
}


@lru_cache(maxsize=128)
def _font(name, size):
    return ImageFont.truetype(str(FONTS / name), size)


@lru_cache(maxsize=4)
def _field(pattern):
    """Synthetic scan with contour lines. The camera pans over a larger field."""
    y, x = np.ogrid[:816, :800]
    a = np.hypot(x-147, y-310)
    b = np.hypot(x-633, y-740)
    v = np.sin(a*(.05+.013*pattern)) + np.cos(b*.061) + .58*np.sin(.215*(a-b))
    image = (122 + 37*v).astype(np.uint8)
    image[image % 23 < 2] = 226
    return image


class Document:
    """Render rows lazily in document order so random frame access is reproducible."""

    def __init__(self, spec):
        self.template = spec["template"]
        category, self.cols, pitch = LAYOUTS[self.template]
        if category != spec["category"]:
            raise ValueError("Template does not belong to the requested category")
        self.font = spec["font"]
        rng = self.rng = random.Random(int(spec["seed"]))
        self.pitch = pitch + rng.randrange(10)
        self.size = rng.randint(15, 20)
        self.width = rng.randrange(1336, 1569, 8)
        self.left = rng.choice((0, W-self.width))
        self.invert = rng.choice((True, False))
        self.bg = rng.randint(21, 42)
        self.start, self.speed = rng.randrange(self.pitch), rng.randint(5, 12)
        self.phase = rng.random()*math.tau
        self.scan = _field(rng.randrange(4))
        self.row = 0
        self.labels = []
        # Allocate for the furthest scroll position. Render only the rows requested.
        height = H + self.start + 300*self.speed + 48
        self.page = Image.new("L", (self.width, height), self.bg)
        self.alpha = Image.new("L", self.page.size)
        self.pen = ImageDraw.Draw(self.page)
        self.category = category

    def _label(self, x, cy, text):
        """Use the actual ink bounds, not the line height or the advance width."""
        size = self.size + self.rng.randint(-2, 2)
        raster = _font(self.font, size).getmask(text, mode="L")
        mask = Image.frombytes("L", raster.size, bytes(raster))
        mask = mask.crop(mask.getbbox())
        y = cy - mask.height//2
        rect = x, y, x + mask.width, y + mask.height
        self.alpha.paste(mask, rect)
        self.page.paste(self.rng.randint(185, 235), rect, mask)
        self.labels.append((*rect, text))

    def _zh(self, x, y, width):
        rng, pen = self.rng, self.pen
        if self.template == "notes":
            obj = rng.choice(("前端轴套", "联动装置", "隔离挡板", "进气接口", "固定支座", "精密导轨"))
            task = rng.choice(("擦净表面", "调整间距", "校准水平", "核实材质", "对准中心"))
            text = f"安装{obj}前先{task}并记录第{rng.randint(1, 99)}组数据"
            if self.row % 5 == 0:
                pen.rectangle((x, y-11, x+4, y+11), 170)
            x += 18 if self.row % 5 else 44
        elif self.template == "ledger":
            pen.line((x, y+self.pitch//2-2, x+width-12, y+self.pitch//2-2), 88)
            pen.line((x, y-11, x, y+11), 119)
            item = rng.choice(("仓库", "车间", "工位", "机台", "班组"))
            text = f"{item}{rng.randint(10, 99)}本月入库{rng.randint(100, 9999)}件"
            x += 24
        elif self.template == "checklist":
            pen.rectangle((x+5, y-7, x+19, y+7), outline=178)
            if rng.randrange(2):
                pen.line((x+8, y, x+11, y+4, x+17, y-4), 215, 2)
            part = rng.choice(("电源", "开关", "阀门", "线路", "手柄", "接口", "外壳"))
            test = rng.choice(("状态正常", "位置正确", "标识清晰", "连接可靠", "表面干净"))
            text = f"检查第{rng.randint(10, 99)}号{part}{test}"
            x += 42
        else:  # Dispatch tickets with printed tracking bars.
            batch = rng.randint(1000, 9999)
            for i in range(24):
                pen.line((x+3*i, y-13, x+3*i, y+13), 185, rng.randint(1, 2))
            text = f"运输单{batch}号已送往第{rng.randint(1, 9)}装卸区"
            x += 102
        self._label(x, y, text)

    def _code(self, x, y, width):
        rng, pen = self.rng, self.pen
        i, n = rng.randint(0, 31), rng.randint(1, 998)
        if self.template == "editor":
            name = rng.choice(("length", "count", "current", "slope", "width"))
            text = rng.choice((f"float {name} = {n}.25f;", f"{name}[{i}] += 0.{n:03};",
                               f"return min({name}, {n});"))
            indent = 22*rng.randrange(4)
            pen.line((x+9, y-self.pitch//2, x+9, y+self.pitch//2), 78)
            x += 28 + indent
        elif self.template == "terminal":
            text = f"job_{n:03} {rng.choice(('ready','done','queued'))} {i} ms"
            pen.line((x+5, y-5, x+10, y, x+5, y+5), 195, 2)
            x += 24
        elif self.template == "diff":
            added = x >= width
            pen.rectangle((x+2, y-11, x+width-19, y+11), self.bg + (24 if added else 9))
            base, tip = (11, 21) if added else (21, 11)
            pen.polygon(((x+base, y-6), (x+base, y+6), (x+tip, y)), 197)
            name = rng.choice(("gain", "offset", "speed", "level", "angle"))
            text = f"{name}[{i}]={'' if added else '-'}{n}.50;"
            x += 40
        else:  # Debug watch tree
            indent = 14*(self.row % 4)
            pen.polygon(((x+indent, y-6), (x+indent, y+6), (x+indent+7, y)), 195)
            text = f"axes[{i}].rotation = -{n}.125"
            x += 25 + indent
        self._label(x, y, text)

    def _cad(self, x, y, width):
        rng, pen = self.rng, self.pen
        cx, r = x+63, rng.randint(33, 43)
        pen.line((x+5, y, cx+55, y), 99)
        pen.line((cx, y-46, cx, y+46), 99)
        d = rng.randint(100, 9999)/100
        err = rng.randint(1, 49)
        if self.template in ("bearings", "flanges"):
            flange = self.template == "flanges"
            for radius in (r, r-7, 14):
                pen.ellipse((cx-radius, y-radius, cx+radius, y+radius), outline=195)
            for a in range(0, 360, 60 if flange else 36):
                px = cx + round((r-14)*math.cos(math.radians(a)))
                py = y + round((r-14)*math.sin(math.radians(a)))
                pen.ellipse((px-4, py-4, px+4, py+4), outline=222, fill=151 if flange else None)
            if flange:
                text = (f"R{d:.2f}", f"{2*d:.2f}±0.0{err%9+1}", f"-0.{err:03} mm")
            else:
                text = (f"D {d:.2f}", f"+0.{err:03}", f"{d/2:.3f} H7")
        elif self.template == "sections":
            pen.rectangle((x+12, y-32, x+111, y+32), outline=205)
            for i in range(18, 85, 6):
                pen.line((x+i, y+31, x+i+24, y-31), 159)
            pen.rectangle((x+12, y-12, x+111, y+12), fill=self.bg, outline=203)
            text = (f"L = {d:.2f}", f"-{err/100:.2f}", f"{d:.1f} ±0.5")
        else:  # Housing cross-section
            for i in (0, 14, 24):
                pen.rounded_rectangle((x+8+i, y-48+i, x+119-i, y+48-i), 11, outline=188)
            text = (f"Depth {d:.3f}", f"Tap M{err} x 1.5", f"Bore {d+4:.2f}")
        for i, value in enumerate(text):
            cy = y + 32*(i-1)
            pen.line((cx+r, y, x+124, cy, x+139, cy), 154)
            self._label(x+151, cy, value)

    def _mixed(self, x, y, width):
        rng, pen = self.rng, self.pen
        n = rng.randrange(1000)
        if self.template == "dashboard":
            pen.rounded_rectangle((x, y-42, x+width-14, y+42), 7, fill=self.bg+13)
            pen.rectangle((x+18, y+19, x+width-36, y+25), 96)
            pen.rectangle((x+18, y+19, x+18+n*(width-54)//1000, y+25), 211)
            name = rng.choice(("Capacity", "Load", "Uptime", "Memory"))
            self._label(x+18, y-14, f"{name} {n/10:.1f}%")
        elif self.template == "meters":
            rect = x+20, y-34, x+98, y+44
            pen.arc(rect, 180, 360, fill=93, width=6)
            pen.arc(rect, 180, 180+n*.18, fill=223, width=6)
            pen.line((x+59, y+5, x+59-round(30*math.cos(n*.00314)), y+5-round(30*math.sin(n*.00314))), 188, 2)
            self._label(x+117, y, f"{n/100:.2f} mV")
        elif self.template == "spectrum":
            self._label(x+17, y, f"Band {n:03} {n/10:.1f} Hz")
            for j in range(56):
                a = x+width-304 + 5*j
                pen.line((a, y+21, a, y+21-rng.randint(3, 43)), 164, 3)
        else:  # Locations and occupied shelves
            self._label(x+6, y, f"Bay {n:03}")
            for i in range(8):
                for j in range(3):
                    a, b = x+width-162+17*i, y-25+17*j
                    pen.rectangle((a, b, a+13, b+13), fill=rng.choice((70, 181)))

    def _rows(self, bottom):
        width = (self.width - 24)//self.cols
        paint = {"zh": self._zh, "code": self._code, "cad": self._cad, "mixed": self._mixed}[self.category]
        while self.row*self.pitch < bottom:
            y0 = self.row*self.pitch
            y = y0 + self.pitch//2
            if self.category == "cad":
                for i in range(0, self.pitch, 12):
                    self.pen.line((0, y0+i, self.width, y0+i), 59)
                for i in range(0, self.width, 12):
                    self.pen.line((i, y0, i, y0+self.pitch-1), 59)
            elif self.row % 2:
                self.pen.rectangle((0, y0, self.width-1, y0+self.pitch-1), self.bg+5)
            for c in range(self.cols):
                x = 12 + c*width
                if c:
                    self.pen.line((x-6, y0, x-6, y0+self.pitch-1), 91)
                paint(x, y, width)
            self.row += 1

    def _motion(self, dest, t):
        """A moving scan, reference checker, and scope traces as hard negatives."""
        w = dest.shape[1]
        phase = self.phase + t*.061
        left = 102 + round(94*math.sin(phase))
        top = 78 + round(74*math.cos(phase))
        dest[:656] = self.scan[top:top+656, left:left+w]
        dest[:656:48, :] = 67
        dest[:656, ::48] = 67
        for i in range(6):
            for j in range(8):
                x, y = 20+12*j, 20+12*i
                dest[y:y+12, x:x+12] = 222 if (i+j)%2 else 27
        dest[660::24] = 74
        dest[660:, ::24] = 74
        x = np.arange(w)
        for i in range(3):
            trace = 728+124*i + 29*np.sin(.04*x + (i+1)*phase) + 11*np.cos(.28*x + 6*phase)
            cv2.polylines(dest, [np.column_stack((x, trace)).astype(np.int32)], False, 218-i*23, 2, cv2.LINE_AA)

    def frame(self, t):
        """Return limited-range Y, full-range glyph alpha and clipped half-open boxes."""
        if not isinstance(t, (int, np.integer)) or not 0 <= t < 300:
            raise ValueError("Expected frame 0..299")
        t = int(t)
        offset = self.start + t*self.speed + round(24*(1+math.sin(t*.12+self.phase)))
        bottom = offset+H-TOP
        self._rows(bottom)
        y = np.full((H, W), self.bg, np.uint8)
        glyphs = np.zeros_like(y)
        area = np.s_[TOP:, self.left:self.left+self.width]
        rect = 0, offset, self.width, bottom
        y[area] = np.asarray(self.page.crop(rect))
        glyphs[area] = np.asarray(self.alpha.crop(rect))
        self._motion(y[TOP:, :self.left] if self.left else y[TOP:, self.width:], t)
        if self.invert:
            np.subtract(251, y, out=y)
        lines = [(x0+self.left, max(y0-offset, 0)+TOP, x1+self.left, min(y1-offset+TOP, H), text)
                 for x0, y0, x1, y1, text in self.labels if y0 < bottom and y1 > offset]
        return y, glyphs, sorted(lines, key=lambda line: (line[1], line[0]))
