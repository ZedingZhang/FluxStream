"""Typography and layout of the silent 1080p demo. All video is supplied by demo.py."""
from functools import lru_cache
from pathlib import Path
import os

from PIL import Image, ImageDraw, ImageFont

BG = "#08141f"
PANEL = "#0f2130"
LINE = "#234054"
INK = "#f4f9fd"
DIM = "#a4c1d4"
MINT = "#55e1cd"
GOLD = "#ffc06d"
SANS = "msyh.ttc"
BOLD = "msyhbd.ttc"
LATIN = "seguisb.ttf"
MONO = "consola.ttf"


@lru_cache(maxsize=64)
def font(face, size):
    return ImageFont.truetype(str(Path(os.environ.get("WINDIR", "C:/Windows"))/"Fonts"/face), size)


def put(draw, x, y, text, size, color=INK, face=SANS, anchor="lm", limit=1792):
    f = font(face, size)
    if draw.textlength(text, font=f) > limit:
        raise ValueError(f"Caption exceeds column width: {text}")
    draw.text((x, y), text, fill=color, font=f, anchor=anchor)


def page(chapter, title, right):
    image = Image.new("RGB", (1920, 1080), BG)
    d = ImageDraw.Draw(image)
    for i, height in enumerate((19, 38, 28, 22)):
        x = 64 + 12*i
        d.rectangle((x, 58-height//2, x+6, 58+height//2), MINT)
    put(d, 128, 55, "FluxStream", 40, face=LATIN)
    d.line((377, 41, 377, 76), LINE, 2)
    put(d, 414, 58, "GPU VIDEO   /   WEBRTC", 24, DIM, MONO)
    for j, section in enumerate(("双进程", "画布交互", "文字质量", "超时回退", "实测结果")):
        x = 965 + j*184
        active = chapter == j+1
        put(d, x, 59, f"0{j+1}", 21, MINT if active else DIM, MONO)
        put(d, x+37, 56, section, 25, MINT if active else DIM, BOLD if active else SANS)
        if active:
            d.line((x, 91, x+148, 91), MINT, 3)
    put(d, 62, 134, title, 53, face=BOLD, limit=1050)
    put(d, 1856, 142, right, 28, DIM, anchor="rm", limit=790)
    d.rectangle((64, 1054, 1855, 1059), LINE)
    return image, d


def footer(d, label, text, note, color=MINT):
    d.line((64, 862, 1855, 862), LINE, 2)
    d.rounded_rectangle((64, 896, 352, 966), 11, PANEL, outline=color, width=2)
    put(d, 208, 929, label, 30, color, BOLD, "mm", 270)
    put(d, 390, 926, text, 38, INK, BOLD, limit=1460)
    put(d, 390, 995, note, 27, DIM, limit=1460)


def cue_at(t, click, wheel):
    # Each end time is exclusive. QPC validates command times separately.
    cues = [
        (5, "本机回环", "同一台电脑，两个独立的窗口",
         "左侧 Host 生成测试画布，右侧 Viewer 显示收到的画面。右上角的帧号随画面更新。"),
        (10, "视频路径", "H.264 硬件编码与解码",
         "Host 采集测试窗口，交给 NVENC 编码。Viewer 使用 D3D11VA 解码。"),
        (15, "候选对", "两端都选中了 127.0.0.1",
         "看窗口左下角的 UDP 地址。视频和控制消息走本机 WebRTC 连接。"),
        (17.3, "Host  /  F8", "授权后，Viewer 可以操作测试画布",
         "初始状态为只读。输入仅在这两个进程间传递。"),
        (19.2, "点击", f"左孔定位     {click}",
         "从 Viewer 收到按下事件，计到首个带相同响应编号的解码帧提交显示。"),
        (24, "按住并拖动", "从左孔拖到右孔，再松开",
         "拖动轨迹回到 Viewer。顶部响应编号和底部坐标可用于核对。"),
        (28.4, "输入文字", "在 Viewer 输入  FluxStream 183.50 mm",
         "Host 更新画布底部的文字，Viewer 收到视频后显示结果。"),
        (31.2, "滚轮", f"滚动检测记录     {wheel}",
         "这是本次录制中的单次响应。长测的延迟分布见最后一页。"),
        (35, "Host  /  F8", "撤销授权，回到只读",
         "再次点击画布，Host 没有执行新的输入。系统桌面始终不接受控制。"),
        (39.3, "Host  /  2", "将编码预算从 8 降至 2 Mbps",
         "此时关闭 AI。只改变发送端预算，网络仍是本机回环。"),
        (43.4, "Host  /  F7", "开启 AI，把更多比特留给文字",
         "选区有效时，NVENC 降低文字区域的量化强度。选区失效时，面板显示“回退”。"),
        (47, "关  /  开", "再切换一次 AI，接下来看相同帧的细节",
         "实时切换展示功能。下一组对照来自独立的冻结测试集。"),
    ]
    chapter = 1 if t < 15 else 2 if t < 35 else 3
    return chapter, next(c[1:] for c in cues if t < c[0])


def panels(cue):
    chapter, captions = cue
    title = ("低延迟视频如何抵达另一端", "一次输入如何回到画面", "低码率下，文字还能读对吗？")[chapter-1]
    image, d = page(chapter, title, "双窗口实录    /    1080p60 视频流    /    30 fps 录制")
    footer(d, *captions)
    return image


def comparison(sample, images):
    frame = sample["frame"]
    motion = "静止" if sample["motion"] == "still" else "滚动"
    image, d = page(3, "同一帧的四种结果", f"离线对照    /    2 Mbps 预算    /    {motion}    /    第 {frame} 帧")
    put(d, 64, 229, "编码方式", 24, DIM)
    put(d, 280, 229, "原始亮度裁剪   /   放大 3 倍", 24, DIM)
    put(d, 1344, 229, "OCR 识别结果", 24, DIM)
    for i, (key, caption) in enumerate(zip(("reference", "plain", "ai", "reuse"),
                                           ("原图", "普通编码", "AI 当帧", "AI 复用模拟"))):
        y = 332 + 142*i
        d.rounded_rectangle((64, y-64, 1855, y+64), 12, PANEL)
        put(d, 87, y, caption, 29, INK, BOLD)
        image.paste(images[i].resize((1023, 81), Image.Resampling.NEAREST), (280, y-40))
        value = sample["text"][key]
        color = MINT if value == sample["truth"] else GOLD
        face = MONO if value.isascii() else SANS
        put(d, 1344, y, value, 29, color, face, limit=500)
    notes = {
        2329: ("改善", "普通编码下，OCR 只读出一个字。两种 AI 方法都读对了整行。"),
        1644: ("误读", "普通编码读对了单号，AI 当帧却把 5573 读成 55T3。"),
        4402: ("复用失误", "AI 当帧读对了 883，复用模拟把末位的 3 读成了 8。"),
    }
    footer(d, *notes[frame], "青色表示与标注一致，橙色表示有差异。AI 当帧使用当前帧的区域图，复用模拟使用较早的结果。",
           MINT if frame == 2329 else GOLD)
    return image


def overload(row, count, fps, summary):
    image, d = page(4, "模型超时，视频仍在更新", "故障注入    /    Host 码流回放    /    1/3 倍速")
    d.rounded_rectangle((1216, 198, 1855, 827), 16, PANEL)
    phases = {"normal": "正常推理", "delay": "注入 250 ms 延迟", "recover": "恢复推理",
              "gpu_busy": "模拟 GPU 忙", "resize": "改变区域图尺寸", "reset": "模拟重置",
              "layout": "改变布局标识", "motion": "模拟快速移动"}
    put(d, 1262, 260, phases[row["phase"]], 36, GOLD, BOLD)
    put(d, 1262, 338, "Viewer 过去 1 秒的独立帧数", 26, DIM)
    put(d, 1262, 422, f"{fps} fps", 80, MINT, LATIN)
    d.line((1262, 499, 1806, 499), LINE, 2)
    fields = [("画面编号", f"#{int(row['frame']):06d}"), ("当前决策", row["reason"]),
              ("使用区域块数", row["blocks"]), ("累计回退帧", str(count))]
    for i, (name, value) in enumerate(fields):
        put(d, 1262, 554+68*i, name, 28, DIM)
        put(d, 1806, 556+68*i, value, 33, INK, MONO, "rm")
    fresh = min(summary["fresh_frames_per_stall"])
    total = summary["delayed_completions"]
    footer(d, "独立压力测试", f"共 {total} 次延迟，每次等待的前 245 ms 内，Viewer 至少显示 {fresh} 张新画面。",
           "区域图超过 150 ms 就丢弃。累计回退包含整次测试中截至当前帧所有未应用区域图的情况。", GOLD)
    return image


def results(metrics, report):
    device = report["gpu_id"].removeprefix("NVIDIA GeForce ")
    image, d = page(5, "画质收益与运行代价", f"长测  /  {device}  /  驱动 {report['driver']}  /  Win 11")
    quality = {r["method"]: r for r in metrics["quality"]["summary"] if r["target"] == 2_000_000}
    live = report["live"]
    put(d, 64, 242, "W11 冻结测试集   /   1080p30   /   2 Mbps 预算", 32, MINT, BOLD)
    put(d, 1160, 242, "30 分钟回环   /   1080p60   /   AI 开启", 32, MINT, BOLD)
    d.rounded_rectangle((64, 296, 1111, 813), 14, PANEL)
    d.rounded_rectangle((1160, 296, 1855, 813), 14, PANEL)
    for i, (x, label) in enumerate(zip((102, 558, 795, 1066), ("编码方式", "实际 Mbps", "字符错误率", "背景 SSIM"))):
        put(d, x, 356, label, 28, DIM, anchor="rm" if i else "lm")
    for i, (method, title) in enumerate((("plain", "普通编码"), ("ai", "AI 当帧"), ("reuse", "AI 复用模拟"))):
        q = quality[method]
        y = 471+i*132
        d.line((102, y-66, 1066, y-66), LINE, 2)
        put(d, 102, y, title, 34, INK, BOLD)
        put(d, 558, y, f"{q['actual_bps']/1e6:.3f}", 42, INK, MONO, "rm")
        put(d, 795, y, f"{q['cer']:.2%}", 42, MINT if i else INK, MONO, "rm")
        put(d, 1066, y, f"{q['ssim']:.4f}", 42, GOLD if i else INK, MONO, "rm")
    lag = live["capture_to_present_ms"]
    rows = [("实际码率", f"{live['effective_bps']/1e6:.3f} Mbps"), ("独立帧率", f"{live['fps']:.2f} fps")]
    rows.extend((f"采集至呈现   {k}", f"{lag[k]:.3f} ms") for k in ("p50", "p95", "p99"))
    for i, (label, value) in enumerate(rows):
        y = 362 + i*95
        put(d, 1200, y, label, 29, DIM)
        put(d, 1814, y, value, 40, MINT if i == 3 else INK, MONO, "rm")
    drop = quality["plain"]["ssim"] - quality["ai"]["ssim"]
    footer(d, "未达目标", f"AI 当帧的背景 SSIM 下降 {drop:.4f}，超过 0.01 的上限。",
           "画质与延迟来自独立实验。回环数据不代表跨机网络延迟。原图、失败样例和复现步骤见仓库文档。", GOLD)
    return image
