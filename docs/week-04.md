# 第 4 周 · WebRTC 本机回环

Host 和 Viewer 在同一台 Windows 11 电脑上独立运行。**10 次新建会话全部通过**，Viewer 合计收到 233 帧、10 次控制应答。每一轮的两个进程都从 WebRTC 视频统计中查到已选中的 `127.0.0.1` UDP 主机候选对，端口交叉匹配。

[逐轮 CSV](samples/rtc-smoke.csv) · [原生适配层构建](../rtc_bridge/README.md) · [开发计划](roadmap.md)

![Viewer 显示第 30 帧，状态栏可见只读连接、UDP 回环、控制应答与首帧时间](images/rtc-viewer.png)

图中是第 1 轮的 Viewer。画面右上角的编号来自 Host 写入的像素，底部的接收数来自解码回调。两者在这张图中都为 30，发生丢帧时可能不同。窗口大小会影响预览缩放，传输分辨率固定为 1280 × 720。

## 如何复现

按[首页](../README.md)构建，使用交互式 Windows 桌面和 PowerShell 7.2+。先跑信令测试和全部回归，再启动双进程场景。

```powershell
ctest --preset win-release -R "signaling|candidate|session_state" --no-tests=error
ctest --preset win-release --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case rtc-smoke
```

手动演示时，在两个终端分别运行 `Host.exe --rtc demo` 和 `Viewer.exe --rtc demo`。Host 可以先打开等待，Viewer 会查找同名会话约 10 秒。会话名可用 1 到 96 个英文字母、数字、短横线或下划线。

关闭任一端，留下的窗口应清空视频、候选对、应答和计数并显示“已断开”。单独重启对端时，原窗口仍然保持断开。按 `Esc` 退出旧窗口，再重新启动两端即可建立新会话。

![Host 退出后，Viewer 清空视频和连接指标并提示会话已断开](images/rtc-disconnected.png)

## 建连耗时

测试环境为 Windows 11 Pro x64 build 26300、GeForce RTX 3060、驱动 610.88、MSVC 19.44.35230、Release。WebRTC 使用 [M161 预编译静态库](https://github.com/shiguredo-webrtc-build/webrtc-build/releases/tag/m161.8219.0.0)，由 GN 和 Ninja 在本机编译适配层。测试画布种子 1337，目标 30 fps，发送端初始码率 4 Mbps，上限 6 Mbps。

| Viewer 计时终点 | 最小值 | p50 | p95 |
|---|---:|---:|---:|
| 首次观察到 PeerConnection 连接成功 | 212.914 ms | 232.924 ms | 281.367 ms |
| 应用首次取出解码后的 BGRA 图像 | 279.304 ms | 295.576 ms | 343.448 ms |
| 视频、回环候选对和控制通道全部通过验证 | 361.919 ms | 375.823 ms | 429.856 ms |

计时从 Viewer 进入 RTC 会话、创建窗口前开始，使用本机 QPC。三个时间点均相对同一个起点，不能相加。首帧包括找寻 Host、协商和解码，截止于把图像交给面板之前。面板显示画面还需等到验证通过。统计请求间隔约 150 ms。持续播放的逐帧延迟和屏幕发光时间均未测量。

[测试脚本](../tools/rtc-smoke.ps1)每轮启动全新的两个进程，交替变换启动和关闭顺序。第 1、2 轮等双方至少 30 帧后保存面板截图，其他轮在双方就绪后再等待约 450 ms。各轮时长不同，累计帧数只说明有持续媒体输出。每列耗时独立排序，按最近秩法取第 5 和第 10 个样本，10 轮的 p95 等于最大值。样本量有限，首次加载和其他负载会影响耗时。

## 如何确认传输路径

1. **信令隔离。** 使用当前登录会话可访问的独立命名管道 `\\.\pipe\FluxStream.Signal-<name>`。16 字节消息头包含长度、版本、类型、MID 长度、媒体行号和会话号。只传 offer、answer、增量 ICE 和停止通知。SDP 最多 64 KiB，单条候选最多 2048 字节。远端描述尚未应用时暂存候选，单会话最多接收 64 条，拒绝过期、越界及重复消息。
2. **限制回环。** 网络管理器只提供 IPv4 回环地址，关闭 TCP、STUN 和 TURN。收发双方都检查 SDP 内嵌候选和增量候选，只允许 `127.0.0.1` 的 UDP host 候选。SDP 可用 `0.0.0.0` 作未定地址占位符，不能用作 ICE 候选。
3. **实际编解码。** Host 在独立线程离屏绘制测试画布，每帧完整读回一次 BGRA，用 libyuv 转为 I420 后交给 libvpx VP8 编码。视频经 SRTP 和 UDP 回环到达 Viewer。Viewer 只取最新解码图像并校验其中的帧号与 CRC。Host 的“提交帧数”统计送给 WebRTC 的输入，Viewer 的“接收帧数”统计解码回调，两者都可能与上一次 RTP 统计采样不同。
4. **验证选中的候选对。** [适配层](../rtc_bridge/bridge.cc)从有帧数和字节数的视频 RTP 流追踪 `codec_id` 和 `transport_id`，再按 `selected_candidate_pair_id` 找到本地和远端候选。要求 VP8、DTLS 已连接、存在 SRTP 密码套件、候选对状态为 `succeeded`，两侧都满足回环策略。脚本交叉核对双方端口和候选数量。字段见[该版原生统计定义](https://webrtc.googlesource.com/src/+/4861d8c0bf592de7af462ca4f507f86f9f281796/api/stats/rtcstats_objects.h)和 [W3C WebRTC Stats](https://www.w3.org/TR/webrtc-stats/)。
5. **控制应答。** Viewer 经 `control` DataChannel 发一次 `ping`，Host 回一次 `pong`。双方检查消息内容和原生收发计数。只有上述检查全部通过，面板才进入“已连接 · 只读”。

## 异常与回归

| 检查 | 实测结果 |
|---|---|
| 信令、候选和状态机 | 3 项专项测试及全部 16 项 CTest 均通过。新目录复用依赖压缩包，重新解压、校验、生成和编译后也通过 16 项 |
| 单边重启 | 交互模式分别重启 Host、Viewer，检查旧窗口标题仍为“已断开”。检查了两个方向的断开面板截图 |
| 格式错误、发送部分信令后停顿、缺少 Host | Viewer 分别报告 `invalid_signaling`、`signaling_io_timeout`、`signaling_timeout`，均返回 1，未写就绪文件，未记录有效候选对 |
| 界面停顿 | 独立测试副本里暂停 Host 的 UI 线程 4.2 秒，Viewer 在 4.8 秒观察期内多解出 146 帧。用于模拟拖动窗口时的阻塞，未把暂停逻辑放进正式构建 |
| 原有硬件视频链路 | `local-video -Seconds 15` 跑出 720p 30.026 fps 和 1080p 30.162 fps，三次重启均恢复第 454 帧。`tests/viewer.ps1` 验证意外断开和 16 个色块，最大通道误差 3 |

## 本地产物与范围

每次在 `runs/<run_id>/` 生成环境清单 `manifest.json`、逐轮表 `trials.csv` 和汇总 `metrics.json`。每个编号目录的 `host.json` 和 `viewer.json` 保存退出原因及最后一份传输统计。临时端口仅供本地核对。公开 CSV 省略端口、机器标识和工具路径。诊断报告不写入原始 SDP、ICE 凭据或候选行。

本周验证的是只读测试源和控制应答，不采集用户桌面、麦克风或键鼠。软件 VP8 路径有整帧回读。第 3 周的 [NVENC 和 D3D11VA 管道演示](week-03.md)独立保留，GPU H.264 接入 WebRTC 安排在第 5–6 周。
