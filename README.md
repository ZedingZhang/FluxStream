# FluxStream

Windows 低延迟远程桌面项目，探索 GPU 视频加速和低码率下的文字保真。

**第 6 周已打通 WebRTC 1080p60 硬件编解码。** 在一台 RTX 3060 电脑上，Host 采集自己的测试窗口，Viewer 通过 UDP 回环接收并硬解。在 30 秒内提交 1,800 个不同帧，采集到 Viewer 调用 Present 的 p95 为 **14.288 ms**，两端整帧 CPU 回读均为 0。[查看测试方法和四档结果](docs/week-06.md)。

![Viewer 使用 D3D11VA 显示 1080p60 测试画布，底部展示 UDP 回环和控制应答](docs/images/rtc-gpu-viewer.png)

| 启动参数 | 媒体路径 | 当前用途 |
|---|---|---|
| `--rtc-gpu` | WGC → NV12 → NVENC H.264 → WebRTC / UDP 回环 → D3D11VA → DXGI | 1080p30 或 1080p60，按像素帧号测量延迟 |
| `--rtc-h264` | D3D11 自绘画布 → NV12 → NVENC → WebRTC / UDP 回环 → FFmpeg 软件解码 | 1080p30，验证 GPU 送帧、码率调整和关键帧 |
| `--rtc` | 自绘测试源 → 软件 VP8 → WebRTC / UDP 回环 → 软件解码 | 验证建连、媒体和控制应答，目标 720p30 |
| `--local-video` | WGC → NVENC H.264 → 本机管道 → D3D11VA | [第 3 周硬件编解码对照](docs/week-03.md)，支持 720p30，另有 1080p30 / 60 对照 |

四种模式都只展示程序自己的测试画布。第 7 周计划加入画布交互，第 8–12 周进行文字区域识别和低码率画质实验。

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

### 启动 WebRTC 演示

在项目根目录打开两个终端，分别运行以下命令。两端使用相同的会话名。

```powershell
.\out\build\win-release\Host.exe --rtc-gpu demo 60
```

```powershell
.\out\build\win-release\Viewer.exe --rtc-gpu demo 60
```

两端帧率必须一致。需要 1080p30 时，将两条命令末尾的 `60` 都换为 `30`。等 Viewer 下方显示 `UDP 127.0.0.1`、`已收 pong` 和递增的帧数。在 Host 窗口按 `1`、`2`、`3` 分别设置 8、2、4 Mbps 上限，按 `R` 请求关键帧，按空格暂停或恢复。[Host 面板](docs/images/rtc-gpu-host.png)分别显示码率上限与当前编码目标。

Viewer 等待 Host 最长约 10 秒。任意一端按 `Esc` 或关闭窗口后，另一端会清空画面并显示“已断开”。再次演示时退出旧窗口，重新启动两端。硬解不可用时可将两端参数改为 `--rtc-h264 demo` 测试第 5 周的软件解码。没有 NVENC 时可用 `--rtc demo` 运行第 4 周的 VP8 版本。需要显式切换模式，程序不会自动降级。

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

先用已知文字位置验证区域编码的效果，再决定是否引入 TensorRT 模型。技术设计里的性能数字是研发目标。
