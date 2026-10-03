#!/usr/bin/env python3
import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("netp_v2_high_fidelity_sim.py")
SPEC = importlib.util.spec_from_file_location("netp_v2_high_fidelity_sim", SCRIPT)
MOD = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MOD
SPEC.loader.exec_module(MOD)


class HighFidelitySimulationTests(unittest.TestCase):
    def test_quantized_inference_is_deterministic(self):
        first = MOD.TinyNN().infer_quantized([0.0, 0.1, 0.0, 0.0, 0.0, 0.4, 0.0])
        second = MOD.TinyNN().infer_quantized([0.0, 0.1, 0.0, 0.0, 0.0, 0.4, 0.0])
        self.assertEqual(first, second)

    def test_full_run_publishes_and_emits_raw_events(self):
        simulator = MOD.Simulator("burst", duration=5, seed=7, publish_interval=2)
        result, events = simulator.run("full", 1)
        self.assertGreater(len(events), 0)
        self.assertGreater(result["inference_count"], 0)
        self.assertGreater(result["training_count"], 0)
        self.assertGreater(result["publishes"], 0)
        self.assertEqual(result["generation"], result["publishes"])

    def test_repeated_run_is_reproducible(self):
        simulator = MOD.Simulator("bandwidth_drop", duration=3, seed=11, publish_interval=50)
        first, _ = simulator.run("full", 2)
        second, _ = simulator.run("full", 2)
        self.assertEqual(first, second)


if __name__ == "__main__":
    unittest.main()
