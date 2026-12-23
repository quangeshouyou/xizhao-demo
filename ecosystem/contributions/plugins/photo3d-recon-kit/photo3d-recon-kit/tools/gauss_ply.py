#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gauss_ply —— 3DGS PLY 读写公共库（photo3d-recon-kit）
====================================================

纯 Python 标准库实现，支持 ASCII / binary_little_endian / binary_big_endian 的
顶点元素读写（列式存储，适合数十万高斯）。用于统计、相似变换与对齐。

标准 3DGS 属性：x, y, z, nx, ny, nz, f_dc_0..2, f_rest_*, opacity, scale_0..2, rot_0..3
（rot 为 wxyz 顺序四元数；scale 为对数尺度；opacity 为 logit 不透明度。）
"""

from __future__ import annotations

import struct

PLY_TYPES = {
    'char': 'b', 'int8': 'b',
    'uchar': 'B', 'uint8': 'B',
    'short': 'h', 'int16': 'h',
    'ushort': 'H', 'uint16': 'H',
    'int': 'i', 'int32': 'i',
    'uint': 'I', 'uint32': 'I',
    'float': 'f', 'float32': 'f',
    'double': 'd', 'float64': 'd',
}

CANONICAL_TYPES = {
    'b': 'char', 'B': 'uchar', 'h': 'short', 'H': 'ushort',
    'i': 'int', 'I': 'uint', 'f': 'float', 'd': 'double',
}


def _fmt_char(ply_type):
    c = PLY_TYPES.get(ply_type)
    if not c:
        raise ValueError('不支持的 PLY 属性类型: %s' % ply_type)
    return c


def read_ply(path):
    """读取 PLY 文件，返回 {format, comments, elements: [{name, count, properties, columns}]}。

    columns 为属性名 -> 值列表（列式存储）。
    """
    with open(path, 'rb') as f:
        first = f.readline()
        if not first.startswith(b'ply'):
            raise ValueError('不是 PLY 文件（缺少 ply 魔数）')
        fmt = None
        comments = []
        elements = []
        cur = None
        while True:
            line = f.readline()
            if not line:
                raise ValueError('PLY 头不完整（缺少 end_header）')
            try:
                s = line.decode('ascii', errors='replace').strip()
            except Exception:
                raise ValueError('PLY 头解析失败')
            if s == 'end_header':
                break
            if s.startswith('comment'):
                comments.append(s[8:].strip() if len(s) > 7 else '')
                continue
            if s.startswith('obj_info'):
                continue
            if s.startswith('format'):
                parts = s.split()
                if len(parts) < 3:
                    raise ValueError('PLY format 行无效')
                fmt = parts[1]
                continue
            if s.startswith('element'):
                parts = s.split()
                if len(parts) < 3:
                    raise ValueError('PLY element 行无效: ' + s)
                cur = {'name': parts[1], 'count': int(parts[2]), 'properties': []}
                elements.append(cur)
                continue
            if s.startswith('property'):
                parts = s.split()
                if not cur:
                    raise ValueError('property 出现在 element 之前')
                if parts[1] == 'list':
                    # 列表属性：仅记录，不展开（3DGS 顶点不含 list）
                    cur['properties'].append({'type': 'list', 'name': parts[-1],
                                              'count_type': parts[2], 'item_type': parts[3]})
                else:
                    if len(parts) < 3:
                        raise ValueError('property 行无效: ' + s)
                    cur['properties'].append({'type': parts[1], 'name': parts[2]})
                continue

        if fmt not in ('ascii', 'binary_little_endian', 'binary_big_endian'):
            raise ValueError('不支持的 PLY 格式: %s' % fmt)

        for el in elements:
            props = el['properties']
            names = [p['name'] for p in props]
            cols = {n: [] for n in names}
            el['columns'] = cols
            if not props:
                continue
            if any(p['type'] == 'list' for p in props):
                # 含 list 属性的元素：二进制不处理（返回空），ASCII 逐行读取保留标量列
                if fmt != 'ascii':
                    el['columns'] = cols
                    continue
                for _ in range(el['count']):
                    line = f.readline()
                    if not line:
                        break
                    parts = line.decode('utf-8', errors='replace').split()
                    if len(parts) < len(props):
                        continue
                    for p, v in zip(props, parts):
                        if p['type'] != 'list':
                            cols[p['name']].append(_ascii_cast(v, p['type']))
                continue
            if fmt == 'ascii':
                for _ in range(el['count']):
                    line = f.readline()
                    if not line:
                        break
                    parts = line.decode('utf-8', errors='replace').split()
                    if len(parts) < len(props):
                        continue
                    for p, v in zip(props, parts):
                        cols[p['name']].append(_ascii_cast(v, p['type']))
            else:
                endian = '<' if fmt == 'binary_little_endian' else '>'
                st = struct.Struct(endian + ''.join(_fmt_char(p['type']) for p in props))
                chunk = f.read(st.size * el['count'])
                n = min(el['count'], len(chunk) // st.size)
                rows = list(st.iter_unpack(chunk[:n * st.size]))
                for i in range(n):
                    row = rows[i]
                    for p, v in zip(props, row):
                        cols[p['name']].append(v)
    return {'format': fmt, 'comments': comments, 'elements': elements}


def _ascii_cast(v, ply_type):
    c = _fmt_char(ply_type)
    if c in 'fd':
        return float(v)
    return int(float(v))


def write_ply(path, properties, columns, count=None, comments=None):
    """写出 binary_little_endian 顶点 PLY。

    properties: [(ply_type, name)] 列表；columns: 属性名 -> 列表；count 缺省取首列长度。
    """
    names = [n for _t, n in properties]
    if count is None:
        count = len(columns[names[0]]) if names else 0
    with open(path, 'wb') as f:
        hdr = ['ply', 'format binary_little_endian 1.0']
        for c in (comments or []):
            hdr.append('comment ' + c)
        hdr.append('element vertex %d' % count)
        for t, n in properties:
            hdr.append('property %s %s' % (t, n))
        hdr.append('end_header')
        f.write(('\n'.join(hdr) + '\n').encode('ascii'))
        st = struct.Struct('<' + ''.join(_fmt_char(t) for t, _n in properties))
        pack = st.pack
        bufs = [columns[n] for n in names]
        out = bytearray()
        for i in range(count):
            out += pack(*[b[i] for b in bufs])
            if len(out) >= 1 << 20:
                f.write(out)
                out = bytearray()
        if out:
            f.write(out)


def vertex_element(ply):
    for el in ply['elements']:
        if el['name'] == 'vertex':
            return el
    raise ValueError('PLY 中缺少 vertex 元素')


def bbox_of_columns(cols):
    xs = cols.get('x') or []
    ys = cols.get('y') or []
    zs = cols.get('z') or []
    if not xs:
        return {'min': [0.0, 0.0, 0.0], 'max': [0.0, 0.0, 0.0], 'center': [0.0, 0.0, 0.0],
                'size': [0.0, 0.0, 0.0]}
    mn = [min(xs), min(ys), min(zs)]
    mx = [max(xs), max(ys), max(zs)]
    return {
        'min': [round(v, 6) for v in mn],
        'max': [round(v, 6) for v in mx],
        'center': [round((mn[i] + mx[i]) * 0.5, 6) for i in range(3)],
        'size': [round(mx[i] - mn[i], 6) for i in range(3)],
    }


def percentile(sorted_vals, p):
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return float(sorted_vals[0])
    k = (len(sorted_vals) - 1) * p
    lo = int(k)
    hi = min(lo + 1, len(sorted_vals) - 1)
    frac = k - lo
    return float(sorted_vals[lo] * (1 - frac) + sorted_vals[hi] * frac)


def sigmoid(x):
    if x >= 0:
        z = 2.718281828459045 ** (-x)
        return 1.0 / (1.0 + z)
    z = 2.718281828459045 ** x
    return z / (1.0 + z)
