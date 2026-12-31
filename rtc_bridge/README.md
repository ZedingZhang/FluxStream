# WebRTC 构建探查

**W01 已在 Windows x64 编译并运行两个上游组件。完整的 libwebrtc 和 PeerConnection 仍待 W04 验证。** 此处的独立 GN 目标不进入 Host、Viewer 的 CMake 构建。

## 重跑小目标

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

## W04 复试完整上游构建

本次另以锁定版上游 [根 .gn](https://webrtc.googlesource.com/src/+/9c32e0df59a8c19b7f8d25255da1b9e911fc29fa/.gn#9) 和 BUILD.gn 运行 `gn gen`。稀疏源码目录缺少 `//build/dotfile_settings.gni`，GN 在第 9 行导入处退出，状态码 1。该文件由 Chromium 的 build 依赖提供。小目标的自定义构建规则仅用于隔离验证，不能替代上游依赖同步。

以下命令供完整构建时复试，**本次未执行**。请在安装好完整 [Windows 编译环境](https://chromium.googlesource.com/chromium/src/+/main/docs/windows_build_instructions.md) 的新 PowerShell 7 会话，从项目根目录开始。此步骤按照 [WebRTC 原生构建说明](https://webrtc.github.io/webrtc-org/native-code/development/) 使用 depot_tools 与上游 GN 工具链，首次同步需要多 GB 下载。使用新的独立检出目录，避免覆盖已有开发环境。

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

先确认上游 [rtc_numerics](https://webrtc.googlesource.com/src/+/9c32e0df59a8c19b7f8d25255da1b9e911fc29fa/rtc_base/BUILD.gn) 及 [webrtc](https://webrtc.googlesource.com/src/+/9c32e0df59a8c19b7f8d25255da1b9e911fc29fa/BUILD.gn#545) 均可编译，再以两个独立进程验证 VP8、DataChannel 和实际选中的回环候选对。后续验收见[第 4 周开发计划](../docs/roadmap.md)。
