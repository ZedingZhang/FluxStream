# FluxStream 本机演示包

在制作包的 Windows 11 x64 电脑上解压到一个新目录。运行需要交互式桌面、PowerShell 7.2 以上、Microsoft Visual C++ x64 运行库、支持 NVENC API 13.0 及 H.264 动态码率的 NVIDIA 驱动和显卡，以及 Windows Graphics Capture、D3D11VA 硬解支持。实时演示不调用 Python、编译器或网络下载器。

## 启动与授权

只打开自己从可信源构建的包。可用 `Get-FileHash .\FluxStream.zip` 与打包时另存的 SHA-256 比对，AI 版将文件名改为 `FluxStream-AI.zip`。完整解压，在解压目录用 PowerShell 运行。

```powershell
pwsh -NoProfile -File .\Start-FluxStream.ps1 -VerifyOnly
pwsh -NoProfile -File .\Start-FluxStream.ps1
```

1. 启动前会核对清单里的文件。默认开两个独立进程，传输 1080p60 H.264，AI 关闭。Host 只采集程序生成的画布。WebRTC 媒体走本机 UDP 回环，不需远程账号或外部服务器。
2. 等待两个窗口显示“已连接 · 只读”。在 Host 按 F8 后可在 Viewer 点击、拖动、键入 `183.50 mm`，观察动作编号和响应时间。控制仅限测试画布。再次按 F8 撤销。Viewer 失焦或断开时清空按键状态。
3. 在 Host 按 1、2、3 分别设置 8、2、4 Mbps 编码上限。按空格暂停或恢复，恢复后需要重新授权。按 Esc 或关闭任一端可断开。关闭两个窗口，再运行启动命令会创建新的只读会话。

AI 版可显式启用文字区编码。首次运行可能需要等待模型加载。Host 按 F7 切换，按 2 查看低带宽效果。引擎针对本机生成，更换显卡或运行环境时重新导出。

```powershell
pwsh -NoProfile -File .\Start-FluxStream.ps1 -AI -Fps 30
```

如果验包失败，请从原始构建重新打包，避免混用不同版本的程序、DLL 和模型。若连接失败，先确认桌面已解锁、系统运行库及 NVIDIA 驱动已安装，关闭两端后运行 `.\Host.exe --diagnose`。若首帧前断开，保留启动输出并检查同一时段的显卡驱动事件。项目在这台测试机上观察过两次首帧前断开，原因仍在排查。CPU 软件回退不能用来验证硬件性能。

## 查看实测与复现

下列文件是项目实测记录，画布与文档均为合成数据。它们不会随本次启动更新。

| 文件 | 打开方式与内容 |
|---|---|
| `fluxstream-demo.mp4` | 用视频播放器观看 90 秒无声演示，包括操作回放、同帧对比、识别失误和超时回退 |
| `soak.html` | 用本地浏览器检查第 12 周的 30 分钟长测，查看逐秒帧率、进程内存、显存和重连 |
| `quality-final.html` | 用本地浏览器切换第 11 周独立测试的码率、帧率及轮次，保留原图识别误差和背景损失超标记录 |
| `quality-final.png` | 放到原始尺寸，核对同帧文字 |

制作包时从[项目仓库](https://github.com/ZedingZhang/FluxStream)的根目录，在已配置的 x64 Developer PowerShell 中运行。需要 Visual Studio 2022 的 C++ 桌面工具、Windows SDK、CMake 3.23 以上和 Ninja。首次构建按依赖清单下载 SDK。

```powershell
cmake --preset win-release -DFLUXSTREAM_RTC=ON
cmake --build --preset win-release
pwsh -NoProfile -File tools/package.ps1
pwsh -NoProfile -File tools/demo/test-package.ps1
```

制作 AI 版前按仓库 `ml/README.md` 配置 CUDA、TensorRT 和模型依赖，启用 `FLUXSTREAM_TENSORRT=ON`，用 `python -m ml.export out/models/text-roi-v1` 在目标机导出并验证引擎。给打包与验包命令都加 `-IncludeAI`。按仓库说明运行 `pwsh -File tools/lab.ps1 -Case quality-final` 可从冻结的 `presets/text-roi-test.csv` 重新生成文档、编码及评分。实时画布由 Host 使用种子 1337 自行生成。

## 依赖与使用范围

`manifest.json` 记录每个载荷文件的 SHA-256、WebRTC 提交、FFmpeg 版本及可选引擎信息。清单用于发现缺件和损坏，可信来源需自行确认。版本锁定信息见 `deps.lock.json`。本地 ZIP 仅供制作包的电脑演示，避免将依赖二进制、引擎或用户会话记录上传到公共仓库。

- `notices/WebRTC-NOTICE.txt` 和 `WebRTC-VERSIONS.txt` 来自构建桥接 DLL 的 SDK。
- `notices/FFmpeg-LICENSE` 和 `FFmpeg-README.txt` 来自共享库压缩包，附构建配置与对应源码地址。
- `notices/NVENC-header.txt` 仅涵盖编译时使用的 NVENC 头文件。驱动由系统提供。
- AI 版另附 `notices/CUDA-LICENSE.txt`、`TensorRT-Acknowledgements.txt` 和 `TensorRT-Readme.txt`，TensorRT 的许可协议链接见其 Readme。
