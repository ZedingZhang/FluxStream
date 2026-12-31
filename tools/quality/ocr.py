"""Line recognition with the pinned PP-OCRv4 recognition model, no detector."""
import hashlib
from pathlib import Path
import sys

import cv2
import numpy as np
import onnxruntime as ort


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

    def read(self, crops):
        """Aspect fit luma to height 48, right pad to a multiple of 32, CTC greedy."""
        keys = [(c.shape, hashlib.sha256(c.tobytes()).digest()) for c in crops]
        groups = {}
        for key, crop in zip(keys, crops):
            if key in self.cache:
                continue
            h, w = crop.shape
            width = (w * 48 + h - 1) // h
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
                    self.cache[key] = "".join(self.symbols[i] for i in indices).strip(" ")
        return [self.cache[k] for k in keys]
