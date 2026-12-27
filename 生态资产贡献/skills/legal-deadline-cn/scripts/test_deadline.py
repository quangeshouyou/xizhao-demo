#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""legal-deadline-cn 自测脚本（纯标准库 unittest）。

运行：python scripts/test_deadline.py
也可：python -m unittest test_deadline -v（在 scripts 目录下）
"""

import json
import os
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import deadline  # noqa: E402


class TestSummons(unittest.TestCase):
    def test_12h(self):
        r = deadline.compute("summons", "2026-12-19T09:00:00", now="2026-12-19T12:00:00")
        self.assertEqual(r["final_deadline"], "2026-12-19T21:00:00")
        self.assertEqual(r["remaining_hours"], 9.0)
        self.assertFalse(r["overdue"])
        self.assertEqual(r["alert"], "T-12H")

    def test_24h_severe(self):
        r = deadline.compute("传唤", "2026-12-19T09:00:00", severe=True, now="2026-12-19T12:00:00")
        self.assertEqual(r["final_deadline"], "2026-12-20T09:00:00")
        self.assertEqual(r["remaining_hours"], 21.0)
        self.assertEqual(r["alert"], "T-24H")


class TestContinuedInterrogation(unittest.TestCase):
    def test_24h(self):
        r = deadline.compute("continued_interrogation", "2026-12-19T08:00:00", now="2026-12-19T09:00:00")
        self.assertEqual(r["final_deadline"], "2026-12-20T08:00:00")

    def test_48h_approved(self):
        r = deadline.compute("继续盘问", "2026-12-19T08:00:00", approved=True, now="2026-12-19T09:00:00")
        self.assertEqual(r["final_deadline"], "2026-12-21T08:00:00")


class TestCriminalDetention(unittest.TestCase):
    def test_example_overdue(self):
        # 命令行示例：2026-12-10 09:00 起算，延长 4 日（共 7 日）→ 2026-12-17 24:00 届满
        r = deadline.compute("criminal_detention", "2026-12-10T09:00:00", extend=4,
                             now="2026-12-19T10:00:00")
        self.assertEqual(r["nodes"][0]["deadline"], "2026-12-13T23:59:59")
        self.assertEqual(r["nodes"][1]["deadline"], "2026-12-17T23:59:59")
        self.assertEqual(r["final_deadline"], "2026-12-17T23:59:59")
        self.assertTrue(r["overdue"])
        self.assertEqual(r["alert"], "OVERDUE")
        self.assertLess(r["remaining_hours"], 0)

    def test_base_3_days(self):
        r = deadline.compute("criminal_detention", "2026-12-10T09:00:00", now="2026-12-10T10:00:00")
        self.assertEqual(len(r["nodes"]), 1)
        self.assertEqual(r["final_deadline"], "2026-12-13T23:59:59")
        self.assertEqual(r["alert"], "NORMAL")

    def test_major_suspect_30_days(self):
        for ct in ("liucuan", "duoci", "jiehuo", "流窜作案"):
            r = deadline.compute("criminal_detention", "2026-12-10T09:00:00", case_type=ct,
                                 now="2026-12-10T10:00:00")
            self.assertEqual(r["final_deadline"], "2027-01-09T23:59:59")
            self.assertEqual(r["nodes"][-1]["days"], 30)
            self.assertEqual(len(r["nodes"]), 2)

    def test_invalid_extend(self):
        with self.assertRaises(ValueError):
            deadline.compute("criminal_detention", "2026-12-10T09:00:00", extend=5)


class TestArrestReview(unittest.TestCase):
    def test_7_days(self):
        r = deadline.compute("arrest_review", "2026-12-10T09:00:00", now="2026-12-14T10:00:00")
        self.assertEqual(r["final_deadline"], "2026-12-17T23:59:59")
        self.assertFalse(r["overdue"])
        # 12-14 10:00 → 12-17 23:59:59 = 85.9997 小时（>72），应落入 NORMAL
        self.assertEqual(r["alert"], "NORMAL")


class TestArrestReviewAlert(unittest.TestCase):
    def test_alert_normal(self):
        r = deadline.compute("arrest_review", "2026-12-10T09:00:00", now="2026-12-14T10:00:00")
        self.assertEqual(r["alert"], "NORMAL")
        self.assertAlmostEqual(r["remaining_hours"], 86.0, delta=0.01)


class TestInvestigationCustody(unittest.TestCase):
    def test_stages(self):
        expected = {
            1: "2027-02-10T23:59:59",
            2: "2027-03-10T23:59:59",
            3: "2027-05-10T23:59:59",
            4: "2027-07-10T23:59:59",
        }
        for stage, dl in expected.items():
            r = deadline.compute("investigation_custody", "2026-12-10T09:00:00", stage=stage,
                                 now="2026-12-11T09:00:00")
            self.assertEqual(len(r["nodes"]), stage)
            self.assertEqual(r["final_deadline"], dl)

    def test_max_stage(self):
        r = deadline.compute("investigation_custody", "2026-12-10T09:00:00", stage="max",
                             now="2026-12-11T09:00:00")
        self.assertEqual(len(r["nodes"]), 4)
        self.assertEqual(r["final_deadline"], "2027-07-10T23:59:59")

    def test_month_end_clamp(self):
        # 2026-12-31 逮捕 → 2 个月应为 2027-02-28
        r = deadline.compute("investigation_custody", "2026-12-31T10:00:00", stage=1,
                             now="2027-01-01T10:00:00")
        self.assertEqual(r["final_deadline"], "2027-02-28T23:59:59")


class TestBailAndSurveillance(unittest.TestCase):
    def test_bail_12_months(self):
        r = deadline.compute("bail_pending_trial", "2026-12-10T09:00:00", now="2026-12-11T09:00:00")
        self.assertEqual(r["final_deadline"], "2027-12-10T23:59:59")
        self.assertEqual(r["alert"], "NORMAL")

    def test_residential_6_months(self):
        r = deadline.compute("监视居住", "2026-12-10T09:00:00", now="2026-12-11T09:00:00")
        self.assertEqual(r["final_deadline"], "2027-06-10T23:59:59")


class TestAdministrativeDetention(unittest.TestCase):
    def test_default_10_days(self):
        r = deadline.compute("administrative_detention", "2026-12-10T09:00:00", now="2026-12-11T09:00:00")
        self.assertEqual(r["final_deadline"], "2026-12-20T23:59:59")

    def test_days_and_combined(self):
        r = deadline.compute("administrative_detention", "2026-12-10T09:00:00", days=8,
                             combined_days=15, now="2026-12-11T09:00:00")
        self.assertEqual(r["nodes"][0]["deadline"], "2026-12-18T23:59:59")
        self.assertEqual(r["final_deadline"], "2026-12-25T23:59:59")
        self.assertFalse(r["nodes"][1]["exceeds_limit"])

    def test_combined_exceeds_cap(self):
        r = deadline.compute("administrative_detention", "2026-12-10T09:00:00", days=10,
                             combined_days=25, now="2026-12-11T09:00:00")
        self.assertTrue(r["nodes"][1]["exceeds_limit"])
        self.assertTrue(any("超过 20 日" in n for n in r["notes"]))


class TestAlertLevels(unittest.TestCase):
    def _remaining(self, now):
        r = deadline.compute("summons", "2026-12-19T00:00:00", now=now)
        return r

    def test_boundaries(self):
        # 截止 2026-12-19T12:00:00
        cases = [
            ("2026-12-19T08:00:01", "T-4H"),    # 3.9997h
            ("2026-12-19T08:00:00", "T-4H"),    # 恰好 4h
            ("2026-12-19T07:59:59", "T-12H"),   # 4.0003h
            ("2026-12-19T00:00:00", "T-12H"),   # 恰好 12h
            ("2026-12-18T23:59:59", "T-24H"),   # 12.0003h
            ("2026-12-18T12:00:00", "T-24H"),   # 恰好 24h
            ("2026-12-18T11:59:59", "T-72H"),   # 24.0003h
            ("2026-12-16T12:00:00", "T-72H"),   # 恰好 72h
            ("2026-12-16T11:59:59", "NORMAL"),  # 72.0003h
            ("2026-12-19T12:00:00", "OVERDUE"), # 恰好到期
            ("2026-12-19T12:00:01", "OVERDUE"),
        ]
        for now, expect in cases:
            r = self._remaining(now)
            self.assertEqual(r["alert"], expect, msg="now=%s" % now)


class TestMisc(unittest.TestCase):
    def test_alias_and_error(self):
        self.assertEqual(deadline.normalize_measure("刑事拘留"), "criminal_detention")
        with self.assertRaises(ValueError):
            deadline.normalize_measure("unknown_measure")

    def test_table_render(self):
        r = deadline.compute("criminal_detention", "2026-12-10T09:00:00", extend=4,
                             now="2026-12-19T10:00:00")
        table = deadline.format_table(r)
        self.assertIn("刑事拘留", table)
        self.assertIn("已超期", table)
        self.assertIn("免责声明", table)
        self.assertIn("2026-12-17T23:59:59", table)

    def test_cli_example(self):
        script = os.path.join(HERE, "deadline.py")
        proc = subprocess.run(
            [sys.executable, script, "--measure", "criminal_detention",
             "--start", "2026-12-10T09:00:00", "--extend", "4",
             "--now", "2026-12-19T10:00:00", "--format", "json"],
            capture_output=True, text=True, encoding="utf-8",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["overdue"])
        self.assertEqual(data["final_deadline"], "2026-12-17T23:59:59")
        self.assertEqual(data["alert"], "OVERDUE")

    def test_cli_both_format(self):
        script = os.path.join(HERE, "deadline.py")
        proc = subprocess.run(
            [sys.executable, script, "--measure", "arrest_review",
             "--start", "2026-12-10T09:00:00", "--now", "2026-12-14T10:00:00"],
            capture_output=True, text=True, encoding="utf-8",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("审查批捕", proc.stdout)
        self.assertIn('"final_deadline": "2026-12-17T23:59:59"', proc.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
