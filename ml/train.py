"""Gate on 32 training images before starting an independent supervised run."""
import argparse
import csv
from pathlib import Path
import platform
import time

import numpy as np
import torch
from torch.nn import functional as F

from . import data
from .model import TextROI, counts, load_weights, normalize, save_weights, select

BATCH = 8
EPOCHS = 30
PATIENCE = 5
LR = .001
CAPS = (480, 720, 1200, 2040)


def load_split(directory, config, part, device):
    meta = data.read(directory / "manifest.json")
    if any(meta[k] != v for k, v in data.fingerprints(config).items()):
        raise ValueError("Preset, renderer or fonts changed since the data build")
    result = []
    n = len(list(data.sample_index(config, part)))
    for field, shape in (("y", (n, 544, 960)), ("mask", (n, 68, 120))):
        path = directory / f"{part}-{field}.npy"
        if data.digest(path) != meta["files"][path.name]:
            raise ValueError(f"Data checksum mismatch for {path.name}")
        array = np.load(path, allow_pickle=False)
        if array.shape != shape or array.dtype != np.uint8:
            raise ValueError(f"Invalid data in {path.name}")
        result.append(torch.from_numpy(array).to(device))
    return result


def read_result(directory, config):
    result = data.read(directory / "training.json")
    weights = directory / "weights.npz"
    if result["weights"] != data.digest(weights):
        raise ValueError("Weight checksum mismatch")
    if result["inputs"] != data.fingerprints(config):
        raise ValueError("Training and validation inputs differ")
    return result, weights


def loss(logits, target, weight):
    bce = F.binary_cross_entropy_with_logits(logits, target, pos_weight=weight)
    prob = logits.sigmoid()
    dice = (2 * (prob*target).sum() + 1) / (prob.sum() + target.sum() + 1)
    return bce + 1 - dice


@torch.no_grad()
def predict(model, x):
    model.eval()
    return torch.cat([model(normalize(batch))[:, 0] for batch in x.split(BATCH)]).cpu().numpy()


def fit(x, y, seed, *, validation=None, out=None):
    torch.manual_seed(seed)
    net = TextROI().to(x.device)
    optimizer = torch.optim.AdamW(net.parameters(), lr=LR)
    frequency = y.float().mean()
    weight = ((1-frequency) / frequency).sqrt()
    history = []
    best_score = -1
    check = validation is None
    vx, vy = (x, y) if check else validation
    truth = vy.cpu().numpy()
    for epoch in range(1, (250 if check else EPOCHS)+1):
        net.train()
        total = torch.zeros((), device=x.device)
        for ids in torch.randperm(len(x), device=x.device).split(BATCH):
            optimizer.zero_grad(set_to_none=True)
            logits = net.logits(normalize(x[ids]))
            value = loss(logits, y[ids, None].float(), weight)
            value.backward()
            optimizer.step()
            total += value.detach()*len(ids)
        if check and epoch % 10:
            continue
        prob = predict(net, vx)
        if not torch.isfinite(total) or not np.isfinite(prob).all():
            raise ValueError("Non-finite training loss or predictions")
        score = counts(prob >= .5, truth)
        history.append(dict(epoch=epoch, loss=total.item()/len(x), **score))
        print(f"  {epoch:3d} loss {history[-1]['loss']:.4f} F1@0.50 {score['f1']:.4f}", flush=True)
        if check:
            if score["f1"] >= .93:
                shifted = [counts(prob >= .5, np.roll(truth, d, axis=a))["f1"]
                           for a in (1, 2) for d in (-1, 1)]
                if score["f1"] <= max(shifted):
                    raise ValueError("Overfit prediction aligns better with a shifted reference")
                return dict(history=history, best_shifted_f1=max(shifted))
        elif score["f1"] > best_score:
            best_epoch, best_score = epoch, score["f1"]
            save_weights(net, out / "weights.npz")
            best_prob = prob
        elif epoch - best_epoch >= PATIENCE:
            break
    if check:
        raise ValueError("32-sample sanity check did not reach F1 >= 0.93")
    replay = predict(load_weights(out / "weights.npz").to(x.device), vx)
    difference = float(np.abs(replay-best_prob).max())
    if not np.isfinite(difference) or difference > 1e-6:
        raise ValueError("Reloaded weights changed validation predictions")
    return dict(history=history, best_epoch=best_epoch, max_reload_error=difference,
                positive_weight=weight.item()), replay


def threshold_search(prob, truth):
    rows = [dict(threshold=i/100, **counts(prob >= i/100, truth)) for i in range(30, 96, 5)]
    best = max(rows, key=lambda r: (r["f1"], -abs(r["threshold"]-.5)))
    return rows, best["threshold"]


def train(dataset, out, device):
    config = data.checked_preset()
    seed = config["seed"]
    torch.use_deterministic_algorithms(True)
    torch.backends.cudnn.allow_tf32 = False
    torch.set_num_threads(4)
    started = time.monotonic()
    x, y = load_split(dataset, config, "train", device)
    vx, vy = load_split(dataset, config, "validation", device)
    out.mkdir(parents=True, exist_ok=False)
    print("Overfit first 32 training layouts, all eight templates", flush=True)
    check = fit(x[:32], y[:32], seed)
    data.write(out / "overfit.json", check)
    print(f"New model, {len(x)} training and {len(vx)} validation frames", flush=True)
    result, prob = fit(x, y, seed, validation=(vx, vy), out=out)
    truth = vy.cpu().numpy()
    search, threshold = threshold_search(prob, truth)
    with (out / "thresholds.csv").open("w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, list(search[0]))
        writer.writeheader()
        writer.writerows(search)
    budgets = []
    for cap in CAPS:
        selected = np.stack([select(p, threshold, cap) for p in prob])
        budgets.append(dict(cap=cap, mean_blocks=float(selected.sum((1, 2)).mean()),
                            **counts(selected, truth)))
    result.update(seed=seed, training_frames=len(x), validation_frames=len(vx), batch=BATCH,
                  max_epochs=EPOCHS, patience=PATIENCE, lr=LR, threshold=threshold, budgets=budgets,
                  parameters=sum(p.numel() for p in TextROI().parameters()),
                  torch=str(torch.__version__), cuda=torch.version.cuda, python=platform.python_version(),
                  device=torch.cuda.get_device_name() if device == "cuda" else device,
                  elapsed_seconds=round(time.monotonic()-started, 2),
                  inputs=data.fingerprints(config), dataset=data.digest(dataset / "manifest.json"),
                  weights=data.digest(out / "weights.npz"))
    data.write(out / "training.json", result)
    print(f"Best epoch {result['best_epoch']}, threshold {threshold}, saved under {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dataset", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--device", choices=("cuda", "cpu"), default="cuda")
    args = parser.parse_args()
    train(args.dataset, args.out, args.device)
