# 第 5 周 · WebRTC 硬编码与码率控制

**在同一台 RTX 3060 电脑上，Host 经 WebRTC 发送 1080p30 H.264，Viewer 解码收到 500 帧。** 发送端整帧 CPU 回读、ToI420、缩放、纹理池丢帧和退出后未归还槽位均为 0。Viewer 使用 FFmpeg 软件解码。硬解与显示延迟留到第 6 周验证。

[逐秒码率和队列](samples/rtc-rate-seconds.csv) · [关键帧时间线](samples/rtc-keyframes.csv) · [适配层](../rtc_bridge/README.md) · [开发计划](roadmap.md)

![上限从 8 降到 2 再恢复到 4 Mbps，每秒输出随之下降和回升，暂停期间没有输出](images/rtc-rate-step.svg)

## 实测结果

Windows 11 Pro x64，GeForce RTX 3060，驱动 32.0.16.1088，NVENC API 13.0，WebRTC M161，Release 构建。两个进程只交换自绘测试画布，种子 1337。每个非暂停的完整秒窗口均产出 30 帧。

| 应用上限 | 稳态窗口 | NVENC 平均目标 | H.264 平均输出 | 各秒提交前排队 p95 的最大值 |
|---|---:|---:|---:|---:|
| 8 Mbps | 4 秒 | 7.340 Mbps | 3.485 Mbps | 0.698 ms |
| 2 Mbps | 3 秒 | 1.915 Mbps | 1.914 Mbps | 0.927 ms |
| 4 Mbps | 3 秒 | 3.985 Mbps | 3.338 Mbps | 0.958 ms |

图和 CSV 以每次指令为起点，按编码完成时间统计完整的 1 秒窗口。表中两个码率均值去掉每档第一秒，排队一列保留切换时的第一秒。末尾不足一秒的部分没有柱子。输出取 NVENC 返回的访问单元总字节数乘 8，不含 RTP、SRTP 和 UDP 开销。每秒的目标值取该秒所有帧的实际设置均值。8 Mbps 档下这幅画布只用到约 3.49 Mbps，测量文字保真时仍需匹配**实际输出**。

| 事件 | 本次观察 |
|---|---|
| 连接 | Viewer 从启动会话到首次取到解码图像 311.335 ms，含信令与建连。双方确认 DTLS/SRTP、UDP 回环主机候选对、端口交叉匹配和控制应答 |
| 显式请求 IDR | 发出请求后 12.938 ms 完成第 80 帧，编码回调标记为关键帧 |
| 限速与恢复 | 19 次 `SetRates`，12 次 NVENC 重配置。两次改上限后首次应用新参数的帧号分别为 161 和 294 |
| 暂停 | 持续 3415.551 ms，连续 3 个整秒窗口产出 0 帧。控制通道保持连接 |
| 恢复 | 46.419 ms 后产出首个 IDR，源帧号 529。Viewer 最终从图像像素读出帧号 603 |
| 结束 | Host 共生成 604 个源帧，NVENC 输出 501 个访问单元，Viewer 收到 500 帧，双方各记录 10 个 IDR。Viewer 主动退出，Host 报告对端关闭 |

两个关键帧响应时间从 Host 接受操作算到 NVENC 完成输出。`queue_p95_us` 从原生帧交给 WebRTC 前的时间戳算到调用 NVENC 提交前，含期间的队列等待、重配置及纹理拷贝提交开销。`peak_leases` 是提交时采样的最大在用纹理槽数，本次各活动窗口均为 1。以上口径都不含 Viewer 的渲染或显示等待。

图和 CSV 的零点是 Host 首次完成连接验证的时刻。首个 IDR 在此之前 127.604 ms 已输出，见时间线首行。图中白点只画零点之后的 IDR。暂停期间源帧号继续增加，因此帧号跳跃不直接代表网络丢包。关闭时编码、RTP 统计和接收回调在不同位置停止计数。

## 如何复现

按[首页](../README.md)构建，在可交互的 Windows 桌面运行。

```powershell
ctest --preset win-release -R "native_frame|h264|rate_change|keyframe" --no-tests=error
ctest --preset win-release --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case rate-step
```

脚本创建独立目录，等两个进程都完成回环验证，再向本次测试的 Host 窗口发送按键。`runs/<run_id>/` 下的 `host-commands.csv` 和 `encoded.csv` 记录 QPC 时间和逐帧参数。`nvenc.json` 记录设备能力，`host.json`、`viewer.json` 记录实际传输与退出状态。`metrics.json` 汇总结果。只提交程序自己的截图与两份汇总 CSV。

手动演示时，在两个终端分别启动 `Host.exe --rtc-h264 demo` 和 `Viewer.exe --rtc-h264 demo`。点击 Host 后，按 `1`、`2`、`3` 选择 8、2、4 Mbps，按 `R` 请求 IDR，空格暂停或恢复，`Esc` 退出。手动启动时也可在会话名之后加已存在的空目录，再加 `--snapshot` 保存面板截图。

![Host 第 30 帧时显示码率上限 8 Mbps，实际目标 6.28 Mbps，转为 I420 次数为 0](images/rtc-h264-host.png)

![Viewer 解码并显示带有 CAD、代码、表格及源帧号的自绘测试画布](images/rtc-h264-viewer.png)

## 如何判定链路正确

1. **协商与码流。** 本周固定 H.264 High Level 4.0，`profile-level-id=640028`，`packetization-mode=1`。适配层检查解析后的远端 SDP、选中 RTP 编解码器的参数和实现名。发送前解析实际 SPS，核对尺寸与等级，检查 IDR 前有 SPS 和 PPS，切片类型与回调标志一致。格式不匹配时会话失败。需要 VP8 时手动把两端都切到 `--rtc`。
2. **纹理与回调。** GPU 把 BGRA 转成 NV12，复制到四个纹理槽之一。`kNative` 帧的最后一个引用释放后才可复用。编码器等待当前帧的异步完成事件，再复制压缩数据交给 [WebRTC 编码回调](https://webrtc.googlesource.com/src/+/4861d8c0bf592de7af462ca4f507f86f9f281796/api/video_codecs/video_encoder.h)，保留 RTP 时间戳。零整帧回读只描述发送端，GPU 内部拷贝和接收端软件解码仍有成本。
3. **码率与暂停。** 每帧取应用上限和 WebRTC 已调整分配值中的较小值。目标变化时等上一帧完成，调用 [NvEncReconfigureEncoder](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-video-encoder-api-prog-guide/index.html#reconfigure-api) 更新码率和 VBV。显式零目标停止编码。手动暂停还会发送 `hold`，恢复时发送 `play`，首个有效帧强制 IDR。Viewer 清空旧画面，收到新帧后恢复直播状态。
4. **验收检查。** 脚本逐行核对目标变化和重配置标记，检查降速及回升阶段都发生实际重配置、稳态目标和有效输出都先降后升。显式请求和恢复后的 IDR 必须在 1 秒内输出。Viewer 要读出恢复之后的图像标记，退出后所有槽位必须归还。

## 回归与边界

- 以第 4 周提交 `f8cd28c` 为基线。计划复查覆盖 W05 的原生帧、编码回调、码率和 IDR。代码复查后补测了显式零目标、丢弃下一帧时保留关键帧请求，以及首次配置 CTest 的行为。
- 默认构建的 20 项 CTest 全部通过，包括 4 项 WebRTC 编码专项。用同一份源码和已核对哈希的依赖缓存独立构建，再次通过 20 项。关闭 `FLUXSTREAM_RTC` 后通过其余 16 项。
- VP8 回环 10/10，重启两端及三种信令异常通过。管道 720p30 短测、3 次 Viewer 重连、1080p30 探测、颜色与意外断开、硬编码探测和 QP 区域互换均通过。
- 混用 VP8 与 H.264、无法写入编码记录、适配层缺失或版本不符均返回明确错误。用副本模拟目标码率恒定且切档时未重配，验收脚本拒绝该记录。
- `rtc-gpu`、D3D11VA 接入 WebRTC、1080p60 和管道对照仍待 W06。快速滚动后观察积压的人工验收保留未勾选。
