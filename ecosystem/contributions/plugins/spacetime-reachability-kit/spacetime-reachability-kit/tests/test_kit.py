#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""spacetime-reachability-kit 本地自测（纯标准库，离线运行）。"""
from __future__ import annotations
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))

import reachability  # noqa: E402


class TestReachability(unittest.TestCase):
    def test_feasible(self):
        r = reachability.judge({"events": [
            {"id": "e1", "subject": "张三", "time": "2026-12-20 21:00:00", "pos": [0, 0, 0]},
            {"id": "e2", "subject": "张三", "time": "2026-12-20 21:05:00", "pos": [300, 0, 0]}]})
        self.assertTrue(r["ok"])
        self.assertEqual(r["pairs"][0]["status"], "feasible")
        self.assertEqual(r["pairs"][0]["transport"], "步行")

    def test_impossible(self):
        r = reachability.judge({"events": [
            {"id": "e1", "subject": "张三", "time": "2026-12-20 21:00:00", "pos": [0, 0, 0]},
            {"id": "e2", "subject": "张三", "time": "2026-12-20 21:01:00", "pos": [1200, 0, 0]}]})
        self.assertEqual(r["pairs"][0]["status"], "impossible")
        self.assertEqual(r["summary"]["impossible"], 1)

    def test_tight_run(self):
        r = reachability.judge({"events": [
            {"id": "e1", "subject": "甲", "time": "2026-12-20 21:00:00", "pos": [0, 0, 0]},
            {"id": "e2", "subject": "甲", "time": "2026-12-20 21:06:00", "pos": [1500, 0, 0]}]})
        self.assertEqual(r["pairs"][0]["status"], "tight")
        self.assertEqual(r["pairs"][0]["transport"], "奔跑")

    def test_unknown_time(self):
        r = reachability.judge({"events": [
            {"id": "e1", "subject": "甲", "time": "bad", "pos": [0, 0, 0]},
            {"id": "e2", "subject": "甲", "time": "2026-12-20 21:06:00", "pos": [10, 0, 0]}]})
        self.assertEqual(r["pairs"][0]["status"], "unknown")

    def test_same_time_diff_place(self):
        r = reachability.judge({"events": [
            {"id": "e1", "subject": "甲", "time": "2026-12-20 21:00:00", "pos": [0, 0, 0]},
            {"id": "e2", "subject": "甲", "time": "2026-12-20 21:00:00", "pos": [50, 0, 0]}]})
        self.assertEqual(r["pairs"][0]["status"], "impossible")

    def test_coincidence(self):
        r = reachability.judge({"events": [
            {"id": "e1", "subject": "甲", "time": "2026-12-20 21:00:00", "pos": [0, 0, 0]},
            {"id": "e2", "subject": "乙", "time": "2026-12-20 21:00:20", "pos": [0.5, 0, 0]}]})
        self.assertEqual(len(r["coincidences"]), 1)
        self.assertEqual(r["coincidences"][0]["subjects"], ["乙", "甲"])

    def test_place_object_and_anchor(self):
        scene = {"dims": {"x": 100, "y": 3, "z": 50},
                 "objects": [{"id": "o1", "name": "东门", "min": [0, 0, 0], "max": [20, 3, 10]},
                             {"id": "o2", "name": "西门", "min": [80, 0, 0], "max": [100, 3, 10]}],
                 "anchors": [{"id": "a1", "label": "血迹", "x": 0.5, "y": 0.1, "z": 0.5}]}
        r = reachability.judge({"scene": scene, "events": [
            {"id": "e1", "subject": "甲", "time": "2026-12-20 21:00:00", "place": "东门"},
            {"id": "e2", "subject": "甲", "time": "2026-12-20 21:05:00", "place": "西门"},
            {"id": "e3", "subject": "乙", "time": "2026-12-20 21:04:00", "place": "血迹"}]})
        self.assertTrue(r["ok"])
        self.assertEqual(len(r["pairs"]), 1)
        self.assertIn(r["pairs"][0]["status"], ("feasible", "tight"))

    def test_empty_events(self):
        r = reachability.judge({"events": []})
        self.assertFalse(r["ok"])
        self.assertEqual(r["code"], "NO_INPUT")


if __name__ == "__main__":
    unittest.main(verbosity=2)
