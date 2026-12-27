"""照片/视频帧质量检测与智能选帧（纯 numpy + PIL/opencv，不依赖外部服务）。

- 照片质量：清晰度（480×360 灰度 Laplacian 方差）、平均亮度、过曝/欠曝像素占比、对比度、
  dHash 感知哈希（用于近重复视角去重提示）。
- 视频智能抽帧：按时间均匀采样候选帧 → 清晰度 + 时间覆盖 + 感知哈希多样性综合打分贪心挑选，
  自动过滤明显模糊帧，避免相邻帧重复。
- 统计报告：可用视角数、清晰/模糊/过曝数量、视角多样性估计、预计耗时（按质量档）。

阈值基于实测校准：正常照片/清晰视频帧 Laplacian 方差约 400~4300，
高斯模糊 6px 后约 1.6，明显失焦 < 20。
"""
import math
import os

DEFAULT_MIN_SHARPNESS = 20.0
OVEREXPOSED_MEAN = 235.0
OVEREXPOSED_RATIO = 0.45
UNDEREXPOSED_MEAN = 18.0
UNDEREXPOSED_RATIO = 0.45
ANALYZE_W, ANALYZE_H = 480, 360


def _laplacian_var(gray):
    """4 邻域拉普拉斯方差（gray: HxW float32）。"""
    import numpy as np
    a = gray
    if a.shape[0] < 3 or a.shape[1] < 3:
        return 0.0
    lap = (4.0 * a[1:-1, 1:-1] - a[:-2, 1:-1] - a[2:, 1:-1] - a[1:-1, :-2] - a[1:-1, 2:])
    return float(lap.var())


def analyze_gray(arr):
    """对灰度数组做质量指标计算，返回 dict。"""
    import numpy as np
    a = np.asarray(arr, dtype=np.float32)
    if a.ndim == 3:
        # RGB -> gray
        a = a[:, :, 0] * 0.299 + a[:, :, 1] * 0.587 + a[:, :, 2] * 0.114
    mean = float(a.mean()) if a.size else 0.0
    if a.size:
        # 归一化到 0..255
        mx = float(a.max())
        if mx <= 1.0001 and a.min() >= 0.0:
            a = a * 255.0
            mean = float(a.mean())
    over = float((a > 245.0).mean()) if a.size else 0.0
    under = float((a < 10.0).mean()) if a.size else 0.0
    contrast = float(a.std()) if a.size else 0.0
    return {
        'sharpness': round(_laplacian_var(a), 2),
        'brightness': round(mean, 1),
        'contrast': round(contrast, 1),
        'overexposed_ratio': round(over, 3),
        'underexposed_ratio': round(under, 3),
    }


def dhash_gray(gray, hash_size=8):
    """差值哈希（9×8 灰度比较左右相邻像素），返回整数。"""
    import numpy as np
    from PIL import Image
    a = np.asarray(gray, dtype=np.float32)
    im = Image.fromarray(a.astype('uint8'))
    im = im.resize((hash_size + 1, hash_size), Image.BILINEAR)
    d = np.asarray(im, dtype=np.float32)
    bits = (d[:, 1:] > d[:, :-1]).flatten()
    h = 0
    for b in bits:
        h = (h << 1) | int(bool(b))
    return h


def hamming(a, b):
    return bin(int(a) ^ int(b)).count('1')


def analyze_pil(im):
    """分析 PIL RGB 图像；返回质量字典（含 dhash）。"""
    from PIL import Image
    try:
        small = im.convert('L').resize((ANALYZE_W, ANALYZE_H), Image.BILINEAR)
    except Exception:
        small = im.resize((ANALYZE_W, ANALYZE_H))
        if small.mode != 'L':
            small = small.convert('L')
    import numpy as np
    arr = np.asarray(small, dtype=np.uint8)
    st = analyze_gray(arr)
    st['dhash'] = dhash_gray(arr)
    st['w'], st['h'] = im.size
    return st


def analyze_bgr(bgr):
    """分析 OpenCV BGR 帧（缩放到 480×360 计算）。"""
    import cv2
    import numpy as np
    small = cv2.resize(bgr, (ANALYZE_W, ANALYZE_H))
    g = cv2.cvtColor(small, cv2.COLOR_BGR2GRAY)
    st = analyze_gray(np.asarray(g, dtype=np.uint8))
    st['dhash'] = dhash_gray(g)
    st['w'], st['h'] = int(bgr.shape[1]), int(bgr.shape[0])
    return st


def quality_flags(st, min_sharpness=DEFAULT_MIN_SHARPNESS):
    """根据指标给出质量标签列表：blurry/overexposed/underexposed。"""
    flags = []
    if not st:
        return flags
    if float(st.get('sharpness', 0.0)) < float(min_sharpness):
        flags.append('blurry')
    if float(st.get('brightness', 0.0)) >= OVEREXPOSED_MEAN or float(st.get('overexposed_ratio', 0.0)) >= OVEREXPOSED_RATIO:
        flags.append('overexposed')
    if float(st.get('brightness', 128.0)) <= UNDEREXPOSED_MEAN or float(st.get('underexposed_ratio', 0.0)) >= UNDEREXPOSED_RATIO:
        flags.append('underexposed')
    return flags


def relative_blurry(st, median_sharp, min_sharpness=DEFAULT_MIN_SHARPNESS):
    """相对模糊判定：绝对阈值以下，或低于整体中位数的 12%。"""
    if not st:
        return False
    s = float(st.get('sharpness', 0.0))
    if s < float(min_sharpness):
        return True
    if median_sharp and median_sharp > 0 and s < float(median_sharp) * 0.12:
        return True
    return False


def fingerprint_duplicate(dhash_int, selected_hashes, min_hamming=8):
    """与已选帧 dhash 比较，过近视为重复视角。"""
    for h, _ in selected_hashes:
        if hamming(dhash_int, h) < min_hamming:
            return True
    return False


def video_frame_candidates(video_path, max_candidates=360):
    """读取视频并按固定步长采样候选帧；返回 (candidates, total_frames, fps)。
    candidates: [{idx, frame(bgr)}]；总帧数很多时仅保留最多 max_candidates 帧以控制内存。"""
    import cv2
    cap = cv2.VideoCapture(video_path)
    total = int(cap.get(cv2.CAP_PROP_FRAME_COUNT) or 0)
    fps = float(cap.get(cv2.CAP_PROP_FPS) or 0.0)
    if total <= 0:
        # 部分格式帧数未知：边读边采样
        frames = []
        while True:
            ok, fr = cap.read()
            if not ok:
                break
            frames.append(fr)
            if len(frames) > 6000:
                break
        cap.release()
        total = len(frames)
        if total <= 0:
            return [], 0, fps
        stride = max(1, int(math.ceil(total / float(max_candidates))))
        cands = [{'idx': i, 'frame': frames[i]} for i in range(0, total, stride)][:max_candidates]
        return cands, total, fps
    stride = max(1, int(math.ceil(total / float(max_candidates))))
    cands = []
    idx = 0
    while True:
        ok, fr = cap.read()
        if not ok:
            break
        if idx % stride == 0:
            cands.append({'idx': idx, 'frame': fr})
        idx += 1
        if len(cands) >= max_candidates:
            # 继续读取以得到真实可读帧数上限（最多再读一小段，避免无限开销）
            if idx > total + 5:
                break
    cap.release()
    return cands, max(idx, total), fps


def select_frames_smart(candidates, total_frames, target_n, min_sharpness=DEFAULT_MIN_SHARPNESS,
                        min_hash_hamming=8, min_time_gap_frac=0.02, log=print):
    """智能选帧：清晰度过滤 + 时间覆盖 + 感知哈希去重。

    返回 (selected, meta)：selected 为按时间排序的候选索引列表；meta 统计字典。
    """
    info = {'candidates': len(candidates), 'target': int(target_n), 'filtered_blurry': 0,
            'filtered_duplicate': 0, 'sharpness_median': 0.0}
    if not candidates:
        return [], info
    stats = []
    for c in candidates:
        try:
            st = analyze_bgr(c['frame'])
        except Exception:
            st = {'sharpness': 0.0, 'brightness': 128.0, 'dhash': 0, 'overexposed_ratio': 0.0, 'underexposed_ratio': 0.0}
        c['q'] = st
        stats.append(st)
    sharp_vals = sorted(s['sharpness'] for s in stats)
    med = sharp_vals[len(sharp_vals) // 2] if sharp_vals else 0.0
    info['sharpness_median'] = round(med, 2)
    eff_min = max(float(min_sharpness), med * 0.10)
    good = []
    for ci, c in enumerate(candidates):
        s = c['q']['sharpness']
        if s < eff_min:
            info['filtered_blurry'] += 1
            continue
        # 极端过曝帧也不适合重建
        if c['q']['overexposed_ratio'] > 0.65:
            info['filtered_blurry'] += 1
            continue
        good.append(ci)
    if len(good) < min(3, len(candidates)):
        # 宽松回退：按清晰度取前若干
        good = sorted(range(len(candidates)), key=lambda i: -candidates[i]['q']['sharpness'])[:max(target_n, 3)]
    target_n = max(1, min(int(target_n), len(good)))
    # 贪心：先覆盖时间槽，每槽取清晰度最高的；再按综合分补足到 target_n，并做哈希去重
    selected = []
    selected_hashes = []
    # 1) 时间分位槽：覆盖整个拍摄过程
    slots = []
    for k in range(target_n):
        lo = int(round((k + 0.05) * (len(candidates) - 1) / float(target_n)))
        hi = int(round((k + 0.95) * (len(candidates) - 1) / float(target_n)))
        if hi < lo:
            hi = lo
        slots.append((lo, hi))
    used = set()
    for lo, hi in slots:
        cand_in = [i for i in good if lo <= i <= hi and i not in used]
        if not cand_in:
            continue
        best = max(cand_in, key=lambda i: candidates[i]['q']['sharpness'])
        # 与已选帧查重（哈希太近且时间太近则跳过）
        dup = False
        for si in selected:
            gap = abs(best - si) / float(max(1, len(candidates) - 1))
            if gap < min_time_gap_frac and hamming(candidates[best]['q']['dhash'], candidates[si]['q']['dhash']) < min_hash_hamming:
                dup = True
                break
        if dup:
            info['filtered_duplicate'] += 1
            continue
        selected.append(best)
        used.add(best)
        selected_hashes.append((candidates[best]['q']['dhash'], best))
    # 2) 若不足 target_n，按（清晰度 + 时间距离 + 哈希距离）综合分补足
    if len(selected) < target_n:
        rem = [i for i in good if i not in used]
        sharp_max = max(candidates[i]['q']['sharpness'] for i in good) or 1.0
        while len(selected) < target_n and rem:
            best_i, best_score = None, -1e9
            for i in rem:
                q = candidates[i]['q']['sharpness'] / sharp_max
                tdist = min([abs(i - si) for si in selected], default=len(candidates)) / float(max(1, len(candidates)))
                hdist = min([hamming(candidates[i]['q']['dhash'], h) for h, _ in selected_hashes], default=64) / 64.0
                score = 0.55 * q + 0.30 * min(1.0, tdist * 4.0) + 0.15 * hdist
                if score > best_score:
                    best_score = score
                    best_i = i
            if best_i is None:
                break
            # 与已选帧完全重复（哈希 & 时间都很近）则丢弃
            too_close = any(abs(best_i - si) / float(max(1, len(candidates) - 1)) < min_time_gap_frac and
                            hamming(candidates[best_i]['q']['dhash'], h) < min_hash_hamming for h, si in selected_hashes)
            if too_close:
                info['filtered_duplicate'] += 1
                rem.remove(best_i)
                continue
            selected.append(best_i)
            selected_hashes.append((candidates[best_i]['q']['dhash'], best_i))
            rem.remove(best_i)
    selected.sort()
    return selected, info


def estimate_time_seconds(views, quality, has_target=True):
    """按视角数与质量档粗估各阶段耗时（秒），用于前端提示与管线报告。
    依据实测：8 视角快档约 187s；132 视角快档 SfM 约数分钟。
    """
    v = max(3, int(views or 0))
    tables = {
        'fast':     {'sfm_fixed': 25, 'sfm_per_view': 1.2, 'train_step': 0.026, 'steps': 6000},
        'standard': {'sfm_fixed': 25, 'sfm_per_view': 1.2, 'train_step': 0.030, 'steps': 18000},
        'high':     {'sfm_fixed': 25, 'sfm_per_view': 1.2, 'train_step': 0.040, 'steps': 30000},
    }
    t = tables.get(quality, tables['standard'])
    sfm = t['sfm_fixed'] + t['sfm_per_view'] * (v ** 1.35) / 2.0
    train = t['train_step'] * t['steps'] * (0.55 + 0.45 * min(2.5, v / 16.0))
    align = 6.0 if has_target else 3.0
    total = sfm + train + align + 8.0
    return {
        'views': v,
        'quality': quality if quality in tables else 'standard',
        'steps': t['steps'],
        'sfm_s': round(sfm, 1),
        'train_s': round(train, 1),
        'align_s': round(align, 1),
        'total_s': round(total, 1),
        'note': '粗估（按 6GB 显存 GPU / 单机桌面节点），实际耗时受视角重叠与磁盘影响',
    }
