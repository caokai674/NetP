#!/usr/bin/env python3
import importlib.util
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("netp_v2_benchmark.py")
SPEC = importlib.util.spec_from_file_location("netp_v2_benchmark", SCRIPT)
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class NetpV2BenchmarkTests(unittest.TestCase):
    def test_percentile_interpolates_and_empty_is_none(self):
        self.assertEqual(MOD.percentile([], 0.5), None)
        self.assertEqual(MOD.percentile([1, 3], 0.5), 2)
        self.assertAlmostEqual(MOD.percentile([1, 2, 3, 4], 0.95), 3.85)

    def test_perf_parser_requires_all_counters(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "perf.stat"
            path.write_text(
                "10;;cycles\n20;;instructions\n30;;context-switches\n"
                "40;;cache-misses\n"
            )
            self.assertEqual(MOD.parse_perf(path)["cycles"], 10.0)

    def test_csv_telemetry_preserves_rows(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "a.csv").write_text("packets,inference_count\n1,0\n2,1\n")
            csv_path, rows = MOD.latest_csv(root)
            self.assertEqual(csv_path.name, "a.csv")
            self.assertEqual(len(rows), 2)
            self.assertEqual(rows[-1]["inference_count"], "1")


if __name__ == "__main__":
    unittest.main()
