"""Compare one startup matrix against the published W13 first attempts, slot by slot."""
import argparse
import csv
from math import isfinite
from pathlib import Path

from . import startup

METRICS = ("viewer_present_return_ms", "host_ai_loaded_ms", "host_roi_nonempty_ms")


def baseline_ms(row, field):
    if row[field] == "":
        return None
    value = float(row[field])
    if not isfinite(value) or value <= 0:
        raise ValueError(f"Invalid baseline {field}")
    return value


def compare(result, baseline):
    """Keep unattempted rows blank. Only compare elapsed times of two successful attempts."""
    with baseline.open(encoding="utf-8-sig", newline="") as stream:
        reference = list(csv.DictReader(stream, strict=True))
    if len(reference) != len(startup.SLOTS):
        raise ValueError("Expected a full baseline including the two diagnostic injections")
    trials = {row["index"]: row for row in result["attempts"]}
    for index, old in enumerate(reference, 1):
        out = startup.schedule(index)
        if any(old[k] != str(v) for k, v in out.items()) or old["outcome"] != ("ok" if index <= 40 else "early_exit"):
            raise ValueError(f"Unexpected W13 baseline at slot {index}")
        row = trials.get(index)
        out.update(boot_sample=row["boot_sample"] if row else None, w13_outcome=old["outcome"],
                   outcome=("invalid" if row["errors"] else row["outcome"]) if row else "not_run")
        for role, keys in (("host", startup.HOST + startup.AI + ("canvas_device", "ai_plugin_loaded", "ai_failed")),
                           ("viewer", startup.VIEWER + ("ice_connected",))):
            ep = row[role] if row else {}
            for event in (*keys, "peer_create", "peer_created", "failure"):
                out[f"{role}_{event}_ms"] = ep.get("events_ms", {}).get(event)
            for key in ("launch_ms", "exit_code", "reason", "drained"):
                out[f"{role}_{key}"] = ep.get(key)
            out[f"{role}_failure"] = ep.get("details", {}).get("failure")
        out["host_ai_failed"] = row["host"]["details"].get("ai_failed") if row else None
        out["driver_query"] = row["driver_query"] if row else None
        out["driver_events"] = len(row["driver_events"]) if row else None
        for field in METRICS:
            value = out[field]
            prior = baseline_ms(old, field)
            if (prior is not None) != (index <= 40 and (field == METRICS[0] or out["ai"])):
                raise ValueError(f"Inconsistent W13 timing at slot {index}")
            out["w13_"+field] = prior
            out["delta_"+field] = (round(value-prior, 3) if out["outcome"] == "ok"
                                   and prior is not None and value is not None else None)
        yield out


def write(root, baseline):
    rows = list(compare(startup.measure(root), baseline))
    with (root/"comparison.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, rows[0], lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("baseline", type=Path)
    args = parser.parse_args()
    write(args.root, args.baseline)
