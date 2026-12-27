#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""sign-language-3d-kit 本地自测（纯标准库，离线运行）。

运行：
    PYTHONIOENCODING=utf-8 python -X utf8 tests/test_kit.py -v
"""
from __future__ import annotations
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)

import validate_gloss  # noqa: E402
import fingerspell  # noqa: E402
import dict_validate  # noqa: E402


class TestValidateGloss(unittest.TestCase):
    def test_valid(self):
        r = validate_gloss.validate({"gloss": [
            {"word": "明天", "type": "sign", "emotion": "neutral"},
            {"word": "东门", "type": "name", "emotion": "neutral"},
            {"word": "9", "type": "number", "emotion": "neutral"}]})
        self.assertTrue(r["ok"])
        self.assertEqual(r["word_count"], 3)
        self.assertEqual(r["type_counts"].get("sign"), 1)

    def test_empty_gloss(self):
        r = validate_gloss.validate({"gloss": []})
        self.assertFalse(r["ok"])

    def test_missing_gloss(self):
        r = validate_gloss.validate({"foo": 1})
        self.assertFalse(r["ok"])
        self.assertEqual(r["code"], "BAD_REQUEST")

    def test_invalid_type_emotion_normalized_warn(self):
        r = validate_gloss.validate([{"word": "我", "type": "xx", "emotion": "yy"}])
        self.assertTrue(r["ok"])
        self.assertTrue(any(i["field"] == "type" for i in r["issues"]))
        self.assertEqual(r["type_counts"].get("sign"), 1)

    def test_empty_word_error(self):
        r = validate_gloss.validate([{"word": "  ", "type": "sign"}])
        self.assertFalse(r["ok"])

    def test_over_limit_warns(self):
        items = [{"word": "词%d" % i, "type": "sign", "emotion": "neutral"} for i in range(45)]
        r = validate_gloss.validate(items)
        self.assertTrue(r["ok"])
        self.assertTrue(any("40" in i["message"] for i in r["issues"]))


class TestFingerspell(unittest.TestCase):
    def test_basic(self):
        r = fingerspell.process_item("东门", "dongmen")
        self.assertTrue(r["ok"])
        self.assertEqual("".join(r["letters"]), "dongmen")
        self.assertEqual(r["letter_count"], 7)

    def test_tones_and_sep(self):
        r = fingerspell.process_item("东门", "dong1 men2")
        self.assertTrue(r["ok"])
        self.assertEqual(r["pinyin"], "dongmen")

    def test_umlaut(self):
        r = fingerspell.process_item("绿", "lv")
        self.assertTrue(r["ok"])
        r2 = fingerspell.process_item("女", "nǚ".replace("ǚ", "ü"))
        self.assertTrue(r2["ok"])
        self.assertEqual(r2["pinyin"], "nv")

    def test_invalid_char(self):
        r = fingerspell.process_item("东", "dong9mén!")
        self.assertFalse(r["ok"])
        self.assertTrue(any("非法" in i["message"] for i in r["issues"]))

    def test_missing_pinyin(self):
        r = fingerspell.process_item("东门", "")
        self.assertFalse(r["ok"])

    def test_items_list(self):
        r = fingerspell.process_items([{"word": "水", "pinyin": "shui"}, {"word": "帮助", "pinyin": "bang zhu"}])
        self.assertTrue(r["ok"])
        self.assertEqual(r["count"], 2)


class TestDictValidate(unittest.TestCase):
    def test_csv_ok(self):
        text = "word,pinyin,category\n谢谢,xiexie,日常\n帮助,bangzhu,日常\n"
        entries, err = dict_validate.parse_dict(text, "csv")
        self.assertIsNone(err)
        r = dict_validate.validate_entries(entries)
        self.assertTrue(r["ok"])
        self.assertEqual(r["valid"], 2)

    def test_csv_dup_and_missing(self):
        text = "word,pinyin\n谢谢,xiexie\n谢谢,xiexie\n帮助,\n"
        entries, _ = dict_validate.parse_dict(text, "csv")
        r = dict_validate.validate_entries(entries)
        self.assertFalse(r["ok"])
        self.assertEqual(r["duplicates"], 1)
        self.assertEqual(r["missing_pinyin"], 1)

    def test_json_and_existing(self):
        entries, _ = dict_validate.parse_dict('{"words":[{"word":"水","pinyin":"shui"},{"word":"火","pinyin":"huo"}]}', "json")
        r = dict_validate.validate_entries(entries, existing=["水"])
        self.assertFalse(r["ok"])
        self.assertEqual(r["duplicates"], 1)

    def test_invalid_pinyin(self):
        entries = [{"word": "测试", "pinyin": "ce'shi-1", "category": "", "desc": ""},
                   {"word": "坏词", "pinyin": "ce!shi", "category": "", "desc": ""}]
        r = dict_validate.validate_entries(entries)
        self.assertEqual(r["invalid"], 1)

    def test_empty_word(self):
        entries = [{"word": "", "pinyin": "a", "category": "", "desc": ""}]
        r = dict_validate.validate_entries(entries)
        self.assertFalse(r["ok"])
        self.assertEqual(r["invalid"], 1)

    def test_bom_and_quoted(self):
        text = "﻿word,pinyin,desc\n\"谢,谢\",xiexie,\"包含,逗号\"\n"
        entries, _ = dict_validate.parse_dict(text, "csv")
        self.assertEqual(entries[0]["word"], "谢,谢")
        self.assertEqual(entries[0]["pinyin"], "xiexie")


if __name__ == "__main__":
    unittest.main(verbosity=2)
