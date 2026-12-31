# 第 2 周 · NVENC 硬编码与局部画质

**结论**　RTX 3060 上的 H.264 硬编码可以按宏块调整局部画质。目标 2 Mbps 时，指定区域的亮度均方误差相对关闭 QP 图降低了约 48%，同时另一侧误差增加约 27%～28%。下一步可以验证文字框选区。是否值得训练模型，要等第 8 周的 OCR 与背景质量对照。

[下载真实窗口采集的 H.264 样片](samples/720p30.h264) · [查看逐帧数据](samples/qp-swap.csv) · [开发计划](roadmap.md)

## 1. 复现

在 Windows 11 x64 上使用支持 H.264 High、NV12、ARGB、异步编码和自定义 VBV 的 NVIDIA GPU。以下命令在已启用 MSVC 的 PowerShell 7.2+ 中执行。构建依赖见[首页](../README.md)。

```powershell
cmake --preset win-release
cmake --build --preset win-release
ctest --preset win-release --no-tests=error
pwsh -NoProfile -File tools/setup-video.ps1
pwsh -NoProfile -File tools/lab.ps1 -Case encoder-probe
pwsh -NoProfile -File tools/lab.ps1 -Case qp-check
```

首次配置会下载 [nvEncodeAPI.h](https://github.com/FFmpeg/nv-codec-headers/blob/e844e5b26f46bb77479f063029595293aa8f812d/include/ffnvcodec/nvEncodeAPI.h)，缓存到 `out/tools/nvcodec/`。离线时可预放同一版本的文件。FFmpeg 与 ffprobe 可用 [Gyan Windows 构建](https://www.gyan.dev/ffmpeg/builds/)或 PATH 中的已有工具。安装脚本与 CMake 都校验[锁定的 SHA-256](../deps.lock.json)。硬编码只调用系统驱动提供的 NVENC，FFmpeg 负责离线验证和封装。

每次验收都会生成新的 `runs/<run_id>/`。其中的 `manifest.json` 记录运行前的能力探测、程序哈希、工具版本和驱动。单独运行 `--diagnose` 不会启动编码会话。编码后的实测记录保存在每组独立的 JSON 和 CSV 中。分享文件前请检查设备标识、路径与时间戳。

## 2. 真实窗口的 10 秒样片

本次使用 GeForce RTX 3060、驱动 610.88、NVENC API 13.0、FFmpeg 9.1、Release 构建和种子 1337。Host 只采集自己的 1280 × 720 测试画布。预览仍直接显示采集帧。下图取自独立解码器读出的第 30 帧。

![H.264 解码后的画布、代码、尺寸标注、滚动表格和色条](images/nvenc-preview.png)

| 项目 | 实测结果 |
|---|---|
| 采集与排空 | 10.005556 秒，提交 300 帧，输出 300 个访问单元，独立解码 300 帧，29.983 fps |
| 码流 | H.264 High，逐行，8-bit 4:2:0，BT.709 有限范围，无 B 帧，6 个 IDR |
| 码率 | 目标 2,000 kbps，实际 2,136,176 字节，按采集时长计 1,707.992 kbps。未启用填充 |
| 资源 | 4 个输入槽，正常运行覆盖 0 帧。编码路径整帧 CPU 回读 0 次，测试帧号条读取 300 次，合计 2,764,800 字节 |
| 取帧至码流可用 | p50 6.014 ms，p95 7.195 ms，p99 7.448 ms |
| 色彩 | 解码后的 16 个色块中心对比原 RGB，单通道最大绝对偏差为 6，暗部灰阶单调递增 |

`sample.h264` 是 Annex B 裸流，`sample.mp4` 将相同码流按 30 fps 封装，未重新编码。裸流的帧率字段可能由工具猜测。复核时使用真实帧数和已配置的帧率。仓库中的精选样片可以独立检查。

```powershell
ffprobe -v error -show_entries stream=codec_name,width,height,has_b_frames -of json docs/samples/720p30.h264
ffmpeg -v error -xerror -framerate 30 -i docs/samples/720p30.h264 -f null -
```

若使用项目本地工具，上面两条命令的程序位于 `out/tools/ffmpeg-9.1-essentials_build/bin/`。验收脚本会自动定位它们。

### 数据流与时延口径

1. WGC 返回 BGRA 纹理后，Host 保留自有副本。D3D11 VideoProcessor 将其转为 BT.709 有限范围 NV12，随后复制到已注册的输入槽。GPU 上允许纹理复制。
2. [NVENC 实现](../src/video/nvenc.cpp)使用 P3、超低延迟调优、CBR、2 帧 VBV、60 帧 GOP，关闭前瞻、空间与时间 AQ。首帧和第 46 个提交帧主动请求 IDR。每个 IDR 附带 SPS/PPS。每个槽独立持有映射、输出缓冲、完成事件和 QP 字节。
3. 提交线程不等待单帧完成事件。独立线程按序取出压缩字节、解锁并解除映射。消费端取走结果后才能重用槽。驱动繁忙时对同一次提交最多重试 4 次，每次释放锁等 2 ms。停止时先提交最后一个候选帧，发送 EOS 并等待驱动确认，然后排空结果并释放资源。实现依据见 [NVENC 编程指南](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-video-encoder-api-prog-guide/index.html)。
4. `sample.csv` 逐帧记录采集交付、调用色彩转换、复制输入、提交编码、锁定码流及提取完成的同机 QPC 时间。总耗时按同帧的 `output_us - received_us` 计算，包含帧号读取与排队。这里没有测量 GPU 内核执行时间、网络、Viewer 解码和显示延迟。第 1 周的预览延迟走另一条路径，不能与本表直接相加。

### 串行、异步与过载

- `serial` 和 `direct` 分别将同一批 30 帧离屏画布经显式 NV12 或直接 BGRA 输入编码器。两组均成功解码，均有 2 个 IDR。取输入到提取完成的 p95 分别为 1.723 ms 和 1.625 ms，色块最大偏差分别为 6 和 8。主实验固定为显式 NV12，以便直接取得编码前的亮度基准。
- `burst` 暂停消费编码结果，连续提供 12 帧。4 个槽占满后，未提交候选只保留 1 帧。输出顺序为 1、2、3、4、12，覆盖 7 帧。脚本从最后一张解码图的像素读取帧号，确认实际画面为 12。
- 记录与码流交叉检查。每帧的字节数、帧型、关键帧请求、时间顺序及槽重用边界都须匹配。独立解码出现错误时验收失败。

## 3. 低码率下的左右选区交换

每组使用 1920 × 1080、30 fps、120 帧的离屏合成序列，内容包括小字、细线和垂直滚动。相同画布被复制到左右两侧，不绘制二进制帧号条。独立参考步骤检查每行两半的原始亮度完全相同，回读 120 张 Y 平面并压成无损 FFV1。重新解码的 SHA-256 必须与原始亮度一致。四轮编码本身均无整帧回读。

[QP 图](../src/roi/qp_map.h)使用 16 × 16 宏块，按行存放 120 × 68 个有符号字节。左区从 (96, 192) 开始，右区从 (1056, 192) 开始，大小均为 768 × 672。每次优先 2,016 个宏块，占全图 24.71%，选中块 ΔQP = −5，其他块为 0。

| 处理方式 | 实际 kbps | 左侧 Y MSE ↓ | 右侧 Y MSE ↓ |
|---|---:|---:|---:|
| 关闭 QP 图 | 1,970.972 | 23.6625 | 23.7697 |
| 启用全零图 | 1,970.972 | 23.6625 | 23.7697 |
| 左侧优先 | 1,985.406 | **12.1958** | 30.1618 |
| 右侧优先 | 1,981.188 | 30.3018 | **12.1933** |

**目标区亮度均方误差分别下降 48.46% 和 48.70%。** 另一侧分别上升 26.89% 和 28.06%。最大实际码率差按最高值除以最低值减 1 计算，为 0.73%。三次独立运行中，每种模式对应的码流哈希保持一致。关闭 QP 图与全零图的码流也逐字节相同。

### 如何复算与判定

[逐帧 CSV](samples/qp-swap.csv) 的每行对应同一帧。列名前缀为模式，后缀 `bytes` 表示访问单元字节数，`left_mse` 和 `right_mse` 分别表示两个固定矩形的亮度均方误差。实测码率为字节总和 × 8 ÷ 4 秒 ÷ 1,000。使用 [FFmpeg psnr 滤镜](https://ffmpeg.org/ffmpeg-filters.html#psnr)逐帧比较解码亮度与未编码亮度，再对每侧等权平均。改善比例用 1 减去优先编码误差与关闭 QP 图误差的比值。

本次可行性试验要求四组实际码率均在目标值 ±5% 内，最大组间差不超过 3%。全零图与关闭组的两侧误差偏差均不超过 1%。左右优先组必须各自让目标侧误差比关闭组降低至少 5%，且优先位置交换时，误差较低的位置也随之交换。任一条件不满足，脚本保留测量并返回失败。

这是对量化参数控制能力的短序列验证。MSE 不代表字符识别率或用户阅读体验。模型训练、完整 120 秒性能评测和双进程硬解均未包含在本次测试中。
