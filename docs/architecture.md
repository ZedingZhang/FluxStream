# FluxStream 技术设计

**单机双进程远程桌面原型 · Windows 11 · NVIDIA NVENC**

在同一台电脑上打开两个独立程序。Host 显示滚动代码、中文表格和 CAD 尺寸标注，Viewer 接收压缩视频。用户在 Viewer 点击、拖动、键入，Host 的测试画布响应。把视频预算从 8 Mbps 降到 2 Mbps，切换普通编码、边缘检测和 AI 三种策略，检查小数点、负号、括号和汉字笔画能否保留。最后导出同一帧的原图、解码图、局部放大图和延迟分布。

> 第一个技术决策是把 AI 放到发送端。文字位置由模型判断，像素仍由原图编码，接收端不需要模型。先让手工指定的文字区域取得可测收益，再投入训练。本文给出设计目标与实验参数。已有的实测记录包括[采集与预览](week-01.md)、[硬编码与局部画质](week-02.md)、[双进程本机视频](week-03.md)、[WebRTC 回环](week-04.md)、[WebRTC 硬编码与码率控制](week-05.md)、[WebRTC 硬解与帧延迟](week-06.md)、[画布操作回放](week-07.md)、[低码率文字评分](week-08.md)、[模型选参](week-09.md)、[实时推理](week-10.md)、[独立测试集对照](week-11.md)和[稳定性与演示包](week-12.md)。

配套的[单人开发计划](roadmap.md)给出 12 周里程碑、首周日程、风险和逐项验收。

## 1. 产品边界与成功标准

| 场景 | 操作与设置 | 首版通过条件 |
|---|---|---|
| 基础演示 | 同机 Host + Viewer，720p30，持续运动 | 3 分钟无崩溃、花屏或画面递归，重启 Viewer 后可恢复 |
| 性能基线 | 同机 WebRTC，1080p60，8 Mbps，AI 关，持续滚动 | 目标每秒 ≥57 个不同帧，采集到提交 p50 ≤35 ms、p95 ≤50 ms。若未达标保留 1080p30 可演示版 |
| 操作闭环 | 在 Viewer 触发 200 次带序号的点击，Host 改变色块并显示响应序号 | 全部动作只执行一次，按键无残留，事件到首个响应帧提交 p95 争取 ≤85 ms |
| 低带宽画质 | 1080p30，2 / 4 Mbps，原生分辨率解码，固定脚本 | 与最强非 AI 基线相比，2 Mbps 下字符错误率相对降低 ≥10%，非文字区 SSIM 下降 ≤0.01，AI 带来的 p95 增量 ≤3 ms |
| 资源稳定性 | 同卡同时采集、编码、推理、解码、显示 30 分钟 | 无 GPU 设备丢失、无无限排队，预热后最后 5 分钟与最初 5 分钟相比，进程专用内存均值增加 <50 MiB，并记录显存曲线 |

建议使用 Windows 11、支持 H.264 编解码和 GPU 推理的 NVIDIA 显卡及 1080p 显示器。遇到多显卡或虚拟显示适配器时，记录 DXGI Adapter LUID，核对实际编码、CUDA 与渲染设备。文中的 100 Hz 刷新率用于说明采样节奏。

第一版只在本机交互式桌面运行，使用单路 8-bit SDR、H.264 4:2:0。只控制自有测试画布。可选只读分享用户明确选择的普通窗口。暂缓公网穿透、账号服务、无人值守、文件剪贴板、HDR、多显示器和 4K。真实双机远控排在此版本之后。

## 2. 一帧如何从 Host 到达 Viewer

```text
Host.exe                                              Viewer.exe
自绘窗口 / 经选择的窗口                              键鼠事件、统计面板
      │ WGC                                                │
      ▼                                           WebRTC DataChannel
D3D11 自有 BGRA 纹理池 ◄── 测试画布更新 ◄───────────────────┘
      ├─ 每 100 ms 取样 → 缩小亮度图 → TensorRT → 最新有效 QP 图
      ▼                                              │
NVENC H.264 ◄─────────────────────────────────────────┘
      │ 压缩帧
      └── libwebrtc → SRTP / UDP 本机回环 → libwebrtc
                                               │
                                  FFmpeg D3D11VA 硬解
                                               │
                                  D3D11 合成 → Present
```

**数据必须真正经过编解码。** 两个程序分别创建设备和时钟记录器，不通过共享显存直接交付原始画面。命名管道用于本地信令。早期调试可经独立管道发送带长度的压缩帧，后续作为隔离传输问题的对照，不参与 WebRTC 成绩。

### 技术选择及替代路径

| 部位 | 默认选型 | 选择依据和备用方案 |
|---|---|---|
| 客户端 | C++20、CMake、Ninja、Win32 窗口 + D3D11 | 先掌握呈现时机。后续可用 Qt 实现控制面板，视频表面不经 QImage 每帧复制 |
| 采集 | Windows Graphics Capture，简称 WGC | 指定 Host 的 HWND，避免单屏递归。双机全屏时再评估 DXGI Desktop Duplication |
| 编码 | NVIDIA Video Codec SDK 的 NVENC 原生接口 | 可直接控制纹理注册、码率重配和逐宏块 QP。FFmpeg 负责接收硬解、离线检查和软件对照 |
| 传输 | 原生 libwebrtc PeerConnection，单视频流 | 复用分包、拥塞控制、节奏控制和重传。先以 VP8 软件编码验证连通性，独立保留本地压缩流诊断模式 |
| 解码 | FFmpeg D3D11VA，AV_PIX_FMT_D3D11 | 与渲染复用同一设备。失败时软解上传仅供定位，报告明确标注 |
| AI | PyTorch 训练 → ONNX → TensorRT FP16 | 轻量文字分割，异步更新编码参数。模型不可用时退回边缘算法或均匀编码 |

### 构建与早期风险

主程序用 CMake Presets 固定 x64 Release 与 RelWithDebInfo。第 1 周同时检查 Windows SDK、C++/WinRT、GPU 驱动、Video Codec SDK API 版本、FFmpeg 解码器、Python 及可用空间。AI 阶段再锁定兼容的 CUDA、TensorRT、PyTorch、ONNX opset。把具体版本、提交号、编译参数和 GPU LUID 写入每份实验清单。

W04 的 [rtc_bridge](../rtc_bridge/README.md) 由 GN 和 Ninja 用 Chromium clang-cl、libc++ 编译，链接固定版本的 [libwebrtc M161 预编译静态库](https://github.com/shiguredo-webrtc-build/webrtc-build/releases/tag/m161.8219.0.0)。CMake 构建的 MSVC 程序通过 C ABI 使用不透明句柄、轮询和显式释放函数。模块之间只传定长数据和借用的缓冲区，不跨边界传 STL、异常或转移堆内存释放责任。若要从上游源码重建库，另需按[原生构建说明](https://webrtc.github.io/webrtc-org/native-code/development/)同步完整工具链。W05 的 Host 和 W06 的 Viewer 分别由自己的纹理池持有 COM 引用，适配层仅借用纹理，最后一个原生帧引用释放时归还槽位。

## 3. 采集、编码和渲染

### 3.1 采集正确性

1. Host 自绘无边框测试窗口，场景带已知文字、运动轨迹和可校验帧号。通过 [CreateForWindow](https://learn.microsoft.com/en-us/windows/win32/api/windows.graphics.capture.interop/nf-windows-graphics-capture-interop-igraphicscaptureiteminterop-createforwindow) 选择它，禁采鼠标，测试光标由画布根据远端输入绘制。
2. 调用 [CreateFreeThreaded](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.direct3d11captureframepool.createfreethreaded) 建立双缓冲 WGC 帧池。回调只发通知，由 D3D 线程取最新帧。归还捕获帧前，将有效区域复制到程序自己的 BGRA8 纹理槽。不能在归还后继续读原始 Surface。[微软帧处理说明](https://learn.microsoft.com/en-us/windows/apps/develop/media-authoring-processing/screen-capture#process-capture-frames)
3. 以 ContentSize 为准。尺寸变化时丢弃过渡帧，释放借用的帧，重建帧池，更新布局版本，清空旧 AI 结果。源窗口最小化或无有效尺寸时暂停，恢复时强制关键帧。固定编码画布，等比缩放加黑边。窗口关闭则停止采集，禁止自动改抓整个桌面。
4. 100 Hz 桌面转 60 fps 时按 `t0 + n × 1/60 s` 调度，截止时只取最新帧。若每次都从上一帧重新等待 16.67 ms，10 ms 刷新间隔可能使输出跌到 50 fps。性能测试用持续运动源。为静止桌面保留最近一张自有完整纹理，重连、恢复或收到关键帧请求时用新媒体时间戳重编码为 IDR。重发不计入不同内容帧数，停止分享时清空缓存。

单屏演示可将 1080p 的 Host 画布放在后面，Viewer 用小窗口或切换显示。先用遮挡测试确认源仍更新。并排讲解时用两块缩小预览，评测时保存解码后的原始尺寸截图，在 1∶1 像素放大镜中看小字。若窗口尺寸、DPI 或最小化改变内容，使用离屏确定性回放完成同源画质测试，单列真实 WGC 结果。

### 3.2 GPU 内存和排队

| 资源 | 容量起点 | 处理规则 |
|---|---:|---|
| 采集到编码的待选帧 | 1 | 新帧覆盖尚未提交的旧帧，记录覆盖次数。无空闲槽时跳过本次采样 |
| NVENC 输入、输出、完成事件 | 各 4 个 | 按完成通知归还。4 个资源槽不代表排队 4 帧 |
| AI 取样纹理 | 2 个，推理在途最多 1 次 | 忙时跳过本次推理，主线继续编码 |
| 解码到渲染 | 1 个已解码待显示帧 | 过时画面可替换。不要任意丢已编码的参考帧 |

每进程以一个线程串行管理 D3D11 immediate context。NVENC 的提交与完成等待分开，按 SDK 约束同步同一设备上的调用。状态从 `Free → Copied → Submitted → Completed → Free`，直到设备和所有引用均完成才重用纹理。首版用串行路径确认正确性，再对照异步事件。停机时先停采集和新推理，排空编码器，释放映射与注册，最后释放设备。

单张 1080p BGRA 图约 7.91 MiB，60 fps 全帧回读约 475 MiB/s，若再上传还要再走一次。热路径允许 GPU 内复制，以及压缩帧、统计和小型 QP 表进入 CPU。禁止用“零拷贝”概括所有步骤。记录完整回读次数、字节数和 GPU 时间，调试截图另算。

### 3.3 NVENC 参数起点

- 首先枚举支持的编码格式、配置、输入格式，检查版本并做 10 秒试编。BGRA8 直接输入时按 [NVIDIA D3D11 示例](https://github.com/NVIDIA/video-sdk-samples/blob/master/nvEncBroadcastSample/nvEnc/nvCodec/nvEncoder/NvEncoderD3D11.cpp) 对应 `NV_ENC_BUFFER_FORMAT_ARGB`。再比较 D3D11 VideoProcessor 显式转 NV12 的耗时与清晰度。正式实验固定同一路径，检查 BT.709、有限范围和 VUI 一致性，用灰阶和彩条验证无偏色或黑位压缩。
- H.264 逐行，低延迟或超低延迟调优，P3 起测，CBR，`frameIntervalP=1`，关闭 B 帧和 lookahead。初始 IDR 周期约 2 秒，首帧、重连、明确的关键帧请求触发 IDR 并提供 SPS/PPS。对照更长 GOP 对静态文字、丢包恢复和峰值码率的影响。
- VBV 先试 1 帧与 2 帧预算。2 Mbps / 30 fps 对应每帧平均约 66,667 bit，即 8.33 kB，关键帧可以更大。若文字在 IDR 后明显变糊，先查峰值和缓冲，再调整模型。记录每帧字节数、类型、重配事件和编码耗时。[NVENC 编程指南](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvenc-video-encoder-api-prog-guide/index.html)
- 2 / 4 Mbps 档优先保住文字分辨率，先用 1080p30，与 720p60、1080p60 做等码率对照。交互档用 1080p60、8 Mbps。低带宽和高帧率是两套不同测试。

### 3.4 Viewer 硬解和呈现

向 FFmpeg 提供与渲染一致的 D3D11 设备及线程同步约定。硬解输出使用 [AVFrame 的纹理与数组切片](https://ffmpeg.org/doxygen/trunk/hwcontext__d3d11va_8h_source.html#l00127)，保留帧引用直到读取完成。遇到 [D3D11_BIND_DECODER 数组限制](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_bind_flag)，先让 VideoProcessorBlt 读取指定切片，或在显存中复制到可采样纹理。避免把 `av_hwframe_transfer_data` 放在实时显示路径。

用 flip model 交换链、[帧延迟等待对象](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-getframelatencywaitableobject) 和最大帧延迟 1 起测。等待可提交时取最新已解码帧。分别记录调用 Present 前和返回时间，便于区分渲染排队及阻塞。

## 4. 双进程连接与交互

### 4.1 两种运行方式

**pipe 模式用于调试。** Host 等待 Viewer，以长度前缀传输完整 H.264 Annex B 访问单元。固定字段为协议版本、消息类型、会话号、布局代次、帧号、采集时间、关键帧标志、负载长度。禁止直接发送含指针或编译器填充的 C++ 结构体。限制最大长度，处理截断、短读和断开。发送阻塞时在下一帧编码前限流，接收端失去参考链时请求新 IDR。

**rtc 模式用于正式演示。** Host 与 Viewer 各有独立 PeerConnection。本机命名管道只传 offer、answer、trickle ICE 和会话参数，媒体走 SRTP，控制走 DataChannel。流程为 `等待连接 → 协商 → 已连接只读 → 本地允许画布交互 → 断开清理`。在首帧与首个输入事件之间明确显示状态。

- 管道设置仅允许当前登录会话的 DACL 与 `PIPE_REJECT_REMOTE_CLIENTS`，使用唯一会话名、版本和长度校验。不要记录原始 SDP、ICE 凭据或用户键入文本。[命名管道权限](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights) · [CreateNamedPipeW](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-createnamedpipew)
- libwebrtc [默认忽略回环网卡](https://chromium.googlesource.com/external/webrtc/+/refs/heads/main/rtc_base/network.h#51)。在创建连接前，按锁定版本的 [工厂 Options](https://webrtc.googlesource.com/src/+/refs/heads/main/api/peer_connection_interface.h#1564) 允许 loopback。测试模式还要限制网络枚举与候选交换到回环 host UDP，检查 SDP 内及增量候选，禁用外部 STUN/TURN。用 GetStats 验证最终选择的候选对确为回环，连接方式不符即失败。不要把本地信令当成媒体走回环的证明。
- 如果回环候选失败，记录本地候选和筛选原因，检查工厂设置与网络管理器，先切回 pipe 保证 GPU 和 AI 工作独立推进。不得悄悄改用外网。链路调试也保留 [WebRTC 标准安全机制](https://www.rfc-editor.org/rfc/rfc8827.html)。

W04 已实现只读阶段。Host 在独立线程上生成 720p30 测试图并读回 BGRA，适配层转 I420 后交给 VP8 编码器。Viewer 从解码回调取最新图像。控制通道只交换一次 ping 和 pong。退出时停止源线程、释放轨道和连接并清空面板。详细判定条件见[回环实测](week-04.md)。

### 4.2 硬件编解码适配

**W05 发送端已接通。** `--rtc-h264` 使用固定 1920×1080、30 fps 的自绘源。Host 把 BGRA 在 GPU 上转为 NV12，复制到四个独立纹理槽之一，用 `kNative` 引用交给编码器。每次发送只允许一个访问单元等待 NVENC 完成，再调用 WebRTC 编码回调。Host 的面板显示计数，避免为预览把整帧读回 CPU。

该模式只协商 H.264 High Level 4.0（`640028`）和分包模式 1。核对远端 SDP、实际使用的 RTP 编解码器统计和编码出的 SPS。双方参数不匹配时结束会话并报告原因，可显式重启两端的 `--rtc` VP8 模式。Viewer 通过 FFmpeg 软件解码后将 I420 交给接收轨道。[W05 实测](week-05.md)覆盖目标码率调整、暂停和请求 IDR。

**W06 已接入硬解和渲染。** `--rtc-gpu` 在管道与 WebRTC 两条链路使用同一套自绘窗口和 WGC 驱动。两端显式选择 30 或 60 fps，对应 High Level 4.0 或 4.2（`64002a`）。硬解工厂只接受 D3D11VA 输出，校验 NV12 数组切片、可见画幅及 BT.709 有限范围。硬解或协商失败会报错。60 fps 不可用时需在两端明确选择 30 fps 重试。

Viewer 在解码队列将当前切片转换到四个 BGRA 槽之一。VideoSink 只保留最新引用并唤醒 UI。UI 等待 DXGI 交换链，验证缩放前的帧号，复制到可重绘的自有 GPU 纹理，绘制后记录 Present 前后时间。下次拉取或销毁连接时释放上一份借用。两端读取的只是帧号条，显式截图单独统计。按每帧记录和每秒 WebRTC 统计量计算延迟与缓冲，详见[第 6 周实测](week-06.md)。

**实现及后续验证要点**

1. 先让 720p30 的 I420 测试图经内置 VP8 传输，排除 ICE 和信令问题。再在 [PeerConnectionFactory](https://webrtc.googlesource.com/src/+/refs/heads/main/api/create_peerconnection_factory.h) 注入编码器和解码器工厂，显式保留已知可用的软件测试路径。记录实际协商的 codec、profile、level、硬件设备与回退原因。
2. 将自有纹理槽包装成 [kNative VideoFrameBuffer](https://webrtc.googlesource.com/src/+/refs/heads/main/api/video/video_frame_buffer.h)，编码器声明原生句柄支持。实现 ToI420 供兼容与调试，统计转换、裁剪和隐式回读。正常 GPU 测试要求整帧 CPU 回读为 0。先在 GPU 上固定输出尺寸，不让意外的自适应缩放触发 CPU 转换。
3. 编码回调返回完整访问单元以及输入 RTP 时间戳、帧类型和尺寸。H.264 优先协商 packetization-mode=1，SPS、约定的 profile 和双方解码能力一致。1080p60 需 120 × 68 × 60 = 489,600 宏块/秒，按[等级表](https://webrtc.googlesource.com/src/+/refs/heads/main/api/video_codecs/h264_profile_level_id.cc#134) 验证 Level 4.2，无法协商时降到双方支持的分辨率与帧率。
4. [SetRates](https://webrtc.googlesource.com/src/+/refs/heads/main/api/video_codecs/video_encoder.h) 下发目标码率，0 表示暂停。合并频繁重配，恢复时发 IDR。响应显式关键帧请求。RTP 分片、pacing、NACK/PLI 和抖动缓冲由 libwebrtc 管理。Viewer 自定义解码器交回携带 D3D11 纹理引用的原生视频帧，VideoSink 只消费解码输出。

### 4.3 键鼠、音频与退出

| 通道 | 交付规则 | 要解决的问题 |
|---|---|---|
| `control` | 可靠有序。会话授权、按下、抬起、滚轮、清空状态 | 点击携带自身坐标和输入序号，断开或失焦释放全部按键 |
| `motion` | 无序、最大重传次数 0。仅发送最近绝对位置 | 按序号丢弃迟到的移动，发送缓冲增长时合并，点击后旧坐标不得回滚 |
| 视频 | 单向 H.264 | 帧号、布局代次和最近响应输入号只进入测试图或统计记录 |
| 可选音频 | WebRTC Opus，48 kHz，10 ms 音频块 | 先用测试脉冲与闪帧对齐。仅捕获独立来源，禁用整机声音回采 |

依据 [DataChannel 交付语义](https://www.rfc-editor.org/rfc/rfc8831.html#section-6.6)，跨通道不依赖顺序。Viewer 先扣除黑边，再算 `u=(x-left)/contentWidth`、`v=(y-top)/contentHeight`，落在黑边的点击丢弃，映射回 Host 像素并限制边界。两端声明每显示器 DPI 感知。布局代次不匹配时拒绝输入，防止窗口缩放后误点。超时、ESC、失焦、断开或撤销授权都要清空按键状态。

**W07 已实现测试画布交互。** `--rtc-gpu` 需要两个通道都打开，默认只读。Host 按 `F8` 后生成新的授权代次。Viewer 的每个动作都有会话内单调递增的序号、授权代次、布局代次和同机 QPC 时间戳。鼠标位置和可靠事件分别判序，按钮按下和释放都携带自己的坐标。失焦、尺寸变化或捕获中断会发出带新布局代次的清空命令。可靠通道最长 1.5 秒无有效输入或心跳就撤销授权。

Host 将最近一次点击、滚轮或键入的序号和授权代次低 8 位画在帧号右侧，附带 CRC-8。Viewer 只在授权时读取第二条 288 × 8 像素标记，核对当前授权和待响应序号，记录该编号首次提交的画面。参见[操作延迟与异常恢复](week-07.md)。

**单机不用全局 SendInput。** 让 Host 自己的测试控件处理事件，避免 Viewer 再次接到注入事件。模拟双击、拖动、按住 Shift 后断线、窗口缩放后点四角。普通窗口只读。音频拓展使用 [Windows 进程音频回环](https://learn.microsoft.com/en-us/samples/microsoft/windows-classic-samples/applicationloopbackaudio-sample/) 限定 Host 的音频进程树，Viewer 必须在其外部。默认关闭声音播放，先验证音轨和时间戳。

## 5. 低带宽下的 AI 文字保真

桌面共享的主要风险是把 `0/O`、`1/l`、小数点、代码括号或 CAD 尺寸读错。优先把有限比特用于这些区域。QP 是编码器量化参数，较低的 QP 通常能保留更多细节，也会增加局部码率。需要同时检查其他区域有没有被压坏。

### 5.1 先做两个不依赖模型的实验

**实验 A，验证编码器能否改变局部画质。** 在同一张画面左右各摆完全相同的细字与纹理，交替给左右两侧分配固定的负 ΔQP。对比关闭、全零、左侧优先、右侧优先四组，对实际码率、局部误差和编码器返回码做检查。若改善没有跟随区域交换，先处理接口、驱动、码控和映射方向。只有没有报错，不能证明生效。

[第 2 周的固定选区实验](week-02.md)已在 RTX 3060 上验证了左右交换效果。选区外的误差同步上升，需要同时评估字符识别和背景质量。

**实验 B，估计能取得的收益。** 从自绘画布直接导出文字框，生成理想区域图，在 2 和 4 Mbps 下与普通编码、Sobel 边缘密度选块对比。若理想图也无法改善识读，检查码率、帧率、字符颜色、压缩伪影和 OCR 误差。若 1080p30 普通编码已接近无错，单列更困难的滚动或混合场景，不把它替换进已冻结的测试集。

[第 8 周的离线实验](week-08.md)对照普通编码、空间 AQ、Sobel 和已知文字框。2 Mbps 下，真实框相对最强可部署基线降低了 19.27% 的 CER，背景 SSIM 降幅为 0.00103。选用发送端路线继续验证。模型阶段需沿用相同实际码率和选区面积，重点复查中文笔画和快速滚动中的过期选区。

### 5.2 从模型到编码器

| 步骤 | 原型规格 |
|---|---|
| 输入 | 1920 × 1080 的 8 位 Y，2 × 2 平均下采样到 960 × 540，底部补 4 行 Y=16，按 `(Y−16)/219` 归一化。单张形状 `[1,1,544,960]`，W09 用 FP32，W10 的 TensorRT 主干使用 FP16 |
| 网络 | 三层 3×3 卷积，stride=2、padding=1，通道 8 / 16 / 32。再接 3×3 上下文层（stride=1、padding=1）。这四层均用 BatchNorm 和 ReLU。1×1 分类头后接 sigmoid |
| 输出 | `[1,1,68,120]` 每块文字概率，与原图 16×16 H.264 宏块对齐。最后一行仅 8 个有效像素高 |
| 选块 | 概率降序，同分按行优先。上限不超过 25% 的块。W09 在 2 Mbps 验证集选定概率 ≥0.90、每帧最多 1,200 块、ΔQP −5，其他块 0。阈值以下不补齐 |
| 接口 | `NV_ENC_RC_PARAMS::qpMapMode = NV_ENC_QP_MAP_DELTA`，逐帧填 `qpDeltaMap` 和 `qpDeltaMapSize`。有符号 int8、逐行、120 × 68 = 8,160 字节，生命周期覆盖使用该图的编码任务 |
| 有效期 | 取样 10 Hz，一次只运行一个任务。超 150 ms、布局变化、场景切换或快速滚动时停用旧图。720p 的网格为 80 × 45，未配对应模型时走普通编码 |

这里使用 QP Delta 模式，与 Emphasis Map 含义不同。先关闭时域和空间 AQ 隔离变量，另做开启编码器原生 AQ 的强基线。按所用版本的 [nvEncodeAPI.h 字段定义](https://github.com/FFmpeg/nv-codec-headers/blob/master/include/ffnvcodec/nvEncodeAPI.h) 及实际 GPU 试编结果决定是否启用。DELTA 会改变码控结果，限额不能只看面板设定。

### 5.3 数据与训练

[第 9 周实验](week-09.md)已按以下方案完成合成数据、训练与离线验证。可从[模型目录](../ml/weights/text-roi-v1)直接加载权重。第 9 周逐帧离线生成选区。[第 10 周](week-10.md)已将异步推理、跨帧复用和实时回退接入 WebRTC。

- 自己生成带标注的英文代码、中文段落、表格、细线 CAD 标注，加入图片和运动背景。渲染器同时输出无损帧、文本内容、字形掩码和可见文字框。避免私人桌面、客户图纸或真实密钥。负样本包含密集线条、棋盘格和图标。
- 第一轮用约 2,000 个不同布局和 30 条 10 秒滚动片段。按字体族、文档和场景模板分组后再按约 70/15/15 划分，先划分再扩增，同一片段的相邻帧不得跨集。测试集固定清单。对未裁掉的有效面积标注，初始标注规则为块内字形像素占比 ≥2%，小标点另设专项样本。
- 先过拟合 32 个样本排查坐标偏移。然后用加权 BCE + Dice，AdamW，初始学习率 0.001，batch 8，最多 30 轮，验证集连续 5 轮无改进就停止。阈值、覆盖上限与 ΔQP 只在验证集调。记录块级召回率、精确率和固定面积下的覆盖率，最终以解码后的可读性取舍。
- 训练与实时测量分时进行。用同一批测试图验证 PyTorch、ONNX 和 TensorRT 的输入归一化、输出网格、重点块重合度，记录 FP16 误差。保存权重、导出脚本、数据清单和引擎构建参数，目标机根据兼容性重新构建引擎。

### 5.4 GPU 推理与降级

[W10 实现](../src/roi)由 Host 按需加载。`--ai` 指定可信的本机引擎，`F7` 切换，Viewer 不依赖 CUDA。实测与构建入口见[实时推理记录](week-10.md)。

[第 11 周对照](week-11.md)在独立文档上分开测量逐帧推理、模拟复用和真实回放。`quality_replay` 仅在启用 RTC 和 TensorRT 的测试构建中使用，以预生成的文档替换 WGC，保留真实编码、WebRTC 传输和 Viewer 硬解。按实际呈现的像素帧号取交集，再对相应的 H.264 码流离线评分。普通 Host 仍通过 WGC 测量视频延迟。

1. 通过 [CUDA 与 D3D11 互操作接口](https://docs.nvidia.com/cuda/cuda-runtime-api/cuda_runtime_api/group__CUDART__D3D11.html) 确认同一适配器。AI 只读取独立的 R8_UNORM 亮度纹理，启动时注册两块资源，不逐帧注册，不直接注册 NV12 解码面。
2. D3D11 先缩小并写入取样纹理。CUDA 在非默认流上 map，按 cudaArray 读取，用 kernel 形成连续 FP16 输入，尽早 unmap。映射与解除映射涉及[跨 API 同步](https://docs.nvidia.com/cuda/cuda-runtime-api/group__CUDART__INTEROP.html)，需记录等待时间。独立纹理避免编码与推理争用同一资源。
3. 固定形状、预分配输入输出、提前预热，调用 [TensorRT enqueueV3](https://docs.nvidia.com/deeplearning/tensorrt/latest/inference-library/c-api-docs.html)。GPU 做阈值与限额筛选，将 8,160 字节图异步拷回固定页内存。完成事件就绪后发布不可变结果，包含帧号、采样时间、尺寸和布局代次。
4. 编码线程只读取最后一张有效图，绝不等待同帧推理。用小尺寸亮度差和布局事件识别快速变化，初始尝试超过 20% 采样点变化大于 16/255 时弃图。W10 用[验证片段](samples/ai-motion.json)校准为超过 5%（576 点中至少 29 点）。记录采用率、过期率、错位率和 GPU 争用。

```text
输入帧到达
  若到取样时刻且 AI 空闲，提交当前帧的独立缩略图
  读取最近一次完成的结果
  若尺寸、布局、时效和运动检查都通过，绑定对应 QP 图
  否则使用全零图，或在普通编码会话中禁用图
  提交编码，记录选择原因、时间及帧号
```

若同卡争用导致 p95 增量超过 3 ms，先将推理从 10 Hz 降至 5 Hz，同步复查图龄和覆盖率，再试减少通道。若跟不上滚动则临时回普通编码。不要排队追赶，也不要为了覆盖率无条件使用旧图。

**备选 AI 实验。** 若第 2 周证实逐块 QP 无法生效，或第 8 周理想图的收益不足，保留原视频协议，在 Viewer 侧改做低码率去块和去振铃。用自有原图与实际 NVENC 解码图配对，训练同分辨率 Y 通道小型残差 CNN，输出限幅并保留原 UV。与原图直出、普通锐化比较。到显示截止时只有本帧结果就绪才替换，超时直接显示原始解码帧。关键字符误读增加时默认关闭。两条 AI 路线择一完成。

## 6. 性能与画质如何证明

### 6.1 延迟预算与帧关联

同机两进程用 [QPC 计时](https://learn.microsoft.com/en-us/windows/win32/sysinfo/acquiring-high-resolution-time-stamps)，统一换算成微秒，禁止各自从程序启动时刻归零。WGC 的 SystemRelativeTime 为 100 ns 单位的 QPC 时间，先做单位和起点校验。缺失时用实际取帧时刻并另标指标，不能混在同一分布里。

| 区间 | 1080p60 初始排查预算 | 达不到时首先查 |
|---|---:|---|
| 源合成时间 → 拿到可编码纹理 | 10 ms | WGC 取帧节奏、排队、D3D 争用 |
| 交给编码器 → 压缩帧可用 | 6 ms | 回读、B 帧、前瞻、VBV 与重配 |
| 编码输出 → 解码器收到完整帧 | 18 ms | 发送节奏、关键帧突发、抖动缓冲 |
| 解码提交 → 可渲染纹理 | 6 ms | 软解回退、参考帧等待、格式转换 |
| 可渲染 → 调用 Present | 10 ms | 交换链等待、界面线程阻塞 |

预算用于定位问题。总延迟按同一帧的首尾时间相减后再取 p50、p95、p99，不能用分段 p95 相加。阶段之间额外的队列等待也要计入总时间。GPU 命令提交耗时与 GPU 执行时间分别用 QPC、D3D 时间戳查询或 CUDA event 记录。

- **视频延迟** 在可识别源帧的测试场景中，按像素帧号计算 `接收侧 Present 调用前 − 源窗口 Present 调用前`。第 1 周的接收侧为同进程预览，独立标注。实测部分 WGC 时间戳晚于取帧时间，因此单列原始值。普通窗口缺少源端提交记录时，改报取帧到提交时长。另报 Present 返回耗时。该结果不含屏幕扫描与像素响应。
- **操作延迟** 取 `首次显示响应编号的 Present 调用前 − Viewer 收到输入事件`。测试画布让响应编号保持到下一个输入。收到本次响应确认或超时后再发下一次。Host 另记执行次数，区分重复执行、漏帧与响应超时。真实按键到屏幕发光需外部高速拍摄或硬件测量。
- **关联方法** 测试画布嵌入大格黑白编码的帧号、输入号与校验位。两端用异步小区域回读或 GPU 识别，按 `run_id + epoch + frame_id` 关联。相同帧号只计首次提交，报告缺失和重复率，抽测开关标记的开销。真机 WGC 采集取实际画面读得的编号，不能假设每次绘制都被捕获。不要直接假设两端 RTP 时戳相等。
- **开销隔离** 跑性能时不全屏截图、不在线 OCR。跑画质时从解码后、缩放和 HUD 之前提取固定帧，离线评分。用于质量评测的帧号标记区域需在所有方案里一致，计算画质时排除。

### 6.2 实验矩阵

| 问题 | 固定条件 | 变量与输出 |
|---|---|---|
| GPU 路径降低多少开销 | 相同源、码率、编码器、GOP | 诊断版 CPU 回读再上传 / 直接 BGRA / GPU 转 NV12。对比 CPU 占用、显存流量、帧率、p95 和偏色 |
| 低带宽下如何取舍 | 2 / 4 Mbps，确定性滚动脚本 | 1080p30 / 1080p60 / 720p60。低分辨率统一缩放回相同画布再做阅读测试 |
| AI 贡献有多大 | 固定 1080p30、相同 GOP、帧序列、覆盖上限 | 均匀、原生 AQ、Sobel、真实文字框、AI。真实框仅作参考，不能当作可部署算法。先离线，再验证实时旧图影响 |
| 是否确实实时 | 1080p30 与 1080p60 分开 | 关闭 AI / 只推理不改 QP / 推理并生效。分别报告推理 p95、采用率、视频 p95、GPU 显存峰值 |
| 发生拥塞时会怎样 | 同一随机种子与重复脚本 | 先做 8→2→4 Mbps 编码预算变化。可选在受控仿真里增加 0 / 1 / 3% 丢包和延迟，记卡顿时长、NACK、PLI、恢复时间 |

**低码率与弱网分开测。** 在单机回环上限制编码器输出，只能说明有限视频预算下的画质。真实排队、带宽骤降和丢包使用独立的 [WebRTC 网络仿真测试](https://webrtc.googlesource.com/src/+/main/video/pc_full_stack_tests.cc) 或后续双机受控链路。仿真结果单列，不把它写成真实公网成绩。

- 每组同一构建、同一驱动、固定随机种子与输入，预热 30 秒，取 120 秒，重复 3 次，轮换运行顺序。记录 GPU 温度和其他负载。先用 2 Mbps 一小组做决策，再跑核心矩阵，避免每次提交都做全组合。
- 固定输出帧率，统计 `8 × 编码有效字节数 / 秒数`，同时记录媒体发送字节、头部与重传、有效帧率及 1 秒峰值。实际视频码率相差不超过 3% 才直接比较，超出则重调或画出码率与失真曲线。测试集只做最终评估。
- 以渲染器真值做分行 OCR，固定引擎、版本、字体缩放与裁剪，保留大小写、符号和空格规则。`CER = (替换 + 删除 + 插入) / 真值字符总数`。报告原图 OCR 误差下限、中英文 CER、关键符号误读和背景区域亮度 SSIM。若基线 CER 从 5.0% 降到 4.5%，相对降低为 10%，绝对降低为 0.5 个百分点。这只是计算示例。基线为零时报告绝对变化。
- 实时质量要覆盖容易丢失的帧。计算 CER 时以实际可见帧号匹配该帧的真值和文字框，汇报共同解码帧的保真度及各组覆盖率。按固定时刻另计帧龄、运动错位和冻结比例，以免跳过难帧取得高分。切勿用新一帧的文字框裁剪上一帧。
- 每秒取 [WebRTC 统计](https://www.w3.org/TR/webrtc-stats/#dom-rtcinboundrtpstreamstats-jitterbufferdelay)。`1000 × ΔjitterBufferDelay / ΔjitterBufferEmittedCount` 是区间平均缓冲毫秒数，分母为零记空缺。记录传输选中候选对、实际码率、往返时间、丢包与重传。

### 6.3 可复现的产物

每次运行使用独立目录。基准只用测试图或明确授权的素材。发布前删除含窗口内容的原始调试截图、SDP 和机器标识，保留可重新生成的数据和清单。

```text
runs/<run_id>/
  manifest.json       源代码版本、构建、驱动、模型、场景和所有参数
  host.csv            帧号、QPC、入队、编码完成、帧类型、字节数、QP 图龄
  viewer.csv          帧号、输入号、解码与 Present 时间、掉帧原因
  rtc.jsonl           每秒的连接和媒体统计
  quality.csv         场景、码率、算法、OCR、关键符号错误、背景 SSIM
  report.html         延迟分布、时间线、同帧裁剪、失败案例及复现命令
```

## 7. 什么时候进入真正的双机远控

在单机能稳定连接、画布控制通过、低码率结果可复现后再借第二台电脑。Host 使用本机显式选择的桌面，Viewer 运行在另一台设备。把本地信令换成经过身份验证的加密信令，使用成熟库绑定会话与对端，默认只读，控制需 Host 明确允许并持续显示状态，可随时撤销。

只有双机授权模式才通过 Windows [SendInput](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-sendinput) 操作普通桌面，遵守完整性级别限制。锁屏、进入安全桌面、权限不足或连接中断时停止控制并释放按键。先做有线局域网，分开测试不同显卡和显示器。跨机器不能直接减两端 QPC，可在 Viewer 一侧测输入往返，或用高速相机同拍源屏与接收屏。
