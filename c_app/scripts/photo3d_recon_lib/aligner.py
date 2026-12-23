"""通用照片 3DGS 对齐与导出（改编自 recon_research/photo3dgs/scripts/align_and_export.py）。

两种模式：
  1) 传入 --target_ply（案件已有 3DGS 扫描模型）：
     由相机水平轴估计重力方向 + 最小面积俯视包围盒估计 Manhattan 朝向 → 目标点云稳健包围盒定尺度 →
     24 种轴对齐旋转候选（含任意 Y-up 朝向）按对称最近邻距离打分 → 稳健相似变换 ICP 精修 →
     过滤/限量导出标准 3DGS PLY（binary LE, SH0）并输出对齐报告。
  2) 无 target（新案件/无扫描）：按重力方向 Y-up、Manhattan 水平朝向对齐，房间地面置于 y=0、水平居中，
     尺度按 --assumed_height_m（默认 2.6m）自动估计，输出归一化模型与报告（记录假设与置信信息）。
不绑定具体案件/固定路径。
"""
import argparse, json, math, os, sys
import numpy as np


def _read_ply_cloud(path):
    """读取任意 3DGS/点云 PLY（binary LE/BE 或 ascii），返回 (xyz[N,3], opacity[N] 或 None)。"""
    f = open(path, 'rb')
    hdr = b''
    while b'end_header' not in hdr:
        chunk = f.read(1)
        if not chunk:
            f.close()
            raise RuntimeError('PLY 文件损坏：缺少 end_header')
        hdr += chunk
    hdr += f.readline()
    txt = hdr.decode('ascii', errors='replace')
    lines = txt.splitlines()
    fmt = 'binary_little_endian'
    n = 0
    props = []       # (type, name)
    in_vertex = False
    saw_vertex = False
    type_map = {
        'char': 'i1', 'int8': 'i1', 'uchar': 'u1', 'uint8': 'u1',
        'short': 'i2', 'int16': 'i2', 'ushort': 'u2', 'uint16': 'u2',
        'int': 'i4', 'int32': 'i4', 'uint': 'u4', 'uint32': 'u4',
        'float': 'f4', 'float32': 'f4', 'double': 'f8', 'float64': 'f8',
    }
    for l in lines:
        p = l.strip().split()
        if not p:
            continue
        if p[0] == 'format' and len(p) >= 2:
            fmt = p[1]
        elif p[0] == 'element' and len(p) >= 3:
            if p[1] == 'vertex':
                n = int(p[2]); in_vertex = True; saw_vertex = True
            else:
                in_vertex = False
        elif p[0] == 'property' and in_vertex and len(p) >= 3 and p[1] != 'list':
            props.append((p[1], p[2]))
    if not saw_vertex or n <= 0 or not props:
        f.close()
        raise RuntimeError('PLY 不含有效 vertex 元素')
    names = [nm for _, nm in props]
    if not all(k in names for k in ('x', 'y', 'z')):
        f.close()
        raise RuntimeError('PLY vertex 缺少 x/y/z 属性')
    xi, yi, zi = names.index('x'), names.index('y'), names.index('z')
    oi = None
    for cand in ('opacity', 'alpha'):
        if cand in names:
            oi = names.index(cand)
            break
    if fmt.startswith('ascii'):
        data = np.loadtxt(f, max_rows=n, dtype=np.float64, ndmin=2)
        f.close()
        if data.shape[1] < len(props):
            # 列数不一致时逐行解析
            f2 = open(path, 'r', encoding='ascii', errors='replace')
            rows = []
            past = False
            for l in f2:
                if past:
                    rows.append([float(x) for x in l.split()])
                    if len(rows) >= n:
                        break
                elif l.strip() == 'end_header':
                    past = True
            f2.close()
            data = np.array(rows, dtype=np.float64)
        xyz = data[:, [xi, yi, zi]]
        op = data[:, oi] if oi is not None else None
        return xyz, op
    # binary
    dt_fields = []
    for t, nm in props:
        dt_fields.append((nm, '<' + type_map.get(t, 'f4') if 'little' in fmt else '>' + type_map.get(t, 'f4')))
    dt = np.dtype(dt_fields)
    raw = f.read(dt.itemsize * n)
    f.close()
    if len(raw) < dt.itemsize * n:
        raise RuntimeError('PLY 数据不完整')
    arr = np.frombuffer(raw, dtype=dt, count=n)
    xyz = np.stack([arr['x'].astype(np.float64), arr['y'].astype(np.float64), arr['z'].astype(np.float64)], 1)
    op = arr[names[oi]].astype(np.float64) if oi is not None else None
    return xyz, op


def _opacity_prob(op):
    if op is None:
        return None
    op = np.asarray(op, dtype=np.float64)
    finite = op[np.isfinite(op)]
    if finite.size == 0:
        return None
    # 3DGS 标准 PLY 的 opacity 是 logit；若取值明显超出 [0,1] 则按 logit 做 sigmoid
    if finite.min() < -1e-4 or finite.max() > 1.0 + 1e-4:
        return 1.0 / (1.0 + np.exp(-np.clip(op, -60, 60)))
    return op


def _qvec2rotmat(q):
    w, x, y, z = q
    return np.array([
        [1 - 2 * y * y - 2 * z * z, 2 * x * y - 2 * w * z, 2 * x * z + 2 * w * y],
        [2 * x * y + 2 * w * z, 1 - 2 * x * x - 2 * z * z, 2 * y * z - 2 * w * x],
        [2 * x * z - 2 * w * y, 2 * y * z + 2 * w * x, 1 - 2 * x * x - 2 * y * y],
    ], dtype=np.float64)


def _read_colmap_images(path):
    out = {}
    lines = open(path, encoding='utf-8').read().splitlines()
    i = 0
    while i < len(lines):
        line = lines[i].strip(); i += 1
        if not line or line.startswith('#'):
            continue
        t = line.split()
        q = [float(x) for x in t[1:5]]; tr = [float(x) for x in t[5:8]]
        R = _qvec2rotmat(q); C = -R.T @ np.array(tr)
        out[' '.join(t[9:])] = {'R': R, 't': np.array(tr), 'C': C}
        i += 1
    return out


def _umeyama(src, dst, with_scale=True):
    mu_s = src.mean(0); mu_d = dst.mean(0)
    X = src - mu_s; Y = dst - mu_d
    U, S, Vt = np.linalg.svd(Y.T @ X / len(src))
    D = np.eye(3); D[2, 2] = np.sign(np.linalg.det(U @ Vt))
    R = U @ D @ Vt
    s = float(np.trace(np.diag(S) @ D) / max((X ** 2).sum() / len(src), 1e-15)) if with_scale else 1.0
    t = mu_d - s * R @ mu_s
    return s, R, t


def _robust_bbox(P, plo=0.5, phi=99.5):
    lo = np.percentile(P, plo, axis=0); hi = np.percentile(P, phi, axis=0)
    return lo, hi


def _nn_stats(src, tgt, tree=None, maxn=60000, seed=0):
    from scipy.spatial import cKDTree
    rng = np.random.RandomState(seed)
    A = src[rng.choice(len(src), min(maxn, len(src)), replace=False)]
    B = tgt[rng.choice(len(tgt), min(maxn, len(tgt)), replace=False)]
    if tree is None:
        tree = cKDTree(B)
    d, _ = tree.query(A)
    treeA = cKDTree(A)
    dr, _ = treeA.query(B)
    return {'src_to_tgt_mean': float(d.mean()), 'src_to_tgt_median': float(np.median(d)), 'src_to_tgt_p90': float(np.percentile(d, 90)),
            'tgt_to_src_mean': float(dr.mean()), 'tgt_to_src_median': float(np.median(dr)), 'sym_mean': float((d.mean() + dr.mean()) / 2)}


def _rotations24():
    """24 个正方体旋转（行列式 +1 的带符号置换矩阵），用于任意轴对齐朝向匹配。"""
    mats = []
    perms = [(0, 1, 2), (0, 2, 1), (1, 0, 2), (1, 2, 0), (2, 0, 1), (2, 1, 0)]
    for perm in perms:
        for sx in (-1, 1):
            for sy in (-1, 1):
                for sz in (-1, 1):
                    Q = np.zeros((3, 3))
                    for r in range(3):
                        Q[r, perm[r]] = (sx, sy, sz)[r]
                    if abs(np.linalg.det(Q) - 1.0) < 1e-6:
                        mats.append(Q)
    return mats


def _load_target(target_ply):
    xyz, op = _read_ply_cloud(target_ply)
    ok = np.all(np.isfinite(xyz), 1) & np.all(np.abs(xyz) < 20.0, 1)
    if ok.sum() < 100:
        ok = np.all(np.isfinite(xyz), 1)
    opb = _opacity_prob(op)
    if opb is not None:
        ok2 = ok & np.isfinite(opb) & (opb > 0.2)
        if ok2.sum() >= 100:
            ok = ok2
        else:
            ok3 = ok & np.isfinite(opb) & (opb > 0.05)
            if ok3.sum() >= 100:
                ok = ok3
    if ok.sum() < 50:
        raise RuntimeError('目标 PLY 有效点过少，无法对齐')
    T = xyz[ok]
    # 去除极端离群（按径向 0.2%..99.8%）
    med = np.median(T, 0)
    rad = np.linalg.norm(T - med, axis=1)
    rlim = np.percentile(rad, 99.8)
    T = T[rad <= rlim]
    if len(T) > 400000:
        T = T[np.random.RandomState(7).choice(len(T), 400000, replace=False)]
    lo, hi = _robust_bbox(T, 0.5, 99.5)
    return T, lo, hi


def run_alignment(train_dir, sparse_txt, out_ply, out_report,
                  target_ply=None, target_model_id=None,
                  assumed_height_m=2.6, max_points=448000, no_icp=False):
    """执行对齐与导出。返回结果摘要字典（同时写 out_report JSON）。"""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from gauss_io import write_3dgs_ply, transform_gaussians
    from scipy.spatial import cKDTree
    import torch

    os.makedirs(os.path.dirname(os.path.abspath(out_ply)), exist_ok=True)
    ckpt_path = os.path.join(train_dir, 'ckpt_final.pt')
    if not os.path.exists(ckpt_path):
        ckpt_path = os.path.join(train_dir, 'ckpt_last.pt')
    if not os.path.exists(ckpt_path):
        raise RuntimeError('训练目录缺少 ckpt_final.pt / ckpt_last.pt')
    ck = torch.load(ckpt_path, map_location='cpu', weights_only=False)
    meta_path = os.path.join(train_dir, 'train_meta.json')
    if os.path.exists(meta_path):
        meta = json.load(open(meta_path, encoding='utf-8'))
    else:
        meta = {}
    center = np.array(ck.get('center', meta.get('center', [0, 0, 0])), np.float64)
    s_norm = float(ck.get('s_norm', meta.get('s_norm', 1.0)))
    p = ck['params']
    means_sfm = p['means'].numpy().astype(np.float64) / s_norm + center
    log_scales_norm = p['scales'].numpy().astype(np.float64)
    scales_lin_sfm = np.exp(log_scales_norm) / s_norm
    log_scales_sfm = np.log(scales_lin_sfm)
    quats = p['quats'].numpy().astype(np.float64)
    op_logit = p['opacities'].numpy().astype(np.float64)
    opac = 1.0 / (1.0 + np.exp(-np.clip(op_logit, -60, 60)))
    dc = p['sh0'].numpy().astype(np.float64)[:, 0, :]
    N = len(means_sfm)
    print(f'loaded {N} gaussians from {train_dir}', flush=True)

    # ---------- SfM 世界 → 房间坐标系（Y 向上） ----------
    cams = _read_colmap_images(os.path.join(sparse_txt, 'images.txt'))
    if not cams:
        raise RuntimeError('sparse_txt/images.txt 为空')
    rights = np.array([v['R'][0] for v in cams.values()]); ups = np.array([-v['R'][1] for v in cams.values()])
    M = rights.T @ rights
    w, v = np.linalg.eigh(M); u = v[:, 0]
    if ups.mean(0) @ u < 0:
        u = -u
    u = u / max(np.linalg.norm(u), 1e-12)
    A = np.eye(3) - np.outer(u, u)
    w2, v2 = np.linalg.eigh(A)
    e1 = v2[:, np.argmax(w2)]; e2 = np.cross(u, e1); e1 = np.cross(e2, u)
    if np.dot(np.cross(e1, u), e2) < 0:
        e2 = -e2

    # ---------- 几何点云过滤（相对尺度阈值，不依赖具体房间尺寸） ----------
    all_rad = np.percentile(np.linalg.norm(means_sfm - np.median(means_sfm, 0), axis=1), 97.0)
    gs_max = scales_lin_sfm.max(1)
    keep_g = np.all(np.isfinite(means_sfm), 1) & (opac > 0.08) & (gs_max < max(all_rad * 0.25, 1e-6))
    if keep_g.sum() < 50:
        keep_g = np.all(np.isfinite(means_sfm), 1) & (opac > 0.03)
    Pg = means_sfm[keep_g]; Wg = opac[keep_g]
    med = np.median(Pg, 0); rad = np.linalg.norm(Pg - med, axis=1)
    rlim = np.percentile(rad, 96.0)
    Pg2 = Pg[rad < rlim]
    if len(Pg2) < 50:
        Pg2 = Pg
    print('geometry cloud', len(Pg2), 'of', N, flush=True)

    # ---------- Manhattan yaw：最小稳健包围盒面积 ----------
    rs = np.random.RandomState(11)
    sub = Pg2[rs.choice(len(Pg2), min(30000, len(Pg2)), replace=False)]
    xy = np.stack([sub @ e1, sub @ e2], 1)
    angs = np.arange(0, 90, 0.25)
    best = None
    for th in angs:
        c, s_ = math.cos(math.radians(th)), math.sin(math.radians(th))
        x = c * xy[:, 0] + s_ * xy[:, 1]; y = -s_ * xy[:, 0] + c * xy[:, 1]
        q = np.stack([x, y], 1)
        lo = np.percentile(q, 1.0, axis=0); hi = np.percentile(q, 99.0, axis=0)
        ar = float((hi - lo).prod())
        if best is None or ar < best[0]:
            best = (ar, float(th))
    theta = best[1]
    a1 = math.cos(math.radians(theta)) * e1 + math.sin(math.radians(theta)) * e2
    a2 = math.cos(math.radians(theta)) * e2 - math.sin(math.radians(theta)) * e1
    if np.dot(np.cross(a1, u), a2) < 0:
        a2 = -a2
    B = np.stack([a1, u, a2], 1)  # 列：x右 y上 z前，det=+1
    if np.linalg.det(B) < 0:
        a2 = -a2; B = np.stack([a1, u, a2], 1)

    coords = Pg2 @ B
    lo_s, hi_s = _robust_bbox(coords, 0.5, 99.5)
    dims_src = hi_s - lo_s
    csrc_room = (lo_s + hi_s) / 2
    center_src_world = B @ csrc_room
    print('source room robust dims (SfM units):', np.round(dims_src, 3), flush=True)
    if np.any(dims_src <= 1e-6) or not np.all(np.isfinite(dims_src)):
        raise RuntimeError('SfM 房间尺寸退化，无法对齐')

    target_info = None
    if target_ply and os.path.exists(target_ply):
        T, T_lo, T_hi = _load_target(target_ply)
        T_dims = T_hi - T_lo
        T_c = (T_lo + T_hi) / 2
        target_info = {'path': target_ply, 'model_id': target_model_id or '', 'lo': T_lo.tolist(), 'hi': T_hi.tolist(),
                       'dims': T_dims.tolist(), 'points': int(len(T))}

        # 旋转不变初始尺度：排序后的三维尺寸比几何平均
        ss = np.maximum(np.sort(dims_src), 1e-9); ts = np.maximum(np.sort(T_dims), 1e-9)
        s_scale = float(np.exp(np.mean(np.log(ts / ss))))
        assert s_scale > 0
        # 候选旋转：24 个轴对齐旋转，按对称 NN 评分（子采样提速）
        src_sc = Pg2[rs.choice(len(Pg2), min(12000, len(Pg2)), replace=False)]
        tgt_sc = T[np.random.RandomState(5).choice(len(T), min(20000, len(T)), replace=False)]
        tgt_tree = cKDTree(tgt_sc)
        src_ctr = center_src_world
        candidates = []
        for qi, Q in enumerate(_rotations24()):
            R = Q @ B.T
            t = T_c - s_scale * (R @ src_ctr)
            Qc = (s_scale * (src_sc @ R.T)) + t
            d, _ = tgt_tree.query(Qc)
            # 反向也对齐检查（简化：目标到源的均距用另一棵树）
            score = float(d.mean())
            candidates.append({'idx': qi, 'score': score, 'R': R, 't': t})
        candidates.sort(key=lambda c: c['score'])
        # 反向校验前 4 个候选并取对称均距最优
        for cand in candidates[:4]:
            Qc = (s_scale * (src_sc @ cand['R'].T)) + cand['t']
            tree_src = cKDTree(Qc)
            dr, _ = tree_src.query(tgt_sc)
            cand['score'] = float((cand['score'] + dr.mean()) / 2)
        candidates[:4] = sorted(candidates[:4], key=lambda c: c['score'])
        chosen = candidates[0]
        R_cur, t_cur, s_cur = chosen['R'], chosen['t'], s_scale
        print(f'chosen candidate #{chosen["idx"]} score={chosen["score"]:.4f} scale0={s_scale:.4f}', flush=True)

        # 稳健相似变换 ICP
        P_sub = Pg2[np.random.RandomState(1).choice(len(Pg2), min(50000, len(Pg2)), replace=False)]
        T_ref = T[np.random.RandomState(2).choice(len(T), min(80000, len(T)), replace=False)]
        tree_ref = cKDTree(T_ref)
        diagT = float(np.linalg.norm(T_dims))
        sizefac = max(diagT / 6.0, 0.05)
        hist = []
        if not no_icp:
            for maxd in (0.30 * sizefac, 0.22 * sizefac, 0.16 * sizefac, 0.12 * sizefac, 0.09 * sizefac):
                for it in range(8):
                    Q = (s_cur * (P_sub @ R_cur.T)) + t_cur
                    d, idx = tree_ref.query(Q)
                    m = d < maxd
                    if m.sum() < 500:
                        break
                    dm = d[m]; thr2 = np.percentile(dm, 85)
                    m2 = d < min(maxd, thr2)
                    if m2.sum() < 500:
                        break
                    s2, R2, t2 = _umeyama(P_sub[m2], T_ref[idx[m2]], with_scale=True)
                    if s2 <= 0 or not np.isfinite(s2):
                        break
                    # 限制单次尺度/位置突变，避免误匹配发散
                    if not (0.5 * s_cur <= s2 <= 2.0 * s_cur):
                        break
                    s_cur, R_cur, t_cur = float(s2), R2, t2
                Q = (s_cur * (Pg2 @ R_cur.T)) + t_cur
                st = _nn_stats(Q, T, tree=cKDTree(T_ref), maxn=30000)
                hist.append({'maxd': maxd, 'scale': s_cur, **st})
                print(f'ICP maxd={maxd:.3f}: s={s_cur:.4f} symNN={st["sym_mean"]:.4f}', flush=True)
        Qall = (s_cur * (Pg2 @ R_cur.T)) + t_cur
        fnn = _nn_stats(Qall, T, tree=tree_ref, maxn=30000)
        lo_a, hi_a = _robust_bbox(Qall, 0.5, 99.5)
        margin_xz = max(0.08 * max(float(T_dims[0]), float(T_dims[2])), 0.15)
        margin_y = max(0.06 * float(T_dims[1]), 0.12)
        bounds_lo = np.array([T_lo[0] - margin_xz, T_lo[1] - margin_y, T_lo[2] - margin_xz])
        bounds_hi = np.array([T_hi[0] + margin_xz, T_hi[1] + margin_y, T_hi[2] + margin_xz])
        max_scale_export = max(0.08 * float(np.max(T_dims)), 0.15)
        out_dims_room = T_dims
        alignment = {
            'method': 'target-3dgs-24rot-nn+similarity-icp',
            'target': target_info,
            'source_sfm': {'up_vector': u.tolist(), 'room_basis_columns': B.tolist(), 'manhattan_yaw_theta_deg': theta,
                           'robust_room_dims_sfm_units': dims_src.tolist()},
            'transform_sfm_to_target': {'note': 'p_target = s * R @ p_sfm + t', 's': float(s_cur), 'R': R_cur.tolist(), 't': t_cur.tolist(),
                                        'matrix_4x4': np.vstack([np.hstack([s_cur * R_cur, t_cur[:, None]]), [0, 0, 0, 1]]).tolist(),
                                        'determinant_sR': float(np.linalg.det(s_cur * R_cur))},
            'chosen_candidate': chosen['idx'],
            'candidate_scores': [{'idx': c['idx'], 'score': c['score']} for c in candidates[:8]],
            'icp_history': hist,
            'residuals': {'nn_geometry_cloud_to_target_m': fnn,
                          'aligned_bbox_dims_before_export': (hi_a - lo_a).tolist(),
                          'aligned_bbox_center_diff': ((lo_a + hi_a) / 2 - T_c).tolist()},
        }
        new_means, new_log_scales, new_quats = transform_gaussians(means_sfm, log_scales_sfm, quats, R_cur, s_cur, t_cur)
        new_scales = np.exp(new_log_scales)
        ok = (np.all(np.isfinite(new_means), 1) & np.all(np.isfinite(new_scales), 1) & np.all(np.isfinite(new_quats), 1)
              & (opac > 0.035) & (new_scales.max(1) < max_scale_export) & (new_scales.min(1) > 1e-4))
        ok &= np.all(new_means >= bounds_lo, 1) & np.all(new_means <= bounds_hi, 1)
    else:
        # 无目标：自动估计尺度（默认按房间高度 2.6m）并输出 Y-up、地面居中归一化模型
        if dims_src[1] < 0.15 * max(dims_src[0], dims_src[2]):
            scale_basis = 'assumed_max_extent'
            s_scale = float(max(assumed_height_m, 2.0) / max(float(dims_src[0]), float(dims_src[2])))
            note = '垂直方向占比偏小，改按水平最大边长估计尺度'
        else:
            scale_basis = 'assumed_room_height'
            s_scale = float(assumed_height_m / dims_src[1])
            note = ''
        R_cur = B.T
        if np.linalg.det(R_cur) < 0:
            a2 = -a2; B = np.stack([a1, u, a2], 1); R_cur = B.T
        t_cur = np.array([-s_scale * csrc_room[0], -s_scale * lo_s[1], -s_scale * csrc_room[2]])
        # 目标输出包围盒
        T_lo = np.array([-0.5 * s_scale * dims_src[0], 0.0, -0.5 * s_scale * dims_src[2]])
        T_hi = np.array([0.5 * s_scale * dims_src[0], s_scale * dims_src[1], 0.5 * s_scale * dims_src[2]])
        T_dims = T_hi - T_lo
        margin_xz = max(0.08 * max(float(T_dims[0]), float(T_dims[2])), 0.15)
        margin_y = max(0.06 * float(T_dims[1]), 0.12)
        bounds_lo = np.array([T_lo[0] - margin_xz, T_lo[1] - margin_y, T_lo[2] - margin_xz])
        bounds_hi = np.array([T_hi[0] + margin_xz, T_hi[1] + margin_y, T_hi[2] + margin_xz])
        max_scale_export = max(0.08 * float(np.max(T_dims)), 0.15)
        out_dims_room = T_dims
        alignment = {
            'method': 'no-target-auto-yup-floor-normalized',
            'target': None,
            'source_sfm': {'up_vector': u.tolist(), 'room_basis_columns': B.tolist(), 'manhattan_yaw_theta_deg': theta,
                           'robust_room_dims_sfm_units': dims_src.tolist()},
            'scale_estimation': {'basis': scale_basis, 'assumed_height_m': assumed_height_m,
                                 'estimated_scale_sfm_to_m': s_scale, 'note': note,
                                 'warning': '无 3DGS 扫描目标时尺度为估计值（默认按房间高度 %.2fm），仅用于观察/比例参考，现场量测请以扫描对齐模型或标定为准' % assumed_height_m},
            'transform_sfm_to_target': {'note': 'p_out = s * R @ p_sfm + t (Y-up, 地面 y=0, 水平居中)', 's': float(s_scale),
                                        'R': R_cur.tolist(), 't': t_cur.tolist(),
                                        'matrix_4x4': np.vstack([np.hstack([s_scale * R_cur, t_cur[:, None]]), [0, 0, 0, 1]]).tolist()},
        }
        new_means, new_log_scales, new_quats = transform_gaussians(means_sfm, log_scales_sfm, quats, R_cur, s_scale, t_cur)
        new_scales = np.exp(new_log_scales)
        ok = (np.all(np.isfinite(new_means), 1) & np.all(np.isfinite(new_scales), 1) & np.all(np.isfinite(new_quats), 1)
              & (opac > 0.035) & (new_scales.max(1) < max_scale_export) & (new_scales.min(1) > 1e-4))
        ok &= np.all(new_means >= bounds_lo, 1) & np.all(new_means <= bounds_hi, 1)
        lo_a, hi_a = T_lo, T_hi
        fnn = {}
        hist = []

    idx_ok = np.where(ok)[0]
    if len(idx_ok) == 0:
        # 兜底：仅按透明度+有限性取最多点，避免全被过滤
        ok = np.all(np.isfinite(new_means), 1) & (opac > 0.02)
        idx_ok = np.where(ok)[0]
    if len(idx_ok) > max_points:
        order = np.argsort(-opac[idx_ok])
        idx_ok = idx_ok[order[:max_points]]
        idx_ok = idx_ok[np.lexsort((new_means[idx_ok, 2], new_means[idx_ok, 1], new_means[idx_ok, 0]))]
    means_out = new_means[idx_ok].astype(np.float32)
    scales_out = new_scales[idx_ok].astype(np.float32)
    quats_out = new_quats[idx_ok].astype(np.float32)
    opac_out = opac[idx_ok].astype(np.float32)
    dc_out = dc[idx_ok].astype(np.float32)
    if len(means_out) == 0:
        raise RuntimeError('对齐后无有效高斯可导出')
    write_3dgs_ply(out_ply, means_out, scales_out, quats_out, opac_out, dc_out,
                   extra_comment='xizhao photo3d_recon generic pipeline (COLMAP SfM + gsplat 3DGS)')
    lo_e, hi_e = _robust_bbox(means_out.astype(np.float64), 0.5, 99.5)
    report = {
        'schema': 'photo3d.alignment.v2',
        'target_model_id': target_model_id or '',
        'target_ply': target_ply or '',
        'alignment': alignment,
        'export': {'path': out_ply, 'points': int(len(means_out)), 'pre_cap_points': int(ok.sum()),
                   'total_gaussians': int(N), 'max_points': int(max_points),
                   'opacity_min': float(opac_out.min()), 'opacity_median': float(np.median(opac_out)),
                   'scale_m_p50': float(np.median(scales_out)), 'scale_m_p99': float(np.percentile(scales_out, 99))},
        'room_dims_m': [float(x) for x in out_dims_room],
        'exported_bbox_0p5_99p5': {'lo': lo_e.tolist(), 'hi': hi_e.tolist(), 'dims': (hi_e - lo_e).tolist()},
        'train_dir': train_dir,
    }
    try:
        json.dump(report, open(out_report, 'w', encoding='utf-8'), indent=1, ensure_ascii=False)
    except Exception as e:
        print('write report warning:', e, flush=True)
    summary = {
        'ply_path': out_ply,
        'points': int(len(means_out)),
        'total_gaussians': int(N),
        'alignment_method': alignment['method'],
        'alignment_mode': 'target' if target_info else 'auto_normalize',
        'target_model_id': target_model_id or '',
        'target_ply': target_ply or '',
        'dims_m': [float(x) for x in out_dims_room],
        'exported_dims_m': [float(x) for x in (hi_e - lo_e)],
        'bbox_min': [float(x) for x in lo_e], 'bbox_max': [float(x) for x in hi_e],
        'transform': {'s': float(alignment['transform_sfm_to_target']['s']),
                      'R': alignment['transform_sfm_to_target']['R'],
                      't': alignment['transform_sfm_to_target']['t']},
        'export_keep_ratio': float(len(means_out) / max(1, N)),
        'report_path': out_report,
        'scale_estimation': alignment.get('scale_estimation'),
        'residual_sym_nn_m': (alignment.get('residuals', {}).get('nn_geometry_cloud_to_target_m', {}) or {}).get('sym_mean'),
    }
    return summary


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--train_dir', required=True)
    ap.add_argument('--sparse_txt', required=True)
    ap.add_argument('--out_ply', required=True)
    ap.add_argument('--out_report', required=True)
    ap.add_argument('--target_ply', default='')
    ap.add_argument('--target_model_id', default='')
    ap.add_argument('--assumed_height_m', type=float, default=2.6)
    ap.add_argument('--max_points', type=int, default=448000)
    ap.add_argument('--no_icp', action='store_true')
    a = ap.parse_args()
    res = run_alignment(a.train_dir, a.sparse_txt, a.out_ply, a.out_report, a.target_ply or None,
                        a.target_model_id or None, a.assumed_height_m, a.max_points, a.no_icp)
    print(json.dumps({k: res[k] for k in ('ply_path', 'points', 'dims_m', 'alignment_method', 'export_keep_ratio')}, ensure_ascii=False), flush=True)


if __name__ == '__main__':
    main()
