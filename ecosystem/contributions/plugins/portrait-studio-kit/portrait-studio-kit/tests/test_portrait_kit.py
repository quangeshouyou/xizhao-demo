# -*- coding: utf-8 -*-
import base64
import json
import os
import struct
import sys
import unittest
import zlib

TOOLS = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'tools')
sys.path.insert(0, TOOLS)

import portrait_features as pf
import portrait_prompt as pp
import portrait_3d_map as pm
import scene_entities as se
import portrait_payload_check as pc


def tiny_png(w=32, h=32):
    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    raw = b''.join(b'\x00' + b'\x80\x80\x80' * w for _ in range(h))
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b'')


class PortraitKitTest(unittest.TestCase):
    def test_features_text_extract(self):
        r = pf.normalize_features('suspect', {}, '男，三十多岁，圆脸，短发偏分，浓眉，黑框眼镜，穿深蓝色夹克')
        f = r['features']
        self.assertTrue(r['ok'])
        self.assertEqual(f.get('gender'), '男')
        self.assertEqual(f.get('face_shape'), '圆脸')
        self.assertEqual(f.get('glasses'), '黑框眼镜')
        self.assertIn('深蓝色', f.get('clothing_top', ''))
        self.assertGreater(r['completeness'], 0.2)

    def test_features_options_normalize(self):
        r = pf.normalize_features('vehicle', {'color': '白', 'vehicle_type': 'suv'})
        self.assertEqual(r['features']['color'], '白色')
        self.assertEqual(r['features']['vehicle_type'], 'SUV')

    def test_prompt(self):
        r = pp.compile_prompt('suspect', {'gender': '男', 'hair_style': '短发', 'glasses': '黑框眼镜'})
        self.assertIn('male', r['prompt'])
        self.assertIn('photorealistic', r['prompt'])
        self.assertIn('cartoon', r['negative_prompt'])
        rv = pp.compile_prompt('vehicle', {'color': '白色', 'vehicle_type': 'SUV'})
        self.assertIn('white', rv['prompt'])
        self.assertIn('SUV', rv['prompt'])
        self.assertIn('vehicle', rv['note'] if 'note' in rv else 'vehicle')

    def test_3d_map(self):
        r = pm.map_3d({'gender': '女', 'age_range': '60岁以上', 'hair_style': '长发', 'hair_color': '棕色',
                       'eyebrows': '柳叶眉', 'clothing_style': '西装', 'expression': '微笑'})
        m = r['mapping']
        self.assertEqual(m['hair_mesh'], 'hair_long01')
        self.assertEqual(m['brow_mesh'], 'brow_eyebrow001')
        self.assertEqual(m['expression_morph'], 'smile')
        self.assertEqual(m['cloth_mesh'], 'cloth_female_elegantsuit01')
        self.assertGreater(m['demo_morph']['female_old'], 0.5)
        self.assertEqual(m['skin_texture'], 'skin_o_female.jpg')
        self.assertEqual(r['engine_payload']['opts']['type'], 'suspect')
        r2 = pm.map_3d({'gender': '男', 'hair_style': '光头', 'clothing_style': '夹克', 'expression': '凶狠'})
        self.assertIsNone(r2['mapping']['hair_mesh'])
        self.assertEqual(r2['mapping']['cloth_mesh'], 'cloth_male_casualsuit05')
        self.assertEqual(r2['mapping']['expression_morph'], 'angry')

    def test_scene_entities(self):
        r = se.norm_entities({'title': '案发', 'time_of_day': '夜晚', 'entities': [
            {'role': '嫌疑人', 'kind': 'suspect', 'name': '甲', 'position': '画面左侧中景', 'action': '持刀威胁'},
            {'role': '其他', 'kind': 'vehicle', 'name': '白SUV', 'position': '画面右侧中景'},
            {'role': '被害人', 'kind': 'suspect', 'name': '乙', 'position': '画面中央'},
        ]})
        self.assertEqual(r['entity_count'], 3)
        self.assertEqual(r['entities'][0]['norm']['x'], 0.22)
        self.assertEqual(r['entities'][1]['bbox_m'][0], 1.9)
        self.assertEqual(r['env']['time_of_day'], '夜晚')

    def test_payload_check(self):
        png = base64.b64encode(tiny_png()).decode()
        ok = pc.check({'case_id': 'c1', 'target_type': 'suspect', 'name': '甲', 'features': {'gender': '男'}, 'png_b64': png, 'as_evidence': True})
        self.assertTrue(ok['ok'])
        self.assertEqual(ok['png']['width'], 32)
        bad = pc.check({'case_id': 'c1', 'target_type': 'bad', 'png_b64': 'AAAA'})
        self.assertFalse(bad['ok'])
        self.assertGreaterEqual(len(bad['errors']), 2)


if __name__ == '__main__':
    unittest.main()
