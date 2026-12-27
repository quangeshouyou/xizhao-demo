#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""signal-localization-kit 自测（纯标准库 unittest，逐个子进程调用 tools/*.py）。"""
import json
import math
import os
import subprocess
import sys
import unittest

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS = os.path.join(BASE, "tools")


def run_tool(name, payload):
    script = os.path.join(TOOLS, name)
    env = dict(os.environ)
    env["PYTHONIOENCODING"] = "utf-8"
    proc = subprocess.run(
        [sys.executable, "-X", "utf8", script, "--json", json.dumps(payload, ensure_ascii=False)],
        capture_output=True, text=True, encoding="utf-8", env=env, timeout=30,
    )
    return proc.returncode, json.loads(proc.stdout)


def rssi_for_distance(tx, n, d):
    return tx - 10.0 * n * math.log10(d)


class TestRssiLocalize(unittest.TestCase):
    def test_two_station_intersection(self):
        obs = [
            {"x": 0, "y": 0, "rssi": round(rssi_for_distance(-59, 2.2, 5.0), 2)},
            {"x": 10, "y": 0, "rssi": round(rssi_for_distance(-59, 2.2, 5.0), 2)},
        ]
        rc, out = run_tool("rssi_localize.py", {"stations": obs})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        est = out["estimate"]
        self.assertEqual(est["method"], "two_station_intersection")
        self.assertAlmostEqual(est["x"], 5.0, delta=0.6)
        self.assertAlmostEqual(est["y"], 0.0, delta=0.6)
        self.assertFalse(est["ambiguous"])
        self.assertGreater(est["radius_m"], 0.0)
        self.assertEqual(len(out["distances"]), 2)

    def test_two_station_ambiguous_mirror(self):
        # 目标在 (5,4) 时两圆交点关于基线对称，h>0.35 应标记 ambiguous 并给出两个候选
        obs = [
            {"x": 0, "y": 0, "rssi": round(rssi_for_distance(-59, 2.2, math.hypot(5, 4)), 2)},
            {"x": 10, "y": 0, "rssi": round(rssi_for_distance(-59, 2.2, math.hypot(5, 4)), 2)},
        ]
        rc, out = run_tool("rssi_localize.py", {"stations": obs})
        self.assertEqual(rc, 0)
        est = out["estimate"]
        self.assertTrue(est["ambiguous"])
        self.assertEqual(len(est["candidates"]), 2)
        ys = sorted(abs(c["y"]) for c in est["candidates"])
        self.assertAlmostEqual(ys[0], 4.0, delta=0.6)

    def test_multi_station_wls(self):
        target = (4.0, 6.0)
        anchors = [(0, 0), (10, 0), (0, 10), (10, 10)]
        stations = [
            {"x": x, "y": y, "rssi": round(rssi_for_distance(-59, 2.2, math.hypot(target[0] - x, target[1] - y)), 2)}
            for x, y in anchors
        ]
        rc, out = run_tool("rssi_localize.py", {"stations": stations})
        self.assertEqual(rc, 0)
        est = out["estimate"]
        self.assertEqual(est["method"], "station_cross_wls")
        self.assertAlmostEqual(est["x"], 4.0, delta=0.6)
        self.assertAlmostEqual(est["y"], 6.0, delta=0.6)
        self.assertFalse(est["ambiguous"])
        self.assertLess(est["residual_m"], 0.5)

    def test_calibration_from_pairs(self):
        pairs = [
            {"distance_m": d, "rssi": round(rssi_for_distance(-61, 2.4, d) + jitter, 2)}
            for d, jitter in ((1.0, 0.3), (2.0, -0.2), (4.0, 0.4), (8.0, -0.3), (16.0, 0.2), (32.0, -0.1))
        ]
        stations = [
            {"x": 0, "y": 0, "rssi": round(rssi_for_distance(-61, 2.4, 5.0), 2)},
            {"x": 10, "y": 0, "rssi": round(rssi_for_distance(-61, 2.4, 5.0), 2)},
        ]
        rc, out = run_tool("rssi_localize.py", {"stations": stations, "calibration_pairs": pairs})
        self.assertEqual(rc, 0)
        self.assertTrue(out["calibration"]["used"])
        self.assertEqual(out["calibration"]["pairs"], 6)
        self.assertAlmostEqual(out["path_n"], 2.4, delta=0.15)
        self.assertAlmostEqual(out["tx_power"], -61.0, delta=1.5)
        self.assertAlmostEqual(out["estimate"]["x"], 5.0, delta=0.8)

    def test_explicit_override_beats_calibration(self):
        pairs = [{"distance_m": d, "rssi": round(rssi_for_distance(-50, 3.0, d), 2)} for d in (1, 2, 4, 8, 16)]
        stations = [
            {"x": 0, "y": 0, "rssi": round(rssi_for_distance(-59, 2.2, 5.0), 2)},
            {"x": 10, "y": 0, "rssi": round(rssi_for_distance(-59, 2.2, 5.0), 2)},
        ]
        rc, out = run_tool("rssi_localize.py", {
            "stations": stations, "tx_power": -59, "path_n": 2.2, "calibration_pairs": pairs,
        })
        self.assertEqual(rc, 0)
        self.assertAlmostEqual(out["path_n"], 2.2, delta=1e-6)
        self.assertAlmostEqual(out["tx_power"], -59.0, delta=1e-6)
        self.assertAlmostEqual(out["estimate"]["x"], 5.0, delta=0.6)

    def test_bad_json_returns_error(self):
        script = os.path.join(TOOLS, "rssi_localize.py")
        proc = subprocess.run(
            [sys.executable, "-X", "utf8", script, "--json", "{not json"],
            capture_output=True, text=True, encoding="utf-8", timeout=30,
        )
        self.assertEqual(proc.returncode, 1)
        out = json.loads(proc.stdout)
        self.assertFalse(out["ok"])
        self.assertEqual(out["code"], "BAD_JSON")

    def test_insufficient_stations(self):
        rc, out = run_tool("rssi_localize.py", {"stations": [{"x": 0, "y": 0, "rssi": -70}]})
        self.assertEqual(rc, 1)
        self.assertFalse(out["ok"])
        self.assertEqual(out["code"], "BAD_REQUEST")

    def test_coincident_stations_no_solution(self):
        rc, out = run_tool("rssi_localize.py", {"stations": [
            {"x": 1, "y": 1, "rssi": -70}, {"x": 1, "y": 1, "rssi": -72},
        ]})
        self.assertEqual(rc, 1)
        self.assertFalse(out["ok"])
        self.assertEqual(out["code"], "NO_SOLUTION")


class TestFingerprintMatch(unittest.TestCase):
    def _fingerprints(self):
        return [
            {"x": 4, "y": 3, "signals": [
                {"kind": "ble", "bssid": "AA:01", "rssi": -68},
                {"kind": "ble", "bssid": "AA:02", "rssi": -74},
                {"kind": "wifi", "bssid": "BB:01", "rssi": -61},
            ]},
            {"x": 9, "y": 1, "signals": [
                {"kind": "ble", "bssid": "AA:01", "rssi": -88},
                {"kind": "ble", "bssid": "AA:02", "rssi": -80},
                {"kind": "wifi", "bssid": "BB:01", "rssi": -82},
            ]},
            {"x": 10, "y": 10, "signals": [
                {"kind": "ble", "bssid": "AA:01", "rssi": -90},
                {"kind": "ble", "bssid": "AA:02", "rssi": -70},
                {"kind": "wifi", "bssid": "BB:01", "rssi": -60},
            ]},
        ]

    def test_kn_match_nearbest(self):
        obs = [
            {"kind": "ble", "bssid": "AA:01", "rssi": -69},
            {"kind": "ble", "bssid": "AA:02", "rssi": -73},
            {"kind": "wifi", "bssid": "BB:01", "rssi": -62},
        ]
        rc, out = run_tool("fingerprint_match.py", {"observation": obs, "fingerprints": self._fingerprints()})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        self.assertTrue(out["matched"])
        self.assertAlmostEqual(out["x"], 4.0, delta=2.5)
        self.assertAlmostEqual(out["y"], 3.0, delta=2.5)
        self.assertGreater(out["radius_m"], 0.0)
        self.assertLess(out["best_mae_db"], 3.0)
        self.assertGreaterEqual(len(out["candidates"]), 1)

    def test_refuse_when_too_few_shared(self):
        obs = [{"kind": "ble", "bssid": "AA:01", "rssi": -70}]
        rc, out = run_tool("fingerprint_match.py", {"observation": obs, "fingerprints": self._fingerprints()})
        self.assertEqual(rc, 0)
        self.assertFalse(out["matched"])
        self.assertIsNone(out["x"])

    def test_refuse_when_error_exceeds_threshold(self):
        obs = [
            {"kind": "ble", "bssid": "AA:01", "rssi": -30},
            {"kind": "ble", "bssid": "AA:02", "rssi": -30},
            {"kind": "wifi", "bssid": "BB:01", "rssi": -30},
        ]
        rc, out = run_tool("fingerprint_match.py", {"observation": obs, "fingerprints": self._fingerprints(), "max_error": 10})
        self.assertEqual(rc, 0)
        self.assertFalse(out["matched"])
        self.assertIsNone(out["x"])
        self.assertGreater(len(out["candidates"]), 0)

    def test_bad_request(self):
        rc, out = run_tool("fingerprint_match.py", {"observation": [], "fingerprints": []})
        self.assertEqual(rc, 1)
        self.assertFalse(out["ok"])
        self.assertEqual(out["code"], "BAD_REQUEST")


class TestArpaCpa(unittest.TestCase):
    def test_moving_target_vector_and_predictions(self):
        payload = {
            "target": {"x": 6, "y": 4, "vx": 0.13, "vy": 0.46},
            "observers": [{"device": "WN-A", "x": 0, "y": 0}, {"device": "WN-B", "x": 10, "y": 0}],
        }
        rc, out = run_tool("arpa_cpa.py", payload)
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        vec = out["vector"]
        self.assertTrue(vec["available"])
        self.assertAlmostEqual(vec["speed_mps"], math.hypot(0.13, 0.46), delta=0.002)
        self.assertAlmostEqual(vec["speed_kmh"], math.hypot(0.13, 0.46) * 3.6, delta=0.05)
        self.assertAlmostEqual(vec["course_deg"], math.degrees(math.atan2(0.13, 0.46)), delta=0.2)
        self.assertEqual(len(vec["predictions"]), 3)
        self.assertEqual(vec["predictions"][0]["t_s"], 5.0)
        self.assertAlmostEqual(vec["predictions"][0]["x"], 6.65, delta=0.02)
        self.assertAlmostEqual(vec["predictions"][0]["y"], 6.3, delta=0.02)
        self.assertEqual(len(out["arpa"]), 2)
        a0 = out["arpa"][0]
        self.assertEqual(a0["observer_device"], "WN-A")
        self.assertAlmostEqual(a0["range_m"], math.hypot(6, 4), delta=0.02)
        self.assertAlmostEqual(a0["bearing_deg"], math.degrees(math.atan2(6, 4)), delta=0.2)
        self.assertIn(a0["risk"], ("high", "medium", "low"))

    def test_head_on_high_risk(self):
        payload = {
            "target": {"x": 10, "y": 0, "vx": -1, "vy": 0},
            "observers": [{"device": "WN-A", "x": 0, "y": 0}],
        }
        rc, out = run_tool("arpa_cpa.py", payload)
        self.assertEqual(rc, 0)
        a = out["arpa"][0]
        self.assertEqual(a["risk"], "high")
        self.assertAlmostEqual(a["cpa_m"], 0.0, delta=0.05)
        self.assertAlmostEqual(a["tcpa_s"], 10.0, delta=0.1)
        self.assertAlmostEqual(out["vector"]["course_deg"], 270.0, delta=0.1)

    def test_stationary_target_unknown_risk(self):
        payload = {
            "target": {"x": 3, "y": 4, "vx": 0, "vy": 0},
            "observers": [{"device": "WN-A", "x": 0, "y": 0}],
        }
        rc, out = run_tool("arpa_cpa.py", payload)
        self.assertEqual(rc, 0)
        self.assertFalse(out["vector"]["available"])
        self.assertIsNone(out["vector"]["course_deg"])
        self.assertEqual(out["vector"]["predictions"], [])
        a = out["arpa"][0]
        self.assertEqual(a["risk"], "unknown")
        self.assertAlmostEqual(a["range_m"], 5.0, delta=0.02)

    def test_bad_target(self):
        rc, out = run_tool("arpa_cpa.py", {"target": {"x": "a"}, "observers": []})
        self.assertEqual(rc, 1)
        self.assertFalse(out["ok"])
        self.assertEqual(out["code"], "BAD_TARGET")


class TestFusionTracker(unittest.TestCase):
    def _rssi(self, d, loss=0.0, tx=-59.0, n=2.2):
        return round(tx - 10.0 * n * math.log10(max(d, 0.3)) - loss, 2)

    def test_multisample_outlier_and_wls(self):
        st = [
            {"x": 0, "y": 0, "rssi_samples": [-74, -74, -100]},
            {"x": 10, "y": 0, "rssi": -74},
        ]
        rc, out = run_tool("fusion_tracker.py", {"stations": st})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        est = out["estimate"]
        self.assertAlmostEqual(est["x"], 5.0, delta=1.0)
        self.assertAlmostEqual(est["y"], 0.0, delta=1.0)
        s0 = [s for s in out["stations"] if s["index"] == 0][0]
        self.assertEqual(s0["samples"], 3)
        self.assertAlmostEqual(s0["rssi"], -74.0, delta=0.01)
        self.assertTrue(out["fusion"]["used"])

    def test_ransac_excludes_bad_station(self):
        tgt = (4.0, 6.0)
        st = [
            {"x": 0, "y": 0, "rssi": self._rssi(math.hypot(4, 6))},
            {"x": 10, "y": 0, "rssi": self._rssi(math.hypot(6, 6))},
            {"x": 0, "y": 10, "rssi": self._rssi(math.hypot(4, 4))},
            {"x": 10, "y": 10, "rssi": -40.0},
        ]
        rc, out = run_tool("fusion_tracker.py", {"stations": st})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        self.assertIn(3, out["outliers"])
        self.assertAlmostEqual(out["estimate"]["x"], 4.0, delta=1.0)
        self.assertAlmostEqual(out["estimate"]["y"], 6.0, delta=1.0)

    def test_wall_compensation(self):
        st = [
            {"x": 0, "y": 0, "rssi": self._rssi(5.0, loss=10.0)},
            {"x": 10, "y": 0, "rssi": self._rssi(5.0, loss=0.0)},
        ]
        pay = {"stations": st, "barriers": [{"x1": 2.5, "y1": -5, "x2": 2.5, "y2": 5, "loss_db": 10}]}
        rc, out = run_tool("fusion_tracker.py", pay)
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        self.assertTrue(out["barriers"]["applied"])
        self.assertGreaterEqual(out["barriers"]["crossings"], 1)
        self.assertAlmostEqual(out["estimate"]["x"], 5.0, delta=1.0)
        self.assertAlmostEqual(out["estimate"]["y"], 0.0, delta=1.0)

    def test_ranging_stations_only(self):
        st = [
            {"x": 0, "y": 0, "distance_m": 5.0, "sigma_m": 0.4},
            {"x": 10, "y": 0, "distance_m": 5.0, "sigma_m": 0.4},
        ]
        rc, out = run_tool("fusion_tracker.py", {"stations": st})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        self.assertAlmostEqual(out["estimate"]["x"], 5.0, delta=0.6)
        self.assertAlmostEqual(out["estimate"]["y"], 0.0, delta=0.6)
        self.assertTrue(all(s["source"] == "ranging" for s in out["stations"]))

    def test_prior_shifts_posterior(self):
        st = [
            {"x": 0, "y": 0, "rssi": self._rssi(5.0)},
            {"x": 10, "y": 0, "rssi": self._rssi(5.0)},
        ]
        rc, out = run_tool("fusion_tracker.py", {"stations": st, "priors": [{"x": 0.0, "y": 0.0, "radius": 1.5}]})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        self.assertGreater(out["fusion"]["priors"], 0)
        self.assertLess(out["estimate"]["x"], 4.9)

    def test_bad_request(self):
        rc, out = run_tool("fusion_tracker.py", {"stations": [{"x": 0, "y": 0, "rssi": -70}]})
        self.assertEqual(rc, 1)
        self.assertFalse(out["ok"])
        self.assertEqual(out["code"], "BAD_REQUEST")


class TestManifest(unittest.TestCase):
    def test_manifest_tools_exist(self):
        manifest_path = os.path.join(BASE, "manifest.json")
        with open(manifest_path, "r", encoding="utf-8") as f:
            manifest = json.load(f)
        self.assertEqual(manifest["id"], "signal-localization-kit")
        names = {t["name"] for t in manifest["tools"]}
        self.assertEqual(names, {"rssi_localize", "fingerprint_match", "arpa_cpa", "fusion_tracker"})
        for t in manifest["tools"]:
            self.assertTrue(os.path.isfile(os.path.join(BASE, t["entry"])), t["entry"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
