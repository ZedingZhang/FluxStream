# 文字区域模型

从本仓库根目录运行。这里的模型为编码器选择 16 × 16 文字块，输入仅用未压缩的亮度平面。离线 `Host --quality-encode` 和实时 `Host --rtc-gpu` 都能使用模型生成的有符号 QP 图。训练和 OCR 保持独立运行。

## 环境

- Windows x64、CPython 3.12、PowerShell 7。实测 Python 3.12.10，RTX 3060 12 GB，驱动 610.88。安装 [requirements.txt](requirements.txt) 中的 CUDA 12.8 版 PyTorch，下载约 2.86 GB。已有项目专用解释器时，可以直接用它作为 `$py`。
- 字体从本机 `%WINDIR%\Fonts` 读取，详见[数据预设](../presets/text-roi.json)。需要简体中文补充字体、用于字体族隔离测试的 Courier New Bold（`courbd.ttf`）和绘图用的 `msyhbd.ttc`。不分发字体文件。训练和验证须用同一套字体文件。
- 数据集约 1.3 GB，画质实验启动时至少留 12 GiB。训练和离线推断可选 `--device cpu`，画质实验的编码仍需 NVENC。精确复现实测权重需相同的软硬件环境，CPU 训练可能选择不同参数。

```powershell
py -3.12 -m venv .venv
$py = '.\.venv\Scripts\python.exe'
& $py -m pip install -r ml/requirements.txt
& $py -m pytest ml/tests -q
```

这台机器使用独立的 `out/tools/ml/venv/` 环境。若已按此布局配置，运行 `$py = '.\out\tools\ml\venv\Scripts\python.exe'` 即可。不要把 PyTorch 安装进 W08 的嵌入式评分环境。

## 导出和验证实时引擎

在 x64 Developer PowerShell 中从仓库根目录运行。默认构建不开启 TensorRT。可选插件使用项目内的 CUDA 12.8.1 编译器、运行库、CCCL 和 TensorRT 10.13.3.9 SDK。压缩包合计约 1.87 GB。[安装脚本](../tools/setup-ai.ps1)下载到 `out/tools/ai`，按固定 SHA-256 校验。使用 Visual Studio 2022 的 x64 编译环境，NVCC 需要能定位 `VC/Auxiliary/Build/vcvarsall.bat`。

```powershell
pwsh -NoProfile -File tools/setup-ai.ps1
$wheel = 'out/tools/ai/TensorRT-10.13.3.9/python/tensorrt-10.13.3.9-cp312-none-win_amd64.whl'
& $py -m pip install -r ml/requirements-export.txt
& $py -m pip install --no-deps $wheel
cmake --preset win-release -DFLUXSTREAM_RTC=ON -DFLUXSTREAM_TENSORRT=ON
cmake --build --preset win-release --parallel 4
& $py -m ml.export out/models/text-roi-v1
```

如果使用本机 `out/tools/ml` 下由 uv 管理的环境，可用以下两行替换上面的两条 pip 安装命令。

```powershell
& .\out\tools\ml\uv.exe pip install --python $py -r ml/requirements-export.txt
& .\out\tools\ml\uv.exe pip install --python $py --no-deps $wheel
```

每次导出使用新目录。只做 CPU 校验时，安装 `requirements-export.txt` 后执行 `& $py -m ml.export runs/w10-onnx --onnx-only`，可跳过 SDK、插件和 wheel。FP32 ONNX 文件固定使用 opset 17，TensorRT 从它的副本构建，输入及前四层卷积使用 FP16，分类头和 sigmoid 保留 FP32。模型只处理单帧，显式关闭 TF32，工作区上限为 256 MiB。

`metrics.json` 记录验证帧、输入指纹、权重与产物哈希、构建环境、算子精度及误差。达到[预设容差](export.py)才写出 `text-roi.plan`。引擎与系统和 GPU 有关，请在目标机器上自行构建并只加载可信的本地产物。仓库不提交引擎、SDK 或采集数据。验证已导出的引擎及 C++ 端完整路径可运行以下命令。

```powershell
$env:FLUXSTREAM_TRT_PLAN = (Resolve-Path out/models/text-roi-v1/text-roi.plan).Path
$env:FLUXSTREAM_ROI_PROBE = (Resolve-Path out/build/win-release/ai/roi_gpu_probe.exe).Path
& $py -m pytest ml/tests -q -rs
ctest --preset win-release -R 'roi_age|ai_fallback|device_reset' --no-tests=error
pwsh -NoProfile -File tools/lab.ps1 -Case ai-overload
```

导出对照覆盖 12 张验证静图和 5 段验证视频的 4 个时刻。设置两个环境变量后，还会将相同的 32 张全分辨率 Y 图送入独立的原生探针，逐字节对比 C++ GPU 和 Python TensorRT 的选区图。仅安装训练环境时，pytest 会标记跳过缺少依赖的导出或 GPU 测试。双进程演示和统计口径见[实时推理记录](../docs/week-10.md)。

## 只加载已训练模型

以下示例在 CPU 上用第一张验证图生成 8,160 字节的 QP 图。只需已安装的 Python 依赖与本机字体。模型文件仅包含数值数组，加载时禁用 pickle。预设中的概率阈值和预算针对 1080p30、2 Mbps 的验证集。

```powershell
@'
import torch
from ml import data
from ml.model import load_weights, normalize, select
from ml.render import Document

root = data.ROOT / "ml/weights/text-roi-v1"
card = data.read(root / "selection.json")
weights = root / "weights.npz"
assert data.digest(weights) == card["weights"]
spec = next(data.documents(data.checked_preset(), "validation"))
y, _, _ = Document(spec).frame(0)
image = torch.from_numpy(data.thumbnail(y))[None]
with torch.inference_mode():
    p = load_weights(weights)(normalize(image))[0, 0].numpy()
qp = select(p, card["threshold"], card["cap"]) * card["delta"]
assert qp.shape == (68, 120) and qp.nbytes == 8160
print(spec["id"], (qp < 0).sum(), qp.dtype)
'@ | & $py -
```

## 从头复现

输出目录必须是新目录。重跑时换一个 `$id`。数据构建会比对 [W08 预留组](../presets/quality-baseline.json) 和[独立测试清单](../presets/text-roi-test.csv)，只渲染训练和验证。脚本不会读取用户桌面。

```powershell
$id = 'w09-' + (Get-Date -Format 'yyyyMMdd-HHmmss')
$data = "datasets/$id"
$run = "runs/$id"
& $py -m ml.data $data
& $py -m ml.train $data "$run/model" --device cuda
& $py -m ml.report $data "$run/model" "$run/report" --device cuda
```

| 产物 | 阅读方式 |
|---|---|
| `manifest.json`、`train.csv`、`validation.csv` | 字体、渲染器、预设与数组的 SHA-256，文档、帧号与缩略图指纹 |
| `model/overfit.json`、`training.json` | 32 张样本对齐检查，正式训练的逐轮损失、验证指标、最优轮次、重载误差与数据来源 |
| `model/weights.npz`、`thresholds.csv` | PyTorch 参数与 BN 统计量，未限额时的各阈值统计 |
| `report/validation.csv` | 全量和四类画面的 TP、FP、FN、精确率、召回率与 F1。`budget_fn` 是 FN 中被面积上限额外裁掉的真阳性数 |
| `report/errors.png`、`errors.csv` | 每类选原始概率最高的误检和最低的漏检。保留原图、字形、帧号、墨迹像素数与从零开始的块坐标 |

## 在实际码流上选参

先按[项目构建说明](../README.md#构建与运行)构建 `win-release`，可关闭 WebRTC。运行下面的命令准备 FFmpeg、W08 识别器和离线对照。保留整个模型目录，脚本会核对权重和数据来源。在预设、渲染器和字体哈希一致的环境下，也可以直接用 `ml/weights/text-roi-v1` 替换 `"$run/model"`，跳过训练。

```powershell
pwsh -NoProfile -File tools/setup-video.ps1
pwsh -NoProfile -File tools/setup-quality.ps1
& $py -m ml.tune "$run/model" "$run/tune" --device cuda
```

查看 `tune/selection.json` 中的阈值、面积上限和 ΔQP。`attempts.csv` 保留试编字节统计，`scores.csv` 与 `categories.csv` 保留总分和分场景指标。`blocks.csv` 逐帧给出文字像素总数、各预算实际选块数及覆盖的文字像素数，剔除 `frames.csv` 中的预热段（`epoch=0`）后再汇总。码率超差、原图 OCR 不可靠、校验失败或无可接受方案都会以非零状态退出。原始 NV12 和二值掩码只用于试编，退出后保留哈希与压缩视频。

打开 `tune/crops.png` 按原尺寸比较同一行在不同编码方法下的表现。`tune/crops.json` 记录对应的真值、行识别结果和裁剪坐标。`tune/coverage.csv` 按帧平均统计模型与 Sobel 的字形覆盖率。Sobel 逐帧使用模型选出的块数，再独立按边缘密度排名。`tune/symbols.csv` 单列含标点的小字号行及其 OCR 计分。详见[第 9 周报告](../docs/week-09.md)。请勿使用独立测试组调参。

## 冻结测试集与端到端评测

第 11 周采用 `text-roi-v1` 的原始权重与选区参数，检查 [W09 测试清单](../presets/text-roi-test.csv)、字体、导出引擎和识别器的哈希。完整入口为 `pwsh -File tools/lab.ps1 -Case quality-final`，默认按环境变量 `FLUXSTREAM_PYTHON`、`.venv`、`out/tools/ml/venv` 的顺序选择解释器。运行后保留画质测试的中间码流和评分记录。已生成完整数据时可用 `& $py -m ml.final_report runs/<run_id>` 重新生成离线 HTML。[实验步骤与边界](../docs/week-11.md)说明不同组的输入、输出及比较条件。


## 第 15 周开发集原图 OCR

W11 测试集保留为回归集。新一轮校准只读[开发集](../presets/reading-v2-dev.csv)。准备 Windows x64、PowerShell 7.2 及以上版本和[锁定字体](../presets/reading-v2-lock.json)，在仓库根目录执行下列命令。

```powershell
pwsh -NoProfile -File tools/lab.ps1 -Case reference-check
```

该入口会调用 `tools/setup-quality.ps1`，直接使用固定的 CPU 版 ONNX Runtime 和 PP-OCRv4 模型。可以跳过 C++ 构建、FFmpeg、PyTorch、TensorRT 和 GPU 环境。每次运行在 `runs/` 下新建目录。先查看 `blind.png` 并独立抄录，再看 `key.json`。在 `errors.json` 中按 `index` 取四位补零的 `originals/0000.png` 一类文件。图像包含固定的原始上下文，未做 OCR 缩放。`report.md` 和 `scores.csv` 分列严格 CER 及去空格诊断，`manifest.json` 保存指纹和门槛判断。

如需复现选参对照，可使用上面配置的 ML 解释器执行下列命令。它重复同一批开发帧的所有固定配置，耗时更长。检查程序始终采用[识别规则](../presets/reading-ocr-v2.json)预先指定的配置，不会按当次结果重新选择。

```powershell
& $py -B -X utf8 -u -m ml.reference "runs/reference-compare-$([guid]::NewGuid().ToString('N'))" --compare
```

清单或字体不匹配时请先核对文件与版本。保留原指纹和失败记录，避免重写已冻结的数据。[W15 记录](../docs/week-15.md)给出了同环境复测结果和误读样例。
