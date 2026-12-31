# FluxStream

面向 Windows 的低延迟远程桌面项目，探索 GPU 硬件编解码和低码率下的文字保真。

**项目状态**　当前提供 C++20 工程骨架、Host / Viewer 两个可执行入口和启动测试。两个程序只打印版本与角色后退出。屏幕采集、网络传输、输入控制和 AI 推理仍在规划中。

## 快速开始

需要支持 C++20 的编译器、CMake 3.23 或更新版本和 Ninja。在 Windows 上可用 Visual Studio 的 x64 Native Tools 命令行执行以下命令。初始版本无需 NVIDIA 驱动或 CUDA。

```powershell
git clone https://github.com/ZedingZhang/FluxStream.git
cd FluxStream
cmake --preset win-release
cmake --build --preset win-release
ctest --preset win-release
.\out\build\win-release\Host.exe
.\out\build\win-release\Viewer.exe
```

## 开发路线

| 阶段 | 目标 | 验证方法 |
| --- | --- | --- |
| 第 1–3 周 | 指定窗口采集、NVENC 编码和 D3D11VA 解码 | 在同一台机器的两个进程间传输 H.264，按帧号测量延迟 |
| 第 4–7 周 | WebRTC 回环传输、测试画布交互 | 验证实际媒体路径，测量输入到响应帧的时间 |
| 第 8–12 周 | 文字区域检测、编码质量分配和对照评测 | 在相同实际码率下对比字符错误率、背景画质与延迟 |

首版以单机双进程为目标。计划让 Host 采集自有测试窗口，Viewer 显示解码画面，输入只作用于测试画布。先用已知文字位置验证区域编码是否有效，再决定是否引入 TensorRT 模型。

## 文档

- [技术设计](docs/architecture.md)包含采集与渲染链路、WebRTC 接入、AI 选区和性能评测方法。
- [开发计划](docs/roadmap.md)包含 12 周里程碑、各阶段任务与验收清单。

文档中的性能数字是待验证的研发目标。当前可执行的构建和测试命令见上方快速开始。
