# FluxStream 开发计划

**12 周 · 1 人 · 每周约 16 小时 · 核心工作量约 192 小时**

首版交付 Windows 上两个可以独立启动的程序。Viewer 通过真实压缩视频查看 Host 的测试画布，点击和输入能改变画面。降低码率后，可以在同一组代码、表格和 CAD 标注上验证 AI 能否提高可读性。配套[技术设计与实验方法](architecture.md)解释接口、数据流、性能测量和失败路径。

首版后的第 13 周完成了[首帧诊断与重复启动基线](week-13.md)。第 14 周增加了[文字增强回退、设备错误退出与同名重连验证](week-14.md)。第 15 周完成了[原图 OCR 校准和新文档分组](week-15.md)。第 16 周增加了[固定预算、等码率配对与画布阶跃对照](week-16.md)。下表保留首版 12 周的安排。

## 先看里程碑

| 周次 | 时间分配 | 当周可展示的结果 |
|---|---|---|
| W01 | 工具链 4h，窗口采集 8h，WebRTC 构建探查 4h | 两个窗口互不递归，画面带帧号 |
| W02 | 硬编 10h，固定区域试验 6h | 可解码的 H.264 与左右区域互换的画质对照 |
| W03 | 管道 5h，硬解 7h，呈现与统计 4h | 两个进程实时显示第一幅有延迟记录的桌面视频 |
| W04 | 信令与回环 10h，VP8 测试 6h | 真实 WebRTC 连接，确认媒体走回环 |
| W05 | NVENC 适配 12h，编码回调与码率 4h | H.264 可协商，能响应码率和关键帧请求 |
| W06 | 硬解适配 10h，队列与延迟 6h | 1080p30 稳定运行，得到首份 1080p60 时间线 |
| W07 | 输入协议 8h，交互回放和异常恢复 8h | Viewer 点击、拖动、键入改变 Host 画面，断线不粘键 |
| W08 | 评测工具 8h，非 AI 与理想选区 8h | 能用同码率结果决定是否值得训练文字分割模型 |
| W09 | 数据 6h，训练与验证 10h | 固定测试集、模型权重、误检漏检样例 |
| W10 | ONNX / TensorRT 6h，异步 GPU 接入 10h | 推理可开关、过载可回退，不阻塞视频 |
| W11 | 公平对照 10h，延迟优化与弱网选做 6h | 码率与画质曲线、延迟分布和失败样例 |
| W12 | 稳定性 6h，发布材料 6h，机动 4h | 可复现的双进程演示包、实验报告与短视频 |

### 三个能独立收尾的版本
第 3 周交付本机硬件编解码原型。第 7 周交付支持画布交互的 WebRTC 版本。第 12 周交付带 AI 与对照实验的作品。若每周只有 8 小时，按约 24 周安排。首次构建原生 WebRTC 或调试驱动若超过预算，再预留 2～4 周，不从对照实验中挪时间。

## 当前条件与目标

仓库已实现 Host 自绘画布、WGC 采集、独立预览、NVENC 硬编码、固定选区画质对照和 Viewer 的 D3D11VA 硬解显示。第 4 周打通 VP8 回环，第 5 周在 WebRTC 接入 NVENC，第 6 周用 D3D11VA 硬解并实测 1080p30 和 1080p60，第 7 周实现授权后的画布交互，第 8 周完成低码率文字画质对照，第 9 周训练并离线验证发送端文字模型，第 10 周接入[实时推理](week-10.md)，第 11 周完成[独立对照](week-11.md)。构建命令见[项目首页](../README.md)，测量口径与结果见[第 1 周采集](week-01.md)、[第 2 周编码](week-02.md)、[第 3 周双进程视频](week-03.md)、[第 4 周 WebRTC 回环](week-04.md)、[第 5 周码率控制](week-05.md)、[第 6 周硬解与延迟](week-06.md)、[第 7 周画布交互](week-07.md)、[第 8 周离线画质](week-08.md)和[第 9 周模型验证](week-09.md)。

首版针对单台 Windows 11 电脑和支持 H.264 硬件编解码的 NVIDIA 显卡。先实现 Win32 测试窗口，设置界面、系统音频和双机功能后置。

| 指标 | 验收口径 |
|---|---|
| 视频 | 同机持续运动源，1080p60、8 Mbps，目标 ≥57 个不同帧/秒，采集到 Present 调用前 p95 ≤50 ms |
| 操作 | 200 次带编号输入，响应帧提交 p95 目标 ≤85 ms，动作无重复，断线无按键残留 |
| 画质 | 1080p30、2 Mbps，相同实际码率下比最强可部署非 AI 基线的 OCR 字符错误率相对改善 ≥10%，背景 SSIM 降幅 ≤0.01 |
| AI | 计入同卡竞争后视频延迟 p95 增量目标 ≤3 ms。模型超时、加载失败或结果过期仍有画面 |

视频与操作延迟已有同机基准，已知文字框在开发组做过对照，模型在验证集做过离线选参。[第 11 周报告](week-11.md)分别列出冻结测试集的离线画质、复用模拟、双进程共同可见帧和视频延迟。背景 SSIM 降幅和 CAD 原图识别误差超标，保留 AI 默认关闭。实际屏幕发光、跨主机局域网和公网表现不在这些数字的定义内。

## 开发范围和目录

仅实现一个 Host、一个 Viewer、一个可控测试画布、一张显卡和一条视频流。支持明确选择的只读窗口，默认无全局键鼠注入。一个功能需要第二套实现时才提取公共接口。下列目录涵盖已创建的工程入口与未来各阶段的规划路径。

```text
FluxStream/
  CMakeLists.txt          CMakePresets.json        deps.lock.json
  apps/host/              apps/viewer/             测试画布、接收窗口
  src/capture/            src/video/               WGC、NVENC、硬解与显示
  src/session/            rtc_bridge/              管道、输入、GN 构建的 WebRTC 适配
  src/roi/                ml/                      区域图、推理、数据与训练
  tests/                  tools/                   CTest、回放、OCR 与报告
  presets/                runs/                    参数清单、逐次实验产物
```

## 快速验证约定

以下命令在已启用 MSVC x64 的项目根目录 PowerShell 中运行。当前 lab 脚本支持 doctor、capture、encoder-probe、qp-check、local-video、rtc-smoke、rate-step、rtc-gpu、rtc-interaction、recovery、ai-overload、quality-baseline、quality-final、soak、startup-matrix、reference-check 和 reading-replay。

```powershell
cmake --preset win-release
cmake --build --preset win-release
ctest --preset win-release --output-on-failure --no-tests=error
pwsh -File tools/lab.ps1 -Case doctor
pwsh -File tools/lab.ps1 -Case capture
pwsh -File tools/setup-video.ps1
pwsh -File tools/lab.ps1 -Case encoder-probe
pwsh -File tools/lab.ps1 -Case qp-check
pwsh -File tools/lab.ps1 -Case local-video
pwsh -File tools/lab.ps1 -Case rtc-smoke
pwsh -File tools/lab.ps1 -Case rate-step
pwsh -File tools/lab.ps1 -Case rtc-gpu
pwsh -File tools/lab.ps1 -Case rtc-interaction
pwsh -File tools/lab.ps1 -Case quality-baseline
```

验证脚本负责启动与关闭测试程序，限制运行时长，将日志和结果保存到 `runs/<run_id>/`。local-video、rtc-smoke、rate-step、rtc-gpu、rtc-interaction、recovery、ai-overload、quality-final、soak、startup-matrix 和 reading-replay 场景会启动发送与接收两个独立进程。每周工作结束时保存能运行的版本、环境清单和一次基准。单元测试可以在无桌面环境运行，WGC 与呈现测试需要交互式桌面。

## 阶段 1 · W01 · 可重复的采集源

### 交付物

可运行的 Host 测试画布与本机预览、环境清单和 WebRTC 最小构建记录。第一天先测 SDK 和显卡，不写设置界面。

### 开发任务

1. **第 1 天，4h。** 复核 `CMakePresets.json` 中的 Release 配置，新增 `deps.lock.json` 和 `tools/lab.ps1` 用于依赖记录和环境诊断。输出适配器 LUID、WGC 支持、NVENC API 版本、D3D11VA H.264 能力与工具路径。若工具未在 PATH 找到，检查实际安装位置。
2. **第 2 天，4h。** 在 `apps/host/` 绘制代码、带小数点的尺寸、滚动表格、颜色条和二进制帧号。用固定种子重放，记录字体文件版本和源文本。
3. **第 3 天，4h。** 在 `src/capture/` 实现指定窗口采集、自有纹理复制和预览。测试尺寸改变、遮挡、最小化与恢复。先以 720p30 工作。
4. **第 4 天，4h。** 在 `rtc_bridge/` 锁定 libwebrtc 提交，开始最小 GN 编译，记录 C++ 工具链与构建参数。超时先记为风险，在 W04 继续，不阻塞 W02。

### 自动验证

- [x] `cmake --preset win-release` 与 `cmake --build --preset win-release` 成功。
- [x] `ctest --preset win-release -R "clock|frame_id|scheduler" --no-tests=error` 覆盖时钟单位、帧号校验和 100 Hz 转 60 fps。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case capture` 自动录入 3 分钟帧号，执行 10 次尺寸变化，检查恢复后没有旧代次画面，生成预览截图。

### 人工验收

- [ ] 将 Host 的独立预览窗口移到源窗口前方，检查没有画中画递归。用 100% 和 150% DPI 检查黑边与裁剪。

实测在 100% 显示缩放下完成。预览窗口遮挡源窗口时未见递归，100% 与 150% 建议矩形的模拟截图均已检查。真实系统 150% 缩放仍待单独核验。

## 阶段 2 · W02 · 硬编与局部画质验证

### 交付物

`src/video/` 下的 D3D11 NVENC 编码器、可以独立解码的 H.264 文件、固定区域试验结果。

### 开发任务

1. 枚举硬编能力，注册纹理，先完成串行输入、完整访问单元输出、关键帧和停止排空。关闭 B 帧与前瞻，验证色彩。
2. 接入四槽资源和完成事件。将待编码队列限制为最新一帧，记录每段耗时、过载丢弃和 CPU 回读。
3. 在 `src/roi/` 实现固定矩形 QP 图，2 Mbps 下对照左右镜像选区。提前判断主 AI 路线的硬件可行性。

### 自动验证

- [x] `ctest --preset win-release -R "qp_map|resource_lifetime" --no-tests=error` 校验 1080p 的 8,160 项、边界与重用。
- [x] `pwsh -File tools/lab.ps1 -Case encoder-probe` 在新目录生成本次样片，由脚本自动调用 `ffprobe -v error -show_entries stream=codec_name,width,height,has_b_frames -of json "$runDir/sample.h264"` 验证 H.264、尺寸与无 B 帧。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case qp-check` 在独立目录重新生成四组样片并解码，验证左右交换后的局部误差变化，输出驱动、码率、原始测量和可用性结论。

### 人工验收

- [ ] 检查灰阶、红蓝通道、暗部和小字。若目标区域改善没有跟随交换，标记 QP 路线待排查，暂缓模型训练。

实机已检查解码截图与色条。目标区改善随左右交换，且存在背景画质代价。[W08](week-08.md) 使用 OCR 和独立背景指标判断训练价值。结果与限制见[第 2 周实测](week-02.md)。

## 阶段 3 · W03 · 双进程视频闭环

### 交付物

`Host.exe` 和 `Viewer.exe` 通过本机管道传输压缩帧，生成第一份按帧号配对的 `host.csv` 与 `viewer.csv`。

### 开发任务

1. 在 `src/session/` 定义有版本、长度上限和超时的二进制帧协议。仅允许当前登录会话连接，支持断开重连，控制写入背压。
2. 在 `apps/viewer/` 和 `src/video/` 接入 FFmpeg D3D11VA 硬解、D3D11 视频处理与呈现。检查解码数组切片、帧所有权和颜色。
3. 两端统一 QPC 时间单位。记录输入、采集、编码、解码、提交与帧龄。静态画面收到关键帧请求时从保留的自有纹理重编码。

### 自动验证

- [x] `ctest --preset win-release -R "pipe|timestamp|decoder" --no-tests=error` 覆盖截断帧、非法长度、时间戳换算和错误退出。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case local-video` 在 720p30 跑 3 分钟，再做 1080p30 探测。静止画面期间重启 Viewer 三次，检查可恢复、硬解已启用且没有整帧回读。

### 人工验收

- [ ] 两个独立进程可启动退出。遮挡源窗口后轮流查看原图与解码画面，确认内容一致、没有卡死或颜色漂移。

实机已完成窗口遮挡、静止时手动请求关键帧的自动化检查，并对照同帧参考图和解码预览。完整复测在 720p 下连续运动 180 秒，三次重启均恢复第 5407 帧。结果、配对 CSV 节选和首轮长间隔记录见[第 3 周实测](week-03.md)。

## 阶段 4 · W04 · WebRTC 回环连接

### 交付物

`rtc_bridge/` 的最小可测适配层、真实回环传输的 VP8 画面、选中候选对和首帧时间报告。

### 开发任务

1. 完成 GN 构建和程序接入。将 libwebrtc 包在薄边界内，明确线程切换、回调生命周期和停止顺序。
2. 在 `src/session/` 使用独立本机信令管道。双方交换 SDP 和 ICE，限制回环候选，建立视频流与 DataChannel。
3. 先走 720p30 VP8 测试源，记录建连状态、候选类型、接收帧数及断线原因。只存脱敏诊断信息。

### 自动验证

- [x] `ctest --preset win-release -R "signaling|candidate|session_state" --no-tests=error` 验证早到候选、过期消息、断线和非回环候选拒绝。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case rtc-smoke` 重复连接 10 次。每次拿到 1 帧、1 次控制应答和真实回环候选对，异常超时要有原因。

### 人工验收

- [ ] 查看连接面板，确认没有把管道画面当成 WebRTC 成功。重启任意一端，界面能显示断开而非假装维持直播。

实机 10 轮全部通过。额外重启 Host 和 Viewer 后，旧窗口均保持“已断开”，已检查双方断开时的面板截图。构建版本、首帧口径与异常测试见[第 4 周实测](week-04.md)。

## 阶段 5 · W05–06 · GPU 视频接入 WebRTC

### 交付物

RTC 模式的 GPU H.264 编解码，`runs/` 中包含 1080p30 可用性报告和 1080p60 延迟分布。

### 开发任务

1. W05 在 `rtc_bridge/` 实现原生视频帧与编码器工厂。保留纹理引用并统计 ToI420，处理编码完成回调、帧类型和时间戳。
2. W05 接入码率变化、暂停、恢复和关键帧请求。检查 SPS、SDP 协商等级和实际输出，确保按需降级可追踪。
3. W06 接入硬解工厂和渲染 VideoSink，测量 WebRTC 缓冲、帧龄、显示等待及设备竞争。
4. W06 在同一场景对照 pipe 与 RTC。若 p95 超标，先定位排队位置，再逐项切换编码资源、渲染等待和缩放路径。

### 自动验证

- [x] `ctest --preset win-release -R "native_frame|h264|rate_change|keyframe" --no-tests=error` 覆盖复用保护、关键帧、0 码率暂停与恢复。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case rtc-gpu` 验证实际 H.264、NVENC 和 D3D11VA，整帧回读计数为 0，导出 30 / 60 fps 两套记录。软件降级不能计入硬件达标。
- [x] `pwsh -File tools/lab.ps1 -Case rate-step` 执行 8→2→4 Mbps 变化，输出 1 秒有效码率、队列与关键帧时间线。

W05 的[实机记录](week-05.md)包含每秒码率、队列和 IDR 时间线。Host 发送 1080p30 时整帧回读、ToI420、缩放和纹理池丢帧均为 0。

W06 完成 [D3D11VA 接入与双模式对照](week-06.md)。四组各测 30 秒，WebRTC 两档分别提交 900 和 1,800 个不同帧，整帧回读均为 0。1080p60 的采集到提交 p95 为 14.288 ms，源窗口到提交 p95 为 24.895 ms。`rtc_gpu_metrics` 测试覆盖逐帧配对、冻结、缓冲窗口和硬件判定。

### 人工验收

- [ ] 快速滚动表格、停止、再开始。观察操作结束后是否仍在播放几秒前的旧帧，并结合图表定位原因。

## 阶段 6 · W07 · 可操作的远程画布

### 交付物

`apps/viewer/` 支持点击、拖动、键入，`apps/host/` 显示授权、响应序号和紧急退出。形成可独立演示的交互版本。

### 开发任务

1. 实现可靠控制与无序移动两个通道，定义输入序号、布局代次、坐标、按钮和按键状态。按目标位置合并移动事件。
2. Host 只对自有画布执行事件，拒绝过期和未授权输入。窗口失焦、超时、断线及退出时释放所有按键。
3. 在 `tests/` 生成 200 次点击与响应脚本。每次等上一次响应或超时，再发下一次，分别统计画布执行记录与视频可见响应。

### 自动验证

- [x] `ctest --preset win-release -R "input|coordinate|focus|stale_event" --no-tests=error` 覆盖黑边、DPI、点击和移动乱序、重放与失焦。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case rtc-interaction` 验证执行无重复、无未释放按键，输出执行数、画面响应数、超时数和输入 p50 / p95。

W07 完成[授权交互和 200 次操作回放](week-07.md)。1080p60 同机实测执行 200 次、视频可见响应 200 次，重复和超时均为 0。输入到首次响应帧提交的 p50 为 29.591 ms，p95 为 39.423 ms。模拟失焦、撤权和按住 Shift 与左键断开后，按键和按钮计数均归零。

### 人工验收

- [ ] 拖动时断开，按住 Shift 时切走窗口，撤销控制后再次点击。确认普通应用不受影响，界面有明确的只读状态。

## 阶段 7 · W08 · 用数据选择 AI 路线

### 交付物

`tools/` 下的离线评分工具和 `presets/` 下的固定场景清单。若 W02 的 QP 图可用，给出普通编码、原生 AQ、边缘选块及已知文字框四组基线。若不可用，直接比较接收端原始解码与普通锐化，导出修复训练所需的成对样本。

### 开发任务

1. 预留独立测试组，只用开发组构建中文、英文代码、CAD 尺寸、混合背景四类脚本。每类均含静止与滚动。固定 OCR 版本与裁剪规则，验证未编码原图的识别误差。
2. 用 1080p30、2 / 4 Mbps 各跑三次，按实际码率配对。区域编码路线与相同面积预算的 Sobel 选块比较，修复路线比较普通锐化与原始解码，检查非文字画面损失。
3. 预先写下决策规则。若真实文字框在 2 Mbps 仍不能优于最强可部署基线，先排查数据和码控。确认收益不足后，W09–10 改做接收端亮度残差去伪影，保持同一套评分。

### 自动验证

- [x] `ctest --preset win-release -R "roi_bounds|frame_join|ocr_metric|bitrate_pair" --no-tests=error` 覆盖四角、末行、空文本、缺帧、重复帧与码率超差。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case quality-baseline` 按选定路线生成四组编码或两组接收端对照，并测原图识别下限。实际视频码率差超过 3% 的组合须标为不可直接对比。

### 人工验收

- [ ] 查看至少 20 组同帧原尺寸局部裁剪。核对 OCR 所称的改善是否真的保住了小数点、负号和汉字笔画。

[第 8 周实测](week-08.md)已逐组检查 [24 组裁剪](images/quality-crops.png)，保留了中文退步和负号漏读的例子，人工验收留待使用者确认。在 2 Mbps 下，已知文字框相对 Sobel −3 降低了 19.27% 的 CER，背景 SSIM 下降 0.00103，关键误读减少。W09 继续验证发送端文字分割。

## 阶段 8 · W09–10 · 训练与实时推理

### 交付物

`ml/` 下的数据构建、训练与导出脚本，`src/roi/` 的 TensorRT 异步推理和可回退的 AI 模式。

### 开发任务

1. W09 按模板、文档和字体划分自生成数据，冻结测试清单。用于 W08 决策的模板、文档和字体组严禁进入独立测试集。先在 32 个样本上过拟合，检查坐标，再训练小模型。若走修复路线，生成原图与其压缩解码帧配对。
2. W09 使用验证集选阈值、覆盖面积和 ΔQP，保留误检漏检样例。修复路线则选择残差上限并检查错笔画。
3. W10 导出 ONNX，构建 TensorRT FP16 引擎，对比 PyTorch 输出。预分配 GPU 缓冲区与事件，实现只读取已完成结果的异步路径。
4. W10 对模型缺失、推理卡顿、尺寸切换和 GPU 忙碌注入故障。主线始终可切换为普通画面，过期槽等 GPU 真正完成再回收。

### 自动验证

- [x] W09 运行 `python -m pytest ml/tests -q` 验证数据不跨集合、输入输出形状、角点对齐、数值权重保存与重载、验证集选参。见[训练与画质记录](week-09.md)和[复现命令](../ml/README.md)。
- [x] W10 扩展同一组测试，验证 PyTorch、ONNX、TensorRT FP16 导出前后精度与选区重合度。
- [x] `ctest --preset win-release -R "roi_age|ai_fallback|device_reset" --no-tests=error` 验证模型缺失、过期和尺寸改变。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case ai-overload` 模拟 250 ms 推理和引擎加载失败，确认实时视频仍有新帧、无旧图错贴，统计跳过与回退原因。见[第 10 周验证记录和热区样例](week-10.md)。

### 人工验收

- [ ] 观察文字热区在快速滚动和窗口缩放时是否错位。已记录[滚动和缩放抽查](week-10.md#交互时的热区)，人工验收留待使用者确认。若走修复路线，逐一查看相似字形及标点，检查有无凭空增加的笔画。

## 阶段 9 · W11–12 · 性能评测与可演示版本

### 交付物

带清单的双进程演示包、`README.md`、`runs/<run_id>/report.html` 和一段约 90 秒的演示视频。保留真实失败案例。

### 开发任务

1. W11 在冻结测试集跑完整对照。接收端路线使用同一码流，比较原始解码、普通锐化与 AI 修复，另报过期回退与新增笔画错误。先分开测画质和时延，再测开启 AI 的系统开销。对不达标的最慢环节只改一个变量并复跑。
2. W11 检查 8→2→4 Mbps 变化与恢复，另按余量选择网络仿真。没有仿真或双机测试时只报告编码预算变化。
3. W12 做持续 30 分钟运行、窗口关闭和重连测试，验证干净目录能启动，准备依赖清单、构建说明、测试数据生成方式和授权说明。
4. W12 录制演示，保留原图与同帧裁剪、延迟分布和复现命令。实测结果和目标分栏，未通过的性能指标保留说明。

### 自动验证

- [x] `ctest --preset win-release --output-on-failure --no-tests=error` 与 `python -m pytest ml/tests -q` 通过。

### 自动化场景验收

- [x] `pwsh -File tools/lab.ps1 -Case quality-final` 生成码率配对、字符错误率、背景保真度、AI 延迟增量和三次重复结果。见[实测与限制](week-11.md)和[本机交互报告](samples/quality-final.html)。
- [x] `pwsh -File tools/lab.ps1 -Case soak -Minutes 30` 无崩溃、资源耗尽或无限队列，生成帧率、内存、显存和候选路径报告。见[长测记录与失败说明](week-12.md)和[本机交互报告](samples/soak.html)。

### 人工验收

- [ ] 从干净目录按说明启动并完成以下演示。确认所有画面都是测试数据，报告中没有原始凭据或私有窗口。

## 附录 · 演示脚本与调整规则

| 时长 | 画面 | 想证明什么 |
|---|---|---|
| 0–15 秒 | Host 和 Viewer 独立进程、H.264 硬编硬解与回环候选 | 视频确实经过编码、传输和解码 |
| 15–35 秒 | 点击、拖动、输入，显示操作编号和响应时间 | 本机交互闭环与撤销授权 |
| 35–65 秒 | 降到 2 Mbps，回放同源场景，切换非 AI 与 AI，展示同帧放大图 | 字符有没有读对，背景有没有被压坏 |
| 65–80 秒 | 故意让模型超时，展示回退计数与帧率 | 模型卡住时视频仍能更新 |
| 80–90 秒 | 一张有实际码率、CER、p95 和环境信息的表 | 收益、代价与实验边界 |

**工期不足时**，先保留采集、硬编硬解、可测量的双进程视频、画布交互和一条 AI 实验。依次后移美化、音频、网络仿真与多模型比较。若 WebRTC 集成受阻，先展示本机管道版本并明确缺失 RTC，继续排查构建和协商。

**下一版本**可增加 1 周进程音频采集与 Opus 同步测试，再安排 2～4 周双机局域网验证、授权远控和输入保护。真实网络数据要独立记录。所有接口依据与实验计算见[配套设计文档](architecture.md)。
