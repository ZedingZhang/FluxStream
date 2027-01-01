# FluxStream

Windows 低延迟远程桌面原型，首版在一台电脑上用两个进程演示。Host 只采集自绘的测试画布，经 NVENC 编码和 WebRTC 回环发送。Viewer 用 D3D11VA 解码。Host 授权后，Viewer 可以操作画布，控制范围不延伸到其他应用。

[**观看 90 秒演示**](docs/media/fluxstream-demo.mp4) · [**第 16 周码率配对与阶跃**](docs/week-16.md) · [**第 15 周原图 OCR 校准**](docs/week-15.md) · [**第 14 周故障处理与重连**](docs/week-14.md) · [**第 13 周首帧实测**](docs/week-13.md) · [**第 12 周实测与复现**](docs/week-12.md) · [**30 分钟报告**](docs/samples/soak.html) · [**文字画质报告**](docs/samples/quality-final.html)

[![FluxStream 本机双窗口演示，点击查看视频](docs/images/demo-preview.png)](docs/media/fluxstream-demo.mp4)

**第 16 周验证了码率配对和切换。** 按编码字节校准后，三轮都达到 2 Mbps 的配对要求，最大组间差 2.599%。共同呈现的采样只有 347/380（91.32%），低于 98% 门槛，尚不能判断同码率下 AI 是否更清晰。默认设置降至 2 Mbps 后仅 1/3 轮按时稳定，继续保留手动档位。另修复了 Viewer 输出纹理槽满时误报解码失败的问题。[实测与复现](docs/week-16.md) · [逐秒阶跃图](docs/images/reading-steps.png) · [文档回放图](docs/images/reading-rates.png)。

**第 15 周修正开发集原图识别基线。** 在 4,960 行合成文字上，按图像空白分段后，原图字符错误率从 5.046% 降到 1.052%，四类均低于 6%。代码误加空格的问题仍在。验收集仅核对清单与指纹，尚未评价新一轮压缩画质。[同帧结果与限制](docs/week-15.md) · [盲读样例](docs/images/reference-blind.png)。

**第 14 周区分文字增强故障和视频设备失效。** 模型缺失、损坏或加载超时时继续发送普通视频。设备失效时结束连接并清除控制权限。使用同名会话重开后，Host 需要重新按 `F8` 才能授权。本周短测重连时曾再次发生 GPU 挂起。隔离画布设备并将模型检查和加载移到首次编码完成后，两批独立复测各 40/40 首试出帧。最终构建四组首帧 p95 均低于 5 秒，20/20 AI 会话产生非空选区。挂起根因仍未确定。[异常行为表和复测记录](docs/week-14.md)

**第 13 周新增双端启动诊断。** RTX 3060 单机首批 40/40 完成呈现。最终构建的两批复测分别在第 4、5 次遇到设备挂起，均已连接但尚未采集到首帧，脚本自动停测。根因仍未确定。[分组结果与故障注入](docs/week-13.md) · [首次中断](docs/samples/startup-incident.csv) · [再次中断](docs/samples/startup-repeat.csv)。

**第 12 周完成打包和稳定性验证。** RTX 3060 开启 AI 连续运行 30 分钟，1080p60 回环平均呈现 59.74 个不同帧/s，采集到提交 p95 为 13.23 ms，两进程专用内存合计增长 2.44 MiB。保留了首次未出帧的连接失败。 在 GitHub 下载 MP4 或 HTML 后可离线打开。

**AI 默认关闭。** 第 11 周 2 Mbps 冻结测试集上，普通编码和 AI 当帧的 OCR 字符错误率分别为 15.57% 和 7.35%。AI 组背景损失超标，原图 CAD 识别误差也超过上限。[结果与失败样例](docs/week-11.md)保留了这两项限制。

<details>
<summary>查看第 7 至 11 周的实验记录</summary>

**第 11 周完成独立测试集与实时对照。** 本机 1080p60 关闭 AI 时，每秒呈现 60 个不同帧，采集到提交 p95 为 11.71 ms。2 Mbps 离线实验中，普通编码与逐帧 AI 的字符错误率分别为 15.57% 和 7.35%。背景 SSIM 降幅超标，CAD 原图识别误差也超过上限，画质尚未通过验收。AI 仍默认关闭。[阅读实测结果](docs/week-11.md) · [交互报告，下载后打开](docs/samples/quality-final.html) · [同帧样例](docs/images/quality-final.png)。

**第 10 周已把文字模型接入实时 WebRTC。** Host 可选用 TensorRT 识别文字块，通过 NVENC 对这些块分配更多编码预算。按 `F7` 切换，推理过载、选区过期或模型缺失时继续发送普通画面。[第 10 周验证记录](docs/week-10.md) · [构建本机引擎](ml/README.md#导出和验证实时引擎)。

**第 9 周已训练发送端文字模型。** 在 1080p30、目标 2 Mbps 的合成验证片段中，模型将同等选区预算下 Sobel 的字符错误率从 **5.88%** 降至 **3.18%**，关键字符误读从 80 次降至 16 次。两组实际码率相差 0.61%。[模型和复现命令](ml/README.md) · [全部 26 组结果与错误样例](docs/week-09.md)。这是训练后的离线选参结果，独立测试结果见第 11 周。

**第 8 周完成低码率画质对照。** 在另一组自绘开发图的 1080p30、2 Mbps 实验中，已知文字框将最强非 AI 基线的字符错误率从 **14.91%** 降至 **12.03%**，相对降低 **19.27%**。[查看 24 组同帧裁剪与全部结果](docs/week-08.md)。

**第 7 周已实现双进程画布交互。** 在同一台电脑上，Host 采集自己的测试窗口，Viewer 收到 H.264 视频后可以点击、拖动和键入。控制默认关闭，由 Host 本地授权。RTX 3060 的 1080p60 回环测试中，200 次点击全部执行并显示，重复和超时均为 0，输入到首个响应帧提交的 p95 为 **39.423 ms**。[查看操作延迟和逐次记录](docs/week-07.md)。

![Viewer 解码的画面显示两个孔之间的拖动标线、画布响应编号及键入文字](docs/images/rtc-interaction-viewer.png)

</details>

| 启动参数 | 媒体路径 | 当前用途 |
|---|---|---|
| `--rtc-gpu` | WGC → NV12 → NVENC H.264 → WebRTC / UDP 回环 → D3D11VA → DXGI | 1080p30 或 1080p60，画布交互与延迟测量 |
| `--rtc-h264` | D3D11 自绘画布 → NV12 → NVENC → WebRTC / UDP 回环 → FFmpeg 软件解码 | 1080p30，验证 GPU 送帧、码率调整和关键帧 |
| `--rtc` | 自绘测试源 → 软件 VP8 → WebRTC / UDP 回环 → 软件解码 | 验证建连、媒体和控制应答，目标 720p30 |
| `--local-video` | WGC → NVENC H.264 → 本机管道 → D3D11VA | [第 3 周硬件编解码对照](docs/week-03.md)，支持 720p30，另有 1080p30 / 60 对照 |

四种模式都只展示程序自己的测试画布。仅 `--rtc-gpu` 支持操作画布，程序不会向其他应用注入键鼠输入。文字模型默认关闭。离线画质对照由单独的命令运行。

## 构建与运行

使用 Windows 11 x64、Visual Studio 2022 的 C++ 桌面工具、Windows SDK（包含 C++/WinRT，60 fps 建议使用 10.0.26100 或更新版本）、CMake 3.23+、Ninja 和 PowerShell 7.2+。首次配置从 [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers/tree/e844e5b26f46bb77479f063029595293aa8f812d) 下载一个头文件，并缓存 [FFmpeg 9.1 共享库包](https://github.com/GyanD/codexffmpeg/releases/tag/9.1)（约 100 MiB），根据 [deps.lock.json](deps.lock.json) 校验 SHA-256。首次构建还会为 [WebRTC 适配层](rtc_bridge/README.md)下载约 833 MiB 的原生 SDK 和编译工具，缓存在 `out/rtc/`。可在配置时加 `-DFLUXSTREAM_RTC=OFF` 跳过这一步，只构建原有演示所需的依赖。

图形演示需要硬件 D3D11 和可交互桌面。H.264 演示需要支持 NVENC API 13.0、H.264 和异步事件的 NVIDIA GPU 及驱动。WebRTC H.264 需要动态码率调整。`--rtc-gpu` 与 `--local-video` 还需要 Windows Graphics Capture 和 D3D11VA H.264 硬解。

在 x64 Developer PowerShell 中运行以下命令。

```powershell
git clone https://github.com/ZedingZhang/FluxStream.git
Set-Location FluxStream
cmake --preset win-release
cmake --build --preset win-release
ctest --preset win-release
```

首次执行完整 CTest 会自动准备画质测试依赖，下载约 93 MiB 到 `out/tools/quality/`。嵌入式 Python 和各安装包的版本与 SHA-256 见[依赖清单](deps.lock.json)，解包后识别模型的 SHA-256 见[画质预设](presets/quality-baseline.json)。安装过程只写入项目目录，不改系统 PATH。画质单测需要 Windows 的微软雅黑、Consolas、Arial 和 Segoe UI 字体。

### 制作本机演示包

在仓库根目录完成上面的 Release 构建后，运行以下命令。打包需要启用 WebRTC。验包会从新目录启动真实窗口，检查只读连接、硬件编解码、关闭和再次连接。

```powershell
pwsh -NoProfile -File tools/package.ps1
pwsh -NoProfile -File tools/demo/test-package.ps1
Expand-Archive -LiteralPath out/demo/FluxStream.zip -DestinationPath out/demo/preview
pwsh -NoProfile -File out/demo/preview/Start-FluxStream.ps1
```

请使用空的解压目录。等两端显示“已连接 · 只读”，在 Host 按 `F8`，然后在 Viewer 里拖动或键入，再按 Host 的 `F8` 撤销。按 `Esc` 或关闭窗口结束。包内附有说明、依赖清单、视频和离线报告。

要用 AI，请先[生成本机引擎](ml/README.md#导出和验证实时引擎)，给打包和验包命令都加 `-IncludeAI`，解压 `FluxStream-AI.zip`，启动时加 `-AI`。在 Host 按 `2` 降到 2 Mbps，按 `F7` 切换文字选区。ZIP 仅供本机使用。[打包说明](tools/demo/README.md) · [长测和重新录制步骤](docs/week-12.md)。

### 启动 WebRTC 演示

在项目根目录打开两个终端，分别运行以下命令。两端使用相同的会话名。

```powershell
.\out\build\win-release\Host.exe --rtc-gpu demo 60
```

```powershell
.\out\build\win-release\Viewer.exe --rtc-gpu demo 60
```

两端帧率必须一致。使用 1080p30 时，将两条命令末尾的 `60` 都换为 `30`。

1. 等待两端显示“已连接 · 只读”。在 [Host 面板](docs/images/rtc-interaction-host.png)按 `F8` 或点击“允许控制”。
2. 确认 Viewer 显示“画布可控”。从连杆左孔拖到右孔，再键入 `183.50 mm`。画面会显示标线、响应编号和输入内容，右下角显示最近一次操作到视频提交的耗时。滚轮可调整表格位置，退格可删除字符。
3. Host 再按 `F8` 撤销授权，或在任一端按 `Esc` 退出。Viewer 失焦或改变窗口尺寸会清空按键和拖动状态。暂停视频会撤销控制，恢复后需重新授权。

Host 的 `1`、`2`、`3` 分别设置 8、2、4 Mbps 上限，`R` 请求关键帧，空格暂停或恢复。

Viewer 等待 Host 最长约 10 秒。任意一端按 `Esc` 或关闭窗口后，另一端收到正常关闭通知会清空画面并显示“已断开”。意外退出或信令超时会显示具体原因。再次演示时退出旧窗口，重新启动两端，初始状态为只读。硬解不可用时可将两端参数改为 `--rtc-h264 demo` 测试第 5 周的软件解码。没有 NVENC 时可用 `--rtc demo` 运行第 4 周的 VP8 版本。需要显式切换模式，程序不会自动降级。

### 启动 H.264 本机管道演示

在项目根目录打开两个终端。在第一个终端启动 Host。

```powershell
.\out\build\win-release\Host.exe --local-video demo 720
```

在第二个终端用相同会话名启动 Viewer。

```powershell
.\out\build\win-release\Viewer.exe --local-video demo
```

将 `720` 换成 `1080` 即可体验 1080p30。点击源画布后按空格暂停或恢复。在 Viewer 中按 `R` 请求关键帧，按 `Esc` 退出。保持源画布静止，再次启动 Viewer 可检查重连。退出 Host 会通知连接中的 Viewer 退出。

单独运行 `Host.exe` 可打开第 1 周的本机预览。拖动画布、遮挡源窗口或调整预览大小可检查采集范围与等比缩放。

## 诊断与验收

### 首帧与连续启动

准备好 WebRTC 和[本机 AI 引擎](ml/README.md#导出和验证实时引擎)后，运行 `pwsh -NoProfile -File tools/lab.ps1 -Case startup-matrix`。默认覆盖 30 / 60 fps、AI 开关各 10 次和两个独立故障场景。结果见运行目录的 `report.md` 和 `startup.json`。[计时定义、开机后首跑标记与异常处理](docs/week-13.md#如何复现)。

### 故障处理和重连

准备好同一套环境后，运行 `pwsh -NoProfile -File tools/lab.ps1 -Case recovery`。它会在自绘画布上模拟目标失效、慢加载和设备错误，并在一次拖动中结束本次测试启动的 Viewer，再用同一管道名连接。测试只向自己的窗口投递输入消息。结果见 `recovery.json` 和各场景的双端日志。若出现真实显卡异常，先保留记录、停止本批测试，确认桌面恢复后再决定是否另开一批。

### 在实时视频中启用文字增强

先按[模型说明](ml/README.md#导出和验证实时引擎)构建可选插件和本机引擎。分别在两个终端运行下面的 Host 和 Viewer 命令。

```powershell
.\out\build\win-release\Host.exe --rtc-gpu demo 30 --ai out/models/text-roi-v1/text-roi.plan
.\out\build\win-release\Viewer.exe --rtc-gpu demo 30
```

在 Host 按 `2` 将码率上限降到 2 Mbps，按 `F7` 开关文字选区。面板显示启用、等待、回退或已关。若提示“文字增强不可用 · 普通视频可用”，可以继续观看，修复模型后需重开会话。省略 `--ai` 时保持原有视频路径。只有 Host 会加载本地引擎。使用 `pwsh -File tools/lab.ps1 -Case ai-overload` 可重放故障并检查输出，逐帧热区回看方法见[实测说明](docs/week-10.md)。

### 训练与验证文字模型

先按[模型说明](ml/README.md)安装 Python 3.12 依赖并设置 `$py`。仓库提供[已训练的权重和选区参数](ml/weights/text-roi-v1)，可以直接在 CPU 上验证，无需重新训练。以下命令在新目录生成训练集和验证集，使用 CUDA 训练并生成错误样例。

```powershell
& $py -m pytest ml/tests -q
& $py -m ml.data datasets/w09
& $py -m ml.train datasets/w09 runs/w09/model --device cuda
& $py -m ml.report datasets/w09 runs/w09/model runs/w09/report --device cuda
```

打开 `runs/w09/report/errors.png` 对照误检和漏检。需要在 2 Mbps 码流上选面积上限和 ΔQP 时，继续运行[离线 NVENC 实验](ml/README.md#在实际码流上选参)。第 11 周的测试集现已转为回归集。

### 第 16 周文档码率与画布阶跃

```powershell
$env:FLUXSTREAM_PYTHON = (Resolve-Path $py).Path
pwsh -NoProfile -File tools/lab.ps1 -Case reading-replay
```

使用启用 RTC、TensorRT 的 Release 构建和已验证的本机引擎。预留约 20 GiB 和 70 分钟。脚本分别运行 1080p30 合成文档回放与 1080p60 WGC 画布阶跃。打开 `runs/<run_id>/report.md` 核对每轮的上限、分配、编码目标、实际输出和 RTP 载荷。[配置与复算](ml/README.md#第-16-周开发集码率对照) · [逐秒数据与结论](docs/week-16.md)。

### 第 15 周开发集原图检查

```powershell
pwsh -NoProfile -File tools/lab.ps1 -Case reference-check
```

使用项目内的 CPU 识别环境，无需启动视频链路。依赖 Windows x64、PowerShell 7.2 和[与冻结版本一致的字体](presets/reading-v2-lock.json)。脚本会验证两份清单，仅对开发文档执行两次渲染和一次识别。先盲读输出目录的 `blind.png`，再通过 `key.json` 核对文字、空格与符号。[复现步骤](ml/README.md#第-15-周开发集原图-ocr) · [实测结果](docs/week-15.md)。

### 第 11 周回归集与实时对照

准备好[本机 TensorRT 引擎和 ML 环境](ml/README.md#导出和验证实时引擎)后，在仓库根目录使用 PowerShell 运行。整套实验会多次启动 Host 和 Viewer，并离线生成、编码和识别自绘文档。保持桌面会话可用，不要最小化测试窗口。建议留出 100 GiB 可用空间。

```powershell
$env:FLUXSTREAM_PYTHON = (Resolve-Path $py).Path
pwsh -File tools/lab.ps1 -Case quality-final
```

打开命令输出目录中的 `report.html`。离线对照使用测试图原文和帧号，实时计时只采集测试窗口。若中断，可在同一构建下加 `-Resume <run_id>`。详见[判定口径和复跑方法](docs/week-11.md)。

### 低码率文字画质

```powershell
ctest --preset win-release -R "roi_bounds|frame_join|ocr_metric|bitrate_pair" --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case quality-baseline
```

完整实验需要可用的 NVENC 和至少 24 GiB 空间，首次运行会准备固定版本的 FFmpeg。脚本离线生成 1080p30 测试图，分别在 2 和 4 Mbps 下测普通编码、原生空间 AQ、Sobel 与已知文字框。结束后打开 `runs/<run_id>/report.html` 查看实际码率、逐组 OCR 错误率、背景画质和原尺寸裁剪。详见[场景与决策规则](presets/README.md)。

### 画布操作回放

```powershell
ctest --preset win-release -R "input|coordinate|focus|stale_event" --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case rtc-interaction
```

保持桌面解锁，让脚本操作它启动的两个测试窗口。第一轮逐次发送 200 次点击。第二轮检查拖动、键入、失焦、撤权、重新授权和按住 Shift 时断开。打开 `runs/<run_id>/metrics.json` 查看结果，`clicks/timeline.csv` 可逐次核对执行时间和首个可见响应帧。

### WebRTC 与管道硬件对照

```powershell
ctest --preset win-release -R "native_frame|h264|decoder|rtc_gpu_metrics" --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case rtc-gpu
```

脚本依次测试 1080p30 和 1080p60，每档各运行一次管道与 WebRTC，默认每组 30 秒。保持桌面解锁，结束后打开运行目录中的 `report.html`。可加 `-Seconds 15` 做短测。完整的延迟、帧龄和每秒统计见[第 6 周实测](docs/week-06.md)。

### WebRTC H.264 码率与关键帧

```powershell
ctest --preset win-release -R "native_frame|h264|rate_change|keyframe" --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case rate-step
```

脚本在测试 Host 上请求关键帧，将上限从 8 调到 2 再调到 4 Mbps，暂停 3 秒以上后恢复。检查实际 NVENC 重配置、Viewer 收到的帧号、发送端整帧回读和释放后的纹理占用。输出包含[每秒码率和队列](docs/samples/rtc-rate-seconds.csv)与[关键帧时间线](docs/samples/rtc-keyframes.csv)。

### WebRTC VP8 回环

```powershell
ctest --preset win-release -R "signaling|candidate|session_state" --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case rtc-smoke
```

脚本进行 10 轮建连，再分别重启两端，测试异常信令和超时。每轮核实 VP8、DTLS/SRTP、选中候选对、图像帧号和控制应答。[逐轮结果](docs/samples/rtc-smoke.csv)中的首帧耗时从 Viewer 启动会话算到首次取出解码图像，包含建连时间。

### H.264 双进程视频

```powershell
pwsh -NoProfile -File tools/lab.ps1 -Case local-video -Seconds 15
pwsh -NoProfile -File tools/lab.ps1 -Case local-video
pwsh -NoProfile -File tests/viewer.ps1
```

第一条是短测。完整验收先在 720p30 下连续运行 180 秒，暂停画布后重启 Viewer 三次，恢复动画，再探测 1080p30。每档分别输出 `host.csv`、`viewer.csv` 和 `metrics.json`。最后一条命令另起一组进程检查解码色条，并模拟测试 Host 意外退出。

### 硬编码与区域画质

在项目根目录使用 PowerShell 7.2+。如果 PATH 已有可用的 ffmpeg 和 ffprobe，可以跳过第一行。安装脚本将固定版本解压到项目的 `out/tools/`，不会修改系统 PATH。

```powershell
pwsh -NoProfile -File tools/setup-video.ps1
pwsh -NoProfile -File tools/lab.ps1 -Case encoder-probe
pwsh -NoProfile -File tools/lab.ps1 -Case qp-check
```

`encoder-probe` 录制 10 秒自绘窗口。打开本次运行目录中的 `sample.mp4` 可直接播放，`sample.h264` 是原始码流。`qp-check` 离屏生成四组相同内容，逐帧解码并输出 `metrics.json`、局部误差记录和无损亮度参考。每次运行都会打印新的目录路径。仓库附带一份[实机 H.264 样片](docs/samples/720p30.h264)和[逐帧对照数据](docs/samples/qp-swap.csv)。

### 采集与预览

```powershell
.\out\build\win-release\Host.exe --diagnose
pwsh -NoProfile -File tools/lab.ps1 -Case doctor
pwsh -NoProfile -File tools/lab.ps1 -Case capture -Seconds 15 -Seed 1337
pwsh -NoProfile -File tools/lab.ps1 -Case capture -Seconds 30 -ResizeCount 120
pwsh -NoProfile -File tools/lab.ps1 -Case capture
```

日常检查可运行 15 秒，30 秒的压力测试切换 120 次源窗口尺寸，完整验收默认 180 秒。运行期间保持桌面解锁，并让脚本自动移动、缩放、最小化和恢复两个窗口。测试只截取本程序的画面。结果写入独立的 `runs/<run_id>/`，不会进入版本控制。

- [第 11 周独立对照](docs/week-11.md)记录实际码率、字符错误率、背景保真度、实时开销与预算恢复。
- [第 10 周实时文字选区](docs/week-10.md)记录导出误差、GPU 推理、过期保护与双进程故障验收。
- [第 9 周文字模型](docs/week-09.md)记录数据隔离、训练复现、误检漏检和低码率选参。
- [第 8 周低码率文字评测](docs/week-08.md)记录实测码率配对、文字可读性、画质代价与 AI 路线选择。
- [第 7 周画布控制与响应](docs/week-07.md)说明输入协议、授权范围和 200 次点击的测量方法。
- [第 6 周 GPU 视频与延迟](docs/week-06.md)对照硬解后的帧率、延迟分布与抖动缓冲。
- [第 5 周 H.264 码率控制](docs/week-05.md)对照预算、编码目标和实际输出，给出暂停及恢复记录。
- [第 4 周 WebRTC 回环](docs/week-04.md)记录建连时间、控制应答、候选对和断开检查。
- [第 3 周双进程视频](docs/week-03.md)说明如何配对帧号、读懂时延和验证重连。
- [第 2 周编码与画质](docs/week-02.md)记录 NVENC 探测和低码率局部画质对照。
- [第 1 周实现和测试说明](docs/week-01.md)涵盖帧标记、时延口径、截图和已知限制。
- [WebRTC 构建说明](rtc_bridge/README.md)列出原生 SDK、GN 适配层和早期探查的版本。
- [技术设计](docs/architecture.md)和[12 周开发计划](docs/roadmap.md)给出后续目标与验收方法。

## 开发路线

| 阶段 | 目标 | 验证方法 |
| --- | --- | --- |
| 第 1–3 周 | 指定窗口采集、NVENC 编码和 D3D11VA 解码 | 在同一台机器的两个进程间传输 H.264，按帧号测量延迟 |
| 第 4–7 周 | WebRTC 回环传输、测试画布交互 | 验证实际媒体路径，测量输入到响应帧的时间 |
| 第 8–12 周 | 文字区域检测、编码质量分配和对照评测 | 在相同实际码率下对比字符错误率、背景画质与延迟 |

[12 周开发计划](docs/roadmap.md)覆盖本机双进程演示、画质对照与稳定性验证。双机网络、系统级远控和音频仍在本版范围之外。
