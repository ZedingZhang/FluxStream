"""One W15 development tape for all W16 calibration and measured replays."""
import csv
from hashlib import sha256
from io import StringIO
from itertools import groupby
from pathlib import Path
import re
import shutil

from . import data, reading
from .reading_manifest import checked_manifest
from .render import H, W

SOURCE = "streams/source.nv12"


def _schedule():
    root = reading.PRESET.parent
    lock = data.read(root / "reading-ocr-v2.json")["corpus_sha256"]
    _, docs, frozen = checked_manifest(root, lock)
    main = {d["id"]: (d, row["image_sha256"]) for d, row in zip(docs, frozen, strict=True)
            if d["motion"] in ("still", "scroll")}
    if len(main) != 304 or not all(key.startswith("dev-") for key in main):
        raise ValueError("Expected only the 304 main development documents")
    frames = []
    layout = still = 0
    # As in W11, repeat the last category first without advancing the sample rotation.
    for epoch, category in enumerate((reading.CATEGORIES[-1], *reading.CATEGORIES)):
        for doc, _ in main.values():
            if doc["category"] != category:
                continue
            layout += 1
            fixed = doc["motion"] == "still"
            picks = [(7*still+5) % 8] if fixed else reading.sample_times(doc)
            for t in range(8 if fixed else 300):
                frames.append(dict(frame=len(frames)+1, layout=layout, document=doc["id"],
                                   category=category, motion=doc["motion"], offset=0 if fixed else t,
                                   sample=int(bool(epoch) and t in picks)))
            if epoch and fixed:
                still += 1
    if len(frames) != 4500 or layout != 380 or sum(r["sample"] for r in frames) != 380:
        raise ValueError("Incomplete development replay schedule")
    return lock, main, frames


def _csv(frames):
    stream = StringIO()
    writer = csv.DictWriter(stream, fieldnames=list(frames[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(frames)
    return stream.getvalue().encode()


def prepare(root: Path) -> list[dict]:
    """Render only the main set. The replay host stamps its own content IDs."""
    lock, main, frames = _schedule()
    quality = root / "quality"
    source = quality / SOURCE
    source.parent.mkdir(parents=True)
    size = len(frames)*W*H*3//2
    if shutil.disk_usage(quality).free < size:
        raise OSError("Insufficient space for the development NV12 tape")
    uv = b"\x80" * (W*H//2)
    digest = sha256()
    with source.open("xb") as stream:
        for key, group in groupby(frames, lambda r: r["document"]):
            doc, expected = main[key]
            seq = reading.Sequence(doc)
            times = reading.sample_times(doc)
            pixels = sha256()
            for offset, copies in groupby(group, lambda r: r["offset"]):
                y = seq.frame(offset)[0]
                if offset in times:
                    pixels.update(sha256(y).digest())
                for _ in copies:
                    for plane in (y, uv):
                        stream.write(plane)
                        digest.update(plane)
            if pixels.hexdigest() != expected:
                raise ValueError(f"Development pixels changed at {key}")
    if source.stat().st_size != size:
        raise ValueError("Incomplete development tape")
    checked_manifest(reading.PRESET.parent, lock)
    metadata = _csv(frames)
    (quality / "frames.csv").write_bytes(metadata)
    data.write(quality / "inputs.json", {"corpus_sha256": lock, "frames.csv": sha256(metadata).hexdigest(),
                                        SOURCE: digest.hexdigest()})
    return frames


def load(root: Path, *, verify_source=False) -> list[dict]:
    """Check the frozen schedule on every use. Reserve the full tape read for verification."""
    lock, _, frames = _schedule()
    quality = root / "quality"
    inputs = data.read(quality / "inputs.json")
    if inputs.get("corpus_sha256") != lock:
        raise ValueError("Development corpus lock changed")
    metadata = _csv(frames)
    if (inputs.get("frames.csv") != sha256(metadata).hexdigest()
            or (quality / "frames.csv").read_bytes() != metadata):
        raise ValueError("Development frame schedule changed")
    source = quality / SOURCE
    digest = inputs.get(SOURCE)
    if (source.stat().st_size != len(frames)*W*H*3//2
            or not isinstance(digest, str) or not re.fullmatch("[0-9a-f]{64}", digest)
            or (verify_source and data.digest(source) != digest)):
        raise ValueError("Development tape changed")
    return frames
