"""Local evidence and portable tables for W16, without endpoints or desktop metadata."""
from collections import Counter
import csv

from . import data, live, reading_plot, replay
from .replay import AFTER, FIRST, LEAD, media

STATUS = {"baseline": "切换前", "stable": "首对 ≤4 秒", "late": "超过 4 秒", "unstable": "未稳定",
          "insufficient": "记录不足", "oscillating": "🟨 均值掩盖波动", "allocation_limited": "目标受分配限制"}


def check_pictures(root, result, frames):
    """Verify the measured streams after locking. Never select new samples in place of missing IDs."""
    picks = {r["frame"]: r for r in frames if r["sample"]}
    checks, missing = [], []
    for series in ("fixed", "matched"):
        for trial in result[series]["trials"]:
            mode, repeat = trial["mode"], trial["repeat"]
            folder = root/series/f"{mode}-{repeat}"
            sent = {r["frame"]: r["rtp"] for r in live.iter_records(folder/"encoded.csv")}
            replay.verify_recording(folder/"ai.h264", list(sent))
            viewer = live.records(folder/"viewer.csv")
            shown = {r["pixel_frame"] for r in viewer if FIRST <= r["pixel_frame"] < AFTER}
            absent = sorted(i for i in picks if i+LEAD not in shown)
            if absent != trial["missing_samples"] or len(shown) != trial["visible"]:
                raise ValueError(f"Presentation evidence changed for {folder.name}")
            # The RTP origin can differ by session. Only record outliers, never use RTP to join pictures.
            offsets = Counter((r["rtp"]-sent[r["pixel_frame"]]) % 2**32 for r in viewer)
            key = dict(series=series, mode=mode, repeat=repeat)
            checks.append(dict(**key, verified_markers=len(sent), presented_session=len(viewer),
                               rtp_offset_outliers=len(viewer)-max(offsets.values()),
                               encoded_not_presented=trial["encoded"]-len(shown), missing_samples=len(absent),
                               missing_not_encoded=sum(i+LEAD not in sent for i in absent)))
            for i in absent:
                frame = picks[i]
                missing.append(dict(**key, frame=i, content=i+LEAD, document=frame["document"],
                                    category=frame["category"], motion=frame["motion"], encoded=int(i+LEAD in sent)))
    media.write_csv(root/"marker-check.csv", checks, lineterminator="\n")
    # Complete coverage still produces a table with the same header.
    with (root/"missing-samples.csv").open("w", newline="", encoding="utf-8") as output:
        fields = ("series", "mode", "repeat", "frame", "content", "document", "category", "motion", "encoded")
        writer = csv.DictWriter(output, fieldnames=fields, lineterminator="\n")
        writer.writeheader()
        writer.writerows(missing)


def step_seconds(steps):
    for r in steps:
        for i, rate in enumerate(r["rates"]):
            yield dict(vbv_frames=r["vbv_frames"], repeat=r["repeat"], budget_bps=r["budget_bps"], second=i+1,
                       frames=r["frame_counts"][i], presented=r["presented_counts"][i],
                       allocation_bps=r["allocations"][i], target_bps=r["targets"][i], effective_bps=rate,
                       in_band=10*abs(rate-r["budget_bps"]) <= r["budget_bps"],
                       delta_bps=None if i == 0 else rate-r["rates"][i-1])


def document_seconds(result):
    for name in ("fixed", "matched"):
        for r in result[name]["trials"]:
            for i, rate in enumerate(r["rates"]):
                yield dict(series=name, mode=r["mode"], repeat=r["repeat"], second=i+1,
                           category=("zh", "code", "cad", "mixed")[i//30],
                           motion="still" if i % 30 < 20 else "scroll", budget_bps=r["budget_bps"], effective_bps=rate)


def document_table(name, title, result):
    group = result[name]
    n = group["common_samples"]
    yield f"## {title}"
    yield ""
    yield (f"六次共同呈现 {group['common_frames']} / 3,600 帧，"
           f"共同采样 {n} / 380（{group['sample_coverage']:.2%}）。"
           f" [共同帧]({name}/common.csv)" if group["common_frames"] else "未找到六次共同呈现的画面。")
    yield ""
    yield "| 轮 | AI | 上限 | 分配 | 目标 | 编码字节 | 有效 | 实际时长折算 | RTP 载荷 | 呈现帧 | 漏采样 |"
    yield "|---:|:---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"
    for r in group["trials"]:
        mode = "开" if r["mode"] == "apply" else "关"
        yield (f"| {r['repeat']} | {mode} | {r['budget_bps']/1e6:.6f} | {r['allocation_bps']/1e6:.3f} "
               f"| {r['target_bps']/1e6:.3f} | {r['bytes']:,} | {r['actual_bps']/1e6:.4f} "
               f"| {r['wall_bps']/1e6:.4f} | {r['payload_bps']/1e6:.3f} | {r['visible']} | {len(r['missing_samples'])} |")
    yield ""
    for p in group["pairs"]:
        flags = []
        if not p["on_target"]:
            flags.append("至少一侧不在 1.94–2.06 Mbps 内")
        if not p["within_gap"]:
            flags.append("组间差超过 3%")
        yield f"- 第 {p['repeat']} 轮差 {p['gap']:.3%}，" + ("，".join(flags) if flags else "两项码率检查通过") + "。"
    if group["sample_coverage"] < .98:
        yield "- 共同采样不足 98%。"
    yield ""
    if name == "fixed":
        yield "固定上限只描述预算相同时的输出，未调整预算来追平另一组。"
    else:
        yield ("通过码率配对与采样覆盖门槛。清晰度仍待同帧评分。" if group["comparable"] else
               "配对或采样覆盖未通过，禁止据此给出等码率画质排名。")
    yield ""


def markdown(result):
    yield "# 文档配对与画布阶跃"
    yield ""
    yield f"{result['gpu']} · 驱动 {result['driver']} · `{result['run_id']}`"
    yield ""
    yield ("表中码率单位均为 Mbps。文档回放采用 W15 开发集，按内容编号合计 120 秒编码字节，"
           "包括编码后未显示的帧。分配与编码目标按帧平均。RTP 只取窗口内完整统计间隔的载荷差值。"
           "各轮以较低有效码率为分母计算组间差。未运行压缩画质评分。")
    yield ""
    yield "[结构化结果](reading.json) · [校准尝试](calibration.csv) · [文档逐秒](reading-seconds.csv) · [画布逐秒](step-seconds.csv)"
    yield ""
    yield ("[发送端帧号复核](marker-check.csv) · [缺失采样](missing-samples.csv)。"
           "逐帧软件解码核对图像编号、轮次标记和校验码。缺失表中 encoded=1 表示已有编码记录，但未找到首次呈现。")
    yield ""
    yield "![三轮文档回放](reading-rates.png)"
    yield ""
    yield from document_table("fixed", "固定 2 Mbps 上限", result)
    yield from document_table("matched", "校准后锁定上限的三轮", result)
    surfaces = result["surfaces"]
    yield "## 纹理槽与呈现"
    yield ""
    yield (f"含预热和校准的 {len(surfaces)} 个完整会话中，"
           f"Host 纹理槽全满 {sum(v['host_pool_drops'] for v in surfaces.values())} 次，"
           f"Viewer 输出槽全满而只解码不显示 {sum(v['viewer_pool_drops'] for v in surfaces.values())} 次，"
           f"Viewer 丢弃过时画面 {sum(v['stale_surfaces'] for v in surfaces.values())} 次。"
           "逐会话记录见 reading.json 的 surfaces。这些计数覆盖整个连接，不能直接抵扣采样窗口的缺帧。")
    yield ""
    yield "## 1080p60 硬解阶跃"
    yield ""
    yield ("响应从 Host 命令记时，分别到首次有效重配输出和首个相应画面的 Viewer 提交。"
           "稳定时间为首次连续两个完整秒都在指定预算 ±10% 内的结束时刻。"
           "预热 30 秒后先运行 120 秒。切换前取最后 7 秒，降档、升档各保持至少 8 秒并取前 7 秒。"
           "低帧秒指编码或首次呈现少于 57 帧的秒，保留码率首次达标时间以供核对。")
    yield ""
    yield "![阶跃输出](reading-steps.png)"
    yield ""
    yield "| 轮 | VBV 帧 | 上限 | 分配 | 目标 | 有效 | RTP 载荷 | 输出 / 呈现 ms | 稳定 s | 峰值 | 最大相邻差 | 结论 |"
    yield "|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|:---|"
    for r in result["steps"]:
        status = STATUS[r["status"]]
        if r["sparse_seconds"]:
            status += "，低帧秒 " + "、".join(map(str, r["sparse_seconds"]))
        if r["underfill_candidate"]:
            status += "，持续不足待排查"
        if r["outside_after_pair"]:
            seconds = "、".join(map(str, r["outside_after_pair"]))
            status += f"，第 {seconds} 秒又越界"
        rates = " | ".join("—" if r[k] is None else f"{r[k]/1e6:.3f}"
                           for k in ("budget_bps", "allocation_bps", "target_bps", "actual_bps", "payload_bps"))
        yield (f"| {r['repeat']} | {r['vbv_frames']} | {rates} | {r['output_ms'] or '—'} / {r['visible_ms'] or '—'} "
               f"| {r['stable_s'] or '—'} | {r['peak_bps']/1e6:.3f} | {r['max_delta_bps']/1e6:.3f} | {status} |")
    yield ""
    yield ("未满足连续两秒条件的段在稳定时间列显示为破折号。判断短时模糊和闪烁时，"
           "请对照 `steps/vbv帧数-轮次/ai.h264` 中的合成画布与逐秒表。码流来自发送端。")
    yield ""


def write(root, result):
    data.write(root/"reading.json", result)
    media.write_csv(root/"step-seconds.csv", list(step_seconds(result["steps"])), lineterminator="\n")
    media.write_csv(root/"reading-seconds.csv", list(document_seconds(result)), lineterminator="\n")
    reading_plot.step_chart(root/"reading-steps.png", result["steps"])
    reading_plot.document_chart(root/"reading-rates.png", result)
    (root/"report.md").write_text("\n".join(markdown(result)), encoding="utf-8", newline="\n")
