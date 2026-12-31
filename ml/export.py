"""Export the W09 sender model and check its deployed block policy on validation frames."""
import argparse
from functools import cache
from hashlib import sha256
import json
import os
from pathlib import Path
import platform

import numpy as np
import onnx
import onnxruntime as ort
import torch

from . import data
from .model import counts, load_weights, normalize, select
from .render import Document
from .train import read_result

BUNDLE = data.ROOT / "ml/weights/text-roi-v1"
LUMA = (1, 1, 544, 960)
PROBABILITY = (1, 1, 68, 120)
OPSET = 17
TRT_VERSION = "10.13.3.9"
WORKSPACE = 256 << 20
LIMITS = {
    "onnx": dict(max_abs=1e-4, mean_abs=1e-6, min_iou=.995),
    "tensorrt": dict(max_abs=.05, mean_abs=.001, min_iou=.97),
}


def validation(config, *, raw=None):
    """Three stills per category and four sampled offsets from every validation clip."""
    samples, planes, masks = [], [], []
    for spec in data.documents(config, "validation"):
        if spec["kind"] == "still" and len(samples) >= 12:
            continue
        page = Document(spec)
        for t in ((0,) if spec["kind"] == "still" else (0, 100, 200, 290)):
            y, alpha, _ = page.frame(t)
            if raw is not None:
                raw.write(y.tobytes())
            planes.append(data.thumbnail(y))
            masks.append(data.targets(alpha))
            samples.append(dict(id=spec["id"], frame=t, category=spec["category"]))
    images = np.stack(planes)
    return normalize(torch.from_numpy(images)), np.stack(masks), dict(
        samples=samples, thumbnail_sha256=sha256(images).hexdigest())


def export_onnx(net, path):
    # The static TorchScript exporter folds each Conv+BN pair into a single Conv.
    torch.onnx.export(net, torch.zeros(LUMA), path, dynamo=False, opset_version=OPSET,
                      input_names=["luma"], output_names=["probability"])
    onnx.checker.check_model(path, full_check=True)


def run_onnx(path, images):
    options = ort.SessionOptions()
    options.intra_op_num_threads = 2
    session = ort.InferenceSession(str(path), options, providers=["CPUExecutionProvider"])
    for tensors, name, shape in ((session.get_inputs(), "luma", LUMA),
                                 (session.get_outputs(), "probability", PROBABILITY)):
        tensor, = tensors
        if (tensor.name, tensor.type, tuple(tensor.shape)) != (name, "tensor(float)", shape):
            raise ValueError(f"Unexpected FP32 ONNX tensor {tensor}")
    return np.stack([session.run(["probability"], {"luma": x.numpy()})[0][0, 0]
                     for x in images.split(1)])


def engine_graph(path):
    """Make precision explicit in a copy. Keep the 1x1 head and sigmoid in FP32 for ranking."""
    model = onnx.load(path)
    graph = model.graph
    if [n.op_type for n in graph.node] != ["Conv", "Relu"]*4 + ["Conv", "Sigmoid"]:
        raise ValueError("Expected the folded TextROI network")
    head = graph.node[-2]
    graph.input[0].type.tensor_type.elem_type = onnx.TensorProto.FLOAT16
    for weight in graph.initializer:
        if weight.name not in head.input:
            values = onnx.numpy_helper.to_array(weight).astype(np.float16)
            weight.CopyFrom(onnx.numpy_helper.from_array(values, weight.name))
    cast = onnx.helper.make_node("Cast", [head.input[0]], ["features"], to=onnx.TensorProto.FLOAT)
    head.input[0] = "features"
    graph.node.insert(len(graph.node)-2, cast)
    onnx.checker.check_model(model, full_check=True)
    return model.SerializeToString()


@cache
def tensorrt():
    if not torch.cuda.is_available():
        raise RuntimeError("TensorRT requires CUDA. Use --onnx-only for CPU validation.")
    # The Windows SDK wheel locates its DLLs by scanning the process PATH.
    sdk = data.ROOT / "out/tools/ai" / f"TensorRT-{TRT_VERSION}" / "lib"
    if sdk.is_dir():
        os.environ["PATH"] = str(sdk) + os.pathsep + os.environ["PATH"]
    import tensorrt as trt

    if trt.__version__ != TRT_VERSION:
        raise ValueError(f"Expected TensorRT {TRT_VERSION}, got {trt.__version__}")
    return trt


def build_engine(graph):
    trt = tensorrt()
    logger = trt.Logger(trt.Logger.WARNING)
    builder = trt.Builder(logger)
    network = builder.create_network(1 << int(trt.NetworkDefinitionCreationFlag.STRONGLY_TYPED))
    parser = trt.OnnxParser(network, logger)
    if not parser.parse(graph):
        raise ValueError("\n".join(str(parser.get_error(i)) for i in range(parser.num_errors)))
    config = builder.create_builder_config()
    config.clear_flag(trt.BuilderFlag.TF32)
    config.set_memory_pool_limit(trt.MemoryPoolType.WORKSPACE, WORKSPACE)
    config.profiling_verbosity = trt.ProfilingVerbosity.DETAILED
    plan = builder.build_serialized_network(network, config)
    if plan is None:
        raise RuntimeError("TensorRT failed to build the engine")
    return bytes(plan)


def run_engine(plan, images):
    if images.ndim != 4 or tuple(images.shape[1:]) != LUMA[1:] or not images.is_contiguous():
        raise ValueError("Expected contiguous NCHW input for the TensorRT engine")
    trt = tensorrt()
    logger = trt.Logger(trt.Logger.WARNING)
    runtime = trt.Runtime(logger)
    engine = runtime.deserialize_cuda_engine(plan)
    if engine is None or engine.num_io_tensors != 2:
        raise ValueError("Cannot load a two-tensor TextROI engine")
    for name, mode, dtype, shape in (("luma", trt.TensorIOMode.INPUT, trt.float16, LUMA),
                                     ("probability", trt.TensorIOMode.OUTPUT, trt.float32, PROBABILITY)):
        if (engine.get_tensor_mode(name) != mode or engine.get_tensor_dtype(name) != dtype
                or tuple(engine.get_tensor_shape(name)) != shape
                or engine.get_tensor_format(name) != trt.TensorFormat.LINEAR
                or engine.get_tensor_location(name) != trt.TensorLocation.DEVICE):
            raise ValueError(f"Unexpected TensorRT tensor {name}")

    inspector = engine.create_engine_inspector()
    layers = []
    for i in range(engine.num_layers):
        info = json.loads(inspector.get_layer_information(i, trt.LayerInformationFormat.JSON))
        layers.append(dict(name=info["Name"], type=info["LayerType"],
                           weights=info.get("Weights", {}).get("Type"), tactic=info.get("TacticName"),
                           inputs=[t["Format/Datatype"] for t in info["Inputs"]],
                           outputs=[t["Format/Datatype"] for t in info["Outputs"]]))
    if not any(layer["weights"] == "Half" and layer["outputs"] == ["Half"] for layer in layers):
        raise ValueError("No FP16 convolution found in the TensorRT engine")

    context = engine.create_execution_context()
    if context is None:
        raise RuntimeError("TensorRT failed to create the execution context")
    stream = torch.cuda.Stream()
    with torch.cuda.stream(stream):
        # A 68x120 FP32 grid has a 32,640-byte stride. Binding slices of a result
        # batch would break the 256-byte alignment requirement on odd frames.
        x = torch.empty(LUMA, device="cuda", dtype=torch.float16)
        y = torch.empty(PROBABILITY, device="cuda", dtype=torch.float32)
        if (not context.set_tensor_address("luma", x.data_ptr())
                or not context.set_tensor_address("probability", y.data_ptr())):
            raise RuntimeError("TensorRT tensor binding failed")
        results = torch.empty((len(images), *PROBABILITY[2:]), device="cuda", dtype=torch.float32)
        for frame, result in zip(images.to(x).split(1), results, strict=True):
            x.copy_(frame)
            if not context.execute_async_v3(stream.cuda_stream):
                raise RuntimeError("TensorRT inference failed")
            result.copy_(y[0, 0])
        return results.cpu().numpy(), layers


def compare(reference, actual, policy, truth):
    """IoU after threshold and budget, computed separately for each frame."""
    if (actual.shape != reference.shape or actual.shape != truth.shape or actual.dtype != np.float32
            or not np.isfinite(actual).all() or actual.min() < 0 or actual.max() > 1):
        raise ValueError("Invalid output probabilities")

    def chosen(values):
        return np.stack([select(p, policy["threshold"], policy["cap"]) for p in values])

    before, after = chosen(reference), chosen(actual)
    union = (before | after).sum((1, 2))
    changed = (before ^ after).sum((1, 2))
    iou = 1 - changed / np.maximum(union, 1)
    diff = np.abs(reference-actual)
    return dict(max_abs=float(diff.max()), mean_abs=float(diff.mean()), min_iou=float(iou.min()),
                mean_iou=float(iou.mean()), changed_blocks=int(changed.sum()),
                selected_blocks=int(after.sum()), validation=counts(after, truth))


def export(out, *, onnx_only=False):
    torch.set_num_threads(2)
    config = data.checked_preset()
    training, weights = read_result(BUNDLE, config)
    card = data.read(BUNDLE / "selection.json")
    if card["weights"] != training["weights"] or card["threshold"] != training["threshold"]:
        raise ValueError("Selection does not match the published model")
    out.mkdir(parents=True, exist_ok=False)
    path = out / "text-roi.onnx"
    net = load_weights(weights)
    export_onnx(net, path)
    images, truth, validation_set = validation(config)
    with torch.inference_mode():
        reference = torch.cat([net(x) for x in images.split(1)])[:, 0].numpy()
    policy = {k: card[k] for k in ("threshold", "cap", "delta")}
    hashes = {"weights.npz": training["weights"], "selection.json": data.digest(BUNDLE / "selection.json"),
              path.name: data.digest(path)}
    report = dict(validation=validation_set, dataset=training["dataset"], sha256=hashes, policy=policy,
                  input=dict(luma=LUMA, source="1920x1080 uint8 Y", resize="2x2 box average",
                             bottom_pad_rows=4, pad_y=16, normalize="(Y-16)/219"),
                  output=dict(probability=PROBABILITY, dtype="FP32"),
                  python=platform.python_version(), torch=str(torch.__version__),
                  onnx=dict(version=onnx.__version__, opset=OPSET, input_dtype="FP32",
                            runtime=ort.__version__, provider="CPUExecutionProvider"))
    comparisons = {"onnx": run_onnx(path, images)}
    if not onnx_only:
        graph = engine_graph(path)
        plan = build_engine(graph)
        comparisons["tensorrt"], layers = run_engine(plan, images)
        hashes["text-roi.plan"] = sha256(plan).hexdigest()
        report["tensorrt"] = dict(version=tensorrt().__version__, cuda=torch.version.cuda,
                                  device=torch.cuda.get_device_name(),
                                  capability=torch.cuda.get_device_capability(),
                                  strongly_typed=True, tf32=False, workspace_bytes=WORKSPACE,
                                  graph_sha256=sha256(graph).hexdigest(), input_dtype="FP16",
                                  head_dtype="FP32", layers=layers)
    report["pytorch"] = compare(reference, reference, policy, truth)
    failed = []
    for name, actual in comparisons.items():
        scores = compare(reference, actual, policy, truth)
        limits = LIMITS[name]
        report[name].update(vs_pytorch=scores, limits=limits)
        if (scores["max_abs"] > limits["max_abs"] or scores["mean_abs"] > limits["mean_abs"]
                or scores["min_iou"] < limits["min_iou"]):
            failed.append(name)
        print(f"{name} vs PyTorch: {scores}")
    report["passed"] = not failed
    data.write(out / "metrics.json", report)
    if failed:
        raise ValueError(f"Parity check failed for {failed}")
    if not onnx_only:
        (out / "text-roi.plan").write_bytes(plan)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--onnx-only", action="store_true", help="Check FP32 ONNX on CPU without TensorRT")
    args = parser.parse_args()
    export(args.out, onnx_only=args.onnx_only)
