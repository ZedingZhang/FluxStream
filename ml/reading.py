"""Version 2 reading documents. The W09 renderer still owns all glyphs and ink boxes."""
from hashlib import sha256

from . import data
from .render import Document

PRESET = data.ROOT / "presets/reading-v2.json"
CATEGORIES = ("zh", "code", "cad", "mixed")
CLIPS = ("scroll", "stop", "turn", "reverse")
# Reuse column count and row pitch, not W09 text or drawing commands.
GEOMETRY = {
    "repair-tickets": "dispatch-sheet", "receiving-queue": "notes",
    "offset-editor": "debug-watch", "filter-trace": "diff",
    "slot-detail": "sections", "shaft-end": "housing-section",
    "weather-stations": "dashboard", "pump-monitors": "spectrum",
}


def documents(config, split):
    """Expand groups before sampling. Page turns get four more independent pages."""
    for i, doc in enumerate(data.documents(config, split)):
        group = i // len(CATEGORIES)
        motion = "still" if doc["kind"] == "still" else CLIPS[group - 75]
        stops, seeds = [], []
        if motion in ("stop", "reverse", "turn"):
            stops = list(range(15 if motion == "turn" else 45, 300, 75))
        if motion == "turn":
            seeds = [int(sha256(f"{doc['seed']}:page:{j}".encode()).hexdigest()[:8], 16)
                     for j in range(1, 5)]
        yield dict(**doc, motion=motion, stops=stops, page_seeds=seeds,
                   number=(100 if split == "dev" else 200) + group)


def sample_times(doc):
    if doc["motion"] == "still":
        return [0]
    if doc["motion"] == "scroll":
        # W11 rotates once per 15-frame window, through all four categories.
        start = CATEGORIES.index(doc["category"]) * 20
        return [15*i + (7*(start+i)+5) % 15 for i in range(20)]
    return [t+delta for t in doc["stops"] for delta in (-14, -1, 0, 7, 14)]


def position(doc, t):
    """Zero-based (page, viewport). A stop is the first frame of a stationary run."""
    if type(t) is not int or not 0 <= t < 300:
        raise ValueError("Expected frame 0..299")
    motion = doc["motion"]
    if motion == "still":
        return 0, 0
    if motion == "scroll":
        return 0, t
    if motion == "turn":
        return sum(t >= stop for stop in doc["stops"]), 0
    # Every 75 frames: move, then hold from frame 45 through 74 inclusive.
    cycle, tick = divmod(t, 75)
    tick = min(tick, 45)
    if motion == "stop":
        return 0, cycle*46 + tick
    if motion == "reverse":
        return 0, cycle*9 + (tick if tick <= 26 else 52-tick)
    raise ValueError("Unknown motion")


class Page(Document):
    def __init__(self, spec, page):
        seed = spec["page_seeds"][page-1] if page else spec["seed"]
        super().__init__(dict(spec, template=GEOMETRY[spec["template"]], seed=seed))
        self.template = spec["template"]
        # Each page has a separate range of numbers, including the turn inserts.
        self.number = spec["number"] + (page+1 if page else 0)

    def _zh(self, x, y, width):
        ticket = self.number*1000 + self.rng.randrange(1000)
        if self.template == "repair-tickets":
            self.pen.rounded_rectangle((x+6, y-11, x+28, y+11), 4, outline=187, width=2)
            self.pen.line((x+11, y, x+16, y+5, x+24, y-6), 219, 2)
            area = self.rng.choice(("北区", "南区", "一号楼", "实验室"))
            text = f"维修单{ticket}已分配至{area}值班组"
        else:
            self.pen.ellipse((x+8, y-6, x+20, y+6), fill=self.rng.choice((92, 207)))
            dock = self.rng.randint(1, 9)
            text = f"到货单{ticket}请在{dock}号库门核对数量"
        self._label(x+42, y, text)

    def _code(self, x, y, width):
        n = self.rng.randrange(10000)
        if self.template == "offset-editor":
            for i in range(1 + self.row % 3):
                u = x+12+18*i
                self.pen.line((u, y-self.pitch//2, u, y+self.pitch//2), 79)
            field = self.rng.choice(("shift", "focus", "tilt"))
            text = f"lens[{self.number}].{field} = -{n/100:.2f};"
            x += 34 + 18*(self.row % 3)
        else:
            if self.row % 6 == 0:
                self.pen.rectangle((x, y-12, x+width-15, y+12), self.bg+22)
            self.pen.ellipse((x+4, y-5, x+14, y+5), outline=195)
            text = f"delay[{self.number}] += {n/1000:.3f};"
            x += 32
        self._label(x, y, text)

    def _cad(self, x, y, width):
        p = self.pen
        r = self.rng.randint(20, 32)
        d = self.number + self.rng.randrange(991)/1000
        if self.template == "slot-detail":
            p.rectangle((x+6, y-38, x+125, y+38), outline=198)
            p.rounded_rectangle((x+17, y-r, x+114, y+r), r, outline=214, width=2)
            p.line((x, y, x+131, y), 120)
            text = (f"Width {d:.2f} mm", f"X -{d:.3f}", f"Pitch {d:.2f}")
        else:
            for radius in (r, r+10):
                p.ellipse((x+64-radius, y-radius, x+64+radius, y+radius), outline=209)
            p.rectangle((x+56, y-r-5, x+72, y-r+4), fill=self.bg, outline=185)
            p.line((x+64, y-49, x+64, y+49), 127)
            text = (f"Length {d:.2f} mm", f"Y -{d:.3f}", f"Radius {d:.2f}")
        for i, value in enumerate(text):
            cy = y + 31*(i-1)
            p.line((x+112, y, x+140, cy, x+154, cy), 172)
            self._label(x+166, cy, value)

    def _mixed(self, x, y, width):
        n = self.rng.randrange(1000)
        if self.template == "weather-stations":
            self._label(x+10, y-14, f"站点{self.number} 风速 {n/10:.1f} m/s")
            for j in range(32):
                u = x+12+10*j
                self.pen.line((u, y+34, u, y+34-self.rng.randrange(5, 30)), 179, 5)
        else:
            self._label(x+18, y, f"泵组{self.number} 压力 {n/10:.1f} kPa")
            for j in range(10):
                u = x+width-184+16*j
                self.pen.rectangle((u, y-14, u+12, y+14), fill=190 if n > 100*j else 76)


class Sequence:
    """Render any frame without advancing a shared random number stream across pages."""
    def __init__(self, doc):
        self.doc = doc
        self.pages = {}

    def frame(self, t):
        page, viewport = position(self.doc, t)
        if page not in self.pages:
            self.pages[page] = Page(self.doc, page)
        return self.pages[page].frame(viewport)
