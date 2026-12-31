"""Verify the static CPU graph and, when installed, a real TensorRT engine."""
from importlib.util import find_spec
import os
from pathlib import Path
import subprocess

import numpy as np
import pytest
import torch

PLAN = os.environ.get("FLUXSTREAM_TRT_PLAN")
if PLAN is None and find_spec("onnx") is None:
    pytest.skip("Install ml/requirements-export.txt to test model export", allow_module_level=True)

import onnx
from ml import data, export, motion, preview
from ml.model import load_weights


@pytest.fixture(scope="module")
def cpu_export(tmp_path_factory):
    out = tmp_path_factory.mktemp("export") / "cpu"
    export.export(out, onnx_only=True)
    return out


def test_onnx_parity(cpu_export):
    report = data.read(cpu_export / "metrics.json")
    assert report["passed"] and "tensorrt" not in report
    assert not (cpu_export / "text-roi.plan").exists()
    assert report["sha256"]["text-roi.onnx"] == data.digest(cpu_export / "text-roi.onnx")
    assert report["policy"] == dict(threshold=.9, cap=1200, delta=-5)
    # SHA-256 of the same rows from the published W09 validation-y.npy, in sample order.
    assert report["validation"]["thumbnail_sha256"] == (
        "5a10d287b2ba8341c63457b8f484d837dda1a20c97b010231862cd382b76eb30")
    frames = report["validation"]["samples"]
    allowed = {(doc["id"], t) for doc, t in data.sample_index(data.checked_preset(), "validation")}
    selected = {(f["id"], f["frame"]) for f in frames}
    assert len(frames) == len(selected) == 32 and selected <= allowed
    assert len({doc for doc, _ in selected if "-clip-" in doc}) == 5
    assert {f["category"] for f in frames} == {"zh", "code", "cad", "mixed"}
    scores = report["onnx"]["vs_pytorch"]
    assert scores["max_abs"] <= 1e-4 and scores["mean_abs"] <= 1e-6
    assert scores["min_iou"] >= .995 and scores["validation"]["f1"] > .85
    with pytest.raises(FileExistsError):
        export.export(cpu_export, onnx_only=True)


def test_explicit_engine_precisions(cpu_export):
    path = cpu_export / "text-roi.onnx"
    original = onnx.load(path)
    graph = onnx.load_from_string(export.engine_graph(path))
    inferred = onnx.shape_inference.infer_shapes(graph).graph
    fp16, fp32 = onnx.TensorProto.FLOAT16, onnx.TensorProto.FLOAT
    assert original.graph.input[0].type.tensor_type.elem_type == fp32
    assert inferred.input[0].type.tensor_type.elem_type == fp16
    assert inferred.output[0].type.tensor_type.elem_type == fp32
    # Four Conv+ReLU pairs feed the FP32 cast, classifier and sigmoid.
    assert [t.type.tensor_type.elem_type for t in inferred.value_info] == [fp16]*8 + [fp32]*2


def test_tensorrt_parity(cpu_export):
    if PLAN is not None:
        plan = Path(PLAN).read_bytes()
    else:
        if find_spec("tensorrt") is None or not torch.cuda.is_available():
            pytest.skip("TensorRT and CUDA required to build and run the FP16 engine")
        plan = export.build_engine(export.engine_graph(cpu_export / "text-roi.onnx"))
    images, truth, validation = export.validation(data.checked_preset())
    report = data.read(cpu_export / "metrics.json")
    assert validation == report["validation"]
    net = load_weights(export.BUNDLE / "weights.npz")
    with torch.inference_mode():
        reference = torch.cat([net(x) for x in images.split(1)])[:, 0].numpy()
    actual, layers = export.run_engine(plan, images)
    assert layers
    scores = export.compare(reference, actual, report["policy"], truth)
    assert scores["max_abs"] <= .05 and scores["mean_abs"] <= .001
    assert scores["min_iou"] >= .97 and scores["validation"]["f1"] > .85


def test_d3d11_gpu_maps(tmp_path):
    probe = os.environ.get("FLUXSTREAM_ROI_PROBE")
    if not probe:
        pytest.skip("Set FLUXSTREAM_ROI_PROBE and FLUXSTREAM_TRT_PLAN for native D3D11 parity")
    assert PLAN
    with (tmp_path / "luma.y").open("wb") as raw:
        images, _, _ = export.validation(data.checked_preset(), raw=raw)
    maps = tmp_path / "result.qp"
    subprocess.run([probe, PLAN, tmp_path / "luma.y", maps], check=True, timeout=90)
    actual = np.fromfile(maps, dtype=np.int8).reshape(-1, 68, 120)
    probabilities, _ = export.run_engine(Path(PLAN).read_bytes(), images)
    expected = np.stack([-5 * export.select(p, .90, 1200) for p in probabilities])
    np.testing.assert_array_equal(actual, expected)


def test_motion_sweep_boundaries():
    y = np.full((1080, 1920), 16, np.uint8)
    y[30, 30] = 235
    sig = motion.signature(y)
    assert sig.shape == (18, 32) and sig[0, 0] == 255 and sig.sum() == 255
    stats = motion.evaluate([(28, 5, 1), (29, 5, 5)], 5)
    assert stats["kept"] == 1 and stats["lost_fraction"] == .2
    assert motion.evaluate([(29, 1, 1)], 5)["lost_fraction"] is None


def test_preview_clips_last_macroblock_row():
    source = np.zeros((1080, 1920, 3), np.uint8)
    qp = np.zeros((68, 120), np.int8)
    qp[-1, -1] = -5
    marked = preview.overlay(source, qp)
    assert np.count_nonzero(marked.any(axis=2)) == 8 * 16
    assert marked[-1, -1].any() and not source.any()
    qp[0, 0] = 5
    with pytest.raises(ValueError):
        preview.overlay(source, qp)


def test_iou_uses_capped_blocks_and_includes_empty_frames():
    policy = dict(threshold=.9, cap=1)
    before = np.zeros((2, 68, 120), np.float32)
    before[0, 0, :2] = .95
    after = before.copy()
    after[0, 0, 1] = .96
    scores = export.compare(before, after, policy, before >= .9)
    assert scores["min_iou"] == 0 and scores["mean_iou"] == .5
    assert scores["changed_blocks"] == 2 and scores["selected_blocks"] == 1
    after[0, 0, 1] = np.nan
    with pytest.raises(ValueError, match="probabilities"):
        export.compare(before, after, policy, before >= .9)
