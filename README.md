# FluxStream

Windows 低延迟远程桌面项目，探索 GPU 视频加速和低码率下的文字保真。

**第 1 周已实现本机窗口采集和预览。** Host 在两个独立窗口中绘制测试画布与采集结果。画面来自 Windows Graphics Capture（WGC）返回的真实帧，采集源仅限 Host 自己的窗口。Viewer 目前只有版本入口。编码、网络传输、远程控制和 AI 推理将在后续阶段开发。

![通过 WGC 采集的测试画布，包括机械图、代码、滚动检测记录与色条](docs/images/capture-preview.png)

## 构建与运行

使用 Windows 11 x64、Visual Studio 2022 的 C++ 桌面工具、Windows SDK（包含 C++/WinRT）、CMake 3.23+ 和 Ninja。预览要求硬件 D3D11 与可交互桌面。当前不依赖 CUDA、FFmpeg 或完整 WebRTC。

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

```powershell
.\out\build\win-release\Host.exe --diagnose
pwsh -NoProfile -File tools/lab.ps1 -Case doctor
pwsh -NoProfile -File tools/lab.ps1 -Case capture -Seconds 15 -Seed 1337
pwsh -NoProfile -File tools/lab.ps1 -Case capture -Seconds 30 -ResizeCount 120
pwsh -NoProfile -File tools/lab.ps1 -Case capture
```

脚本使用 PowerShell 7.2+。日常检查可运行 15 秒，30 秒的压力测试切换 120 次源窗口尺寸，完整验收默认 180 秒。运行期间保持桌面解锁，并让脚本自动移动、缩放、最小化和恢复两个窗口。测试只截取本程序的画面。结果写入独立的 `runs/<run_id>/`，不会进入版本控制。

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
