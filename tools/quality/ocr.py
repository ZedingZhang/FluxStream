"""Line recognition with the pinned PP-OCRv4 recognition model, no detector."""
import hashlib
from pathlib import Path
import sys

import cv2
import numpy as np
import onnxruntime as ort


def word_crops(crop, padding):
    """Find wide background runs using pixels alone, without a transcript or space count."""
    px, py = padding
    background = int(np.median(crop[[0, -1]]))
    contrast = np.abs(crop.astype(np.int16) - background)
    ink = np.flatnonzero((contrast > 60).any(axis=0))
    gaps = np.diff(ink) - 1
    if not np.any(gaps > 0):
        return [crop]
    # Both gates matter: small intra-glyph gaps and loose monospaced
    # punctuation must not automatically turn into word boundaries.
    threshold = max(4, .30*(len(crop)-2*py), 2.5*np.median(gaps[gaps > 0]))
    start = 0
    pieces = []
    for i in np.flatnonzero(gaps >= threshold):
        margin = min(px, gaps[i]//2)
        pieces.append(crop[:, start:ink[i]+1+margin])
        start = ink[i+1]-margin
    pieces.append(crop[:, start:])
    return pieces


class Recognizer:
    def __init__(self, model=None):
        if model is None:
            model = Path(sys.executable).with_name("recognizer.onnx")
        self.digest = hashlib.sha256(model.read_bytes()).hexdigest()
        config = ort.SessionOptions()
        config.intra_op_num_threads = 3
        config.inter_op_num_threads = 1
        self.session = ort.InferenceSession(str(model), config, providers=["CPUExecutionProvider"])
        alphabet = self.session.get_modelmeta().custom_metadata_map["character"]
        self.symbols = [""] + alphabet.splitlines() + [" "]
        if self.session.get_outputs()[0].shape[-1] != len(self.symbols):
            raise ValueError("Unexpected OCR alphabet")
        self.cache = {}

    def read_reference(self, crops, *, padding, width_percent, split_words=False):
        """W15 only. Every detected break predicts one ASCII space, including false positives."""
        if not split_words:
            return self.read(crops, width_percent=width_percent, trim=False)
        groups = [word_crops(crop, padding) for crop in crops]
        words = self.read([c for group in groups for c in group], width_percent=width_percent, trim=False)
        source = iter(words)
        return [" ".join(next(source) for _ in group) for group in groups]

    def read(self, crops, *, width_percent=100, trim=True):
        """Resize to height 48 with optional horizontal scaling, then decode greedy CTC."""
        if type(width_percent) is not int or width_percent <= 0:
            raise ValueError("Expected a positive integer width percentage")
        keys = []
        groups = {}
        for crop in crops:
            key = (crop.shape, hashlib.sha256(crop.tobytes()).digest())
            if width_percent != 100:
                key += (width_percent,)
            keys.append(key)
            if key in self.cache:
                continue
            h, w = crop.shape
            width = (w * 48 * width_percent + h * 100 - 1) // (h * 100)
            padded = max(320, (width + 31) // 32 * 32)
            groups.setdefault(padded, {})[key] = (crop, width)
        for padded, group in groups.items():
            items = list(group.items())
            for start in range(0, len(items), 8):
                batch = items[start:start + 8]
                data = np.zeros((len(batch), 3, 48, padded), np.float32)
                for i, (_, (crop, width)) in enumerate(batch):
                    image = cv2.resize(crop, (width, 48), interpolation=cv2.INTER_LINEAR)
                    data[i, :, :, :width] = image.astype(np.float32) / 127.5 - 1
                scores, = self.session.run(None, {"x": data})
                for (key, _), line in zip(batch, scores.argmax(axis=2), strict=True):
                    indices = line[np.r_[True, line[1:] != line[:-1]]]
                    self.cache[key] = "".join(self.symbols[i] for i in indices)
        return [self.cache[k].strip(" ") if trim else self.cache[k] for k in keys]
