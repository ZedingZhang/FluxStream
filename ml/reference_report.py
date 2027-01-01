"""Development evidence. Keep blind crops and the transcription key separate."""
from PIL import Image, ImageDraw, ImageFont

from . import data


def review_sheet(run, truth, crops, predictions, errors, selected):
    # Prefer a lost sign or punctuation, then a pure space error. Include clean
    # lines as controls. This sheet is for inspection only and never for scoring.
    picks = []
    for category in ("cad", "zh", "code", "mixed"):
        cases = [e for e in errors if e["category"] == category]
        candidates = [e["index"] for e in cases if e["critical_errors"]]
        candidates += [e["index"] for e in cases if e["missing_space_lines"]]
        candidates += [e["index"] for e in cases]
        candidates += [i for i, item in enumerate(truth) if item["category"] == category]
        seen = set()
        for i in candidates:
            doc = truth[i]["document"]
            if doc not in seen:
                picks.append(i)
                seen.add(doc)
            if len(seen) == 3:
                break

    width = max(crops[i].shape[1] for i in picks) + 100
    height = max(crops[i].shape[0] for i in picks) + 44
    sheet = Image.new("RGB", (2*width+60, 6*height+154), "#f1f4f7")
    pen = ImageDraw.Draw(sheet)
    title = ImageFont.truetype(str(data.FONTS / "msyh.ttc"), 23)
    note = ImageFont.truetype(str(data.FONTS / "msyh.ttc"), 16)
    mono = ImageFont.truetype(str(data.FONTS / "consola.ttf"), 18)
    pen.text((24, 16), "FluxStream  /  开发集原图盲读", "#182e44", title)
    pen.text((25, 57), "按原始尺寸查看，逐行记录空格、正负号和标点，再打开答案表。", "#455d72", note)
    key = []
    for n, i in enumerate(picks):
        x = 22 + (n % 2)*(width+16)
        y = 106 + n//2*height
        pen.rounded_rectangle((x, y, x+width, y+height-12), radius=8, fill="white")
        pen.text((x+16, y+height//2-6), f"{n+1:02}", "#146561", mono, anchor="lm")
        tile = Image.fromarray(crops[i])
        sheet.paste(tile, (x+66, y+(height-12-tile.height)//2))
        key.append(dict(number=n+1, **truth[i], prediction=predictions[selected][i]))
    pen.text((24, sheet.height-39), "W15   /   亮度原图，未缩放   /   含易错行与对照行", "#455d72", note)
    sheet.save(run / "blind.png")
    data.write(run / "key.json", key)


def markdown(run, summary, rows):
    selected = summary["selected"]
    verdict = "达标" if summary["source_passed"] else "未达标，暂停画质判分"
    lines = ["# FluxStream 开发集原图 OCR", "",
             f"固定配置 `{selected}` 的原图基线{verdict}。尚未评估压缩画质或封存文档。", "",
             f"两次渲染一致，共 {summary['frames']} 个采样帧，{summary['lines']} 行。"
             "主分保留空格、符号和大小写，无空格列只用于诊断。", "",
             "[先盲读原图](blind.png) · [核对标注](key.json) · [分场景数据](scores.csv) · "
             "[运行指纹](manifest.json) · [逐行误读](errors.json)", "",
             "| 配置 | 类别 | 错误 / 字符 | CER | 无空格 CER | 仅漏空格行 | 关键误读 / 关键字符 |",
             "|---|---|---:|---:|---:|---:|---:|"]
    labels = dict(all="全体", zh="中文", cad="CAD", code="代码", mixed="混排")
    for r in rows:
        if r["motion"] == "all":
            lines.append(f"| {r['profile']} | {labels[r['category']]} | {r['errors']} / {r['characters']} "
                         f"| {r['cer']:.3%} | {r['no_space_cer']:.3%} | {r['missing_space_lines']} "
                         f"| {r['critical_errors']} / {r['critical']} |")
    (run / "report.md").write_text("\n".join(lines)+"\n", encoding="utf-8", newline="\n")
