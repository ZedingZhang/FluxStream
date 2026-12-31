# FluxStream

Windows 低延迟远程桌面项目，探索 GPU 视频加速和低码率下的文字保真。

**第 2 周已打通窗口采集到 H.264 硬编码。** Host 用 Windows Graphics Capture（WGC）采集自有测试窗口，D3D11 将 BGRA 转为 NV12，NVENC 输出可独立解码的码流。1080p30、目标 2 Mbps 的固定选区实验显示，降低局部量化参数能减少目标区域的亮度误差，另一侧误差会增加。[查看第 2 周实测](docs/week-02.md)。

默认运行 Host 会显示源画布与预览窗口。编码与画质对照由下面的脚本启动。Viewer 目前只有版本入口，双进程视频传输和 AI 推理将在后续阶段开发。

![通过 WGC 采集的测试画布，包括机械图、代码、滚动检测记录与色条](docs/images/capture-preview.png)

## 构建与运行

使用 Windows 11 x64、Visual Studio 2022 的 C++ 桌面工具、Windows SDK（包含 C++/WinRT）、CMake 3.23+ 和 Ninja。首次配置从 [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers/tree/e844e5b26f46bb77479f063029595293aa8f812d) 下载一个头文件，并根据 [deps.lock.json](deps.lock.json) 校验 SHA-256。预览需要硬件 D3D11 和可交互桌面。编码测试还需要支持 NVENC API 13.0、H.264 和异步事件的 NVIDIA GPU 及驱动。

在 x64 Developer PowerShell 中运行以下命令。

```powershell
git clone https://github.com/ZedingZhang/FluxStream.git
Set-Location FluxStream
cmake --preset win-release
cmake --build --preset win-release
ctest --preset win-release
.\out\build\win-release\Host.exe
```

拖动无边框画布可移动源窗口。把带标题栏的预览窗覆盖在画布上，可以检查是否递归采集。调整预览窗大小可查看等比缩放效果。聚焦任一窗口后按 Esc 或关闭预览窗即可退出。

## 诊断与验收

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

- [第 1 周实现和测试说明](docs/week-01.md)涵盖帧标记、时延口径、截图和已知限制。
- [WebRTC 最小构建](rtc_bridge/README.md)说明如何用 GN 验证锁定版本的两个源码组件。
- [技术设计](docs/architecture.md)和[12 周开发计划](docs/roadmap.md)给出后续目标与验收方法。

## 开发路线

| 阶段 | 目标 | 验证方法 |
| --- | --- | --- |
| 第 1–3 周 | 指定窗口采集、NVENC 编码和 D3D11VA 解码 | 在同一台机器的两个进程间传输 H.264，按帧号测量延迟 |
| 第 4–7 周 | WebRTC 回环传输、测试画布交互 | 验证实际媒体路径，测量输入到响应帧的时间 |
| 第 8–12 周 | 文字区域检测、编码质量分配和对照评测 | 在相同实际码率下对比字符错误率、背景画质与延迟 |

先用已知文字位置验证区域编码的效果，再决定是否引入 TensorRT 模型。技术设计里的性能数字是研发目标。
