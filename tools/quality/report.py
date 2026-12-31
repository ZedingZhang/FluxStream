"""Build a portable static report from the lab artifacts. No re-encoding."""
from base64 import b64encode
from collections import defaultdict
import csv
from html import escape
from pathlib import Path
from statistics import mean
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from decision import primary_budget
from gallery import CATEGORIES, generate, name, read_json
from media import digest, write_json


def read_rows(path):
    with path.open(encoding="utf-8", newline="") as file:
        return list(csv.DictReader(file))


def table(headers, rows):
    headings = "".join(f"<th scope=col>{escape(c)}</th>" for c in headers)
    body = "".join("<tr>" + "".join(f"<td>{cell}</td>" for cell in row) + "</tr>" for row in rows)
    return f"<div class=scroll><table><thead><tr>{headings}</tr></thead><tbody>{body}</tbody></table></div>"


def comparison(budget, rows):
    matched = "通过" if budget["comparable"] else "超差，不可直接对比"
    status = "ok" if budget["comparable"] else "warn"
    title = "主实验" if budget["target"] == 2_000_000 else "交叉检查"
    html = f"""<section><h2>{budget['target']//1_000_000} Mbps · {title}</h2>
    <p>单轮最大组间差 <b>{budget['max_gap']:.3%}</b>　<span class={status}>码率配对{matched}</span></p>"""
    body = []
    for item in rows:
        method = item["method"]
        tag = ""
        if method == budget.get("baseline"):
            tag = "<small>最强基线</small>"
        if method == budget.get("oracle"):
            tag = "<small>真实框对照</small>"
        cer = float(item["cer"])
        bar = f'<span class=bar style="--w:{min(100, cer*250):.2f}%">{cer:.3%}</span>'
        body.append([escape(name(method)) + tag, f"{float(item['actual_bps'])/1e6:.4f}",
                     f"{float(item['peak_bps'])/1e6:.3f}", bar, item["errors"], item["critical_errors"],
                     f"{float(item['ssim']):.5f}", f"{float(item['text_mse']):.1f}", item["unique_streams"]])
    html += table(["编码方法", "实际 Mbps", "峰值 Mbps", "CER ↓", "编辑数", "关键误读",
                   "背景 SSIM ↑", "框内 MSE ↓", "不同码流"], body)
    if "comparisons" in budget:
        details = []
        errors = {r["method"]: float(r["cer"]) for r in rows}
        for c in budget["comparisons"]:
            gain = "基线为零" if c["relative_gain"] is None else f"{c['relative_gain']:+.2%}"
            points = 100 * (errors[budget["baseline"]] - errors[c["method"]])
            details.append([name(c["method"]), gain, f"{points:+.3f}", f"{c['background_drop']:+.5f}",
                            f"{c['critical_delta']:+d}", "通过" if c["passed"] else "未通过"])
        html += f"<h3>与 {name(budget['baseline'])} 比较</h3>"
        html += table(["真实框", "CER 相对降幅 ↑", "下降百分点 ↑", "背景 SSIM 降幅 ↓",
                       "关键误读增量 ↓", "三项判定"], details)
    return html + "</section>"


def scene_table(run, budget, trials):
    """Show why per-section rates cannot be inferred from a 120 s match."""
    if "baseline" not in budget:
        return ""
    baseline, oracle = budget["baseline"], budget["oracle"]
    methods = (baseline, oracle)
    rates = defaultdict(list)
    for t in trials:
        if int(t["target"]) == budget["target"] and t["method"] in methods:
            for s in read_rows(run / "streams" / t["trial"] / "rates.csv"):
                rates[t["method"], s["category"], s["motion"]].append(int(s["bps"]))
    scores = {(s["method"], s["category"], s["motion"]): float(s["cer"])
              for s in read_rows(run / "scenes.csv") if int(s["target"]) in (0, budget["target"])}
    body = []
    for category, label in CATEGORIES.items():
        for motion, state in (("still", "静止"), ("scroll", "滚动")):
            row = [f"{label} · {state}", f"{scores['reference', category, motion]:.2%}"]
            for method in methods:
                key = (method, category, motion)
                row.extend([f"{scores[key]:.2%}", f"{mean(rates[key])/1e6:.3f}"])
            body.append(row)
    return ("<section><h2>2 Mbps · 分段诊断</h2>"
            "<p>只对完整的 120 秒窗口配对。静止和滚动片段的实际码率不同，分段结果不能直接作为同码率结论。</p>"
            + table(["片段", "原图 CER", name(baseline) + " CER", "实测 Mbps", name(oracle) + " CER", "实测 Mbps"],
                    body) + "</section>")


def evidence(run, primary, summary, trials, receiver):
    if "baseline" not in primary:
        return "<section><h2>同帧裁剪</h2><p>原图识别或码率检查未通过，暂不展示优劣对照。</p></section>"
    rows = generate(run, primary, [s for s in summary if int(s["target"]) == primary["target"]],
                    trials, receiver)
    html = """<section><h2>同帧局部 · 2 Mbps</h2>
    <p>取第一轮四类场景各 6 帧，前两行静止、后四行滚动。交替优先展示真实框相对最强基线误读减少和增加的例子。
    样例用于查错，不估计总体收益。默认按原像素展示 Y 平面，窄屏可左右滚动。</p>
    <input type=checkbox id=fit><label for=fit>适应窗口宽度</label>"""
    sheets = [("crops.png", "原图与四种编码")]
    if receiver:
        sheets.append(("receiver-crops.png", "原图、最强基线及其普通锐化"))
    for file, label in sheets:
        data = b64encode((run / file).read_bytes()).decode("ascii")
        html += f'<h3>{label}</h3><div class=scroll><img alt="{label}" src="data:image/png;base64,{data}"></div>'
    details = []
    for i, row in enumerate(rows, 1):
        details.append([str(i), str(row["frame"]), escape(row["truth"])] +
                       [escape(r["prediction"]) or "（空）" for r in row["ocr"].values()])
    html += "<details><summary>展开逐行 OCR 结果</summary>"
    html += table(["序号", "帧号", "真值", *map(name, rows[0]["ocr"])], details)
    return html + "</details></section>"


def controls(result):
    if "receiver" not in result:
        return ""
    body = [[str(r["target"]//1_000_000), name(r["method"]), f"{r['raw_cer']:.3%}", f"{r['cer']:.3%}",
             f"{r['raw_ssim']:.5f}", f"{r['ssim']:.5f}"] for r in result["receiver"]]
    return """<section><h2>接收端对照</h2>
    <p>在每档最强基线的第一轮解码亮度上做普通锐化。两列使用相同码流，配对样本见 pairs.csv。</p>""" + table(
        ["Mbps", "原始解码", "原始 CER", "锐化 CER", "原始 SSIM", "锐化 SSIM"], body) + "</section>"


def main(run):
    result = read_json(run / "metrics.json")
    manifest = read_json(run / "manifest.json")
    preset = read_json(run / "preset.json")
    policy = preset["decision"]
    trials = read_rows(run / "scores.csv")
    summary = read_rows(run / "summary.csv")
    total_ids = sum(int(r["decoded"]) for r in trials)
    original = result["reference"]
    title = {"sender_roi": "继续验证发送端文字分割", "receiver_restoration": "转向接收端亮度残差修复",
             "inconclusive": "数据未通过检查，暂不选择路线"}[result["route"]]
    source = "通过" if result["source_ok"] else "超出容差"
    primary = primary_budget(result)
    verdict = ""
    if "baseline" in primary:
        best, ideal = primary["baseline"], primary["oracle"]
        pair = {r["method"]: float(r["cer"]) for r in summary if int(r["target"]) == primary["target"]}
        verdict = (f"<p><b>2 Mbps 的最强可部署基线为 {name(best)}，CER {pair[best]:.3%}。"
                   f"{name(ideal)} 的 CER 为 {pair[ideal]:.3%}。</b></p>")
    style = (HERE / "report.css").read_text(encoding="utf-8")
    html = f"""<!doctype html>
    <html lang=zh-CN><meta charset=utf-8><meta name=viewport content="width=device-width,initial-scale=1">
    <title>FluxStream · 低码率文字评测</title><style>{style}</style>
    <header><div>FLUXSTREAM　/　W08　　离线画质实验</div>
    <h1>{title}</h1><p>1080p30　·　{escape(manifest['gpu']['adapter_name'])}　·　NVENC H.264　
    ·　{len(trials)} 次正式编码　·　{total_ids:,} 帧通过编号与 CRC 检查</p></header>
    <main><section><h2>判断依据</h2>{verdict}
    <p>2 Mbps 下，对比字符错误率最低的可部署基线。真实框须使 CER 相对下降至少
    {policy['min_relative_cer_gain']:.0%}，背景 SSIM 下降不超过 {policy['max_background_ssim_drop']:.2f}，关键字符误读不增加。
    4 Mbps 只做交叉检查。真实框取自自绘画布，尚未测试 AI 编码或修复。</p>
    <p>原图 OCR 检查{source}，{original['errors']:,} / {original['characters']:,}，CER 为 <b>{original['cer']:.3%}</b>。
    {"　".join(f"{label} {result['source_by_category'][key]['cer']:.2%}" for key, label in CATEGORIES.items())}</p>
    <p class=note>只使用开发组。每次预热 {preset['warmup_seconds']} 秒，统计 {manifest['seconds']} 秒，峰值按整秒计算。
    每个方法重复 {preset['trials']} 次，合计 {original['characters'] * preset['trials']:,} 个真值字符。相同输入的重复结果不代表独立样本。
    实际码率与目标、同轮各组之间差距均须 ≤{policy['max_rate_gap']:.0%}。</p></section>"""
    for budget in result["budgets"]:
        html += comparison(budget, [s for s in summary if int(s["target"]) == budget["target"]])
    html += scene_table(run, primary, trials) + controls(result)
    html += evidence(run, primary, summary, trials, "receiver" in result)
    html += f"""<footer><b>复现命令</b>　<code>pwsh -File tools/lab.ps1 -Case quality-baseline</code>
    <p>逐轮汇总见 scores.csv，分场景诊断见 scenes.csv，配对检查见 bitrate-pairs.csv。原始识别输出保留在各组的 ocr.json。</p>
    <code>{escape(manifest['run_id'])}</code></footer></main></html>"""
    (run / "report.html").write_text(html, encoding="utf-8")
    manifest["quality"]["report"] = {name: digest(HERE / name) for name in ("report.py", "report.css", "gallery.py")}
    write_json(run / "manifest.json", manifest)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
