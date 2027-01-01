# 第 12 周 · 本机演示包与 30 分钟稳定性

[90 秒无声演示](media/fluxstream-demo.mp4) · [交互报告](samples/soak.html) · [统计摘要](samples/soak.json) · [逐秒数据](samples/soak-per-second.csv)

两个独立进程在同一台 Windows 11 电脑运行。数据只覆盖 Host 自绘窗口、WebRTC 回环和 Viewer 的提交显示。视频预算 8 Mbps，AI 文字选区开启。以下结果不代表跨设备传输、物理屏幕发光时延或操作真实桌面的性能。下载 HTML 后可用浏览器离线切换图表。

## 目标与实测

本机使用 Intel Core i5-10600KF、RTX 3060 12 GB、驱动 610.88、Windows 11 Pro 26300 和 x64 Release。采用第 11 周相同的程序、桥接库、插件与本机引擎。完整运行 ID 为 `20270101-094305-soak-fe7ebc9266a74430bc3fc5ac98b289d8`。

| 项目 | 预定条件或参考目标 | 本机实测 |
|---|---|---|
| 稳定性 | 连续 30 分钟，无崩溃或设备丢失 | 1,800 个连续逐秒样本，主会话和重连均正常结束 |
| 有界队列 | 最多 4 个编码槽，最多 1 个未完成推理 | 实测峰值 1 / 1，发送池丢帧 0，退出后两端占用均为 0 |
| 视频路径 | 实际硬编、硬解与本机候选 | NVENC → H.264 → UDP host ↔ host → D3D11VA，DTLS-SRTP，整帧 CPU 回读 0 次 |
| 显示帧率 | 参考值 ≥57 个不同帧/s | 平均 59.741，最少一秒 55 帧，最大新帧间隔 70.874 ms，无超过 100 ms 的间隔 |
| 采集至提交 | 参考值 p50 ≤35 ms，p95 ≤50 ms | p50 / p95 / p99 为 9.905 / 13.228 / 14.878 ms |
| 源绘制至提交 | 单列分布 | p50 / p95 / p99 为 16.566 / 22.327 / 25.982 ms |
| 画面年龄 | 固定 60 Hz 采样 | p50 / p95 / p99 为 26.413 / 26.686 / 42.794 ms |
| 持续推理 | 每分钟及重连均有实际选区 | 主窗口 30/30，完成 16,478 次，77,754 帧使用非空选区，占 72.00%，最老选区 149.991 ms |
| 关闭与新会话 | 两种关闭方向均正常退出 | 两次对端均记录 `peer_close`，新会话 Viewer 验证耗时 529.049 ms，显示 59.875 帧/s |

**仍有画面未呈现。** 测量段实际编码码率为 6.516 Mbps，107,999 个编码帧中有 465 个未在 Viewer 找到对应的呈现记录，占 0.431%。按呈现时间统计有 107,534 张不同画面，重复 0。Viewer 全会话记录 476 次过时表面丢弃，包含预热与收尾，不能与测量窗口内的缺帧逐一等同。RTC 统计窗口内丢包及重传均为 0。

| 专用内存 | 最初 5 分钟均值 | 最后 5 分钟均值 | 变化 | 门槛 |
|---|---:|---:|---:|---:|
| Host | 477.55 MiB | 479.53 MiB | +1.98 MiB | <50 MiB |
| Viewer | 138.68 MiB | 139.14 MiB | +0.47 MiB | <50 MiB |
| 合计 | 616.23 MiB | 618.67 MiB | +2.44 MiB | <50 MiB |

增量使用未舍入值计算。整卡显存为 948–1,074 MiB，峰值温度 48 °C。两进程句柄数峰值分别为 678 和 552。

### 两次首帧前失败

- 首次启动 30 分钟场景时，Viewer 记录 `peer_disconnected`，显示 0 帧。Host 未留下完整退出报告。下一次从头运行，连续采满 1,800 秒。上表仅统计这段完整运行。
- 后续单独启动 1 分钟诊断也曾在首帧前失败。改进清理逻辑后，脚本给对端最多 3 秒写出错误报告。此次 Host 留下了 `ROI D3D11 initialization failed`、`Canvas HRESULT 0x8899000C`（`D2DERR_RECREATE_TARGET`）和 `rtc_initialization_or_io`。Viewer 再次记录 `peer_disconnected`。随后独立重跑 1 分钟诊断与 8 秒重连均完成，`passed` 为空。使用混合大小写的 `-Case SoAk` 又执行了一次 1 分钟诊断，两端正常退出，清单记录为 `soak`。
- 两次失败时段内，Windows 系统日志均有 NVIDIA 显示驱动事件 153。时间相关性不足以确定根因。两次都还没有进入预热，保留各自的本地日志，不自动重试或拼接窗口。首次启动可靠性仍需排查，30 分钟结果只说明已建立的会话。

## 从构建到本机启动

使用 Windows 11 x64 的交互式桌面、Visual Studio 2022 x64 Developer PowerShell、Windows SDK、CMake、Ninja 与 PowerShell 7.2 以上。运行机需要 Visual C++ x64 运行库，显卡和驱动需支持 WGC、NVENC API 13.0、H.264 异步编码、动态码率与 D3D11VA 硬解。长测和带 AI 的录制还要支持 QP 区域图及 TensorRT。多卡电脑请先核对 Host 使用的显卡与 `nvidia-smi -i 0`，同型号卡仅凭名称无法区分。

从仓库根目录运行。打包脚本使用已有的 Release 产物和项目缓存，不需要联网。首次构建的下载项和版本见[构建说明](../README.md#构建与运行)与[依赖清单](../deps.lock.json)。

```powershell
cmake --preset win-release -DFLUXSTREAM_RTC=ON
cmake --build --preset win-release --parallel 4
pwsh -NoProfile -File tools/package.ps1
pwsh -NoProfile -File tools/demo/test-package.ps1
```

- 基础版为 `out/demo/FluxStream.zip`。完成[模型环境与引擎验证](../ml/README.md#导出和验证实时引擎)后，分别给打包、验包命令添加 `-IncludeAI`，生成并测试 `out/demo/FluxStream-AI.zip`。AI 版包含可选插件和本机引擎，启动时默认仍关闭 AI。
- 两版均附同名 `.sha256` 校验文件。只使用自己从可信源构建的包。解压到新目录，在该目录执行 `pwsh -NoProfile -File .\Start-FluxStream.ps1 -VerifyOnly` 完整核对，再去掉 `-VerifyOnly` 启动。清单用于发现文件缺失与损坏，不能确认发布者身份。
- 初始只读。在 Host 按 `F8` 授权，在 Viewer 点击、拖动、输入、滚动，再回到 Host 按 `F8` 撤销。按 `1`、`2`、`3` 设置 8、2、4 Mbps 预算。AI 包启动时可加 `-AI -Fps 30`，再在 Host 按 `F7` 切换 AI。两端只传测试画布。关闭双方窗口后可启动新会话。
- 自动验包把 ZIP 解压到带空格的中文目录，切换工作目录，将子进程 PATH 缩减为系统目录。先临时改坏清单中的 Viewer 摘要，确认启动被阻止，恢复后核对进程中实际加载的 DLL 地址、视频和控制握手、硬件路径与关闭顺序。基础包还应拒绝 `-AI`。只想做文件检查时可加 `-VerifyOnly`。这个测试复用同一套系统与驱动，未覆盖全新系统安装。

两版首次整包验收均通过。每行是一次新会话，首帧耗时包含启动开销。AI 包启用推理的这一次首帧约需 4.88 秒，不能用持续运行时的帧延迟估算启动耗时。

| 包 | 视频与推理 | 先关闭 | Viewer 首帧 | 呈现帧数 | 对端结果 |
|---|---|---|---:|---:|---|
| 基础 | 60 fps，关闭 | Viewer | 399.909 ms | 126 | peer_close |
| 基础 | 30 fps，关闭 | Host | 470.915 ms | 63 | peer_close |
| AI | 60 fps，关闭 | Viewer | 402.262 ms | 127 | peer_close |
| AI | 30 fps，开启 | Host | 4,883.489 ms | 101 | peer_close |

AI 会话的发送端有 84 个编码帧采用文字选区。验包只核实功能，这些短会话不并入长测。

## 30 分钟与重连的测量方法

1. 使用已导出的 TensorRT 引擎，检查插件、计划文件和验证摘要。创建独立管道名称，启动 Host 和 Viewer。等待真实视频、控制应答及本机 ICE 候选对，确认协商为 H.264 High 4.2，并预热 30 秒。
2. 从同一 QPC 时间轴取连续 1,800 秒。主会话期间不录屏，两个进程写入帧号、时间戳、编码字节、AI 状态与统计值。每秒采样一次进程专用内存和句柄数，取最近的整卡显存、温度和负载。显存包括桌面和其他程序，仅供观察。
3. 按解码像素中的帧号与编码记录关联。相同帧只计第一次提交，延迟按落在窗口内的首次 Present 统计，实际码率按窗口内输出的 H.264 字节统计。帧率和码率的时间边界不同。未呈现量按窗口内编码帧在完整回传记录中有无匹配计算。按 60 Hz 复查画面，连续超过 100 ms 没有新画面记入冻结占比。
4. 主会话先关闭 Viewer，要求 Host 检测对端关闭并正常退出。随后复用同一管道名，先启动全新的 Viewer，再启动新的 Host，验证连接后持续 8 秒，改为先关 Host。此处验证的是关闭后重新建连，未模拟掉线后的自动恢复。
5. 复核退出状态、两端候选端口的对应关系、时序、队列容量和 GPU 资源归还。每个 60 秒区间及重连窗口都要有推理完成和实际文字选区。长测不接受超出 3 秒的无新帧间隔、发送池丢帧或首尾内存增量超限。负载峰值与延迟另列，不能凭稳定性通过推断画质达标。

```powershell
# 使用配置模型时的解释器。长测评分只需要 Python 3.10 以上标准库
$env:FLUXSTREAM_PYTHON = (Resolve-Path $py).Path
pwsh -NoProfile -File tools/lab.ps1 -Case soak -Minutes 30
```

`-Minutes` 接受 1 至 30 的整数。两端 RTC 统计约每秒一次，首尾和中间任一采样间隔超过 1.5 秒则拒绝评分。短跑只用于排错，`passed` 为 `null`。完整运行可用 `& $py -B -m ml.soak runs/<run_id>` 重新评分。缺失日志、设备不符、无效时序或评分失败会返回非零退出码。保留运行目录中的 `manifest.json`、`live/` 和 `reconnect/` 供本地核对。报告只导出选定统计字段，不带地址、端口、信令、窗口内容或本机路径。

## 录制与失败案例

| 时间 | 画面与依据 |
|---|---|
| 00–15 秒 | 从 AI 包启动两个窗口，先关闭 AI。对照 NVENC、D3D11VA 和 WebRTC 回环候选 |
| 15–35 秒 | 在本次启动的窗口内模拟授权、点击、拖动、输入、滚轮与撤销。用响应编号匹配 Viewer 的实际首个响应帧 |
| 35–47 秒 | 从 8 降至 2 Mbps，在 Host 上切换 F7，核对命令时间和实际选区。只改发送预算 |
| 47–65 秒 | [独立测试集原图与裁剪](images/quality-final.png)按原亮度像素放大 3 倍。第 2329 帧代码改善，第 1644 帧当帧 AI 组把单号识别为 `55T3`，第 4402 帧模拟复用误读末位数字 |
| 65–80 秒 | 独立 1080p30 故障注入。按决策时间以 1/3 速度回放 Host 码流。右侧显示 Viewer 过去一秒的不同帧数，回退计数含启动、超时和其他未使用区域图的帧 |
| 80–90 秒 | 第 11 周冻结测试集的同码率比较，与第 12 周长测的实际码率、帧率和延迟分位数分栏展示 |

本次录制的点击编号为 `#000006`，响应 32.0 ms。滚轮编号为 `#000135`，响应 29.4 ms。故障测试共模拟 6 次 250 ms 延迟，延迟阶段 Viewer 显示了 45 个不同帧，每次等待的前 245 ms 至少有 7 张新画面。整段测试包含 23 帧选区过期回退，并验证了恢复后再次使用非空选区。

点击及滚轮显示的是录制时单次响应，使用 Viewer 输入事件到首个匹配像素编号的 Present 时间。统计分布请看[独立的 200 次点击记录](week-07.md)。画质比较沿用第 11 周的独立测试，背景 SSIM 降幅和原图 CAD 识别误差超标，仍保留 AI 默认关闭。[完整限制和逐轮结果](week-11.md)包括真实回放的码率差异。

## 回归测试

首次长测使用项目内的 Python 3.12.10，原始清单的 Python 字段为空。现在评分和记录版本共用同一个解释器。在同一套启用 GPU 探针的 [ML 环境](../ml/README.md#导出和验证实时引擎)中运行。CTest 34 项、pytest 125 项通过，未跳过 GPU 测试。ONNX 导出沿用旧版接口，有两条弃用警告。

```powershell
ctest --preset win-release --output-on-failure --no-tests=error
& $py -m pytest ml/tests -q -rs
pwsh -NoProfile -File tools/lab.ps1 -Case rtc-interaction
pwsh -NoProfile -File tools/lab.ps1 -Case ai-overload
```

额外回归中，200 次点击全部执行并显示，重复与超时均为 0，响应 p95 为 39.261 ms。拖动、失焦、文字、滚轮、撤权、断开和推理过载、模型缺失、引擎损坏场景均通过。

## 重新录制

在同一构建完成长测后，以下命令可重新录制。将变量改成本次长测输出的运行 ID。在视频处理结束前保持桌面解锁，避免最小化、移动或手动操作演示窗口。

```powershell
pwsh -NoProfile -File tools/setup-video.ps1
pwsh -NoProfile -File tools/package.ps1 -IncludeAI
$package = Join-Path $PWD ("out/demo/replay-" + [guid]::NewGuid().ToString('N'))
Expand-Archive -LiteralPath out/demo/FluxStream-AI.zip -DestinationPath $package
$soak = '20270101-094305-soak-fe7ebc9266a74430bc3fc5ac98b289d8'
pwsh -NoProfile -File tools/record-demo.ps1 -Package $package -Soak $soak
```

录制和离线渲染前，分别从原始日志重新计算长测结果并与摘要逐项比对。录制脚本核对 Host、Viewer、桥接库、插件和引擎与长测的摘要一致，仅把本次两个窗口的句柄交给 FFmpeg，关闭鼠标采集。录制与渲染不计入长测。输出为 `runs/<demo_id>/fluxstream-demo.mp4`，FFprobe 检查 1920 × 1080、30 fps、2,700 帧、90 秒及单一 H.264 视频流。可用 `& $py -m ml.demo runs/<demo_id> runs/<soak_id>` 重做字幕合成。重新录制仍引用仓库里已发布的第 11 周三例，包内的画质与长测报告均为仓库中的固定样本。

## 测试数据、依赖与使用范围

- 实时输入来自 [Host 测试画布](../apps/host/canvas.cpp)，种子 1337。脚本只对当前进程创建的演示窗口发送消息，画布控制不使用系统全局输入。
- 文字模型使用[项目内权重和生成方式](../ml/README.md)。[冻结清单](../presets/text-roi-test.csv)记录独立样例。运行 `pwsh -NoProfile -File tools/lab.ps1 -Case quality-final` 会生成参考图、编码、原图 OCR 与同帧对照，建议留出 100 GiB。不打包 Windows 字体。
- ZIP 只面向制作包的本机。打包按文件清单收集 Release 程序、桥接库、FFmpeg 共享库及必要的第三方说明，AI 版再收集模型和运行库。WebRTC、FFmpeg、NVENC、CUDA 及 TensorRT 的说明文件位置见[包内自述](../tools/demo/README.md#依赖与使用范围)。更换设备需重新构建引擎，分发前须自行核对适用条款。公开仓库只新增代码、文档、审核过的统计样本和合成画布演示，排除 ZIP、运行库、引擎和原始会话目录。
