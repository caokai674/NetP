#!/usr/bin/env python3
import importlib.util
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("perf_ref_ab.py")
SPEC = importlib.util.spec_from_file_location("perf_ref_ab", SCRIPT)
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class PerfRefAbTests(unittest.TestCase):
    def write_perf(self, text):
        tmp = tempfile.NamedTemporaryFile("w", delete=False)
        try:
            tmp.write(text)
            tmp.close()
            return Path(tmp.name)
        finally:
            if not tmp.closed:
                tmp.close()

    def test_validate_perf_accepts_complete_counters(self):
        path = self.write_perf(
            "100;;cycles\n"
            "200;;instructions\n"
            "3;;cache-misses\n"
            "4;;context-switches\n"
            "5;;cpu-migrations\n"
        )
        try:
            counters = MOD.validate_perf(path)
            self.assertEqual(counters["cycles"], 100.0)
            self.assertEqual(counters["instructions"], 200.0)
        finally:
            path.unlink(missing_ok=True)

    def test_validate_perf_rejects_unavailable_counter(self):
        path = self.write_perf(
            "<not supported>;;cycles\n"
            "200;;instructions\n"
            "3;;cache-misses\n"
            "4;;context-switches\n"
            "5;;cpu-migrations\n"
        )
        try:
            with self.assertRaisesRegex(ValueError, "unavailable"):
                MOD.validate_perf(path)
        finally:
            path.unlink(missing_ok=True)

    def test_validate_perf_rejects_missing_counter(self):
        path = self.write_perf(
            "100;;cycles\n"
            "200;;instructions\n"
            "3;;cache-misses\n"
            "4;;context-switches\n"
        )
        try:
            with self.assertRaisesRegex(ValueError, "cpu-migrations"):
                MOD.validate_perf(path)
        finally:
            path.unlink(missing_ok=True)

    def test_perf_wraps_iperf_directly(self):
        cmd = MOD.perf_iperf_command("127.0.0.1", 30, 4, Path("/tmp/perf.stat"))
        separator = cmd.index("--")
        self.assertEqual(cmd[separator + 1], "iperf3")
        self.assertNotIn("sleep", cmd)
        self.assertIn("-J", cmd)


if __name__ == "__main__":
    unittest.main()
