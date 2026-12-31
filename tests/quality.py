"""Offline quality contracts, no GPU needed."""
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/quality"))

from decision import assess_rates, choose, decide, primary_budget
from report import comparison
from media import variants
from metrics import (background_ssim, cer, choose_blocks, density, edits, maps, marker,
                     rate_gap, stamp, text_mask, verify_frames)
from ocr import Recognizer
from scenes import Document, H, TOP, W, load_preset, sample_schedule, sample_truth


class Quality(unittest.TestCase):
    def setUp(self):
        self.preset = load_preset(ROOT / "presets/quality-baseline.json")

    def test_roi_bounds(self):
        boxes = [(-5, -4, 16, 16), (W-16, 0, W+1, 16), (0, H-8, 16, H+1),
                 (W-16, H-8, W, H), (8, 8, 16, 16), (-4, -5, -1, -2), (5, 8, 0, 8)]
        mask = text_mask((H, W), boxes)
        self.assertEqual(mask.sum(), 2 * 16 * (16 + 8))
        scores = density(mask)
        self.assertEqual(scores.shape, (68, 120))
        self.assertEqual(scores.sum(), 4)
        blocks = choose_blocks(scores, 4)
        self.assertEqual(blocks.dtype, np.int8)
        self.assertEqual(blocks.nbytes, 8160)
        self.assertEqual(np.flatnonzero(blocks).tolist(), [0, 119, 8040, 8159])
        self.assertEqual(density(text_mask((H, W), [(0, H-1, 1, H)]))[-1, 0], 1 / 128)
        for invalid in (0, 5, 2041):
            with self.assertRaises(ValueError):
                choose_blocks(scores, invalid)

        for doc in self.preset["development"]:
            scene = Document(doc, self.preset["seed"])
            for step in (0, 389):
                y, _, labels = scene.render(step)
                edges, truth, a, b = maps(y, [row[:4] for row in labels], self.preset["blocks"], TOP)
                for grid in (edges, truth):
                    self.assertEqual(grid.sum(), 720)
                    self.assertFalse(grid[:TOP // 16].any())
                self.assertTrue(0 <= a <= b <= 1)
                for left, top, right, bottom, _ in sample_truth(labels, self.preset, step):
                    self.assertTrue(0 <= left < right <= W and TOP <= top < bottom <= H)
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / "preset.json"
            for field in ("template", "document", "font"):
                doc = self.preset["holdout"][1].copy()
                self.preset["holdout"][1][field] = self.preset["development"][0][field].upper()
                path.write_text(json.dumps(self.preset), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "overlap"):
                    load_preset(path)
                self.preset["holdout"][1] = doc
            for deltas in ([], [-3, 0], [-3, -3], [-52], [1], [-2.5], [False]):
                path.write_text(json.dumps(dict(self.preset, qp_deltas=deltas)), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "QP deltas"):
                    load_preset(path)

    def test_frame_join(self):
        period, positions = sample_schedule(self.preset)
        offsets = [n for n in range(900) if n % period in positions]
        self.assertEqual([n // 15 for n in offsets], list(range(60)))
        self.assertEqual(sorted(n % 60 for n in offsets), list(range(60)))
        # A fixed offset would over-represent IDRs and miss many P-frame positions.
        with self.assertRaisesRegex(ValueError, "GOP"):
            sample_schedule(dict(self.preset, sample_offsets=[0]))

        # Known vectors generated independently by flux::encode_marker.
        self.assertEqual(marker(177, 33), 0x7D21000000B1)
        self.assertEqual(marker(0xA5320117, 255), 0xA9FFA5320117)
        strips = np.empty((4, 8, 288), np.uint8)
        epochs = [0, 1, 1, 2]
        for i, e in enumerate(epochs):
            stamp(strips[i], i + 1, e)
        verify_frames(strips, epochs)
        for order in ([0, 2, 3], [0, 1, 1, 3], [0, 2, 1, 3], [0, 1, 2, 3, 3]):
            with self.assertRaises(ValueError):
                verify_frames(strips[order], epochs)
        with self.assertRaises(ValueError):
            verify_frames(strips, [0, 1, 1, 1])
        strips[-1, 4, 47 * 6 + 3] ^= 255
        with self.assertRaisesRegex(ValueError, "CRC"):
            verify_frames(strips, epochs)

    def test_ocr_metric(self):
        self.assertEqual(edits("", ""), (0, 0, 0))
        self.assertEqual(edits("", "X."), (2, 0, 0))
        self.assertIsNone(cer(2, 0))
        self.assertEqual(cer(3, 2), 1.5)
        self.assertEqual(edits(" 甲 乙 ", "甲 乙"), (0, 3, 0))
        self.assertEqual(edits("甲 乙", "甲乙"), (1, 3, 0))
        # Inserting the leading 0, replacing the old 0 and deleting l costs three.
        self.assertEqual(edits("O0Il1", "0O1I1"), (3, 5, 2))
        for letter, digit in (("O", "0"), ("I", "1"), ("l", "1")):
            self.assertEqual(edits(letter, digit), (1, 1, 1))
            self.assertEqual(edits(digit, letter), (1, 1, 1))
        self.assertEqual(edits("-1.25", "125"), (2, 5, 2))
        self.assertEqual(edits("±", ""), (1, 1, 1))
        self.assertEqual(edits("a；", "A;"), (2, 2, 0))
        self.assertEqual(edits("kitten", "sitting"), (3, 6, 0))
        source = np.full((64, 64), 50, np.uint8)
        altered = source.copy()
        altered[:9] = altered[18:36, 20:40] = 120
        self.assertAlmostEqual(background_ssim(source, altered, [(20, 18, 40, 36)], 9), 1.)
        self.assertLess(background_ssim(source, altered, [], 9), .95)
        with self.assertRaises(ValueError):
            background_ssim(source, altered, [(0, 0, 64, 64)], 0)

        rec = Recognizer()
        self.assertEqual(rec.digest, self.preset["model_sha256"])
        doc = Document(self.preset["development"][0], self.preset["seed"])
        y, _, labels = doc.render(0)
        lines = sample_truth(labels, self.preset, 0)
        crops = [y[t:b, l:r] for l, t, r, b, _ in lines]
        output = rec.read(crops)
        self.assertEqual(output[::-1], rec.read(crops[::-1]))
        self.assertGreaterEqual(sum(p == line[-1] for p, line in zip(output, lines, strict=True)), 6)

    def test_bitrate_pair(self):
        for rates in ([], [0], [-1], [float("nan")], [1, float("inf")]):
            with self.assertRaises(ValueError):
                rate_gap(rates)
        self.assertEqual(rate_gap([103, 100]), .03)
        target = 2_000_000
        rows = [dict(method=m, repeat=r, target=target, actual_bps=target)
                for r in (1, 2, 3) for m in variants(self.preset)]
        rows[-1]["actual_bps"] = 2_060_000
        pairs, gap = assess_rates(rows, target, self.preset)
        self.assertEqual(gap, .03)
        self.assertEqual(len(pairs), 84)
        self.assertTrue(all(p["comparable"] for p in pairs))
        # Exact 3% after conversion from bytes over 120 s, then one byte above.
        near = [dict(r, actual_bps=29_850_200 * 8 / 120) for r in rows]
        near[-1]["actual_bps"] = 30_745_706 * 8 / 120
        self.assertTrue(all(p["comparable"] for p in assess_rates(near, target, self.preset)[0]))
        near[-1]["actual_bps"] = 30_745_707 * 8 / 120
        self.assertFalse(all(p["comparable"] for p in assess_rates(near, target, self.preset)[0]))
        rows[-1]["actual_bps"] += 1
        pairs, gap = assess_rates(rows, target, self.preset)
        self.assertGreater(gap, .03)
        self.assertEqual(sum(not p["comparable"] for p in pairs), 7)
        # Equal rates far from the requested budget also fail.
        pairs, _ = assess_rates([dict(t, actual_bps=1_900_000) for t in rows], target, self.preset)
        self.assertFalse(any(p["comparable"] for p in pairs))
        for bad in (rows[:-1], rows + rows[:1]):
            with self.assertRaises(ValueError):
                assess_rates(bad, target, self.preset)
        policy = self.preset["decision"]
        methods = [dict(method=m, mode=m.split("-")[0], cer=e, ssim=s, critical_errors=12)
                   for m, e, s in (("plain", .20, .91), ("aq", .10, .92), ("sobel-2", .10, .93),
                                   ("oracle-3", .09, .92), ("oracle-5", .07, .91))]
        result = choose(methods, policy)
        self.assertEqual((result["baseline"], result["oracle"]), ("sobel-2", "oracle-3"))
        self.assertTrue(result["passed"])
        for change in (dict(ssim=.91999), dict(cer=.09001), dict(critical_errors=13)):
            self.assertFalse(choose(methods[:3] + [dict(methods[3], **change)], policy)["passed"])
        methods[0]["cer"] = 0.
        result = choose(methods, policy)
        self.assertFalse(result["passed"])
        self.assertIsNone(result["comparisons"][0]["relative_gain"])
        budget = dict(result, target=target, max_gap=.01, comparable=True)
        self.assertIs(primary_budget({"budgets": [{"target": 4_000_000}, budget]}), budget)
        table = [dict(r, actual_bps=target, peak_bps=target, errors=round(100 * r["cer"]),
                      unique_streams=1, text_mse=1) for r in methods]
        report = comparison(budget, table)
        self.assertIn("基线为零", report)
        self.assertIn("-9.000", report)
        self.check_route()

    def check_route(self):
        # All methods and repetitions share a tiny synthetic reference. Make the
        # two budgets disagree so the 4 Mbps check cannot pick the direction.
        def measurements(errors):
            return [dict(category=doc["category"], motion=motion, ssim=.93, text_mse=20,
                         errors=errors, characters=100, critical_errors=0, critical=10)
                    for doc in self.preset["development"] for motion in ("still", "scroll")]

        trials, scores = [], {}
        for target in self.preset["targets_bps"]:
            for method, (mode, _) in variants(self.preset).items():
                key = f"{target}-{method}"
                scores[key] = measurements(5 if mode == "oracle" and target == 4_000_000 else 10)
                for r in (1, 2, 3):
                    trials.append(dict(method=method, repeat=r, target=target, actual_bps=target,
                                       peak_bps=target, scores_from=key, video_sha256=key))
        with TemporaryDirectory() as tmp:
            def route(source):
                result, _ = decide(Path(tmp), self.preset, source, trials, scores)
                return result["route"]

            self.preset["targets_bps"].reverse()
            self.assertEqual(route(measurements(1)), "receiver_restoration")
            scores["2000000-oracle-2"] = measurements(8)
            self.assertEqual(route(measurements(1)), "sender_roi")
            self.assertEqual(route(measurements(4)), "inconclusive")
            noisy = measurements(0)
            noisy[0]["errors"] = 13  # Total CER below 3%, one category above 6%.
            self.assertEqual(route(noisy), "inconclusive")
            trials[-1]["actual_bps"] += 120_001
            self.assertEqual(route(measurements(1)), "inconclusive")


if __name__ == "__main__":
    unittest.main()
