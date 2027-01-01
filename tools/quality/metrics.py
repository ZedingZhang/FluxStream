"""Shared metrics for offline, full-resolution, limited-range Y planes."""
from functools import lru_cache
import math

import cv2
import numpy as np

CRITICAL = ".-+±()[]{};<>0O1Il"


def edits(truth, prediction, *, trim=True):
    """Return S+D+I, reference length, and missed/substituted critical characters."""
    if trim:
        truth, prediction = truth.strip(" "), prediction.strip(" ")
    if truth == prediction:
        return 0, len(truth), 0
    # Align on Unicode code points. Break equal-distance ties consistently
    # with substitution before deletion before insertion.
    prev = [(i, 0) for i in range(len(prediction) + 1)]
    for i, ref in enumerate(truth, 1):
        critical = int(ref in CRITICAL)
        row = [(i, prev[0][1] + critical)]
        for j, actual in enumerate(prediction, 1):
            if ref == actual:
                row.append(prev[j - 1])
                continue
            replace, delete, insert = prev[j - 1], prev[j], row[-1]
            n, lost = min((replace[0], replace[1] + critical),
                          (delete[0], delete[1] + critical), insert, key=lambda pair: pair[0])
            row.append((n + 1, lost))
        prev = row
    return prev[-1][0], len(truth), prev[-1][1]


def cer(errors, characters):
    return errors / characters if characters else None


def rate_gap(rates):
    if not rates or any(not math.isfinite(r) or r <= 0 for r in rates):
        raise ValueError("Missing video throughput")
    return (max(rates) - min(rates)) / min(rates)


def marker(frame, epoch):
    """Same 48-bit little-endian layout and CRC-8 as src/capture/frame_id.h."""
    if not 0 < frame < 2**32 or not 0 <= epoch < 256:
        raise ValueError("Invalid source ID")
    value = frame | (epoch << 32)
    check = 255
    for byte in value.to_bytes(5, "little"):
        check ^= byte
        for _ in range(8):
            check = ((check << 1) ^ (7 if check & 128 else 0)) & 255
    return value | (check << 40)


def stamp(y, frame, epoch):
    bits = marker(frame, epoch)
    y[:8, :288] = np.repeat([235 if bits & (1 << i) else 16 for i in range(48)], 6)


def verify_frames(strips, epochs):
    """Reject gaps, duplicates, reordering and corruption before scoring any lines."""
    if strips.shape != (len(epochs), 8, 288):
        raise ValueError(f"Wrong marker stream size {strips.shape}, expected {len(epochs)} frames")
    ids = (strips[:, 4, 3::6] > 127).astype(np.int64) @ (1 << np.arange(48, dtype=np.int64))
    for frame, (value, epoch) in enumerate(zip(ids, epochs, strict=True), 1):
        if value != marker(frame, epoch):
            raise ValueError(f"Bad pixel ID, layout or CRC at frame {frame}: {int(value):012x}")


def text_mask(shape, boxes, pad=0):
    """Rasterize the union of visible, half-open rectangles; avoid negative slicing."""
    h, w = shape
    mask = np.zeros(shape, np.uint8)
    for x0, y0, x1, y1 in boxes:
        if x0 < x1 and y0 < y1:
            mask[max(0, y0-pad):max(0, min(y1+pad, h)), max(0, x0-pad):max(0, min(x1+pad, w))] = 1
    return mask


def density(mask):
    # Use the true area of clipped macroblocks (only eight rows at 1080p).
    h, w = mask.shape
    y = np.r_[0:h:16, h]
    x = np.r_[0:w:16, w]
    corners = cv2.integral(mask)[np.ix_(y, x)]
    return np.diff(np.diff(corners, axis=0), axis=1) / np.outer(np.diff(y), np.diff(x))


@lru_cache
def tie_order(count):
    # A spatially scattered but fixed secondary key, independent of scene truth.
    return (np.arange(count, dtype=np.int64) * 2654435761) & 0xffffffff


def choose_blocks(scores, count):
    if not 0 < count <= scores.size // 4 or np.count_nonzero(scores > 0) < count:
        raise ValueError(f"Cannot select {count} nonempty blocks from {np.count_nonzero(scores)}")
    best = np.lexsort((tie_order(scores.size), -scores.ravel()))[:count]
    selected = np.zeros(scores.size, np.int8)
    selected[best] = 1
    return selected.reshape(scores.shape)


def sobel_density(y, top):
    dx = cv2.Sobel(y, cv2.CV_16S, 1, 0, ksize=3)
    dy = cv2.Sobel(y, cv2.CV_16S, 0, 1, ksize=3)
    strength = cv2.add(cv2.convertScaleAbs(dx), cv2.convertScaleAbs(dy))
    edges = (strength >= 96).astype(np.uint8)
    edges[:top] = 0
    return density(edges)


def maps(y, boxes, count, top):
    text = density(text_mask(y.shape, boxes))
    oracle = choose_blocks(text, count)
    sobel = choose_blocks(sobel_density(y, top), count)
    return sobel, oracle, float(text[sobel != 0].sum() / text.sum()), float(text[oracle != 0].sum() / text.sum())


def background_ssim(original, decoded, boxes, top):
    """Local SSIM. Discard centers whose 11x11 window overlaps text, HUD or image bounds."""
    def blur(img):
        return cv2.GaussianBlur(img, (11, 11), 1.5)

    if original.shape != decoded.shape:
        raise ValueError("SSIM dimensions differ")
    mask = text_mask(original.shape, boxes, pad=5)
    mask[:top+5] = mask[-5:] = mask[:, :5] = mask[:, -5:] = 1
    valid = mask == 0
    if not valid.any():
        raise ValueError("No visible background")
    a = original.astype(np.float32)
    b = decoded.astype(np.float32)
    ma, mb = blur(a), blur(b)
    va = blur(a * a) - ma * ma
    vb = blur(b * b) - mb * mb
    cov = blur(a * b) - ma * mb
    c1, c2 = (0.01 * 219) ** 2, (0.03 * 219) ** 2
    ssim = ((2*ma*mb + c1) * (2*cov + c2)) / ((ma*ma + mb*mb + c1) * (va + vb + c2))
    return float(np.mean(ssim, where=valid, dtype=np.float64))
