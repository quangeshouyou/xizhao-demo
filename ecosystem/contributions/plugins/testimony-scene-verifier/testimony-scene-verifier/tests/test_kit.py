#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""testimony-scene-verifier 本地自测（纯标准库，离线运行）。

运行：
    PYTHONIOENCODING=utf-8 python -X utf8 tests/test_kit.py -v
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)

from verify_scene import (  # noqa: E402
    parse_claims,
    resolve_entity,
    verify_request,
    normalize_scene,
    compute_visibility,
)
from parse_testimony import parse_testimony  # noqa: E402
from cross_examine import run_cross_examine  # noqa: E402
from list_objects import list_objects  # noqa: E402


# ---------------------------------------------------------------------------
# 测试场景
# ---------------------------------------------------------------------------
def scene_base(wall=True, zhang_at="fridge"):
    """标准案件现场：门口(0,0,0)-(0.9,2.1,0.2)；冰箱(4,0,5)-(4.8,1.9,5.7)；
    隔墙 x∈[2.4,2.6] 纵贯房间；张三为可被遮挡的人形对象。"""
    objects = [
        {"id": "door", "name": "门口", "type": "door", "min": [0, 0, 0], "max": [0.9, 2.1, 0.2]},
        {"id": "fridge", "name": "冰箱", "type": "appliance", "min": [4.0, 0, 5.0], "max": [4.8, 1.9, 5.7]},
    ]
    if wall:
        objects.append({"id": "wall", "name": "隔墙", "type": "wall", "min": [2.4, 0, 0], "max": [2.6, 3.0, 5.8]})
    if zhang_at == "fridge":
        objects.append({"id": "zhang", "name": "张三", "type": "person", "min": [4.0, 0, 4.55], "max": [4.4, 1.7, 4.95]})
    elif zhang_at == "door":
        objects.append({"id": "zhang", "name": "张三", "type": "person", "min": [0.2, 0, 0.3], "max": [0.8, 1.7, 0.9]})
    elif zhang_at == "mid":
        # 中心距冰箱 AABB 约 1.2m：位置断言判 questionable
        objects.append({"id": "zhang", "name": "张三", "type": "person", "min": [3.8, 0, 3.6], "max": [4.2, 1.7, 4.0]})
    return {
        "name": "测试案件现场",
        "dims": {"x": 5.2, "y": 3.0, "z": 5.8},
        "objects": objects,
        "anchors": [{"id": "a1", "label": "血迹", "kind": "blood", "x": 0.12, "y": 0.05, "z": 0.3}],
        "rooms": [{"name": "厨房", "min": [3.0, 0, 4.5], "max": [5.2, 3.0, 5.8]}],
    }


def partial_scene():
    """局部遮挡：观察者眼点 [0.5,1.0,0.5] 看目标盒，挡板仅遮住中上部采样点。"""
    return {
        "name": "局部遮挡现场",
        "dims": {"x": 5.0, "y": 3.0, "z": 2.0},
        "objects": [
            {"id": "t", "name": "张三", "type": "person", "min": [3, 0, 0], "max": [4, 1.5, 1]},
            {"id": "b", "name": "挡板", "type": "wall", "min": [2.0, 0.85, 0.0], "max": [2.1, 1.5, 1.0]},
        ],
        "rooms": [{"name": "房间", "min": [0, 0, 0], "max": [5, 3, 2]}],
    }


def distance_scene():
    """距离测试：冰箱中心 [3.5,0.5,0.5]，与 observer.pos [0.5,0.5,0.5] 相距 3.0m。"""
    return {
        "name": "距离现场",
        "dims": {"x": 6, "y": 3, "z": 3},
        "objects": [
            {"id": "fridge", "name": "冰箱", "type": "appliance", "min": [3.0, 0, 0], "max": [4.0, 1.0, 1.0]},
        ],
        "rooms": [],
    }


def _claims(res, ctype=None):
    out = []
    for r in res["results"]:
        for c in r["claims"]:
            if ctype is None or c["type"] == ctype:
                out.append(c)
    return out


# ---------------------------------------------------------------------------
# 1. 解析
# ---------------------------------------------------------------------------
class TestParse(unittest.TestCase):
    def test_parse_observer_and_claims(self):
        p = parse_claims("我站在门口，看到张三蹲在冰箱旁边，离我大约3米。")
        self.assertEqual(p["observer_place"], "门口")
        vis = [c for c in p["claims"] if c["type"] == "visibility"]
        loc = [c for c in p["claims"] if c["type"] == "location"]
        dis = [c for c in p["claims"] if c["type"] == "distance"]
        self.assertEqual(len(vis), 1)
        self.assertEqual(vis[0]["target"], "张三")
        self.assertEqual(vis[0]["polarity"], "sees")
        self.assertEqual(len(loc), 1)
        self.assertEqual((loc[0]["target"], loc[0]["place"]), ("张三", "冰箱"))
        self.assertEqual(len(dis), 1)
        self.assertAlmostEqual(dis[0]["claimed_m"], 3.0)
        self.assertEqual(dis[0]["target"], "张三")

    def test_parse_negation(self):
        p = parse_claims("我站在门口，没看到张三。")
        vis = [c for c in p["claims"] if c["type"] == "visibility"][0]
        self.assertEqual(vis["polarity"], "not_sees")
        p2 = parse_claims("我在客厅，看不见李四")
        vis2 = [c for c in p2["claims"] if c["type"] == "visibility"][0]
        self.assertEqual(vis2["polarity"], "not_sees")
        self.assertEqual(p2["observer_place"], "客厅")

    def test_parse_distance_units(self):
        self.assertAlmostEqual([c for c in parse_claims("离我大约3米")["claims"] if c["type"] == "distance"][0]["claimed_m"], 3.0)
        d_cm = [c for c in parse_claims("我站在门口看到冰箱，距离约350厘米")["claims"] if c["type"] == "distance"][0]
        self.assertAlmostEqual(d_cm["claimed_m"], 3.5)
        d_step = [c for c in parse_claims("我站在门口看到冰箱，距离大约10步")["claims"] if c["type"] == "distance"][0]
        self.assertAlmostEqual(d_step["claimed_m"], 7.0)

    def test_parse_qualitative_near(self):
        p = parse_claims("我坐在客厅，冰箱就在旁边，很近。")
        dis = [c for c in p["claims"] if c["type"] == "distance"]
        self.assertEqual(len(dis), 1)
        self.assertIsNone(dis[0]["claimed_m"])
        self.assertEqual(dis[0]["qualitative"], "near")
        self.assertEqual(p["observer_place"], "客厅")

    def test_parse_alias_and_suffix(self):
        sn = normalize_scene(scene_base())
        ent, _ = resolve_entity("房门旁", sn)
        self.assertIsNotNone(ent)
        self.assertEqual(ent["name"], "门口")
        ent2, _ = resolve_entity("冰箱旁边", sn)
        self.assertEqual(ent2["name"], "冰箱")
        ent3, _ = resolve_entity("窗户边", sn)
        self.assertIsNone(ent3)  # 场景中没有窗
        p = parse_claims("张三站在房门旁。")
        loc = [c for c in p["claims"] if c["type"] == "location"][0]
        self.assertEqual((loc["target"], loc["place"]), ("张三", "房门"))  # 方位后缀“旁”已剥离，别名“房门”在核验时映射到“门口”
        res = verify_request({"scene": scene_base(wall=False), "testimony": "张三站在房门旁。"})
        self.assertIn(_claims(res, "location")[0]["status"], ("consistent", "questionable", "contradicted"))

    def test_parse_multi_sentence(self):
        p = parse_claims("我站在门口。看到张三。张三蹲在冰箱旁边。离我大约3米。")
        types = [c["type"] for c in p["claims"]]
        self.assertEqual(types.count("visibility"), 1)
        self.assertEqual(types.count("location"), 1)
        self.assertEqual(types.count("distance"), 1)
        self.assertEqual(p["observer_place"], "门口")
        dis = [c for c in p["claims"] if c["type"] == "distance"][0]
        self.assertEqual(dis["target"], "张三")

    def test_parse_no_claims(self):
        res = verify_request({"scene": scene_base(), "testimony": "今天天气不错，我们聊了很久。"})
        r = res["results"][0]
        self.assertEqual(r["status"], "unverifiable")
        self.assertEqual(r["claims"], [])
        self.assertEqual(r["confidence"], 0.2)
        self.assertIn("未识别", r["explanation"])
        self.assertEqual(res["summary"]["unverifiable"], 1)

    def test_parse_observer_variants(self):
        self.assertEqual(parse_claims("从门口望去看到张三")["observer_place"], "门口")
        self.assertEqual(parse_claims("我躲在厨房里，看到张三")["observer_place"], "厨房")
        self.assertEqual(parse_claims("我在客厅看到张三")["observer_place"], "客厅")


# ---------------------------------------------------------------------------
# 2. 遮挡几何
# ---------------------------------------------------------------------------
class TestVisibility(unittest.TestCase):
    def test_blocked_by_wall_contradicts_sees(self):
        sc = scene_base(wall=True)
        res = verify_request({"scene": sc, "testimony": "我站在门口，看到张三在冰箱旁边。"})
        v = _claims(res, "visibility")[0]
        self.assertEqual(v["status"], "contradicted")
        self.assertIn("隔墙", v["blockers"])
        self.assertLess(v["visible_ratio"], 0.2)
        self.assertEqual(res["results"][0]["status"], "contradicted")
        self.assertTrue(any("矛盾" in s for s in res["results"][0]["suggestions"]))
        self.assertGreaterEqual(v["confidence"], 0.6)

    def test_no_wall_consistent(self):
        sc = scene_base(wall=False)
        res = verify_request({"scene": sc, "testimony": "我站在门口，看到张三在冰箱旁边。"})
        v = _claims(res, "visibility")[0]
        self.assertEqual(v["status"], "consistent")
        self.assertEqual(v["visible_ratio"], 1.0)
        self.assertEqual(v["blockers"], [])
        self.assertEqual(res["results"][0]["status"], "consistent")
        self.assertGreater(res["summary"]["score"], 0)
        self.assertGreaterEqual(v["confidence"], 0.9)

    def test_partial_occlusion_questionable(self):
        sc = partial_scene()
        eye = [0.5, 1.0, 0.5]
        sn = normalize_scene(sc)
        tgt, _ = resolve_entity("张三", sn)
        ratio, blockers, n = compute_visibility(sn, eye, tgt)
        self.assertEqual(n, 15)
        self.assertTrue(0.2 <= ratio < 0.5, "ratio=%s" % ratio)
        self.assertIn("挡板", blockers)
        res = verify_request({
            "scene": sc, "observer": {"pos": eye},
            "testimony": "我看到张三",
        })
        v = _claims(res, "visibility")[0]
        self.assertEqual(v["status"], "questionable")
        self.assertEqual(v["blockers"], ["挡板"])

    def test_not_sees_consistent_when_blocked(self):
        res = verify_request({"scene": scene_base(wall=True), "testimony": "我站在门口，没看到张三。"})
        v = _claims(res, "visibility")[0]
        self.assertEqual(v["polarity"], "not_sees")
        self.assertEqual(v["status"], "consistent")
        self.assertEqual(res["results"][0]["status"], "consistent")

    def test_not_sees_contradicted_when_visible(self):
        res = verify_request({"scene": scene_base(wall=False), "testimony": "我站在门口，没看到张三。"})
        v = _claims(res, "visibility")[0]
        self.assertEqual(v["status"], "contradicted")
        self.assertEqual(res["results"][0]["status"], "contradicted")

    def test_not_sees_far_downgraded(self):
        sc = {
            "name": "远距离现场", "dims": {"x": 30, "y": 3, "z": 5},
            "objects": [
                {"id": "house", "name": "仓库", "type": "building", "min": [20, 0, 0], "max": [21, 1, 1]},
            ],
            "rooms": [],
        }
        res = verify_request({
            "scene": sc, "observer": {"pos": [0, 1, 0]}, "testimony": "我没看到仓库",
        })
        v = _claims(res, "visibility")[0]
        self.assertEqual(v["status"], "questionable")
        self.assertIn("15", v["explanation"])

    def test_anchor_scaled_and_visible(self):
        res = verify_request({"scene": scene_base(wall=False), "testimony": "我站在门口，看到血迹。"})
        v = _claims(res, "visibility")[0]
        self.assertEqual(v["status"], "consistent")
        self.assertEqual(v["target_pos"], [0.624, 0.15, 1.74])  # 0.12*5.2, 0.05*3.0, 0.3*5.8
        self.assertEqual(v["observer_pos"], [0.45, 2.25, 0.1])   # 门口中心 x/z + 0.75*dims.y


# ---------------------------------------------------------------------------
# 3. 距离与位置断言
# ---------------------------------------------------------------------------
class TestDistanceLocation(unittest.TestCase):
    def _dist(self, claimed_text):
        res = verify_request({
            "scene": distance_scene(), "observer": {"pos": [0.5, 0.5, 0.5]},
            "testimony": claimed_text,
        })
        return _claims(res, "distance")[0]

    def test_distance_consistent_within_tol(self):
        v = self._dist("冰箱离我大约3.2米。")
        self.assertEqual(v["status"], "consistent")
        self.assertAlmostEqual(v["distance_m"], 3.0, places=2)
        self.assertAlmostEqual(v["claimed_m"], 3.2)

    def test_distance_questionable_between_tol(self):
        v = self._dist("冰箱离我大约4.6米。")
        self.assertEqual(v["status"], "questionable")

    def test_distance_contradicted_beyond_double_tol(self):
        v = self._dist("冰箱离我大约8米。")
        self.assertEqual(v["status"], "contradicted")

    def test_distance_requires_observer(self):
        res = verify_request({"scene": distance_scene(), "testimony": "冰箱离我大约3米。"})
        v = _claims(res, "distance")[0]
        self.assertEqual(v["status"], "unverifiable")
        self.assertTrue(res["clarifications"])

    def test_location_consistent(self):
        res = verify_request({"scene": scene_base(wall=False), "testimony": "张三蹲在冰箱旁边。"})
        loc = _claims(res, "location")[0]
        self.assertEqual(loc["status"], "consistent")
        self.assertEqual((loc["target"], loc["place"]), ("张三", "冰箱"))

    def test_location_questionable(self):
        res = verify_request({"scene": scene_base(wall=False, zhang_at="mid"), "testimony": "张三蹲在冰箱旁边。"})
        loc = _claims(res, "location")[0]
        self.assertEqual(loc["status"], "questionable")

    def test_location_contradicted(self):
        res = verify_request({"scene": scene_base(wall=False, zhang_at="door"), "testimony": "张三站在冰箱旁边。"})
        loc = _claims(res, "location")[0]
        self.assertEqual(loc["status"], "contradicted")

    def test_unlabeled_target_unverifiable_and_clarify(self):
        res = verify_request({"scene": scene_base(wall=False), "testimony": "我站在门口，看到李四在厨房里。"})
        r = res["results"][0]
        self.assertEqual(r["status"], "unverifiable")
        self.assertTrue(any("李四" in c for c in res["clarifications"]))
        self.assertTrue(all("不代表不存在" in c["explanation"] for c in r["claims"]))
        self.assertTrue(any("标注" in s for s in r["suggestions"]))

    def test_missing_place_unverifiable(self):
        res = verify_request({"scene": scene_base(wall=False), "testimony": "张三蹲在楼梯旁边。"})
        loc = _claims(res, "location")[0]
        self.assertEqual(loc["status"], "unverifiable")
        self.assertTrue(any("楼梯" in c for c in res["clarifications"]))


# ---------------------------------------------------------------------------
# 4. 互核、汇总、工具与 CLI
# ---------------------------------------------------------------------------
class TestCrossAndCli(unittest.TestCase):
    def test_cross_exam_visibility_conflict(self):
        sc = scene_base(wall=False)
        res = verify_request({
            "scene": sc,
            "testimonies": [
                {"id": "t1", "speaker": "证人A", "text": "我站在门口，看到张三在冰箱旁边。"},
                {"id": "t2", "speaker": "证人B", "text": "我站在门口，没看到张三在冰箱旁边。"},
            ],
        })
        self.assertEqual(len(res["results"]), 2)
        self.assertEqual(res["results"][0]["status"], "consistent")
        self.assertEqual(res["results"][1]["status"], "contradicted")
        vis_conf = [c for c in res["cross_exam"] if c.get("kind") == "visibility"]
        self.assertEqual(len(vis_conf), 1)
        c = vis_conf[0]
        self.assertEqual((c["a"], c["b"], c["target"]), ("t1", "t2", "张三"))
        self.assertIn(c["status"], ("contradicted", "questionable"))
        self.assertIn("看到", c["a_text"] + c["b_text"])

    def test_cross_exam_location_conflict(self):
        sc = scene_base(wall=False, zhang_at="door")
        res = verify_request({
            "scene": sc,
            "testimonies": [
                {"id": "t1", "speaker": "证人A", "text": "张三站在冰箱旁边。"},
                {"id": "t2", "speaker": "证人B", "text": "张三站在门口。"},
            ],
        })
        loc_conf = [c for c in res["cross_exam"] if c.get("kind") == "location"]
        self.assertEqual(len(loc_conf), 1)
        self.assertEqual(loc_conf[0]["target"], "张三")
        self.assertIn(loc_conf[0]["status"], ("contradicted", "questionable"))
        self.assertIn("米", loc_conf[0]["conflict"])

    def test_cross_exam_no_conflict_same_story(self):
        sc = scene_base(wall=False)
        out = run_cross_examine(sc, [
            {"id": "t1", "speaker": "A", "text": "我站在门口，看到张三在冰箱旁边。"},
            {"id": "t2", "speaker": "B", "text": "我站在门口，看到张三在冰箱旁边，距离大约6米。"},
        ])
        self.assertEqual(out["testimony_count"], 2)
        self.assertEqual(out["cross_exam"], [])

    def test_summary_and_score(self):
        sc = scene_base(wall=False)
        res = verify_request({
            "scene": sc, "case_id": "CASE-001",
            "testimonies": [
                {"id": "t1", "speaker": "A", "text": "我站在门口，看到张三在冰箱旁边。"},
                {"id": "t2", "speaker": "B", "text": "我站在门口，没看到张三在冰箱旁边。"},
                {"id": "t3", "speaker": "C", "text": "我站在门口，看到李四在冰箱旁边。"},
            ],
        })
        s = res["summary"]
        self.assertEqual(s["total"], 3)
        self.assertEqual(s["consistent"], 1)
        self.assertEqual(s["contradicted"], 1)
        self.assertEqual(s["unverifiable"], 1)
        self.assertEqual(s["score"], 33)  # round(100*(1+0)/3)
        self.assertIn("言景核验", s["text"])
        self.assertEqual(res["case_id"], "CASE-001")
        self.assertEqual(res["scene"]["object_count"], 3)
        self.assertEqual(res["scene"]["anchor_count"], 1)

    def test_parse_testimony_tool_only_parses(self):
        out = parse_testimony("我站在门口，看到张三蹲在冰箱旁边，离我大约3米。", scene_base())
        self.assertEqual(out["tool"], "testimony_scene_parse")
        self.assertEqual(out["observer_place"], "门口")
        self.assertEqual(out["claim_count"], 3)
        self.assertEqual(out["observer_place_matched"]["name"], "门口")
        self.assertTrue(all("status" not in c for c in out["claims"]))  # 只解析不做几何判定
        out2 = parse_testimony("我站在门口，看到李四", scene_base())
        self.assertTrue(any("李四" in c for c in out2["clarifications"]))

    def test_list_objects(self):
        out = list_objects(scene_base())
        names = [o["name"] for o in out["objects"]]
        self.assertIn("门口", names)
        self.assertIn("冰箱", names)
        self.assertEqual(out["anchors"][0]["pos_m"], [0.624, 0.15, 1.74])
        self.assertEqual(out["rooms"][0]["name"], "厨房")
        self.assertEqual(len(out["objects"]), 4)
        door = [o for o in out["objects"] if o["id"] == "door"][0]
        self.assertEqual(door["min"], [0.0, 0.0, 0.0])
        self.assertEqual(door["max"], [0.9, 2.1, 0.2])

    def test_cli_roundtrip(self):
        env = dict(os.environ, PYTHONIOENCODING="utf-8")
        with tempfile.TemporaryDirectory() as td:
            req = {
                "case_id": "C-9",
                "scene": scene_base(wall=False),
                "observer": {"pos": [0.45, 1.6, 0.1], "yaw_deg": 0},
                "testimony": "我站在门口，看到张三蹲在冰箱旁边，离我大约6米。",
                "testimonies": [
                    {"id": "t1", "speaker": "证人A", "text": "我站在门口，看到张三在冰箱旁边。"},
                    {"id": "t2", "speaker": "证人B", "text": "我站在门口，没看到张三在冰箱旁边。"},
                ],
            }
            req_path = os.path.join(td, "req.json")
            with open(req_path, "w", encoding="utf-8") as f:
                json.dump(req, f, ensure_ascii=False)
            out_path = os.path.join(td, "out.json")
            p = subprocess.run(
                [sys.executable, "-X", "utf8", os.path.join(TOOLS, "verify_scene.py"),
                 "--request", req_path, "--output-json", out_path],
                capture_output=True, text=True, encoding="utf-8", env=env,
            )
            self.assertEqual(p.returncode, 0, p.stderr)
            with open(out_path, encoding="utf-8") as f:
                out = json.load(f)
            self.assertTrue(out["ok"])
            self.assertEqual(out["tool"], "testimony_scene_verify")
            self.assertEqual(len(out["results"]), 3)  # 单证言 + 2 份 testimonies
            self.assertTrue(out["cross_exam"])
            self.assertTrue(out["summary"]["text"])

            # 其它三个工具 CLI 均应可运行且写出 JSON
            for script, extra in (
                ("parse_testimony.py", ["--testimony", "我站在门口看到张三"]),
                ("cross_examine.py", ["--scene", req_path] if False else []),
                ("list_objects.py", []),
            ):
                outp = os.path.join(td, script + ".json")
                cmd = [sys.executable, "-X", "utf8", os.path.join(TOOLS, script),
                       "--request", req_path, "--output-json", outp] + extra
                r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", env=env)
                self.assertEqual(r.returncode, 0, r.stderr)
                with open(outp, encoding="utf-8") as f:
                    data = json.load(f)
                self.assertTrue(data["ok"], script)
            # 场景可直接传 JSON 字符串
            sc_json = json.dumps(scene_base(wall=False), ensure_ascii=False)
            p2 = subprocess.run(
                [sys.executable, "-X", "utf8", os.path.join(TOOLS, "verify_scene.py"),
                 "--scene", sc_json, "--testimony", "我站在门口，看到张三"],
                capture_output=True, text=True, encoding="utf-8", env=env,
            )
            self.assertEqual(p2.returncode, 0, p2.stderr)
            self.assertTrue(json.loads(p2.stdout)["ok"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
