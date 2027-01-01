# WebRTC 原生适配层

**W07 在 [NVENC 和 D3D11VA 硬件视频回环](../docs/week-06.md)上增加了测试画布交互。** 两端使用 `--rtc-gpu demo 60` 或 `--rtc-gpu demo 30`，连接后默认只读，由 Host 授权。两端使用 `--rtc-h264 demo` 可运行 [W05 的 1080p30 软件解码版本](../docs/week-05.md)。`--rtc` 保留 [W04 的 720p30 VP8 回环](../docs/week-04.md)。

## 构建并验证

在项目根目录的 x64 Developer PowerShell 运行。需安装 PowerShell 7.2+、Windows SDK、CMake 和 Ninja。

```powershell
cmake --preset win-release -DFLUXSTREAM_RTC=ON
cmake --build --preset win-release
ctest --preset win-release -R "native_frame|h264|rate_change|keyframe|input|coordinate|focus|stale_event" --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case rtc-interaction
pwsh -NoProfile -File tools/lab.ps1 -Case rtc-gpu
pwsh -NoProfile -File tools/lab.ps1 -Case rate-step
pwsh -NoProfile -File tools/lab.ps1 -Case rtc-smoke
```

[WebRTC.cmake](../cmake/WebRTC.cmake) 让 Host 和 Viewer 依赖 `rtc_bridge` 目标，也可单独执行 `cmake --build --preset win-release --target rtc_bridge`。首次构建会运行 [setup.ps1](setup.ps1)，缓存文件在 `out/rtc/`。重新运行脚本可复核工具和头文件，无需把 SDK 加入系统 PATH。

| 输入 | 锁定值与用途 |
|---|---|
| [WebRTC Build for Windows x86_64](https://github.com/shiguredo-webrtc-build/webrtc-build/releases/tag/m161.8219.0.0) | Shiguredo 的 `m161.8219.0.0` 包，内含 `webrtc.lib`、头文件、`VERSIONS` 和 `NOTICE`。上游提交为 `4861d8c0bf592de7af462ca4f507f86f9f281796` |
| Chromium clang-cl 与 lld-link | `llvmorg-24-init-22876-g87a9299d-3`，匹配 SDK 的 Chromium C++ ABI |
| libc++ 与 buildtools | `9eef546d253af069690a233e59cb7951cbd1a181` 的头文件，搭配 `4713b9cdc3c300a3ce5aed3d490574901ea2fd7f` 的两个配置文件 |
| GN | 沿用 W01 锁定的 `3592282f644d1cad80a621d2789de2b6cf6ce16a`，在 `out/rtc/bridge/` 生成 Ninja 规则 |

[deps.lock.json](../deps.lock.json) 中的 `webrtc_sdk` 单独记录运行版本。[构建规则](BUILD.gn)用 GN 和 Ninja 编译 [bridge.cc](bridge.cc) 和 [h264.cc](h264.cc)，链接预编译的静态库并输出 `flux_rtc.dll`，复制到两个 exe 所在目录。这里没有在本机编译整个上游源码树。初次下载合计约 833 MiB，解压还需额外空间。脚本核对版本、压缩包、库、编译器和选定头文件树的 SHA-256。Gitiles 动态生成的 libc++ 压缩包以展开后的文件树校验。仓库只提交构建规则、代码和锁定值。

默认启用 `BUILD_TESTING`，GN 同时生成 `out/rtc/bridge/rtc_codec_tests.exe`。它使用相同 SDK 的视频帧和编解码器接口，借助[测试后端](../tests/rtc_codec.cc)检查槽位释放、格式、回调、RTP 时间戳、暂停和关键帧请求。硬编码及其控制由 `rate-step` 验证，双向纹理交接和硬解显示由 `rtc-gpu` 验证。

## 调用约定

[flux_rtc.h](flux_rtc.h) 定义唯一导出入口 `flux_rtc_v5`，通过函数表创建和销毁不透明对象。MSVC 应用仅在 `--rtc`、`--rtc-h264` 和 `--rtc-gpu` 模式加载 DLL。请一起更新两个 exe 和 DLL。每个进程一个会话，UI 线程负责轮询和信令。Host 的单独送帧线程先于 PeerConnection 停止。适配层在 WebRTC 信令线程上注销观察者、移除接收端、关闭连接并释放工厂，最后停止信令线程和网络线程。异步 SDP 和统计回调只持有共享消息队列及状态。

- VP8 源按行传入紧密排列的 BGRA。H.264 源用 `push_native` 交接 NV12 纹理槽，应用持有 D3D11 对象。原生帧的最后一个引用在任意线程调用 `release`，归还前禁止覆盖。应用先停止送帧再销毁连接，等待编解码队列退出后才释放回调上下文。
- 编码队列调用 `FrH264::encode`。访问单元的内存由应用持有，适配层验证 SPS、PPS 和切片并在下次编码前复制。软件接收端把解码结果写入适配层分配的 I420 平面。异常在回调内转换成状态码。
- 硬件接收端的 `decode_native` 将解码器的 NV12 数组切片转换至独立的 BGRA 槽，`kNative` 帧带着纹理、槽号和计时记录进入 VideoSink。接收线程只保留最新帧并唤醒 UI。`pull_native` 返回的纹理有效至下次拉取或销毁连接。UI 在此之前复制到本地 GPU 纹理供窗口重绘，最后一个引用调用 `release_native`。硬件模式遇到隐式 I420 转换或缩放即报错。
- W16 在接收端的四个输出槽全部占用时，继续解码本帧以更新 H.264 参考图像，跳过颜色转换和提交。`FR_DECODE_NO_OUTPUT` 对应 `WEBRTC_VIDEO_CODEC_NO_OUTPUT`，不产生新租约。真实解码和设备错误仍会中止。`viewer.json` 的 `pool_drops` 统计由此跳过的帧，`stale_surfaces` 单独统计取得纹理后的过时丢弃。必须使用同一构建的 Viewer 和 `flux_rtc.dll`，旧版 DLL 会将新返回值当作解码错误。[实机验证](../docs/week-16.md)。
- 1080p30 和 1080p60 分别使用 High Level 4.0 和 4.2，均为 `packetization-mode=1`。`SetRates` 分配与应用上限取较小值。暂停时停止提交 NVENC 并通过控制通道发送 `hold`，恢复时发送 `play` 并强制 IDR。显式请求经发送器 `GenerateKeyFrame` 到达编码器。

### 画布输入

仅 `--rtc-gpu` 启用二进制输入。Host 创建两个 DataChannel，Viewer 校验标签、有序性和重传参数。`control` 可靠有序，沿用文本 `ping` / `pong` 握手和暂停、恢复指令。`motion` 无序，`maxRetransmits=0`，仅传 Viewer 发出的绝对位置。两个通道均已打开且握手完成后，应用通过 `send_input` 和 `pull_input` 交换固定 32 字节的消息。`FrInput.motion` 在本地标识通道。授权、布局和跨通道序号检查由应用执行。

控制消息优先交付。接收队列最多 256 条，发送积压达到 8 KiB 时停止接受新的控制消息。控制队列溢出或发送失败会终止会话。移动消息在两端各保留一个待处理位置，发送侧在 `poll` 时等通道缓冲清空再发送，接收侧以第 8～11 字节的小端序号（从 0 计）保留最新位置。任一已建立的通道关闭，适配层即报告断开。

## 重跑 W01 独立小目标

需要 PowerShell 7、MSVC x64 的 Native Tools 环境、Windows SDK 以及 PATH 中的 Ninja。在项目根目录运行。

```powershell
pwsh -NoProfile -File rtc_bridge/probe.ps1 -Fetch
pwsh -NoProfile -File rtc_bridge/probe.ps1
```

第一次加 `-Fetch` 允许下载缺少的文件，来源为 WebRTC 官方 Gitiles 与 [GN 官方预编译包](https://gn.googlesource.com/gn/+/main/README.md#getting-a-binary)。脚本只取三个源码文件、DEPS、许可证、专利说明和 Windows GN。第二条命令全程使用本地缓存。文件和产物位于 `out/rtc/`，不进入版本控制。校验失败时先检查文件来源和锁定值，避免继续运行未知二进制。

脚本按 [deps.lock.json](../deps.lock.json) 选择版本，每次检查各文件 SHA-256，并与 [WebRTC DEPS](https://webrtc.googlesource.com/src/+/9c32e0df59a8c19b7f8d25255da1b9e911fc29fa/DEPS) 中的 depot_tools 和 GN 版本交叉核对。更新时同时复核脚本中的源文件哈希。

## W01 实测记录

| 项目 | 结果 |
|---|---|
| WebRTC | `9c32e0df59a8c19b7f8d25255da1b9e911fc29fa` |
| depot_tools | `5155865cca5e79641f6f1c731279a428e2aa1b63`，仅核对版本，本次小目标不依赖它 |
| GN | `2675 (3592282f644d)`，提交 `3592282f644d1cad80a621d2789de2b6cf6ce16a` |
| 编译环境 | MSVC 19.44.35230 x64、Windows SDK 10.0.26100.0、Ninja 1.11.1.git.kitware.jobserver-1，`/std:c++20 /O2 /EHsc` |
| 生成和编译 | `gn gen build --check` 生成一个本地目标，`ninja -C build rtc_probe` 编译两个翻译单元并链接成功 |
| 运行 | `rtc_probe.exe` 返回 0。离线重复执行通过，单独测试错误 GN 包校验值时脚本以非零状态退出 |

[probe.cc](probe/probe.cc) 用上游 `byte_io.h` 检查 90 kHz 时钟下 60 fps 的 1,500 tick 增量与网络字节序，调用未经修改的 `exp_filter.cc` 验证指数平滑和重置。正常输出包含 `PASS: WebRTC byte_io and ExpFilter (isolated sources only)`。这一步没有创建网络连接，也没有验证媒体收发、编解码适配或完整静态库的链接。

## 可选的 W01 上游源码构建复试

W01 另以锁定版上游 [根 .gn](https://webrtc.googlesource.com/src/+/9c32e0df59a8c19b7f8d25255da1b9e911fc29fa/.gn#9) 和 BUILD.gn 运行 `gn gen`。稀疏源码目录缺少 `//build/dotfile_settings.gni`，GN 在第 9 行导入处退出，状态码 1。该文件由 Chromium 的 build 依赖提供。小目标的自定义构建规则仅用于隔离验证，不能替代上游依赖同步。

以下命令保留给需要复试 W01 版本的开发者，**未在 W04 构建中执行**。请在安装好完整 [Windows 编译环境](https://chromium.googlesource.com/chromium/src/+/main/docs/windows_build_instructions.md) 的新 PowerShell 7 会话，从项目根目录开始。此步骤按照 [WebRTC 原生构建说明](https://webrtc.github.io/webrtc-org/native-code/development/) 使用 depot_tools 与上游 GN 工具链，首次同步需要多 GB 下载。使用新的独立检出目录，避免覆盖已有开发环境。

```powershell
$pin = (Get-Content -Raw deps.lock.json | ConvertFrom-Json).webrtc
$work = Join-Path $PWD 'out/rtc/upstream'
New-Item -ItemType Directory -Path $work -ErrorAction Stop | Out-Null
Set-Location $work
git clone https://chromium.googlesource.com/chromium/tools/depot_tools.git
git -C depot_tools checkout --detach $pin.depot_tools_revision
if ($LASTEXITCODE -or (git -C depot_tools rev-parse HEAD) -ne $pin.depot_tools_revision) { throw 'Check depot_tools' }
$env:DEPOT_TOOLS_UPDATE = '0'
$env:DEPOT_TOOLS_WIN_TOOLCHAIN = '0'
$env:Path = "$work\depot_tools;$env:Path"
gclient config --name=src https://webrtc.googlesource.com/src.git
gclient sync --no-history --revision "src@$($pin.revision)"
if ($LASTEXITCODE -or (git -C src rev-parse HEAD) -ne $pin.revision) { throw 'Check WebRTC sync' }
Set-Location src
New-Item -ItemType Directory -Path out/Flux -ErrorAction Stop | Out-Null
Set-Content -Path out/Flux/args.gn -Encoding ascii -Value @(
    'is_debug = false', 'target_cpu = "x64"', 'rtc_include_tests = false', 'rtc_build_examples = false'
)
gn gen out/Flux
if ($LASTEXITCODE) { throw 'Check upstream GN configuration' }
autoninja -C out/Flux rtc_base:rtc_numerics
if ($LASTEXITCODE) { throw 'Check upstream numeric library' }
autoninja -C out/Flux webrtc
if ($LASTEXITCODE) { throw 'Check upstream webrtc target' }
```

先确认上游 [rtc_numerics](https://webrtc.googlesource.com/src/+/9c32e0df59a8c19b7f8d25255da1b9e911fc29fa/rtc_base/BUILD.gn) 及 [webrtc](https://webrtc.googlesource.com/src/+/9c32e0df59a8c19b7f8d25255da1b9e911fc29fa/BUILD.gn#545) 均可编译。该版本与 W04 的 SDK 独立锁定，替换前需要核对工具链、API 和 ABI 并重跑整个 [rtc-smoke 场景](../tools/rtc-smoke.ps1)。
