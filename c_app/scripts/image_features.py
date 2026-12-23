#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""image_features.py - 图像感知哈希与近重复聚类（纯标准库为主，Pillow 可选）

纯标准库解码（不依赖 Pillow）：
  * PNG：8-bit 灰度/灰度+Alpha/RGB/RGBA，非隔行；zlib 解 IDAT + 完整反滤波
    (None/Sub/Up/Average/Paeth)。调色板、16-bit、隔行 PNG 会明确报错；
    若本机装有 Pillow，load_gray 会自动回退 Pillow 解码。
  * BMP：未压缩 BI_RGB，24/32-bit（以及 8-bit 调色板），支持自底向上/自顶向下。
  * PNM：PGM/PPM（P2/P3 文本、P5/P6 二进制），即兼容已有 PGM 文件。
  * JPEG 及其他 Pillow 支持的格式：仅在 Pillow 已安装时自动使用 Pillow；
    未安装时抛出明确 ImageDecodeError，不会伪造结果。

哈希算法：
  * dHash（64-bit）：缩放到 9x8 灰度，逐行比较相邻像素 右>左 记为 1，返回 16 位十六进制。
  * aHash（64-bit）：缩放到 8x8 灰度，像素 > 平均值 记为 1，返回 16 位十六进制。

公开 API:
    dhash_file(path) -> str          # 16 hex
    ahash_file(path) -> str          # 16 hex
    hamming(hexA, hexB) -> int       # 0..64
    find_near_duplicates(paths, threshold=8) -> list[list[str]]
    decode_gray_pure(path) -> (width, height, gray_bytes)  # 仅纯标准库解码（测试/诊断用）
    load_gray(path) -> (width, height, gray_bytes)         # 自动纯解码 / Pillow 回退
"""
import math
import os
import struct
import zlib

__all__ = [
    "ImageDecodeError", "dhash_file", "ahash_file", "hamming",
    "find_near_duplicates", "decode_gray_pure", "load_gray",
    "decode_png", "decode_bmp", "decode_pnm",
]


class ImageDecodeError(ValueError):
    """图像无法解码（格式不支持、文件损坏、缺少可选依赖等）。"""
    pass


# ---------------------------------------------------------------------------
# 灰度工具
# ---------------------------------------------------------------------------

def _rgb_to_gray(r, g, b):
    # ITU-R BT.601 亮度近似（整数运算避免浮点差异）
    return (299 * r + 587 * g + 114 * b + 500) // 1000


def _rows_to_gray(rows, width, channels, kind):
    """rows: list[bytearray] 每行 width*channels；kind: 'gray'/'ga'/'rgb'/'rgba'。"""
    out = bytearray()
    if kind == "gray":
        for row in rows:
            out.extend(row[:width])
    elif kind == "ga":
        for row in rows:
            out.extend(row[0:width * 2:2])
    elif kind == "rgb":
        for row in rows:
            for x in range(width):
                i = x * 3
                out.append(_rgb_to_gray(row[i], row[i + 1], row[i + 2]))
    elif kind == "rgba":
        for row in rows:
            for x in range(width):
                i = x * 4
                out.append(_rgb_to_gray(row[i], row[i + 1], row[i + 2]))
    else:
        raise ImageDecodeError("内部错误：未知灰度类型 %r" % (kind,))
    return bytes(out)


# ---------------------------------------------------------------------------
# PNG 纯标准库解码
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


def decode_png(data):
    """解码 8-bit 非隔行 PNG（灰度/GA/RGB/RGBA），返回 (w, h, gray_bytes)。"""
    if not isinstance(data, (bytes, bytearray)):
        raise ImageDecodeError("PNG 输入必须为 bytes")
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ImageDecodeError("不是有效的 PNG 文件（签名错误）")
    pos = 8
    n = len(data)
    width = height = bit_depth = color_type = None
    interlace = None
    idat = bytearray()
    seen_ihdr = False
    while pos + 8 <= n:
        length, ctype = struct.unpack(">I4s", data[pos:pos + 8])
        pos += 8
        if pos + length + 4 > n:
            raise ImageDecodeError("PNG 块 %r 数据越界或文件截断" % (ctype,))
        chunk = data[pos:pos + length]
        pos += length + 4  # 跳过 CRC（解析长度/解压仍会校验 zlib 完整性）
        if ctype == b"IHDR":
            if length != 13:
                raise ImageDecodeError("PNG IHDR 长度异常")
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", chunk)
            seen_ihdr = True
            if width <= 0 or height <= 0:
                raise ImageDecodeError("PNG 宽高非法：%dx%d" % (width, height))
            if width * height > 100_000_000:
                raise ImageDecodeError("PNG 像素过多（%dx%d），拒绝解码" % (width, height))
            if comp != 0 or filt != 0:
                raise ImageDecodeError("PNG 压缩/滤波方法不支持")
            if interlace != 0:
                raise ImageDecodeError("PNG 为隔行（Adam7），纯标准库解码不支持，请安装 Pillow")
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    if not seen_ihdr:
        raise ImageDecodeError("PNG 缺少 IHDR")
    if not idat:
        raise ImageDecodeError("PNG 缺少 IDAT 数据")
    if bit_depth != 8:
        raise ImageDecodeError("PNG 位深 %r 不支持（纯标准库仅支持 8-bit；可安装 Pillow）" % (bit_depth,))
    kind_map = {0: ("gray", 1), 2: ("rgb", 3), 4: ("ga", 2), 6: ("rgba", 4)}
    if color_type not in kind_map:
        if color_type == 3:
            raise ImageDecodeError("PNG 为调色板类型（color_type=3），纯标准库解码不支持，请安装 Pillow")
        raise ImageDecodeError("PNG color_type=%r 不支持" % (color_type,))
    kind, channels = kind_map[color_type]
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error as e:
        raise ImageDecodeError("PNG IDAT zlib 解压失败：%s" % e)
    row_bytes = width * channels
    expected = height * (1 + row_bytes)
    if len(raw) != expected:
        raise ImageDecodeError("PNG 解压后长度异常：%d != %d" % (len(raw), expected))
    bpp = channels
    rows = []
    prev = bytearray(row_bytes)
    off = 0
    for y in range(height):
        ftype = raw[off]
        off += 1
        cur = bytearray(raw[off:off + row_bytes])
        off += row_bytes
        if ftype == 0:
            pass
        elif ftype == 1:  # Sub
            for i in range(bpp, row_bytes):
                cur[i] = (cur[i] + cur[i - bpp]) & 0xFF
        elif ftype == 2:  # Up
            for i in range(row_bytes):
                cur[i] = (cur[i] + prev[i]) & 0xFF
        elif ftype == 3:  # Average
            for i in range(row_bytes):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                cur[i] = (cur[i] + ((a + b) >> 1)) & 0xFF
        elif ftype == 4:  # Paeth
            for i in range(row_bytes):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                cur[i] = (cur[i] + _paeth(a, b, c)) & 0xFF
        else:
            raise ImageDecodeError("PNG 行滤波类型 %d 非法" % ftype)
        rows.append(cur)
        prev = cur
    gray = _rows_to_gray(rows, width, channels, kind)
    return width, height, gray


# ---------------------------------------------------------------------------
# BMP 纯标准库解码
# ---------------------------------------------------------------------------

def decode_bmp(data):
    """解码未压缩 BI_RGB BMP（24/32-bit 及 8-bit 调色板），返回 (w, h, gray_bytes)。"""
    if not isinstance(data, (bytes, bytearray)) or len(data) < 54:
        raise ImageDecodeError("BMP 文件过短或不是 bytes")
    if not data.startswith(b"BM"):
        raise ImageDecodeError("不是有效的 BMP 文件（签名错误）")
    pixel_offset = struct.unpack_from("<I", data, 10)[0]
    header_size = struct.unpack_from("<I", data, 14)[0]
    if header_size < 40 or 14 + header_size > len(data):
        raise ImageDecodeError("BMP 头类型/长度不支持（header_size=%d）" % header_size)
    width, height_signed = struct.unpack_from("<ii", data, 18)
    planes, bpp, compression = struct.unpack_from("<HHI", data, 26)
    if width <= 0 or height_signed == 0:
        raise ImageDecodeError("BMP 宽高非法：%dx%d" % (width, height_signed))
    if planes != 1:
        raise ImageDecodeError("BMP planes != 1")
    if compression != 0:
        raise ImageDecodeError("BMP 压缩方式 %d 不支持（仅支持 BI_RGB）" % compression)
    if bpp not in (8, 24, 32):
        raise ImageDecodeError("BMP 位深 %d 不支持（纯标准库支持 8/24/32-bit）" % bpp)
    if width * abs(height_signed) > 100_000_000:
        raise ImageDecodeError("BMP 像素过多，拒绝解码")
    height = abs(height_signed)
    top_down = height_signed < 0
    stride = ((width * bpp + 31) // 32) * 4
    if pixel_offset + stride * height > len(data):
        raise ImageDecodeError("BMP 像素数据截断")
    palette = None
    if bpp == 8:
        colors_used = struct.unpack_from("<I", data, 46)[0]
        if colors_used == 0:
            colors_used = 256
        colors_used = min(colors_used, 256)
        pal_off = 14 + header_size
        if pal_off + colors_used * 4 > len(data):
            raise ImageDecodeError("BMP 调色板截断")
        palette = []
        for i in range(colors_used):
            b, g, r, _ = data[pal_off + i * 4:pal_off + i * 4 + 4]
            palette.append(_rgb_to_gray(r, g, b))
    gray = bytearray(width * height)
    for y in range(height):
        src_row = y if top_down else (height - 1 - y)
        base = pixel_offset + src_row * stride
        out_base = y * width
        if bpp == 24:
            for x in range(width):
                i = base + x * 3
                b, g, r = data[i], data[i + 1], data[i + 2]
                gray[out_base + x] = _rgb_to_gray(r, g, b)
        elif bpp == 32:
            for x in range(width):
                i = base + x * 4
                b, g, r = data[i], data[i + 1], data[i + 2]
                gray[out_base + x] = _rgb_to_gray(r, g, b)
        else:  # 8-bit 调色板
            for x in range(width):
                idx = data[base + x]
                if idx >= len(palette):
                    raise ImageDecodeError("BMP 调色板索引越界")
                gray[out_base + x] = palette[idx]
    return width, height, bytes(gray)


# ---------------------------------------------------------------------------
# PNM (PGM/PPM) 纯标准库解码
# ---------------------------------------------------------------------------

_WS = b" \t\r\n\v\f"


def _pnm_next_token(data, pos):
    n = len(data)
    while pos < n:
        c = data[pos]
        if c in _WS:
            pos += 1
        elif c == 0x23:  # '#'
            while pos < n and data[pos] not in (10, 13):
                pos += 1
        else:
            break
    if pos >= n:
        raise ImageDecodeError("PNM 头意外结束")
    start = pos
    while pos < n and data[pos] not in _WS and data[pos] != 0x23:
        pos += 1
    return data[start:pos], pos


def decode_pnm(data):
    """解码 PGM/PPM（P2/P3 文本、P5/P6 二进制，maxval 1..255），返回 (w, h, gray_bytes)。"""
    if not isinstance(data, (bytes, bytearray)):
        raise ImageDecodeError("PNM 输入必须为 bytes")
    pos = 0
    magic, pos = _pnm_next_token(data, pos)
    if magic not in (b"P2", b"P3", b"P5", b"P6"):
        raise ImageDecodeError("不支持的 PNM 魔数：%r（支持 P2/P3/P5/P6）" % (magic,))
    w_tok, pos = _pnm_next_token(data, pos)
    h_tok, pos = _pnm_next_token(data, pos)
    m_tok, pos = _pnm_next_token(data, pos)
    try:
        width = int(w_tok)
        height = int(h_tok)
        maxval = int(m_tok)
    except ValueError:
        raise ImageDecodeError("PNM 头部数值非法")
    if width <= 0 or height <= 0 or width * height > 100_000_000:
        raise ImageDecodeError("PNM 宽高非法：%dx%d" % (width, height))
    if not (1 <= maxval <= 255):
        raise ImageDecodeError("PNM maxval=%d 不支持（仅支持 1..255）" % maxval)
    channels = 1 if magic in (b"P2", b"P5") else 3
    total = width * height * channels

    def scale(v):
        if v < 0 or v > maxval:
            raise ImageDecodeError("PNM 样本值 %d 超出 maxval=%d" % (v, maxval))
        if maxval == 255:
            return v
        if maxval == 1:
            return 255 if v else 0
        return (v * 255 + maxval // 2) // maxval

    if magic in (b"P2", b"P3"):
        vals = []
        while len(vals) < total:
            tok, pos = _pnm_next_token(data, pos)
            try:
                vals.append(scale(int(tok)))
            except ImageDecodeError:
                raise
            except ValueError:
                raise ImageDecodeError("PNM 文本样本非法：%r" % (tok,))
        if channels == 1:
            return width, height, bytes(vals)
        gray = bytearray()
        for i in range(0, total, 3):
            gray.append(_rgb_to_gray(vals[i], vals[i + 1], vals[i + 2]))
        return width, height, bytes(gray)

    # 二进制 P5/P6：maxval 后必须恰好一个空白分隔符
    if pos >= len(data) or data[pos] not in _WS:
        raise ImageDecodeError("PNM 二进制头缺少空白分隔符")
    if data[pos] == 13 and pos + 1 < len(data) and data[pos + 1] == 10:
        pos += 2
    else:
        pos += 1
    if maxval > 255:
        raise ImageDecodeError("PNM 16-bit 样本不支持")
    if pos + total > len(data):
        raise ImageDecodeError("PNM 二进制像素数据截断")
    raw = data[pos:pos + total]
    if maxval != 255:
        raw = bytes(scale(b) for b in raw)
    if channels == 1:
        return width, height, bytes(raw)
    gray = bytearray(width * height)
    for p in range(width * height):
        i = p * 3
        gray[p] = _rgb_to_gray(raw[i], raw[i + 1], raw[i + 2])
    return width, height, bytes(gray)


# ---------------------------------------------------------------------------
# 统一加载
# ---------------------------------------------------------------------------

def _pillow_available():
    try:
        import PIL.Image  # noqa: F401
        return True
    except Exception:
        return False


def _sniff_bytes(data):
    if data.startswith(b"\x89PNG\r\n\x1a\n"):
        return "png"
    if data.startswith(b"BM"):
        return "bmp"
    if len(data) >= 2 and data[:2] in (b"P2", b"P3", b"P5", b"P6"):
        return "pnm"
    if data.startswith(b"\xff\xd8\xff"):
        return "jpeg"
    if data.startswith(b"GIF8"):
        return "gif"
    return None


def decode_gray_pure(path):
    """仅使用纯标准库解码 PNG/BMP/PNM（PGM/PPM），失败抛 ImageDecodeError。"""
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError as e:
        raise ImageDecodeError("读取文件失败：%s" % e)
    kind = _sniff_bytes(data)
    try:
        if kind == "png":
            return decode_png(data)
        if kind == "bmp":
            return decode_bmp(data)
        if kind == "pnm":
            return decode_pnm(data)
    except ImageDecodeError:
        raise
    except Exception as e:
        raise ImageDecodeError("纯标准库解码异常：%s" % e)
    ext = os.path.splitext(path)[1].lower()
    if kind in ("jpeg", "gif"):
        raise ImageDecodeError("纯标准库不支持 %s 解码（%s）；请安装 Pillow" % (kind.upper(), ext or "无扩展名"))
    raise ImageDecodeError("无法识别的图像格式（%s）；纯标准库仅支持 PNG/BMP/PPM/PGM" % (ext or "未知扩展名"))


def _decode_gray_pillow(path):
    try:
        from PIL import Image
    except Exception as e:
        raise ImageDecodeError("未安装 Pillow，无法解码该图像格式：%s" % e)
    try:
        with Image.open(path) as im:
            im.load()
            g = im.convert("L")
            w, h = g.size
            return w, h, g.tobytes()
    except Exception as e:
        raise ImageDecodeError("Pillow 解码失败：%s" % e)


def load_gray(path):
    """自动加载任意受支持图像为 8-bit 灰度 bytes。

    PNG/BMP/PNM 优先纯标准库；纯解码不支持的变体或 JPEG/其他格式自动使用 Pillow；
    Pillow 不可用或都失败时抛出带明确原因的 ImageDecodeError。
    """
    try:
        with open(path, "rb") as f:
            head = f.read(16)
    except OSError as e:
        raise ImageDecodeError("读取文件失败：%s" % e)
    kind = _sniff_bytes(head)
    pure_first = kind in ("png", "bmp", "pnm")
    pure_err = None
    if pure_first and os.environ.get("IMAGE_FEATURES_PURE_ONLY") not in ("1", "true", "TRUE"):
        try:
            return decode_gray_pure(path)
        except ImageDecodeError as e:
            pure_err = e
    if _pillow_available() and os.environ.get("IMAGE_FEATURES_PURE_ONLY") not in ("1", "true", "TRUE"):
        try:
            return _decode_gray_pillow(path)
        except ImageDecodeError as pe:
            if pure_err is not None:
                raise ImageDecodeError("%s；Pillow 回退也失败：%s" % (pure_err, pe))
            raise
    if pure_err is not None:
        raise pure_err
    # 没有任何可用解码器
    ext = os.path.splitext(path)[1].lower() or "未知"
    raise ImageDecodeError(
        "无法解码 %s：纯标准库仅支持 PNG/BMP/PNM（PGM/PPM），且本机未安装 Pillow（无法解码 JPEG/其他格式）" % ext)


# ---------------------------------------------------------------------------
# 缩放 / 哈希
# ---------------------------------------------------------------------------

def _resize_gray(width, height, gray, tw, th):
    """双线性重采样到 tw x th，返回浮点亮度列表（行优先）。"""
    if width <= 0 or height <= 0:
        raise ImageDecodeError("图像尺寸非法")
    if width == tw and height == th:
        return [float(v) for v in gray]
    out = [0.0] * (tw * th)
    # 预计算 x 方向索引/权重
    x_info = []
    for tx in range(tw):
        sx = (tx + 0.5) * width / tw - 0.5
        if sx < 0:
            sx = 0.0
        if sx > width - 1:
            sx = float(width - 1)
        x0 = int(math.floor(sx))
        fx = sx - x0
        x1 = x0 + 1 if x0 + 1 < width else x0
        x_info.append((x0, x1, fx))
    for ty in range(th):
        sy = (ty + 0.5) * height / th - 0.5
        if sy < 0:
            sy = 0.0
        if sy > height - 1:
            sy = float(height - 1)
        y0 = int(math.floor(sy))
        fy = sy - y0
        y1 = y0 + 1 if y0 + 1 < height else y0
        row0 = y0 * width
        row1 = y1 * width
        base = ty * tw
        for tx, (x0, x1, fx) in enumerate(x_info):
            p00 = gray[row0 + x0]
            p01 = gray[row0 + x1]
            p10 = gray[row1 + x0]
            p11 = gray[row1 + x1]
            top = p00 * (1.0 - fx) + p01 * fx
            bot = p10 * (1.0 - fx) + p11 * fx
            out[base + tx] = top * (1.0 - fy) + bot * fy
    return out


def _dhash_gray(width, height, gray):
    vals = _resize_gray(width, height, gray, 9, 8)
    bits = 0
    for r in range(8):
        base = r * 9
        for c in range(8):
            bits = (bits << 1) | (1 if vals[base + c + 1] > vals[base + c] else 0)
    return bits


def _ahash_gray(width, height, gray):
    vals = _resize_gray(width, height, gray, 8, 8)
    mean = sum(vals) / 64.0
    bits = 0
    for v in vals:
        bits = (bits << 1) | (1 if v > mean else 0)
    return bits


def dhash_file(path):
    """返回 64-bit dHash 的 16 位小写十六进制字符串。"""
    w, h, gray = load_gray(path)
    return "%016x" % _dhash_gray(w, h, gray)


def ahash_file(path):
    """返回 64-bit aHash 的 16 位小写十六进制字符串。"""
    w, h, gray = load_gray(path)
    return "%016x" % _ahash_gray(w, h, gray)


def hamming(hex_a, hex_b):
    """两个 16 位十六进制 64-bit 哈希的汉明距离（0..64）。"""
    if not isinstance(hex_a, str) or not isinstance(hex_b, str):
        raise ValueError("hamming 需要 16 位十六进制字符串")
    if len(hex_a) != 16 or len(hex_b) != 16:
        raise ValueError("哈希长度必须为 16 位十六进制")
    try:
        a = int(hex_a, 16)
        b = int(hex_b, 16)
    except ValueError:
        raise ValueError("哈希包含非十六进制字符")
    return bin(a ^ b).count("1")


def find_near_duplicates(paths, threshold=8):
    """基于 dHash 两两汉明距离的相似簇（并查集传递闭包）。

    Args:
        paths: 图像路径序列。
        threshold: 视为近重复的最大汉明距离（0..64，默认 8）。
    Returns:
        list[list[str]]：仅包含成员数 >=2 的相似簇；簇内保持输入顺序，
        簇按首个成员在输入中的位置排序。解码失败会抛出 ImageDecodeError。
    """
    if not isinstance(threshold, int) or not (0 <= threshold <= 64):
        raise ValueError("threshold 必须为 0..64 的整数")
    paths = list(paths)
    n = len(paths)
    hashes = [dhash_file(p) for p in paths]
    parent = list(range(n))

    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def union(a, b):
        ra, rb = find(a), find(b)
        if ra != rb:
            if ra < rb:
                parent[rb] = ra
            else:
                parent[ra] = rb

    for i in range(n):
        hi = hashes[i]
        for j in range(i + 1, n):
            if hamming(hi, hashes[j]) <= threshold:
                union(i, j)
    groups = {}
    for i in range(n):
        root = find(i)
        groups.setdefault(root, []).append((i, paths[i]))
    grouped = [g for g in groups.values() if len(g) >= 2]
    grouped.sort(key=lambda g: g[0][0])
    return [[p for _, p in g] for g in grouped]


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser(description="图像 dHash/aHash 与近重复检测（纯标准库为主）")
    ap.add_argument("paths", nargs="+", help="图像文件路径")
    ap.add_argument("--threshold", type=int, default=8)
    args = ap.parse_args()
    for p in args.paths:
        print("%s\tdhash=%s\tahash=%s" % (p, dhash_file(p), ahash_file(p)))
    print("clusters:", find_near_duplicates(args.paths, args.threshold))
