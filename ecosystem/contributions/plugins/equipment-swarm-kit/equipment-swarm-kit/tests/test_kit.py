#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""equipment-swarm-kit 自测（纯标准库 unittest，逐个子进程调用 tools/*.py）。"""
import json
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


DEMO_DEVICES = [
    {"id": "sim-drone", "name": "无人机", "category": "drone", "protocol": "sim", "case_id": "A1", "online": True, "battery": 92},
    {"id": "sim-ball", "name": "布控球", "category": "ptz_ball", "protocol": "sim", "case_id": "A1", "online": True, "battery": 88},
    {"id": "sim-bodycam", "name": "执法记录仪", "category": "bodycam", "protocol": "sim", "case_id": "A1", "online": True, "battery": 76},
    {"id": "sim-life", "name": "生命探测仪", "category": "life_detector", "protocol": "sim", "case_id": "A1", "online": True, "battery": 90},
    {"id": "sim-thermal", "name": "热成像", "category": "thermal", "protocol": "sim", "case_id": "A1", "online": True, "battery": 85},
    {"id": "sim-dog", "name": "机器狗", "category": "robot_dog", "protocol": "sim", "case_id": "A1", "online": True, "battery": 70},
    {"id": "sim-pda", "name": "PDA", "category": "pda", "protocol": "sim", "case_id": "A1", "online": True, "battery": 95},
    {"id": "sim-anklet", "name": "电子脚环", "category": "e_anklet", "protocol": "sim", "case_id": "A1", "online": True, "battery": 64},
    {"id": "sim-vehicle", "name": "警车", "category": "vehicle", "protocol": "sim", "case_id": "A1", "online": True, "battery": 80},
    {"id": "sim-command", "name": "指挥车", "category": "mobile_command", "protocol": "sim", "case_id": "A1", "online": True, "battery": 90},
    {"id": "sim-ims", "name": "检测仪", "category": "ims_detector", "protocol": "sim", "case_id": "A1", "online": True, "battery": 82},
    {"id": "sim-ar", "name": "AR眼镜", "category": "ar_glasses", "protocol": "sim", "case_id": "A1", "online": True, "battery": 75},
    {"id": "sim-beacon", "name": "肩灯", "category": "beacon", "protocol": "sim", "case_id": "A1", "online": True, "battery": 78},
    {"id": "sim-alcohol", "name": "酒精检测", "category": "alcohol_tester", "protocol": "sim", "case_id": "A1", "online": True, "battery": 84},
    {"id": "sim-id", "name": "读证", "category": "id_reader", "protocol": "sim", "case_id": "A1", "online": True, "battery": 90},
    {"id": "sim-forensic", "name": "手机取证", "category": "phone_forensics", "protocol": "sim", "case_id": "A1", "online": True, "battery": 83},
]


class TestCatalog(unittest.TestCase):
    def test_catalog_count_and_drivers(self):
        rc, out = run_tool("equip_catalog.py", {})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        self.assertEqual(out["count"], 21)
        self.assertIn("tcp", out["drivers"])
        self.assertIn("rtsp", out["drivers"])
        ids = {c["id"] for c in out["categories"]}
        for k in ("pda", "bodycam", "ptz_ball", "drone", "life_detector", "thermal", "ar_glasses", "e_anklet", "pdt_radio", "vehicle"):
            self.assertIn(k, ids)

    def test_check_action(self):
        rc, out = run_tool("equip_catalog.py", {"check": {"category": "drone", "action": "takeoff"}})
        self.assertEqual(rc, 0)
        self.assertTrue(out["allowed"])
        rc, out = run_tool("equip_catalog.py", {"check": {"category": "drone", "action": "fly_to_moon"}})
        self.assertFalse(out["allowed"])
        rc, out = run_tool("equip_catalog.py", {"check": {"category": "pda", "action": "stream_probe"}})
        self.assertTrue(out["allowed"])

    def test_find_action(self):
        rc, out = run_tool("equip_catalog.py", {"find_action": "thermal_scan"})
        ids = {c["id"] for c in out["categories"]}
        self.assertIn("drone", ids)
        self.assertIn("thermal", ids)
        self.assertNotIn("bodycam", ids)


class TestPlan(unittest.TestCase):
    def test_search_rescue_selects_and_skips(self):
        devs = [d for d in DEMO_DEVICES if d["category"] not in ("drone", "thermal")]
        rc, out = run_tool("equip_plan.py", {"goal": "search_rescue", "case_id": "A1", "devices": devs})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        steps = out["steps"]
        self.assertGreaterEqual(out["counts"]["planned"], 5)
        self.assertGreaterEqual(out["counts"]["skipped"], 2)
        skipped_cats = {s.get("category_required") for s in steps if s["status"] == "SKIPPED"}
        self.assertIn("drone", skipped_cats)
        self.assertIn("thermal", skipped_cats)

    def test_device_preference_case_online_battery(self):
        devs = [
            {"id": "d-off", "category": "drone", "case_id": "A1", "online": False, "battery": 99, "protocol": "sim"},
            {"id": "d-other", "category": "drone", "case_id": "A2", "online": True, "battery": 99, "protocol": "sim"},
            {"id": "d-good", "category": "drone", "case_id": "A1", "online": True, "battery": 50, "protocol": "sim"},
        ]
        rc, out = run_tool("equip_plan.py", {"goal": "search_rescue", "case_id": "A1", "devices": devs})
        drone_step = [s for s in out["steps"] if s.get("category_required") == "drone"][0]
        self.assertEqual(drone_step.get("device_id"), "d-good")

    def test_explicit_steps_validation_and_params(self):
        steps = [
            {"device_id": "sim-drone", "action": "takeoff", "params": {"alt": 30, "evil": "x"}},
            {"device_id": "sim-drone", "action": "fly_to_moon"},
            {"device_id": "unknown", "action": "takeoff"},
            {"device_id": "sim-pda", "action": "signal_scan", "params": {"seconds": 3}},
        ]
        rc, out = run_tool("equip_plan.py", {"devices": DEMO_DEVICES, "steps": steps})
        self.assertEqual(rc, 0)
        self.assertEqual(len(out["steps"]), 2)
        self.assertEqual(out["steps"][0]["params"], {"alt": 30})
        self.assertEqual(out["steps"][1]["action"], "signal_scan")
        self.assertGreaterEqual(len(out["warnings"]), 2)

    def test_invalid_plan_all_rejected(self):
        rc, out = run_tool("equip_plan.py", {"devices": DEMO_DEVICES, "steps": [{"device_id": "sim-drone", "action": "nope"}]})
        self.assertEqual(rc, 1)
        self.assertFalse(out["ok"])
        self.assertEqual(out["code"], "INVALID_PLAN")

    def test_case_full_13_steps(self):
        rc, out = run_tool("equip_plan.py", {"goal": "case_full", "case_id": "A1", "devices": DEMO_DEVICES})
        self.assertEqual(len(out["steps"]), 13)
        self.assertEqual(out["counts"]["skipped"], 0)

    def test_bad_goal(self):
        rc, out = run_tool("equip_plan.py", {"goal": "xxx", "devices": []})
        self.assertEqual(rc, 1)
        self.assertEqual(out["code"], "BAD_GOAL")


class TestSim(unittest.TestCase):
    def test_drone_sequence(self):
        devs = [dict(d) for d in DEMO_DEVICES if d["id"] == "sim-drone"]
        steps = [
            {"device_id": "sim-drone", "action": "takeoff", "params": {"alt": 30}},
            {"device_id": "sim-drone", "action": "thermal_scan", "params": {"dx": 3, "dy": 1}},
            {"device_id": "sim-drone", "action": "snapshot"},
            {"device_id": "sim-drone", "action": "record_start"},
        ]
        rc, out = run_tool("equip_sim.py", {"devices": devs, "steps": steps})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        self.assertEqual(out["counts"]["done"], 4)
        self.assertTrue(all(r["simulated"] for r in out["results"]))
        res = [r["result"] for r in out["results"]]
        self.assertEqual(res[0]["action"], "takeoff")
        self.assertEqual(res[1]["count"], 1)
        self.assertEqual(res[1]["hotspots"][0]["x"], 3.0)
        self.assertIn("image", res[2])
        self.assertIn("stream_url", res[3])
        self.assertEqual(out["telemetry"][0]["status"], "RECORDING")

    def test_life_and_pda_and_whitelist(self):
        devs = [dict(d) for d in DEMO_DEVICES if d["id"] in ("sim-life", "sim-pda")]
        steps = [
            {"device_id": "sim-life", "action": "scan", "params": {"x": 5, "y": 6}},
            {"device_id": "sim-pda", "action": "signal_scan"},
            {"device_id": "sim-life", "action": "takeoff"},
            {"device_id": "ghost", "action": "scan"},
        ]
        rc, out = run_tool("equip_sim.py", {"devices": devs, "steps": steps})
        self.assertEqual(out["counts"]["done"], 2)
        self.assertEqual(out["counts"]["failed"], 2)
        self.assertEqual(out["results"][0]["result"]["detections"][0]["x"], 5.0)
        self.assertEqual(out["results"][1]["result"]["ble"], 4)

    def test_bad_request(self):
        rc, out = run_tool("equip_sim.py", {"devices": [], "steps": []})
        self.assertEqual(rc, 1)


class TestLinkage(unittest.TestCase):
    STEPS = [
        {"device_id": "sim-drone", "device_name": "无人机", "action": "thermal_scan", "label": "热成像搜索",
         "command_id": "c1", "simulated": True,
         "result": {"ok": True, "hotspots": [{"x": 12, "y": 13.5, "temp_c": 36.8, "confidence": 0.86, "source": "simulated"}]}},
        {"device_id": "sim-life", "device_name": "生命探测仪", "action": "scan", "label": "生命探测",
         "command_id": "c2", "simulated": True,
         "result": {"ok": True, "detections": [{"x": 4, "y": 3, "strength": 0.82, "accuracy": 3, "source": "simulated_life_radar"}]}},
        {"device_id": "sim-ball", "device_name": "布控球", "action": "snapshot", "label": "抓拍", "command_id": "c3",
         "simulated": True, "result": {"ok": True, "image": "sim://snapshot/ball.jpg"}},
        {"device_id": "sim-id", "device_name": "读证", "action": "read_id", "label": "读证", "command_id": "c4",
         "simulated": True, "result": {"ok": True, "name": "模拟人员", "id_no": "SIM-0001"}},
        {"device_id": "sim-ims", "device_name": "检测仪", "action": "sample_scan", "label": "检测", "command_id": "c5",
         "simulated": True, "result": {"ok": True, "result": "negative"}},
        {"device_id": "sim-forensic", "device_name": "手机取证", "action": "analyze", "label": "分析", "command_id": "c6",
         "simulated": True, "result": {"ok": True}},
    ]

    def test_linkage_drafts(self):
        rc, out = run_tool("equip_linkage.py", {"case_id": "A1", "steps": self.STEPS})
        self.assertEqual(rc, 0)
        self.assertTrue(out["ok"])
        c = out["counts"]
        self.assertEqual(c["life_points"], 2)
        self.assertEqual(c["evidence"], 3)  # image + ims sample_scan + forensic analyze
        self.assertEqual(c["clues"], 2)  # identity + detection
        self.assertEqual(c["todos"], 1)
        self.assertTrue(any("虚拟演示" in e["description"] for e in out["evidence_drafts"]))
        self.assertEqual(out["todo_drafts"][0]["priority"], "high")

    def test_linkage_no_points(self):
        steps = [self.STEPS[2]]
        rc, out = run_tool("equip_linkage.py", {"case_id": "A1", "steps": steps})
        self.assertEqual(rc, 0)
        self.assertEqual(out["counts"]["life_points"], 0)
        self.assertEqual(out["counts"]["evidence"], 1)
        self.assertEqual(out["todo_drafts"][0]["priority"], "normal")

    def test_linkage_requires_case(self):
        rc, out = run_tool("equip_linkage.py", {"steps": []})
        self.assertEqual(rc, 1)


class TestHealth(unittest.TestCase):
    def test_problems_detected(self):
        devices = [
            {"id": "d1", "name": "无人机", "battery": 10, "last_seen_s_ago": 5, "online": True, "status": "ONLINE",
             "pending_commands": [{"id": "c1", "action": "scan", "age_s": 45}]},
            {"id": "d2", "name": "脚环", "battery": 55, "last_seen_s_ago": 300, "online": False, "status": "SOS_ALARM"},
            {"id": "d3", "name": "枪机", "battery": 90, "last_seen_s_ago": 2, "online": True, "status": "ONLINE"},
        ]
        rc, out = run_tool("equip_health.py", {"devices": devices})
        self.assertEqual(rc, 0)
        types = [p["type"] for p in out["problems"]]
        self.assertIn("low_battery", types)
        self.assertIn("stale_command", types)
        self.assertIn("offline", types)
        self.assertIn("device_alarm", types)
        self.assertEqual(out["online_count"], 2)
        self.assertEqual(out["problem_count"], len(out["problems"]))
        self.assertEqual(len(out["events"]), len(out["problems"]))

    def test_healthy(self):
        rc, out = run_tool("equip_health.py", {"devices": [{"id": "d", "battery": 80, "last_seen_s_ago": 1, "online": True}]})
        self.assertEqual(out["problem_count"], 0)
        self.assertEqual(out["online_count"], 1)

    def test_bad(self):
        rc, out = run_tool("equip_health.py", {})
        self.assertEqual(rc, 1)


class TestManifest(unittest.TestCase):
    def test_manifest(self):
        mp = os.path.join(BASE, "manifest.json")
        m = json.load(open(mp, encoding="utf-8"))
        self.assertEqual(m["id"], "equipment-swarm-kit")
        names = {t["name"] for t in m["tools"]}
        self.assertEqual(names, {"equip_catalog", "equip_plan", "equip_sim", "equip_linkage", "equip_health"})
        for t in m["tools"]:
            self.assertTrue(os.path.isfile(os.path.join(BASE, t["entry"])), t["entry"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
