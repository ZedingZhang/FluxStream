"""The sender predicts one probability per 16x16 H.264 macroblock."""
from pathlib import Path

import numpy as np
import torch
from torch import nn


class TextROI(nn.Module):
    def __init__(self):
        super().__init__()
        layers = []
        channels = 1
        for width, stride in ((8, 2), (16, 2), (32, 2), (32, 1)):
            layers.extend((nn.Conv2d(channels, width, 3, stride=stride, padding=1, bias=False),
                           nn.BatchNorm2d(width), nn.ReLU()))
            channels = width
        self.logits = nn.Sequential(*layers, nn.Conv2d(channels, 1, 1))

    def forward(self, value):
        return torch.sigmoid(self.logits(value))


def normalize(planes):
    """B x 544 x 960 studio-range Y bytes to B x 1 x 544 x 960 floats."""
    return planes[:, None].float().sub_(16).div_(219)


def save_weights(model, path):
    # Only numeric arrays. No pickle, optimizer or machine paths.
    with Path(path).open("wb") as output:
        np.savez(output, **{k: v.detach().cpu().numpy() for k, v in model.state_dict().items()})


def load_weights(path):
    model = TextROI()
    with np.load(path, allow_pickle=False) as arrays:
        state = {k: torch.from_numpy(arrays[k]) for k in arrays.files}
    for k, v in model.state_dict().items():
        arr = state.get(k)
        if arr is None or v.shape != arr.shape or v.dtype != arr.dtype or not torch.isfinite(arr).all():
            raise ValueError(f"Invalid model tensor {k}")
    model.load_state_dict(state)
    return model.eval()


def select(probability, threshold, cap):
    """Rank in raster order for ties. Never fill the budget below threshold."""
    if (probability.shape != (68, 120) or not np.isfinite(probability).all()
            or not 0 <= threshold <= 1 or not 0 < cap <= 2040):
        raise ValueError("Invalid probability map, threshold or block cap")
    indices = np.flatnonzero(probability >= threshold)
    if len(indices) > cap:
        rank = np.argsort(-probability.ravel()[indices], kind="stable")
        indices = indices[rank[:cap]]
    result = np.zeros(probability.shape, np.int8)
    result.flat[indices] = 1
    return result


def counts(predicted, reference):
    if predicted.shape != reference.shape:
        raise ValueError("Prediction and reference grids differ")
    tp = int(np.count_nonzero(np.logical_and(predicted, reference)))
    fp = int(np.count_nonzero(predicted)) - tp
    fn = int(np.count_nonzero(reference)) - tp
    return dict(tp=tp, fp=fp, fn=fn, precision=tp / max(tp+fp, 1), recall=tp / max(tp+fn, 1),
                f1=2*tp / max(2*tp+fp+fn, 1))
