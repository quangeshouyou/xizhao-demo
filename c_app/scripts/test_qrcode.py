#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_qrcode.py - 纯标准库 QR 编码器真实验证

验证层次：
  1. 已知公开测试向量（内置常量）：
     * "HELLO WORLD" 1-M（公开教程示例，alphanumeric 数据码字）的 RS 纠错码字向量
       data = 20 5B 0B 78 D1 72 DC 4D 43 40 EC 11 EC 11 EC 11
       ecc  = C4 23 27 77 EB D7 E7 E2 5D 17
     * 字节模式 "AB" 1-M 的数据码字向量：40 24 14 20 + EC 11 交替填充
     * 格式信息标准常量：M/mask0=0x5412，M/mask1=0x5125
     * 版本信息标准表：v7..v10 = 0x07C94, 0x085BC, 0x09A99, 0x0A4D3
  2. 结构断言：定位图案/分隔符/时序/固定暗模块、格式信息两份副本与 BCH、
     版本 1-10 容量、数据/EC 码字长度、版本信息两份副本。
  3. 真实扫描验证：若本机有 OpenCV (cv2)，用 QRCodeDetectorAruco/QRCodeDetector
     解码生成的 PNG，覆盖版本 1-10、全部 8 种掩码、UTF-8 中文证据串、最大 213 字节。
  4. 独立参考实现逐模块对照：OpenCV QRCodeEncoder 强制版本+同掩码逐模块比较
     （允许 OpenCV 已知余数位 quirk：仅 (size-9,1) 可能不同）。
  5. PNG/SVG 输出结构、API 与错误处理。

运行：python scripts/test_qrcode.py   -> 输出 [PASS]/[FAIL]，退出码 0/1。
"""
import os
import struct
import sys
import tempfile
import zlib
import xml.etree.ElementTree as ET

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import qrcode_gen as qr  # noqa: E402

try:
    import cv2  # type: ignore
    import numpy as np  # type: ignore
except Exception:
    cv2 = None
    np = None


class Runner:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.failures = []

    def section(self, name):
        print("\n=== %s ===" % name)

    def check(self, name, cond, detail=""):
        ok = bool(cond)
        if ok:
            self.passed += 1
            print("[PASS] %s" % name)
        else:
            self.failed += 1
            self.failures.append((name, detail))
            print("[FAIL] %s%s" % (name, (" | " + str(detail)) if detail else ""))
        return ok

    def finish(self):
        print("\n=== SUMMARY ===")
        print("passed=%d failed=%d" % (self.passed, self.failed))
        if self.failed:
            for name, detail in self.failures:
                print("  FAILED: %s | %s" % (name, detail))
            print("RESULT: FAIL")
            return 1
        print("RESULT: PASS")
        return 0


# ---------------------------------------------------------------------------
# 已知公开测试向量（常量）
# ---------------------------------------------------------------------------
PUBLIC_VECTOR_HELLO_WORLD_1M_DATA = [
    0x20, 0x5B, 0x0B, 0x78, 0xD1, 0x72, 0xDC, 0x4D, 0x43, 0x40,
    0xEC, 0x11, 0xEC, 0x11, 0xEC, 0x11,
]
PUBLIC_VECTOR_HELLO_WORLD_1M_ECC = [
    0xC4, 0x23, 0x27, 0x77, 0xEB, 0xD7, 0xE7, 0xE2, 0x5D, 0x17,
]
PUBLIC_VECTOR_AB_BYTE_1M = [
    0x40, 0x24, 0x14, 0x20, 0xEC, 0x11, 0xEC, 0x11, 0xEC, 0x11,
    0xEC, 0x11, 0xEC, 0x11, 0xEC, 0x11,
]
PUBLIC_FORMAT_M_MASK0 = 0x5412
PUBLIC_FORMAT_M_MASK1 = 0x5125
PUBLIC_VERSION_BITS = {7: 0x07C94, 8: 0x085BC, 9: 0x09A99, 10: 0x0A4D3}
PUBLIC_CAPACITY_M = {1: 14, 2: 26, 3: 42, 4: 62, 5: 84,
                     6: 106, 7: 122, 8: 152, 9: 180, 10: 213}


# ---------------------------------------------------------------------------
# 结构检查工具
# ---------------------------------------------------------------------------

def finder_ok(mod, r0, c0):
    for dr in range(7):
        for dc in range(7):
            dist = max(abs(dr - 3), abs(dc - 3))
            expected = 0 if dist == 2 else 1
            if mod[r0 + dr][c0 + dc] != expected:
                return False
    return True


def extract_format_first(mod):
    size = len(mod)
    bits = 0
    for i in range(0, 6):
        bits |= (mod[i][8] & 1) << i
    bits |= (mod[7][8] & 1) << 6
    bits |= (mod[8][8] & 1) << 7
    bits |= (mod[8][7] & 1) << 8
    for i in range(9, 15):
        bits |= (mod[8][14 - i] & 1) << i
    return bits


def extract_format_second(mod):
    size = len(mod)
    bits = 0
    for i in range(0, 8):
        bits |= (mod[8][size - 1 - i] & 1) << i
    for i in range(8, 15):
        bits |= (mod[size - 15 + i][8] & 1) << i
    return bits


def extract_version_blocks(mod):
    size = len(mod)
    top = 0
    left = 0
    for i in range(18):
        a = size - 11 + (i % 3)
        b = i // 3
        top |= (mod[b][a] & 1) << i
        left |= (mod[a][b] & 1) << i
    return top, left


def decode_png_gray(data):
    """最小 PNG 解码（仅本测试模块输出的 filter=0 灰度图）。"""
    assert data.startswith(b"\x89PNG\r\n\x1a\n")
    pos = 8
    idat = bytearray()
    w = h = bit_depth = color_type = None
    while pos + 8 <= len(data):
        ln, typ = struct.unpack(">I4s", data[pos:pos + 8])
        pos += 8
        chunk = data[pos:pos + ln]
        pos += ln + 4
        if typ == b"IHDR":
            w, h, bit_depth, color_type, comp, filt, inter = struct.unpack(">IIBBBBB", chunk)
        elif typ == b"IDAT":
            idat.extend(chunk)
        elif typ == b"IEND":
            break
    raw = zlib.decompress(bytes(idat))
    rows = []
    stride = 1 + w
    for y in range(h):
        line = raw[y * stride:(y + 1) * stride]
        assert line[0] == 0
        rows.append(line[1:])
    return w, h, bit_depth, color_type, rows


def opencv_decoder():
    if cv2 is None:
        return None
    try:
        if hasattr(cv2, "QRCodeDetectorAruco"):
            return cv2.QRCodeDetectorAruco()
    except Exception:
        pass
    try:
        return cv2.QRCodeDetector()
    except Exception:
        return None


def opencv_decode_png(png_bytes, decoder=None):
    if cv2 is None:
        return None
    img = cv2.imdecode(np.frombuffer(png_bytes, dtype=np.uint8), cv2.IMREAD_GRAYSCALE)
    if img is None:
        return ""
    dec = decoder or opencv_decoder()
    if dec is None:
        return ""
    res = dec.detectAndDecode(img)
    return res[0] if res and isinstance(res[0], str) else ""


def opencv_reference_modules(text, version):
    """用 OpenCV QRCodeEncoder 强制版本/Byte/M 编码，返回 (core_modules0_1, mask)。"""
    p = cv2.QRCodeEncoder_Params()
    p.correction_level = cv2.QRCODE_ENCODER_CORRECT_LEVEL_M
    p.mode = cv2.QRCODE_ENCODER_MODE_BYTE
    p.version = version
    enc = cv2.QRCodeEncoder_create(p)
    arr = enc.encode(text)
    core = (arr[2:-2, 2:-2] == 0).astype(np.uint8)  # 1=黑
    # 读取格式信息第一副本（M 级别下 raw>>10 低 3 位为 mask）
    bits = 0
    for i in range(6):
        bits |= int(core[i][8]) << i
    bits |= int(core[7][8]) << 6
    bits |= int(core[8][8]) << 7
    bits |= int(core[8][7]) << 8
    for i in range(9, 15):
        bits |= int(core[8][14 - i]) << i
    mask = ((bits ^ 0x5412) >> 10) & 7
    return core, mask


def main():
    r = Runner()
    tmp = tempfile.mkdtemp(prefix="test_qrcode_")
    try:
        r.section("已知公开测试向量（内置常量）")
        ecc = qr.reed_solomon_remainder(PUBLIC_VECTOR_HELLO_WORLD_1M_DATA, 10)
        r.check("公开向量『HELLO WORLD』1-M RS 纠错码字与标准一致",
                ecc == PUBLIC_VECTOR_HELLO_WORLD_1M_ECC,
                "got=%s expected=%s" % (["%02X" % x for x in ecc], ["%02X" % x for x in PUBLIC_VECTOR_HELLO_WORLD_1M_ECC]))
        ver_ab, cw_ab = qr.data_codewords("AB", 1)
        r.check("公开向量『AB』字节模式 1-M 数据码字 40 24 14 20 + EC 11 填充一致",
                ver_ab == 1 and cw_ab == PUBLIC_VECTOR_AB_BYTE_1M,
                "ver=%r cw=%s" % (ver_ab, ["%02X" % x for x in cw_ab]))
        r.check("格式信息公开常量 M mask0=0x5412 / mask1=0x5125",
                qr.format_bits(0) == PUBLIC_FORMAT_M_MASK0 and qr.format_bits(1) == PUBLIC_FORMAT_M_MASK1,
                (hex(qr.format_bits(0)), hex(qr.format_bits(1))))
        vbits = {v: qr.version_bits(v) for v in (7, 8, 9, 10)}
        r.check("版本信息公开常量 v7..v10 与标准表一致", vbits == PUBLIC_VERSION_BITS,
                {k: hex(v) for k, v in vbits.items()})
        # 格式信息 BCH 校验：任意 mask 解掩码后低 10 位应为 BCH 余数，且 EC 级别 M 位为 00
        fmt_ok = True
        for m in range(8):
            bits = qr.format_bits(m)
            raw = bits ^ 0x5412
            data = raw >> 10
            rem = data
            for _ in range(10):
                rem = (rem << 1) ^ ((rem >> 9) * 0x537)
            if (data >> 3) != 0 or (data & 7) != m or ((data << 10) | rem) != raw:
                fmt_ok = False
        r.check("8 个掩码的格式信息 BCH(15,5) 与 M 级别位正确", fmt_ok)

        r.section("容量表 / 数据码字 / EC 码字长度（版本 1-10，M）")
        caps = {v: qr._capacity_bytes(v) for v in range(1, 11)}
        r.check("版本 1-10 字节容量与标准表一致", caps == PUBLIC_CAPACITY_M, caps)
        lens_ok = True
        details = {}
        for v in range(1, 11):
            n = PUBLIC_CAPACITY_M[v]
            payload = "A" * n
            info = qr.encode_qr(payload, version=v)
            ec_len, b1, d1, b2, d2 = qr.EC_BLOCKS_M[v]
            exp_data = b1 * d1 + b2 * d2
            exp_total = qr.EC_TOTAL_CODEWORDS[v]
            ok = (info["version"] == v and info["size"] == 17 + 4 * v
                  and len(info["data_codewords"]) == exp_data
                  and len(info["ecc_codewords"]) == b1 + b2
                  and all(len(e) == ec_len for e in info["ecc_codewords"])
                  and len(info["all_codewords"]) == exp_total == exp_data + (b1 + b2) * ec_len)
            if not ok:
                lens_ok = False
                details[v] = (exp_data, exp_total, len(info["data_codewords"]), len(info["all_codewords"]))
        r.check("版本 1-10 数据/EC 码字长度、块数与总码字一致", lens_ok, details)
        try:
            qr.encode_qr("A" * 214)
            too_long_err = ""
        except qr.QRCodeError as e:
            too_long_err = str(e)
        except Exception as e:
            too_long_err = "wrong-exc:" + str(e)
        r.check("超过 213 字节（214B）明确抛出 QRCodeError", "超过" in too_long_err or "数据过长" in too_long_err, too_long_err)
        r.check("空文本可编码且不崩溃", qr.encode_qr("")["version"] == 1 and len(qr.encode_qr("")["modules"]) == 21)

        r.section("QR 结构断言（定位图案/分隔符/时序/暗模块/格式/版本信息）")
        struct_ok = True
        struct_details = {}
        for text, expect_v in [("HELLO WORLD", 1), ("https://example.com", 2), ("B" * 60, 4),
                               ("D" * 100, 6), ("E" * 115, 7), ("F" * 140, 8), ("G" * 170, 9), ("H" * 200, 10)]:
            info = qr.encode_qr(text)
            mod = info["modules"]
            size = info["size"]
            checks = []
            checks.append(info["version"] == expect_v)
            checks.append(len(mod) == size and all(len(row) == size for row in mod))
            checks.append(finder_ok(mod, 0, 0) and finder_ok(mod, 0, size - 7) and finder_ok(mod, size - 7, 0))
            # 分隔符全白（浅色=0），左/上/右下等
            sep_ok = True
            for i in range(8):
                if mod[7][i] != 0 or mod[i][7] != 0:
                    sep_ok = False
                if mod[7][size - 8 + i] != 0 or mod[i][size - 8] != 0:
                    sep_ok = False
                if mod[size - 8][i] != 0 or mod[size - 8 + i][7] != 0:
                    sep_ok = False
            checks.append(sep_ok)
            # 时序图案（排除对齐图案覆盖区域：简单验证若干非对齐点）
            timing_ok = True
            for x in range(8, 9 + 4 * (expect_v - 1)):
                if mod[6][x] != (1 if x % 2 == 0 else 0):
                    timing_ok = False
            for y in range(8, 9 + 4 * (expect_v - 1)):
                if mod[y][6] != (1 if y % 2 == 0 else 0):
                    timing_ok = False
            checks.append(timing_ok)
            checks.append(mod[size - 8][8] == 1)  # 固定暗模块
            f1 = extract_format_first(mod)
            f2 = extract_format_second(mod)
            checks.append(f1 == f2 == info["format_bits"] == qr.format_bits(info["mask"]))
            checks.append(((f1 ^ 0x5412) >> 10 & 0x18) == 0)  # EC 级别 M 位 00
            if expect_v >= 7:
                vt, vl = extract_version_blocks(mod)
                checks.append(vt == vl == qr.version_bits(expect_v) == PUBLIC_VERSION_BITS[expect_v])
            if not all(checks):
                struct_ok = False
                struct_details[expect_v] = checks
        r.check("版本 1-10 代表载荷结构与格式/版本信息全部正确", struct_ok, struct_details)

        r.section("PNG / SVG 输出与 API")
        out_png = os.path.join(tmp, "hello.png")
        info = qr.make_qr_png("HELLO WORLD", out_png, scale=8)
        png_bytes = open(out_png, "rb").read()
        w, h, depth, ctype, rows = decode_png_gray(png_bytes)
        expected_dim = (info["size"] + 2 * 4) * 8
        r.check("make_qr_png(text, out_path, scale=8) 生成 PNG，尺寸=(size+2*4)*8",
                w == h == expected_dim and depth == 8 and ctype == 0, (w, h, depth, ctype, expected_dim))
        # 静区全白；第 0 个模块中心为黑
        quiet_ok = all(v == 255 for v in rows[0]) and all(v == 255 for v in rows[-1])
        quiet_ok = quiet_ok and all(row[0] == 255 and row[-1] == 255 for row in rows)
        module_ok = rows[4 * 8][4 * 8] == (0 if info["modules"][0][0] else 255)
        r.check("PNG 静区为白、模块着色正确", quiet_ok and module_ok)
        out_svg = os.path.join(tmp, "hello.svg")
        sinfo = qr.make_qr_svg("HELLO WORLD", out_svg, scale=8)
        svg_text = open(out_svg, "r", encoding="utf-8").read()
        try:
            root = ET.fromstring(svg_text)
            svg_valid = root.tag.endswith("svg") and root.attrib.get("width") == str(expected_dim)
        except Exception:
            svg_valid = False
        r.check("make_qr_svg 输出合法 SVG 且尺寸正确",
                svg_valid and "<path" in svg_text and sinfo["version"] == info["version"])
        # 错误参数
        errs = []
        try:
            qr.encode_qr("x", version=11)
            errs.append("version11-no-error")
        except qr.QRCodeError:
            pass
        try:
            qr.encode_qr("x", mask=9)
            errs.append("mask9-no-error")
        except qr.QRCodeError:
            pass
        try:
            qr.render_png_bytes([[1, 0]], scale=8)
            errs.append("nonsquare-no-error")
        except ValueError:
            pass
        try:
            qr.make_qr_png("x", os.path.join(tmp, "badscale.png"), scale=0)
            errs.append("scale0-no-error")
        except ValueError:
            pass
        r.check("非法 version/mask/非方阵/scale 均明确报错", not errs, errs)

        r.section("真实解码验证（OpenCV QRCodeDetectorAruco / QRCodeDetector）")
        if cv2 is None:
            print("[INFO] 本机未安装 OpenCV(cv2)，跳过真实解码；以上公开向量+结构断言仍已执行")
        else:
            print("[INFO] OpenCV %s，使用 %s" % (cv2.__version__, type(opencv_decoder()).__name__))
            decoder = opencv_decoder()
            decode_cases = [
                ("HELLO WORLD", 1),
                ("https://example.com", 2),
                ("A" * 40, 3),
                ("B" * 60, 4),
                ("C" * 80, 5),
                ("D" * 100, 6),
                ("E" * 115, 7),
                ("F" * 140, 8),
                ("G" * 170, 9),
                ("H" * 200, 10),
                ("x" * 213, 10),
                ("案号(2026)京01刑初123号|证据E-0001|9F86D081884C7D65", 4),
            ]
            all_decode_ok = True
            decode_details = {}
            for idx, (text, exp_v) in enumerate(decode_cases):
                info = qr.encode_qr(text)
                png = qr.render_png_bytes(info["modules"], scale=4, border=4)
                dec = opencv_decode_png(png, decoder)
                ok = (info["version"] == exp_v and dec == text)
                if not ok:
                    all_decode_ok = False
                    decode_details[idx] = {"v": info["version"], "exp_v": exp_v, "dec": dec[:40], "text": text[:40]}
            r.check("OpenCV 真实解码 12 个用例（版本 1-10、UTF-8 中文、213B 上限）全部一致",
                    all_decode_ok, decode_details)
            # 全部 8 种掩码均可被扫描
            masks_ok = True
            mask_details = {}
            for m in range(8):
                info = qr.encode_qr("MASK TEST 0-7 https://example.com", mask=m, version=3)
                png = qr.render_png_bytes(info["modules"], scale=4, border=4)
                dec = opencv_decode_png(png, decoder)
                if dec != "MASK TEST 0-7 https://example.com" or info["mask"] != m:
                    masks_ok = False
                    mask_details[m] = dec
            r.check("强制 mask=0..7 全部生成并通过 OpenCV 解码", masks_ok, mask_details)
            # 默认 scale=8 也可解码（OpenCV QRCodeDetector 对 v1 在 scale 8 有已知检测怪癖，Aruco 无此问题）
            info = qr.encode_qr("https://example.com")
            png8 = qr.render_png_bytes(info["modules"], scale=8, border=4)
            dec8 = opencv_decode_png(png8, decoder)
            r.check("默认 scale=8 PNG 可被 OpenCV 解码", dec8 == "https://example.com", dec8)

        r.section("独立参考实现逐模块对照（OpenCV QRCodeEncoder 强制版本）")
        if cv2 is None or not hasattr(cv2, "QRCodeEncoder_create"):
            print("[INFO] 本机无 OpenCV QRCodeEncoder，跳过逐模块对照")
        else:
            ref_ok = True
            ref_details = {}
            for v in range(1, 11):
                text = "HELLO" if v not in (10,) else "REFERENCE CHECK 0123456789"
                if v == 8:
                    text = "REFERENCE CHECK v8 0123456789"
                try:
                    core, m = opencv_reference_modules(text, v)
                except Exception as e:
                    ref_ok = False
                    ref_details[v] = "opencv-error:" + str(e)
                    continue
                ours = qr.encode_qr(text, version=v, mask=m)
                om = np.array(ours["modules"], dtype=np.uint8)
                if om.shape != core.shape:
                    ref_ok = False
                    ref_details[v] = ("shape", om.shape, core.shape)
                    continue
                diffs = [tuple(map(int, x)) for x in np.argwhere(core != om)]
                # OpenCV 对 v4-6 的余数区存在已知 quirk：(size-9,1) 固定为暗；仅允许该单点差异
                if diffs and diffs != [(ours["size"] - 9, 1)]:
                    ref_ok = False
                    ref_details[v] = diffs[:6]
            r.check("版本 1-10 与 OpenCV 强制版本编码器逐模块一致（仅允许 OpenCV 余数位已知 quirk）",
                    ref_ok, ref_details)

        r.section("真实证据二维码输出（案号|证据ID|SHA256前16位）")
        evidence_text = "（2026）京01刑初123号|E-0001|9F86D081884C7D65"
        ev_png = os.path.join(tmp, "evidence_qr.png")
        ev_info = qr.make_qr_png(evidence_text, ev_png, scale=10)
        r.check("证据二维码 PNG 生成成功且尺寸合理",
                os.path.isfile(ev_png) and os.path.getsize(ev_png) > 200
                and ev_info["version"] in range(1, 11), ev_info.get("version"))
        if cv2 is not None:
            dec = opencv_decode_png(open(ev_png, "rb").read(), opencv_decoder())
            r.check("证据二维码被 OpenCV 正确解码回原文", dec == evidence_text, repr(dec))
    finally:
        import shutil
        shutil.rmtree(tmp, ignore_errors=True)
    return r.finish()


if __name__ == "__main__":
    sys.exit(main())
