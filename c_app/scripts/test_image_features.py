#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_image_features.py - 纯标准库图像哈希/解码测试

覆盖：
  * 纯标准库生成 8x8 图案 PNG、微变体、不同图案（含多种滤波类型）：
    dHash 同图 hamming=0，微变 <= 阈值，不同图 > 阈值，find_near_duplicates 分组正确。
  * PNG 反滤波（None/Sub/Up/Average/Paeth）、灰度/GA/RGB/RGBA、纯标准库 BMP 24-bit、
    PGM/PPM（P2/P3/P5/P6）。
  * 无法解码/不支持格式的明确错误；JPEG 在 Pillow 可用时真实解码，否则明确报错。
输出 [PASS]/[FAIL]，全部通过退出码 0。
"""
import os
import shutil
import struct
import sys
import tempfile
import zlib

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import image_features as imf  # noqa: E402

try:
    from PIL import Image  # type: ignore
except Exception:
    Image = None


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
# 纯标准库图像编码工具
# ---------------------------------------------------------------------------

def _paeth(a, b, c):
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _png_chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)


def encode_png(width, height, pixel_rows, color_type=0, bit_depth=8, interlace=0, filter_cycle=(0,)):
    """pixel_rows: 每行原始样本 bytes（长度 = width*channels）。

    filter_cycle: 每行依次使用的 PNG 滤波类型（0..4）。
    """
    channels = {0: 1, 2: 3, 4: 2, 6: 4}[color_type]
    bpp = channels * (bit_depth // 8) if bit_depth >= 8 else 1
    raw = bytearray()
    prev = bytes(len(pixel_rows[0]))
    for y, row in enumerate(pixel_rows):
        cur = bytes(row)
        ft = filter_cycle[y % len(filter_cycle)]
        enc = bytearray(len(cur))
        if ft == 0:
            enc[:] = cur
        elif ft == 1:  # Sub
            for i in range(len(cur)):
                left = cur[i - bpp] if i >= bpp else 0
                enc[i] = (cur[i] - left) & 0xFF
        elif ft == 2:  # Up
            for i in range(len(cur)):
                enc[i] = (cur[i] - prev[i]) & 0xFF
        elif ft == 3:  # Average
            for i in range(len(cur)):
                left = cur[i - bpp] if i >= bpp else 0
                enc[i] = (cur[i] - ((left + prev[i]) >> 1)) & 0xFF
        elif ft == 4:  # Paeth
            for i in range(len(cur)):
                left = cur[i - bpp] if i >= bpp else 0
                up = prev[i]
                ul = prev[i - bpp] if i >= bpp else 0
                enc[i] = (cur[i] - _paeth(left, up, ul)) & 0xFF
        else:
            raise ValueError(ft)
        raw.append(ft)
        raw.extend(enc)
        prev = cur
    ihdr = struct.pack(">IIBBBBB", width, height, bit_depth, color_type, 0, 0, interlace)
    return (b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr)
            + _png_chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + _png_chunk(b"IEND", b""))


def write_png_gray(path, pattern):
    h = len(pattern)
    w = len(pattern[0])
    rows = [bytes(pattern[r]) for r in range(h)]
    with open(path, "wb") as f:
        f.write(encode_png(w, h, rows, color_type=0))


def write_bmp24(path, rgb_rows):
    h = len(rgb_rows)
    w = len(rgb_rows[0]) // 3
    stride = ((w * 3 + 31) // 32) * 4
    pixel_data = bytearray()
    for y in range(h - 1, -1, -1):  # BMP 自底向上
        row = rgb_rows[y]
        bgr = bytearray()
        for x in range(w):
            r, g, b = row[x * 3], row[x * 3 + 1], row[x * 3 + 2]
            bgr.extend((b, g, r))
        bgr.extend(b"\x00" * (stride - len(bgr)))
        pixel_data.extend(bgr)
    file_size = 54 + len(pixel_data)
    file_hdr = b"BM" + struct.pack("<IHHI", file_size, 0, 0, 54)
    info_hdr = struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, len(pixel_data), 2835, 2835, 0, 0)
    with open(path, "wb") as f:
        f.write(file_hdr + info_hdr + pixel_data)


def write_pgm_p5(path, pattern, maxval=255):
    h = len(pattern)
    w = len(pattern[0])
    raw = bytes(v for row in pattern for v in row)
    if maxval != 255:
        raw = bytes((v * maxval + 127) // 255 for v in raw)
    with open(path, "wb") as f:
        f.write(("P5\n# test pgm\n%d %d\n%d\n" % (w, h, maxval)).encode("ascii") + raw)


def write_pgm_p2(path, pattern):
    h = len(pattern)
    w = len(pattern[0])
    with open(path, "w", encoding="ascii") as f:
        f.write("P2\n%d %d\n255\n" % (w, h))
        for row in pattern:
            f.write(" ".join(str(v) for v in row) + "\n")


def write_ppm_p6(path, rgb_rows):
    h = len(rgb_rows)
    w = len(rgb_rows[0]) // 3
    with open(path, "wb") as f:
        f.write(("P6\n%d %d\n255\n" % (w, h)).encode("ascii") + b"".join(bytes(r) for r in rgb_rows))


def write_ppm_p3(path, rgb_rows):
    h = len(rgb_rows)
    w = len(rgb_rows[0]) // 3
    with open(path, "w", encoding="ascii") as f:
        f.write("P3\n%d %d\n255\n" % (w, h))
        for row in rgb_rows:
            f.write(" ".join(str(v) for v in row) + "\n")


def luma(r, g, b):
    return (299 * r + 587 * g + 114 * b + 500) // 1000


# ---------------------------------------------------------------------------
# 8x8 图案
# ---------------------------------------------------------------------------
PATTERN_A = [
    [0, 0, 0, 0, 255, 255, 255, 255],
    [0, 0, 0, 255, 255, 255, 255, 255],
    [0, 0, 255, 255, 255, 255, 255, 255],
    [0, 0, 0, 0, 0, 255, 255, 255],
    [0, 0, 0, 0, 255, 255, 255, 255],
    [0, 0, 0, 255, 255, 255, 255, 255],
    [0, 0, 0, 0, 0, 0, 255, 255],
    [0, 0, 0, 0, 255, 255, 255, 255],
]
PATTERN_A_VARIANT = [row[:] for row in PATTERN_A]
PATTERN_A_VARIANT[2][0] = 6  # 轻微变化（不改主要明暗关系）
PATTERN_A_VARIANT[5][7] = 249

PATTERN_B = [
    [255, 0, 255, 0, 255, 0, 255, 0],
    [0, 255, 0, 255, 0, 255, 0, 255],
    [255, 0, 255, 0, 255, 0, 255, 0],
    [0, 255, 0, 255, 0, 255, 0, 255],
    [255, 0, 255, 0, 255, 0, 255, 0],
    [0, 255, 0, 255, 0, 255, 0, 255],
    [255, 0, 255, 0, 255, 0, 255, 0],
    [0, 255, 0, 255, 0, 255, 0, 255],
]
PATTERN_B_VARIANT = [row[:] for row in PATTERN_B]
PATTERN_B_VARIANT[0][0] = 250
PATTERN_B_VARIANT[7][7] = 5

PATTERN_C = [
    [0, 0, 0, 0, 0, 0, 0, 0],
    [0, 30, 30, 30, 30, 30, 30, 0],
    [0, 30, 255, 255, 255, 255, 30, 0],
    [0, 30, 255, 0, 0, 255, 30, 0],
    [0, 30, 255, 0, 0, 255, 30, 0],
    [0, 30, 255, 255, 255, 255, 30, 0],
    [0, 30, 30, 30, 30, 30, 30, 0],
    [0, 0, 0, 0, 0, 0, 0, 0],
]


def main():
    r = Runner()
    tmp = tempfile.mkdtemp(prefix="test_image_features_")
    try:
        r.section("环境")
        print("Pillow: %s" % (getattr(Image, "__version__", None) if Image else "missing"))

        # 写出 8x8 图案及微变体
        pa = os.path.join(tmp, "pattern_a.png")
        pa2 = os.path.join(tmp, "pattern_a_variant.png")
        pb = os.path.join(tmp, "pattern_b.png")
        pb2 = os.path.join(tmp, "pattern_b_variant.png")
        pc = os.path.join(tmp, "pattern_c.png")
        write_png_gray(pa, PATTERN_A)
        write_png_gray(pa2, PATTERN_A_VARIANT)
        write_png_gray(pb, PATTERN_B)
        write_png_gray(pb2, PATTERN_B_VARIANT)
        write_png_gray(pc, PATTERN_C)

        r.section("dHash / aHash / hamming")
        ha = imf.dhash_file(pa)
        ha2 = imf.dhash_file(pa2)
        hb = imf.dhash_file(pb)
        hb2 = imf.dhash_file(pb2)
        hc = imf.dhash_file(pc)
        print("dhash A=%s A2=%s B=%s B2=%s C=%s" % (ha, ha2, hb, hb2, hc))
        r.check("dhash_file 返回 16 位小写十六进制",
                all(isinstance(h, str) and len(h) == 16 and all(c in "0123456789abcdef" for c in h)
                    for h in (ha, ha2, hb, hb2, hc)))
        r.check("同图 dHash hamming=0", imf.hamming(ha, imf.dhash_file(pa)) == 0, (ha, imf.dhash_file(pa)))
        da = imf.hamming(ha, ha2)
        db = imf.hamming(hb, hb2)
        r.check("微变图 A->A2 dHash hamming <= 8", da <= 8, "hamming=%d (%s vs %s)" % (da, ha, ha2))
        r.check("微变图 B->B2 dHash hamming <= 8", db <= 8, "hamming=%d (%s vs %s)" % (db, hb, hb2))
        diff_ab = imf.hamming(ha, hb)
        diff_ac = imf.hamming(ha, hc)
        diff_bc = imf.hamming(hb, hc)
        r.check("不同图案 dHash hamming > 8（A/B, A/C, B/C）",
                diff_ab > 8 and diff_ac > 8 and diff_bc > 8,
                "A/B=%d A/C=%d B/C=%d" % (diff_ab, diff_ac, diff_bc))
        r.check("微变图与不同图案仍远离阈值（A2/B > 8）", imf.hamming(ha2, hb) > 8, imf.hamming(ha2, hb))
        aa = imf.ahash_file(pa)
        aa2 = imf.ahash_file(pa2)
        ab = imf.ahash_file(pb)
        print("ahash A=%s A2=%s B=%s" % (aa, aa2, ab))
        r.check("ahash_file 返回 16 位十六进制且同图一致",
                all(isinstance(h, str) and len(h) == 16 for h in (aa, aa2, ab))
                and imf.hamming(aa, imf.ahash_file(pa)) == 0)
        r.check("aHash 微变 <= 8 且与不同图 B 可区分",
                imf.hamming(aa, aa2) <= 8 and imf.hamming(aa, ab) > 8,
                "A/A2=%d A/B=%d" % (imf.hamming(aa, aa2), imf.hamming(aa, ab)))
        r.check("hamming 基础边界：0、64、单 bit",
                imf.hamming("0000000000000000", "0000000000000000") == 0
                and imf.hamming("0000000000000000", "ffffffffffffffff") == 64
                and imf.hamming("0000000000000000", "0000000000000001") == 1)
        bad_h = 0
        for a, b in [("xyz", "0" * 16), ("0" * 15, "0" * 16), ("g" * 16, "0" * 16)]:
            try:
                imf.hamming(a, b)
            except ValueError:
                bad_h += 1
        r.check("hamming 非法输入抛出 ValueError", bad_h == 3, bad_h)

        r.section("find_near_duplicates 分组")
        paths = [pa, pb, pa2, pb2, pc]
        clusters = imf.find_near_duplicates(paths, threshold=8)
        r.check("find_near_duplicates 返回正确相似簇 [[A,A2],[B,B2]]",
                clusters == [[pa, pa2], [pb, pb2]], clusters)
        r.check("find_near_duplicates 高阈值也会把全部并入一簇（真实两两距离）",
                len(imf.find_near_duplicates(paths, threshold=64)) == 1
                and set(imf.find_near_duplicates(paths, threshold=64)[0]) == set(paths))
        expected_t0 = []
        if da == 0:
            expected_t0.append([pa, pa2])
        if db == 0:
            expected_t0.append([pb, pb2])
        r.check("find_near_duplicates 阈值 0：仅哈希完全相同的微变体归组（A/A2=%d B/B2=%d）" % (da, db),
                imf.find_near_duplicates(paths, threshold=0) == expected_t0,
                {"da": da, "db": db, "expected": expected_t0, "clusters": imf.find_near_duplicates(paths, threshold=0)})
        try:
            imf.find_near_duplicates(paths, threshold=65)
            thr_err = ""
        except ValueError as e:
            thr_err = str(e)
        r.check("threshold 越界抛出 ValueError", bool(thr_err), thr_err)

        r.section("PNG 纯标准库反滤波 / 多色彩类型")
        # 4x5 灰度图，逐行循环使用 5 种滤波
        gw, gh = 12, 9
        gray_rows = []
        for y in range(gh):
            gray_rows.append(bytes(((x * 37 + y * 51) % 256) for x in range(gw)))
        filt_ok = True
        filt_detail = {}
        for cyc_name, cyc in [("all0", (0,)), ("cycle", (0, 1, 2, 3, 4)),
                              ("sub", (1,)), ("up", (2,)), ("avg", (3,)), ("paeth", (4,))]:
            p = os.path.join(tmp, "filters_%s.png" % cyc_name)
            with open(p, "wb") as f:
                f.write(encode_png(gw, gh, gray_rows, color_type=0, filter_cycle=cyc))
            try:
                w, h, g = imf.decode_gray_pure(p)
                exp = b"".join(gray_rows)
                if (w, h, g) != (gw, gh, exp):
                    filt_ok = False
                    filt_detail[cyc_name] = "mismatch"
            except Exception as e:
                filt_ok = False
                filt_detail[cyc_name] = "exc:" + str(e)
        r.check("PNG 反滤波 0..4（None/Sub/Up/Average/Paeth）逐字节正确", filt_ok, filt_detail)

        # RGB / RGBA / GA PNG
        rgb_rows = []
        rgba_rows = []
        ga_rows = []
        exp_rgb_gray = bytearray()
        exp_ga_gray = bytearray()
        for y in range(4):
            rr = bytearray()
            ra = bytearray()
            ga = bytearray()
            for x in range(5):
                rv, gv, bv = (x * 50) % 256, (y * 60) % 256, (x * y * 20) % 256
                rr.extend((rv, gv, bv))
                ra.extend((rv, gv, bv, 255 - x))
                av = (x * 40 + y * 30) % 256
                ga.extend((av, 200))
                exp_rgb_gray.append(luma(rv, gv, bv))
                exp_ga_gray.append(av)
            rgb_rows.append(bytes(rr))
            rgba_rows.append(bytes(ra))
            ga_rows.append(bytes(ga))
        rgb_png = os.path.join(tmp, "rgb.png")
        rgba_png = os.path.join(tmp, "rgba.png")
        ga_png = os.path.join(tmp, "ga.png")
        with open(rgb_png, "wb") as f:
            f.write(encode_png(5, 4, rgb_rows, color_type=2, filter_cycle=(0, 1, 4, 2)))
        with open(rgba_png, "wb") as f:
            f.write(encode_png(5, 4, rgba_rows, color_type=6, filter_cycle=(1, 3, 4, 0)))
        with open(ga_png, "wb") as f:
            f.write(encode_png(5, 4, ga_rows, color_type=4, filter_cycle=(3, 4)))
        w1, h1, g1 = imf.decode_gray_pure(rgb_png)
        w2, h2, g2 = imf.decode_gray_pure(rgba_png)
        w3, h3, g3 = imf.decode_gray_pure(ga_png)
        r.check("PNG RGB/RGBA 转灰度正确", (w1, h1, g1) == (5, 4, bytes(exp_rgb_gray))
                and (w2, h2, g2) == (5, 4, bytes(exp_rgb_gray)), (g1.hex(), g2.hex(), bytes(exp_rgb_gray).hex()))
        r.check("PNG 灰度+Alpha 取灰度通道正确", (w3, h3, g3) == (5, 4, bytes(exp_ga_gray)), g3.hex())

        # 不支持的 PNG 明确报错
        bad_pngs = {
            "interlaced": encode_png(2, 2, [b"\x00\x01", b"\x02\x03"], color_type=0, interlace=1),
            "bit16": encode_png(2, 2, [b"\x00\x01\x02\x03"], color_type=0, bit_depth=16),
            "truncated": b"\x89PNG\r\n\x1a\n" + b"\x00" * 10,
        }
        # 调色板 PNG（color_type=3）手工构造
        pal_ihdr = struct.pack(">IIBBBBB", 2, 2, 8, 3, 0, 0, 0)
        pal_raw = b"\x00\x00\x01\x00\x01\x00"
        pal_plte = bytes([0, 0, 0, 255, 255, 255])
        bad_pngs["palette"] = (b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", pal_ihdr)
                               + _png_chunk(b"PLTE", pal_plte)
                               + _png_chunk(b"IDAT", zlib.compress(pal_raw)) + _png_chunk(b"IEND", b""))
        unsupported_errors = []
        for name, data in bad_pngs.items():
            p = os.path.join(tmp, "bad_%s.png" % name)
            with open(p, "wb") as f:
                f.write(data)
            try:
                imf.decode_gray_pure(p)
                unsupported_errors.append(name + ":no-error")
            except imf.ImageDecodeError as e:
                unsupported_errors.append(name + ":" + str(e))
        r.check("隔行/16-bit/调色板/截断 PNG 纯解码抛出明确 ImageDecodeError",
                all("no-error" not in x and ("不支持" in x or "缺少" in x or "越界" in x or "截断" in x or "调色板" in x or "位深" in x or "IHDR" in x)
                    for x in unsupported_errors), unsupported_errors)

        r.section("BMP / PGM / PPM 纯标准库解码与哈希一致性")
        # 用 PATTERN_A 构造 RGB（黑/白 -> RGB 相同），PNG/PGM/BMP 应得到同一 dHash
        rgb_rows = []
        for row in PATTERN_A:
            rr = bytearray()
            for v in row:
                rr.extend((v, v, v))
            rgb_rows.append(bytes(rr))
        bmp_p = os.path.join(tmp, "pattern_a.bmp")
        write_bmp24(bmp_p, rgb_rows)
        wb_, hb_, gb_ = imf.decode_gray_pure(bmp_p)
        exp_a = bytes(v for row in PATTERN_A for v in row)
        r.check("BMP 24-bit 纯解码逐像素正确", (wb_, hb_, gb_) == (8, 8, exp_a), (wb_, hb_, gb_.hex()[:40]))
        r.check("BMP 与 PNG 同图 dHash 完全一致", imf.dhash_file(bmp_p) == ha, (imf.dhash_file(bmp_p), ha))

        pgm5 = os.path.join(tmp, "pattern_a.pgm")
        pgm2 = os.path.join(tmp, "pattern_a_p2.pgm")
        write_pgm_p5(pgm5, PATTERN_A)
        write_pgm_p2(pgm2, PATTERN_A)
        r.check("PGM P5 纯解码正确且 dHash 与 PNG 一致",
                imf.decode_gray_pure(pgm5) == (8, 8, exp_a) and imf.dhash_file(pgm5) == ha)
        r.check("PGM P2（ASCII/注释）纯解码正确且 dHash 与 PNG 一致",
                imf.decode_gray_pure(pgm2) == (8, 8, exp_a) and imf.dhash_file(pgm2) == ha)
        # PGM maxval=15 缩放
        pgm15 = os.path.join(tmp, "scaled15.pgm")
        with open(pgm15, "wb") as f:
            f.write(b"P5\n2 1\n15\n" + bytes([0, 15]))
        r.check("PGM maxval=15 按比例缩放到 0/255",
                imf.decode_gray_pure(pgm15) == (2, 1, bytes([0, 255])), imf.decode_gray_pure(pgm15))
        # PPM P6/P3 from PATTERN_A RGB; expected same gray bytes
        ppm6 = os.path.join(tmp, "pattern_a.ppm")
        ppm3 = os.path.join(tmp, "pattern_a_p3.ppm")
        write_ppm_p6(ppm6, rgb_rows)
        write_ppm_p3(ppm3, rgb_rows)
        r.check("PPM P6/P3 纯解码灰度与 PNG 一致且 dHash 相同",
                imf.decode_gray_pure(ppm6) == (8, 8, exp_a) and imf.decode_gray_pure(ppm3) == (8, 8, exp_a)
                and imf.dhash_file(ppm6) == ha and imf.dhash_file(ppm3) == ha)

        r.section("JPEG / Pillow 可选依赖与错误处理")
        if Image is not None:
            jpg_p = os.path.join(tmp, "pattern_a.jpg")
            # 用 Pillow 把 PATTERN_A（8x8 灰度）真实编码为 JPEG（最近邻放大到 64x64）
            base_img = Image.frombytes("L", (8, 8), exp_a)
            big = base_img.resize((64, 64), Image.Resampling.NEAREST)
            big.save(jpg_p, "JPEG", quality=95)
            h_jpg = imf.dhash_file(jpg_p)
            wj, hj, gj = imf.load_gray(jpg_p)
            r.check("Pillow 已安装：JPEG 自动经 Pillow 解码并生成 16 位 dHash",
                    (wj, hj) == (64, 64) and len(h_jpg) == 16, (wj, hj, h_jpg))
            r.check("JPEG（NEAREST 放大同图）dHash 与 PNG 原图距离 <= 8",
                    imf.hamming(h_jpg, ha) <= 8, "jpg=%s png=%s dist=%d" % (h_jpg, ha, imf.hamming(h_jpg, ha)))
            try:
                imf.decode_gray_pure(jpg_p)
                pure_jpg_err = ""
            except imf.ImageDecodeError as e:
                pure_jpg_err = str(e)
            r.check("JPEG 纯标准库解码路径明确报错（需 Pillow）",
                    "Pillow" in pure_jpg_err and "纯标准库" in pure_jpg_err, pure_jpg_err)
        else:
            fake_jpg = os.path.join(tmp, "fake.jpg")
            with open(fake_jpg, "wb") as f:
                f.write(b"\xff\xd8\xff\xe0" + b"\x00" * 30 + b"\xff\xd9")
            try:
                imf.dhash_file(fake_jpg)
                jpg_err = ""
            except imf.ImageDecodeError as e:
                jpg_err = str(e)
            r.check("Pillow 未安装：JPEG 抛出明确 ImageDecodeError（提示安装 Pillow）",
                    "Pillow" in jpg_err, jpg_err)
            try:
                imf.decode_gray_pure(fake_jpg)
                pure_jpg_err = ""
            except imf.ImageDecodeError as e:
                pure_jpg_err = str(e)
            r.check("JPEG 纯标准库解码路径明确报错（不支持 JPEG）",
                    "纯标准库" in pure_jpg_err and "JPEG" in pure_jpg_err, pure_jpg_err)
        # 不存在文件/损坏文件错误
        err_count = 0
        for pth in [os.path.join(tmp, "missing.png")]:
            try:
                imf.dhash_file(pth)
            except imf.ImageDecodeError as e:
                if "读取文件失败" in str(e):
                    err_count += 1
        with open(os.path.join(tmp, "corrupt.png"), "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\nnot-a-png")
        try:
            imf.dhash_file(os.path.join(tmp, "corrupt.png"))
        except imf.ImageDecodeError as e:
            if "PNG" in str(e):
                err_count += 1
        r.check("不存在/损坏图像抛出明确 ImageDecodeError", err_count == 2, err_count)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return r.finish()


if __name__ == "__main__":
    sys.exit(main())
