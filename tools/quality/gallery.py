"""Native-size evidence for the first matched 2 Mbps repetition."""
import json

from PIL import Image, ImageDraw

from media import frame_path, write_json
from scenes import font

CATEGORIES = {"zh": "中文", "code": "英文代码", "cad": "CAD 尺寸", "mixed": "混合背景"}


def name(method):
    if method.startswith(("roi-", "sobel-")) and method.count("-") == 2:
        mode, cap, delta = method.split("-")
        return f"{'文字模型' if mode == 'roi' else 'Sobel'} {cap} · −{delta}"
    return ({"reference": "原图", "plain": "普通", "aq": "空间 AQ", "sharpen": "普通锐化"}.get(method)
            or method.replace("oracle", "真实框 ").replace("sobel", "Sobel ").replace("-", "−"))


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def examples(truth, ocr, baseline, oracle):
    """Six distinct frames per category. Include both directions of OCR changes."""
    rows = []
    for sample in truth:
        frame = sample["frame"]
        for i, (l, t, r, b, text) in enumerate(sample["lines"]):
            predictions = {k: data[frame, i] for k, data in ocr.items()}
            if any(row["truth"] != text for row in predictions.values()):
                raise ValueError("OCR and renderer disagree on the reference")
            rows.append(dict(category=sample["category"], motion=sample["motion"], frame=frame,
                             line=i, rect=[l, t, r, b], truth=text, ocr=predictions))

    selected = []
    for category in CATEGORIES:
        used, texts = set(), set()
        for motion, directions in (("still", (1, -1)), ("scroll", (1, -1, 1, -1))):
            for direction in directions:
                def rank(row):
                    a, b = row["ocr"][baseline], row["ocr"][oracle]
                    diff = direction * (a["errors"] - b["errors"])
                    symbols = direction * (a["critical_errors"] - b["critical_errors"])
                    return (diff > 0, row["truth"] not in texts, symbols > 0,
                            row["ocr"]["reference"]["errors"] == 0, diff, symbols)

                best = max((row for row in rows if row["category"] == category
                            and row["motion"] == motion and row["frame"] not in used), key=rank)
                used.add(best["frame"])
                texts.add(best["truth"])
                selected.append(best)
    return selected


def contact_sheet(path, folders, rows):
    """Paste actual Y bytes without resizing, tone adjustment or text overlays."""
    cell = max(190, max(r["rect"][2] - r["rect"][0] for r in rows) + 16)
    stride = max(36, max(r["rect"][3] - r["rect"][1] for r in rows) + 10)
    label, title = 158, 54
    image = Image.new("RGB", (label + cell * len(folders), title + stride * len(rows)), "#eff3f5")
    d = ImageDraw.Draw(image)
    d.rectangle((0, 0, image.width, title - 1), fill="#12283d")
    for i, text in enumerate(["2 Mbps  /  帧号", *map(name, folders)]):
        x = label // 2 if i == 0 else label + (i - .5) * cell
        d.text((x, title // 2), text, fill="#f6fcfd", font=font("msyh.ttc", 15), anchor="mm")
    for index, row in enumerate(rows):
        y = title + index * stride
        if index % 2 == 0:
            d.rectangle((0, y, image.width, y + stride - 1), fill="#ffffff")
        if index % 6 == 0:
            d.line((0, y, image.width, y), fill="#65a99e", width=2)
        mid = y + stride // 2
        motion = "静" if row["motion"] == "still" else "滚"
        d.text((10, mid), f"{index+1:02}  {CATEGORIES[row['category']]} · {motion}",
               fill="#203746", font=font("msyh.ttc", 12), anchor="lm")
        d.text((label - 5, mid), str(row["frame"]), fill="#316861", font=font("consola.ttf", 13), anchor="rm")
        for i, folder in enumerate(folders.values()):
            with Image.open(frame_path(folder, row["frame"])) as frame:
                crop = frame.crop(row["rect"])
            image.paste(crop, (label + i * cell + (cell - crop.width) // 2, mid - crop.height // 2))
    image.save(path)


def generate(run, primary, summary, trials, receiver):
    baseline, oracle = primary["baseline"], primary["oracle"]
    sobel = min((s for s in summary if s["mode"] == "sobel"),
                key=lambda s: (float(s["cer"]), -float(s["ssim"])))["method"]
    folders = {"reference": run / "reference"}
    for method in ("plain", "aq", sobel, oracle):
        trial = next(t for t in trials if int(t["target"]) == primary["target"]
                     and t["method"] == method and int(t["repeat"]) == 1)
        folders[method] = run / "streams" / trial["scores_from"]
    if receiver:
        folders["sharpen"] = run / "sharpen-2000k"
    ocr = {m: {(r["frame"], r["line"]): r for r in read_json(f / "ocr.json")} for m, f in folders.items()}
    selected = examples(read_json(run / "reference/truth.json"), ocr, baseline, oracle)
    write_json(run / "crops.json", selected)
    contact_sheet(run / "crops.png", {m: f for m, f in folders.items() if m != "sharpen"}, selected)
    if receiver:
        contact_sheet(run / "receiver-crops.png", {m: folders[m] for m in ("reference", baseline, "sharpen")}, selected)
    return selected
