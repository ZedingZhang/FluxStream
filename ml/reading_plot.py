"""Paired time plots for the W16 markdown reports. Scales are shared within columns."""
from functools import lru_cache
from math import ceil, floor

from PIL import Image, ImageDraw, ImageFont

from . import data

INK, MUTED, GRID = "#142f41", "#456071", "#dbe4e8"
BLUE, RED = "#0868ad", "#c3441d"
S = 2
WIDTH, HEIGHT = 1584, 1112


@lru_cache
def font(size, bold=False):
    return ImageFont.truetype(str(data.FONTS/("msyhbd.ttc" if bold else "msyh.ttc")), size*S)


def draw_chart(path, panels, headers, title, subtitle, legend):
    image = Image.new("RGB", (WIDTH*S, HEIGHT*S), "#ffffff")
    draw = ImageDraw.Draw(image)
    cols = len(headers)
    width = (WIDTH-80)//cols

    def line(points, color, weight=1):
        draw.line([(round(x*S), round(y*S)) for x, y in points], fill=color, width=round(weight*S), joint="curve")

    def label(x, y, text, size=18, color=INK, anchor="lm", bold=False):
        draw.text((x*S, y*S), text, fill=color, font=font(size, bold), anchor=anchor)

    label(44, 50, title, 36, bold=True)
    label(44, 101, subtitle, 20, MUTED)
    for k, (color, name) in enumerate(zip((BLUE, RED), legend, strict=True)):
        x = WIDTH-428+k*198
        line([(x, 54), (x+39, 54)], color, 4)
        label(x+54, 52, name, 21, color, bold=True)
    line([(42, 135), (WIDTH-42, 135)], GRID)
    for col, (heading, target, tolerance) in enumerate(headers):
        left, right = 104+col*width, 40+(col+1)*width-28
        label(left, 174, heading, 24, bold=True)
        rows = panels[col]
        rates = [v/1e6 for a, b, _ in rows for v in (*a, *b)]
        # Choose a common scale for a whole column. Always show the budget band.
        step = .5 if target <= 2 and max(rates) < 4 else 1
        lo = max(0, floor((min(min(rates), target*(1-tolerance))-.1)/step)*step)
        hi = ceil((max(max(rates), target*(1+tolerance))+.1)/step)*step
        for index, (a, b, captions) in enumerate(rows):
            top = 244+index*279
            bottom = top+191

            def y(value):
                return bottom-(value-lo)/(hi-lo)*(bottom-top)

            label(left, top-32, f"R{index+1}", 18, MUTED, bold=True)
            for i, (caption, warning) in enumerate(captions):
                x = left+58+184*i
                if i:
                    label(x-30, top-33, "/", 17, MUTED)
                if warning:
                    end = x*S + draw.textlength(caption, font=font(17))
                    draw.rounded_rectangle(((x-8)*S, (top-49)*S, end+8*S, (top-15)*S), radius=6*S, fill="#ffedac")
                label(x, top-33, caption, 17, "#754300" if warning else INK)
            draw.rectangle((left*S, y(target*(1+tolerance))*S, right*S, y(target*(1-tolerance))*S), fill="#e2f3ed")
            ticks = round((hi-lo)/step)
            for i in range(ticks+1):
                value = lo+i*step
                if ticks > 6 and i % 2 and i != ticks:
                    continue
                line([(left, y(value)), (right, y(value))], GRID)
                label(left-12, y(value), f"{value:g}", 15, MUTED, "rm")
            for u in range(left, right, 12):
                line([(u, y(target)), (min(u+7, right), y(target))], "#477361", 1.5)
            compact = len(a) == 7
            for i in range(len(a)):
                x = left+(right-left)*(i+.5)/len(a)
                if compact:
                    label(x, bottom+21, str(i+1), 16, MUTED, "mm")
                elif i % 30 == 0:
                    x = left+(right-left)*i/len(a)
                    line([(x, top), (x, bottom)], GRID)
                    label(x+(right-left)/8, bottom+21, ("中文", "代码", "CAD", "混排")[i//30], 16, MUTED, "mm")
            for values, color in ((a, BLUE), (b, RED)):
                pts = [(left+(right-left)*(i+.5)/len(a), y(v/1e6)) for i, v in enumerate(values)]
                line(pts, color, 3 if compact else 1.7)
                if compact:
                    for x, v in pts:
                        box = ((x-5)*S, (v-5)*S, (x+5)*S, (v+5)*S)
                        if color == BLUE:
                            draw.ellipse(box, fill=color)
                        else:
                            draw.rectangle(box, fill="white", outline=color, width=2*S)
    line([(42, 1039), (WIDTH-42, 1039)], GRID)
    label(44, 1075, "浅绿色为目标容差区间。黄色标出均值达标但逐秒波动的区间。" if cols == 3 else
          "每类 30 秒，依次为 20 秒静态布局和 10 秒连续滚动。图中按帧序每 30 帧合计，配对按各轮 120 秒总字节判定。",
          19, MUTED)
    image.resize((WIDTH, HEIGHT), Image.Resampling.LANCZOS).save(path)


def step_chart(path, rows):
    panels = []
    headers = []
    index = {(r["budget_bps"], r["repeat"], r["vbv_frames"]): r for r in rows}
    for i, budget in enumerate((8, 2, 4)):
        headers.append((("切换前", "降档后", "升档后")[i]+f"  ·  {budget} Mbps", budget, .1))
        column = []
        for repeat in (1, 2, 3):
            a, b = (index[budget*1_000_000, repeat, vbv] for vbv in (2, 1))
            captions = []
            for r in (a, b):
                item = f"{r['actual_bps']/1e6:.3f} Mbps" if not i else (
                    f"第 {r['stable_s']} 秒" if r["stable_s"] else "未稳定")
                if r["status"] == "insufficient":
                    item = "样本不足"
                if r["status"] == "allocation_limited":
                    item = "分配受限"
                captions.append((f"{r['vbv_frames']} 帧  {item}", r["oscillating"]))
            column.append((a["rates"], b["rates"], captions))
        panels.append(column)
    draw_chart(path, panels, headers, "切换上限后的逐秒输出",
               "WGC 1080p60  ·  AI 开启  ·  纵轴 Mbps，横轴为段内秒序。标注首次连续两秒落在 ±10% 内的结束时刻。",
               ("VBV 两帧", "VBV 一帧"))


def document_chart(path, result):
    panels = []
    for name in ("fixed", "matched"):
        index = {(r["repeat"], r["mode"]): r for r in result[name]["trials"]}
        column = []
        for pair in result[name]["pairs"]:
            i = pair["repeat"]
            a, b = index[i, "off"], index[i, "apply"]
            caption = (f"关  {a['actual_bps']/1e6:.3f}    /    开  {b['actual_bps']/1e6:.3f}"
                       f"    ·    差 {pair['gap']:.2%}    ·    " + ("码率达标" if pair["comparable"] else "码率未达标"))
            column.append((a["rates"], b["rates"], [(caption, False)]))
        panels.append(column)
    draw_chart(path, panels, [("固定 2 Mbps 上限", 2, .03), ("按字节校准后锁定上限", 2, .03)],
               "同一批文档的逐秒输出",
               "WebRTC 回放 1080p30  ·  纵轴 Mbps，横轴为 120 秒内容。浅绿色为 2 Mbps ±3%。图中仅判定码率，采样覆盖率另计。",
               ("AI 关闭", "AI 开启"))
