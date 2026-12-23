#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""qrcode_gen.py - 纯标准库 QR Code 编码器（版本 1-10，纠错级别 M，字节模式 UTF-8）

依据 ISO/IEC 18004 公开规范实现：
  * 字节模式（mode indicator 0100），UTF-8 编码
  * 版本 1-10（版本 10 的字节模式字符计数为 16 bit）
  * 纠错级别 M，Reed-Solomon GF(256)（本原多项式 0x11D），块拆分与交织
  * 8 种标准掩码 + 4 条罚分规则自动选最优；可强制指定 mask 做测试
  * 输出 PNG（纯 zlib + struct，带 4 模块静区）或 SVG
  * 版本 >= 7 写入 18-bit 版本信息；格式信息使用 BCH(15,5) + 0x5412 掩码

公开 API:
    make_qr_png(text, out_path, scale=8, border=4, version=None, mask=None) -> dict
    make_qr_svg(text, out_path, scale=8, border=4, version=None, mask=None) -> dict
    encode_qr(text, version=None, mask=None) -> dict
    render_png_bytes(matrix, scale=8, border=4) -> bytes
    render_svg(matrix, scale=8, border=4) -> str

说明：
  * 版本 1-10 / M 的字节模式最大容量为 213 字节（UTF-8 编码后），超限会抛出 ValueError。
  * 不依赖任何第三方库；真正的可扫描性由 test_qrcode.py 中 OpenCV 解码/独立编码器对照验证。
"""
import os
import struct
import zlib

__all__ = [
    "encode_qr", "make_qr_png", "make_qr_svg", "render_png_bytes", "render_svg",
    "format_bits", "version_bits", "reed_solomon_remainder", "rs_divisor",
    "data_codewords", "ALIGNMENT_POSITIONS", "EC_BLOCKS_M",
]

MAX_VERSION = 10
ECC_LEVEL_M_FORMAT_BITS = 0b00
EC_TOTAL_CODEWORDS = {1: 26, 2: 44, 3: 70, 4: 100, 5: 134,
                      6: 172, 7: 196, 8: 242, 9: 292, 10: 346}

# 版本 -> (每块 EC 码字数, group1 块数, group1 每块数据码字数, group2 块数, group2 每块数据码字数)
# 纠错级别 M（来自 ISO/IEC 18004 表 9）
EC_BLOCKS_M = {
    1: (10, 1, 16, 0, 0),
    2: (16, 1, 28, 0, 0),
    3: (26, 1, 44, 0, 0),
    4: (18, 2, 32, 0, 0),
    5: (24, 2, 43, 0, 0),
    6: (16, 4, 27, 0, 0),
    7: (18, 4, 31, 0, 0),
    8: (22, 2, 38, 2, 39),
    9: (22, 3, 36, 2, 37),
    10: (26, 4, 43, 1, 44),
}

# 对齐图案中心坐标（版本 1 无对齐图案）
ALIGNMENT_POSITIONS = {
    1: [],
    2: [6, 18],
    3: [6, 22],
    4: [6, 26],
    5: [6, 30],
    6: [6, 34],
    7: [6, 22, 38],
    8: [6, 24, 42],
    9: [6, 26, 46],
    10: [6, 28, 50],
}


class QRCodeError(ValueError):
    """QR 编码参数/容量错误。"""
    pass


def _gf_mul(x, y):
    """GF(256) 乘法，本原多项式 x^8 + x^4 + x^3 + x^2 + 1 (0x11D)。"""
    z = 0
    for i in range(7, -1, -1):
        z = (z << 1) ^ ((z >> 7) * 0x11D)
        z ^= ((y >> i) & 1) * x
    return z & 0xFF


def rs_divisor(degree):
    """Reed-Solomon 生成多项式除数（不含首项系数 1，长度=degree）。

    系数按最高次到常数项排列；生成多项式的根为 alpha^0 .. alpha^(degree-1)。
    """
    if degree <= 0:
        raise ValueError("degree must be positive")
    result = [0] * (degree - 1) + [1]
    root = 1
    for _ in range(degree):
        for j in range(degree):
            result[j] = _gf_mul(result[j], root)
            if j + 1 < degree:
                result[j] ^= result[j + 1]
        root = _gf_mul(root, 0x02)
    return result


def reed_solomon_remainder(data, degree):
    """返回 data 码字的 RS 纠错码字列表（长度=degree）。"""
    divisor = rs_divisor(degree)
    result = [0] * len(divisor)
    for b in data:
        if not (0 <= b <= 255):
            raise ValueError("data byte out of range: %r" % (b,))
        factor = b ^ result.pop(0)
        result.append(0)
        for i, coef in enumerate(divisor):
            result[i] ^= _gf_mul(coef, factor)
    return result


def format_bits(mask, ecc_format_bits=ECC_LEVEL_M_FORMAT_BITS):
    """15-bit 格式信息：BCH(15,5) 生成多项式 0x537，异或掩码 0x5412。"""
    if not (0 <= mask <= 7):
        raise ValueError("mask must be 0..7")
    data = ((ecc_format_bits & 0x3) << 3) | mask
    rem = data
    for _ in range(10):
        rem = (rem << 1) ^ ((rem >> 9) * 0x537)
    return ((data << 10) | rem) ^ 0x5412


def version_bits(version):
    """版本 >= 7 的 18-bit 版本信息：BCH(18,6) 生成多项式 0x1F25。"""
    if not (7 <= version <= 40):
        raise ValueError("version bits only exist for versions 7..40")
    rem = version
    for _ in range(12):
        rem = (rem << 1) ^ ((rem >> 11) * 0x1F25)
    return (version << 12) | rem


def _capacity_bytes(version):
    """版本 1-10 / M 字节模式最大 UTF-8 字节数。"""
    if version not in EC_BLOCKS_M:
        raise QRCodeError("仅支持版本 1-10（当前 %r）" % (version,))
    ec, b1, d1, b2, d2 = EC_BLOCKS_M[version]
    total_data = b1 * d1 + b2 * d2
    bits = total_data * 8 - 4 - (8 if version <= 9 else 16)
    return bits // 8


def _pick_version(nbytes):
    for v in range(1, MAX_VERSION + 1):
        if nbytes <= _capacity_bytes(v):
            return v
    raise QRCodeError(
        "数据过长：UTF-8 %d 字节，超过版本 1-10/M 字节模式上限 %d 字节"
        % (nbytes, _capacity_bytes(MAX_VERSION)))


def data_codewords(text, version=None):
    """生成字节模式数据码字（含 mode/count/终止符/字节对齐/EC 11 填充）。

    参数 text 为 str（按 UTF-8 编码）或 bytes。返回 (version, data_cw_list)。
    该函数独立暴露以便测试已知公开向量。
    """
    if isinstance(text, str):
        data = text.encode("utf-8")
    elif isinstance(text, (bytes, bytearray)):
        data = bytes(text)
    else:
        raise TypeError("text must be str or bytes")
    nbytes = len(data)
    if version is None:
        version = _pick_version(nbytes)
    else:
        if not isinstance(version, int) or not (1 <= version <= MAX_VERSION):
            raise QRCodeError("version 必须为 1..%d（当前 %r）" % (MAX_VERSION, version))
        cap = _capacity_bytes(version)
        if nbytes > cap:
            raise QRCodeError("数据 %d 字节超过版本 %d/M 字节容量 %d"
                              % (nbytes, version, cap))
    ec, b1, d1, b2, d2 = EC_BLOCKS_M[version]
    total_data_cw = b1 * d1 + b2 * d2
    bits = []

    def append_bits(value, count):
        for i in range(count - 1, -1, -1):
            bits.append((value >> i) & 1)

    append_bits(0b0100, 4)                       # 字节模式
    append_bits(nbytes, 8 if version <= 9 else 16)  # 字符计数指示符
    for b in data:
        append_bits(b, 8)

    cap_bits = total_data_cw * 8
    # 终止符最多 4 个 0
    term = min(4, cap_bits - len(bits))
    bits.extend([0] * term)
    # 补齐到字节边界
    while len(bits) % 8 != 0:
        bits.append(0)
    # 组装数据码字
    cw = []
    for i in range(0, len(bits), 8):
        val = 0
        for bit in bits[i:i + 8]:
            val = (val << 1) | bit
        cw.append(val)
    # 交替填充 0xEC / 0x11
    pads = [0xEC, 0x11]
    pi = 0
    while len(cw) < total_data_cw:
        cw.append(pads[pi & 1])
        pi += 1
    if len(cw) != total_data_cw:
        raise QRCodeError("内部错误：数据码字数量异常")
    return version, cw


def _add_ecc_and_interleave(version, data_cw):
    """按 QR 规范分块计算 RS 纠错并交织，返回 (all_codewords, data_blocks, ecc_blocks)。"""
    ec_len, b1, d1, b2, d2 = EC_BLOCKS_M[version]
    lengths = [d1] * b1 + [d2] * b2
    if len(data_cw) != sum(lengths):
        raise QRCodeError("数据码字数量与版本块定义不一致")
    blocks = []
    pos = 0
    for ln in lengths:
        blocks.append(list(data_cw[pos:pos + ln]))
        pos += ln
    ecc_blocks = [reed_solomon_remainder(blk, ec_len) for blk in blocks]

    # 数据码字交织：按列依次取各块第 i 个码字（短块先结束则跳过）
    inter = []
    max_data = max(len(b) for b in blocks)
    for i in range(max_data):
        for blk in blocks:
            if i < len(blk):
                inter.append(blk[i])
    # EC 码字交织
    for i in range(ec_len):
        for eb in ecc_blocks:
            inter.append(eb[i])
    total = EC_TOTAL_CODEWORDS[version]
    if len(inter) != total:
        raise QRCodeError("内部错误：交织后码字数 %d != %d" % (len(inter), total))
    return inter, blocks, ecc_blocks


def _draw_finder(modules, isfunc, size, cr, cc):
    for dr in range(-4, 5):
        for dc in range(-4, 5):
            r, c = cr + dr, cc + dc
            if 0 <= r < size and 0 <= c < size:
                dist = max(abs(dr), abs(dc))
                dark = (dist != 2 and dist != 4)
                modules[r][c] = dark
                isfunc[r][c] = True


def _draw_alignment(modules, isfunc, size, cr, cc):
    for dr in range(-2, 3):
        for dc in range(-2, 3):
            r, c = cr + dr, cc + dc
            if 0 <= r < size and 0 <= c < size:
                dark = max(abs(dr), abs(dc)) != 1
                modules[r][c] = dark
                isfunc[r][c] = True


def _draw_format(modules, isfunc, size, mask):
    """把 15-bit 格式信息写入两个副本；不改动数据模块。"""
    bits = format_bits(mask)
    # 第一副本（左上）
    for i in range(0, 6):
        modules[i][8] = bool((bits >> i) & 1)
        isfunc[i][8] = True
    modules[7][8] = bool((bits >> 6) & 1)
    isfunc[7][8] = True
    modules[8][8] = bool((bits >> 7) & 1)
    isfunc[8][8] = True
    modules[8][7] = bool((bits >> 8) & 1)
    isfunc[8][7] = True
    for i in range(9, 15):
        c = 14 - i
        modules[8][c] = bool((bits >> i) & 1)
        isfunc[8][c] = True
    # 第二副本（左下 + 右上）
    for i in range(0, 8):
        c = size - 1 - i
        modules[8][c] = bool((bits >> i) & 1)
        isfunc[8][c] = True
    for i in range(8, 15):
        r = size - 15 + i
        modules[r][8] = bool((bits >> i) & 1)
        isfunc[r][8] = True
    # 固定暗模块
    modules[size - 8][8] = True
    isfunc[size - 8][8] = True


def _draw_version(modules, isfunc, size, version):
    if version < 7:
        return
    bits = version_bits(version)
    for i in range(18):
        bit = bool((bits >> i) & 1)
        a = size - 11 + (i % 3)
        b = i // 3
        # 右上 3x6 与左下 6x3
        modules[b][a] = bit
        isfunc[b][a] = True
        modules[a][b] = bit
        isfunc[a][b] = True


def _mask_condition(mask, row, col):
    if mask == 0:
        return (row + col) % 2 == 0
    if mask == 1:
        return row % 2 == 0
    if mask == 2:
        return col % 3 == 0
    if mask == 3:
        return (row + col) % 3 == 0
    if mask == 4:
        return (row // 2 + col // 3) % 2 == 0
    if mask == 5:
        return (row * col) % 2 + (row * col) % 3 == 0
    if mask == 6:
        return ((row * col) % 2 + (row * col) % 3) % 2 == 0
    if mask == 7:
        return ((row + col) % 2 + (row * col) % 3) % 2 == 0
    raise ValueError("invalid mask: %r" % (mask,))


def _apply_mask(base_modules, isfunc, size, mask):
    modules = [row[:] for row in base_modules]
    for r in range(size):
        for c in range(size):
            if not isfunc[r][c] and _mask_condition(mask, r, c):
                modules[r][c] = not modules[r][c]
    return modules


def _penalty_score(modules, size):
    """ISO/IEC 18004 四条罚分规则。"""
    score = 0
    # 规则 1：行/列相邻同色 >=5
    for r in range(size):
        run = 1
        prev = modules[r][0]
        for c in range(1, size):
            if modules[r][c] == prev:
                run += 1
            else:
                if run >= 5:
                    score += run - 2
                prev = modules[r][c]
                run = 1
        if run >= 5:
            score += run - 2
    for c in range(size):
        run = 1
        prev = modules[0][c]
        for r in range(1, size):
            if modules[r][c] == prev:
                run += 1
            else:
                if run >= 5:
                    score += run - 2
                prev = modules[r][c]
                run = 1
        if run >= 5:
            score += run - 2
    # 规则 2：2x2 同色块
    for r in range(size - 1):
        for c in range(size - 1):
            v = modules[r][c]
            if v == modules[r][c + 1] == modules[r + 1][c] == modules[r + 1][c + 1]:
                score += 3
    # 规则 3：类定位图案 1011101 相邻 4 个浅色模块（行与列）
    pat_a = [True, False, True, True, True, False, True, False, False, False, False]
    pat_b = list(reversed(pat_a))
    for r in range(size):
        row = modules[r]
        for c in range(size - 10):
            win = row[c:c + 11]
            if win == pat_a or win == pat_b:
                score += 40
    for c in range(size):
        col = [modules[r][c] for r in range(size)]
        for r in range(size - 10):
            win = col[r:r + 11]
            if win == pat_a or win == pat_b:
                score += 40
    # 规则 4：深浅比例偏离 50%（每 5% 计 10 分）
    dark = sum(1 for row in modules for v in row if v)
    total = size * size
    k = abs(20 * dark - 10 * total) // total
    score += k * 10
    return score


def encode_qr(text, version=None, mask=None):
    """编码文本并返回完整 QR 矩阵与编码元数据。

    Args:
        text: str（UTF-8 字节模式）或 bytes。
        version: None 自动选择最小可容纳版本；或 1..10 指定版本。
        mask: None 自动按罚分选择；或 0..7 强制掩码。

    返回 dict:
        text/data/version/size/mask/modules/data_codewords/ecc_codewords/all_codewords/format_bits
    """
    if isinstance(text, str):
        data = text.encode("utf-8")
    elif isinstance(text, (bytes, bytearray)):
        data = bytes(text)
    else:
        raise TypeError("text must be str or bytes")
    if mask is not None and (not isinstance(mask, int) or not (0 <= mask <= 7)):
        raise QRCodeError("mask 必须为 0..7（当前 %r）" % (mask,))

    version, data_cw = data_codewords(data, version)
    all_cw, data_blocks, ecc_blocks = _add_ecc_and_interleave(version, data_cw)
    size = 17 + 4 * version

    modules = [[False] * size for _ in range(size)]
    isfunc = [[False] * size for _ in range(size)]

    # 1) 定位图案与分隔符
    _draw_finder(modules, isfunc, size, 3, 3)
    _draw_finder(modules, isfunc, size, 3, size - 4)
    _draw_finder(modules, isfunc, size, size - 4, 3)
    # 2) 时序图案
    for i in range(size):
        if not isfunc[6][i]:
            modules[6][i] = (i % 2 == 0)
            isfunc[6][i] = True
        if not isfunc[i][6]:
            modules[i][6] = (i % 2 == 0)
            isfunc[i][6] = True
    # 3) 对齐图案（仅跳过与三个定位图案重叠的中心；时序线上的对齐图案必须绘制并覆盖时序）
    pos = ALIGNMENT_POSITIONS[version]
    last = size - 7
    for cr in pos:
        for cc in pos:
            if (cr == 6 and cc == 6) or (cr == 6 and cc == last) or (cr == last and cc == 6):
                continue
            _draw_alignment(modules, isfunc, size, cr, cc)
    # 4) 预留格式信息区（用 mask 0 占位；最终会重绘）
    _draw_format(modules, isfunc, size, 0)
    # 5) 版本信息
    _draw_version(modules, isfunc, size, version)

    # 6) 数据位之字形放置
    bits = []
    for b in all_cw:
        for i in range(7, -1, -1):
            bits.append((b >> i) & 1)
    bit_idx = 0
    for right in range(size - 1, 0, -2):
        if right <= 6:
            right -= 1
        upward = ((right + 1) & 2) == 0
        for vert in range(size):
            for j in range(2):
                x = right - j
                y = (size - 1 - vert) if upward else vert
                if not isfunc[y][x] and bit_idx < len(bits):
                    modules[y][x] = bool(bits[bit_idx])
                    bit_idx += 1
    if bit_idx != len(bits):
        raise QRCodeError("内部错误：数据位未完全放置（%d/%d）" % (bit_idx, len(bits)))

    # 7) 掩码选择/应用 + 格式信息
    if mask is not None:
        best_mask = mask
        final_modules = _apply_mask(modules, isfunc, size, best_mask)
        _draw_format(final_modules, isfunc, size, best_mask)
    else:
        best_mask = None
        best_score = None
        final_modules = None
        for m in range(8):
            cand = _apply_mask(modules, isfunc, size, m)
            _draw_format(cand, isfunc, size, m)
            sc = _penalty_score(cand, size)
            if best_score is None or sc < best_score:
                best_score = sc
                best_mask = m
                final_modules = cand
        assert final_modules is not None

    # 转为 0/1 整数矩阵（1=黑）
    mod_int = [[1 if v else 0 for v in row] for row in final_modules]
    return {
        "text": text if isinstance(text, str) else data.decode("utf-8", "replace"),
        "data": data,
        "version": version,
        "size": size,
        "mask": best_mask,
        "modules": mod_int,
        "data_codewords": list(data_cw),
        "ecc_codewords": [list(e) for e in ecc_blocks],
        "all_codewords": list(all_cw),
        "format_bits": format_bits(best_mask),
    }


def _png_chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)


def render_png_bytes(modules, scale=8, border=4):
    """把模块矩阵（1=黑 / True）渲染为 8-bit 灰度 PNG 字节（纯 zlib+struct）。"""
    if not isinstance(scale, int) or not (1 <= scale <= 128):
        raise ValueError("scale 必须为 1..128 的整数")
    if not isinstance(border, int) or border < 0:
        raise ValueError("border 必须为非负整数")
    size = len(modules)
    if size == 0 or any(len(row) != size for row in modules):
        raise ValueError("modules 必须是非空方阵")
    full = size + 2 * border
    width = height = full * scale
    # 构造每行灰度像素（0 黑 / 255 白）
    rows = []
    white_row = b"\xff" * width
    for _ in range(border * scale):
        rows.append(white_row)
    for r in range(size):
        row_pixels = bytearray()
        row_pixels.extend(b"\xff" * (border * scale))
        for c in range(size):
            px = b"\x00" if modules[r][c] else b"\xff"
            row_pixels.extend(px * scale)
        row_pixels.extend(b"\xff" * (border * scale))
        row_bytes = bytes(row_pixels)
        for _ in range(scale):
            rows.append(row_bytes)
    for _ in range(border * scale):
        rows.append(white_row)
    raw = b"".join(b"\x00" + row for row in rows)  # filter type 0
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)  # 8-bit grayscale
    return (b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr)
            + _png_chunk(b"IDAT", zlib.compress(raw, 9))
            + _png_chunk(b"IEND", b""))


def render_svg(modules, scale=8, border=4):
    """渲染为 SVG 字符串（黑底白底，含静区）。"""
    if not isinstance(scale, int) or not (1 <= scale <= 128):
        raise ValueError("scale 必须为 1..128 的整数")
    if not isinstance(border, int) or border < 0:
        raise ValueError("border 必须为非负整数")
    size = len(modules)
    if size == 0 or any(len(row) != size for row in modules):
        raise ValueError("modules 必须是非空方阵")
    full = size + 2 * border
    dim = full * scale
    parts = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" viewBox="0 0 %d %d" shape-rendering="crispEdges">' % (dim, dim, dim, dim),
        '<rect width="100%" height="100%" fill="#ffffff"/>',
        '<path fill="#000000" d="',
    ]
    d = []
    for r in range(size):
        c = 0
        while c < size:
            if modules[r][c]:
                start = c
                while c < size and modules[r][c]:
                    c += 1
                x = (border + start) * scale
                y = (border + r) * scale
                w = (c - start) * scale
                d.append("M%d %dh%dv%dh-%dz" % (x, y, w, scale, w))
            else:
                c += 1
    parts.append("".join(d))
    parts.append('"/></svg>')
    return "".join(parts)


def _ensure_parent(path):
    parent = os.path.dirname(os.path.abspath(path))
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)


def make_qr_png(text, out_path, scale=8, border=4, version=None, mask=None):
    """生成可扫描 QR Code PNG 文件，返回编码元数据 dict（含 path）。"""
    info = encode_qr(text, version=version, mask=mask)
    png = render_png_bytes(info["modules"], scale=scale, border=border)
    _ensure_parent(out_path)
    with open(out_path, "wb") as f:
        f.write(png)
    result = dict(info)
    result.update({"path": out_path, "scale": scale, "border": border, "bytes": len(png)})
    return result


def make_qr_svg(text, out_path, scale=8, border=4, version=None, mask=None):
    """生成可扫描 QR Code SVG 文件，返回编码元数据 dict（含 path）。"""
    info = encode_qr(text, version=version, mask=mask)
    svg = render_svg(info["modules"], scale=scale, border=border)
    _ensure_parent(out_path)
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(svg)
    result = dict(info)
    result.update({"path": out_path, "scale": scale, "border": border, "bytes": len(svg.encode("utf-8"))})
    return result


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser(description="纯标准库 QR Code 生成器（版本 1-10 / M / 字节 UTF-8）")
    ap.add_argument("text", help="要编码的文本（如 案号|证据ID|SHA256前16位）")
    ap.add_argument("out", help="输出路径（.png 或 .svg）")
    ap.add_argument("--scale", type=int, default=8)
    ap.add_argument("--border", type=int, default=4)
    ap.add_argument("--version", type=int, default=None)
    ap.add_argument("--mask", type=int, default=None)
    args = ap.parse_args()
    fn = make_qr_svg if args.out.lower().endswith(".svg") else make_qr_png
    info = fn(args.text, args.out, scale=args.scale, border=args.border,
              version=args.version, mask=args.mask)
    print("OK version=%d size=%d mask=%d -> %s" % (info["version"], info["size"], info["mask"], args.out))
