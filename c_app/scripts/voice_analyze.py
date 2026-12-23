#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
声纹注册与说话人分离离线分析脚本（真实计算，无 mock）。

用法：
    python voice_analyze.py enroll  <wav文件>
    python voice_analyze.py analyze <wav文件> <profiles_json文件>

输出：
    一律向 stdout 输出一个 UTF-8 JSON 对象。
    失败时输出 {"ok":false,"error":"..."}，进程退出码非 0。

算法：
    - scipy.io.wavfile 读取 16-bit PCM WAV；非 16k 用 resample_poly 重采样，
      多声道按均值转单声道（输出统一 16k / int16）。
    - VAD：25ms 帧 / 10ms 帧移，短时能量 + 过零率，静音 300ms 合并，
      过滤 <0.5s 片段；长片段按 3s 窗、1.5s 帧移（50% 重叠）切分。
    - 帧特征：预加重(0.97)、Hamming、rfft、26 Mel 滤波器、log、DCT 取 13 维，
      加上对数能量与过零率，共 15 维；窗口内取均值/标准差 = 30 维，
      再做 L2 归一化。
    - 聚类：sklearn AgglomerativeClustering（平均链接，cosine 距离），
      先按余弦相似度阈值 0.75（距离 0.25）层次聚类；簇数 >6 时用轮廓系数
      在 2..6 中选优；最后按簇质心相似度 >=0.75 合并，避免同一人被切碎。
    - 输出每个说话人的质心（30 维）与每个分段的 16k/16bit WAV base64。
    - similarity = 归一化向量的余弦相似度，仅作候选，绝不表述为同一性结论。

依赖：numpy、scipy、scikit-learn（标准库之外）。
"""

import sys
import io
import json
import wave
import base64
import traceback

import numpy as np
from scipy.io import wavfile
from scipy.signal import resample_poly
from scipy.fftpack import dct
from sklearn.cluster import AgglomerativeClustering
from sklearn.metrics import silhouette_score

# ---------------------------------------------------------------------------
# 基础参数
# ---------------------------------------------------------------------------
SR_TARGET = 16000      # 统一采样率
FRAME_LEN = 400        # 25ms @ 16k
FRAME_HOP = 160        # 10ms @ 16k
NFFT = 512
N_MEL = 26
N_MFCC = 13
FEAT_DIM = (N_MFCC + 1 + 1) * 2   # 13 MFCC + 对数能量 + 过零率，均值+标准差 = 30

WIN_SEC = 3.0          # 长片段切窗长度
WIN_HOP_SEC = 1.5      # 窗帧移（50% 重叠）
MAX_MERGE_SEC = 30.0   # 合并后单段上限，便于 ASR
SIM_MERGE = 0.75       # 余弦相似度聚类阈值（距离 0.25）
SIM_CENTROID = 0.90    # 簇质心近似重复时的合并阈值
DIST_THRESHOLD = 1.0 - SIM_MERGE
MIN_SEG_SEC = 0.5      # 过滤过短语音
MAX_CLUSTERS = 6
# 30 维特征的逐维权重：c0 主要反映音量/信道，能量与过零率对身份贡献弱，
# 因此降低权重，避免余弦相似度被单一维度主导。
_FEAT_W15 = np.array([0.03] + [1.0] * 12 + [0.15, 0.15], dtype=np.float64)
_FEAT_W = np.concatenate([_FEAT_W15, _FEAT_W15])


def _fail(msg):
    """统一的失败输出。"""
    sys.stdout.write(json.dumps({"ok": False, "error": str(msg)}, ensure_ascii=False))
    sys.stdout.write("\n")
    sys.stdout.flush()


def _r6(v):
    return [round(float(x), 6) for x in np.asarray(v).ravel()]


def _disclaimer():
    return "声纹相似度仅为候选参考，需人工确认；不能作为同一性鉴定结论，也不能作为唯一证据。"


def _level(sim):
    """候选分级：只描述相似程度，不做同一性判断。"""
    if sim >= 0.80:
        return "高相似候选（需人工确认）"
    if sim >= 0.65:
        return "需人工复核"
    return "低相似"


# ---------------------------------------------------------------------------
# 读取与预处理
# ---------------------------------------------------------------------------
def read_wav_16k(path):
    """读取 WAV，要求 16-bit PCM；重采样到 16k，多声道转单声道。"""
    try:
        sr, data = wavfile.read(path)
    except Exception as e:
        raise ValueError("无法解析 WAV 文件：%s" % e)
    if data is None or data.size == 0:
        raise ValueError("WAV 为空")
    if data.dtype != np.int16:
        raise ValueError("仅支持 16-bit PCM WAV（当前 dtype=%s）" % data.dtype)
    if data.ndim > 1:
        # 多声道：先转 float64 求均值，再回到 int16
        mono = data.astype(np.float64).mean(axis=1)
    else:
        mono = data.astype(np.float64)
    if sr != SR_TARGET:
        # 用多项式重采样，避免 ffmpeg 依赖
        try:
            g = np.gcd(int(SR_TARGET), int(sr))
            up = int(SR_TARGET) // g
            down = int(sr) // g
            mono = resample_poly(mono, up, down)
        except Exception as e:
            raise ValueError("重采样失败（%s -> 16000）：%s" % (sr, e))
    mono = np.clip(np.round(mono), -32768, 32767).astype(np.int16)
    if mono.size < int(0.2 * SR_TARGET):
        raise ValueError("音频过短（需 >=0.2 秒）")
    return mono


def preemphasis(x):
    x = np.asarray(x, dtype=np.float64)
    if x.size == 0:
        return x
    return np.concatenate(([x[0]], x[1:] - 0.97 * x[:-1]))


def frame_signal(x, flen=FRAME_LEN, hop=FRAME_HOP):
    """分帧，返回 (帧数, flen) 的连续数组；不足一帧时零填充。"""
    x = np.asarray(x, dtype=np.float64)
    if x.size < flen:
        x = np.pad(x, (0, flen - x.size), mode="constant")
    n = 1 + (x.size - flen) // hop
    idx = np.arange(flen)[None, :] + hop * np.arange(n)[:, None]
    return x[idx]


def _iter_frames(x, flen, hop, chunk=2048):
    """分块产生帧，避免长音频一次性占用大量内存。"""
    x = np.asarray(x, dtype=np.float64)
    if x.size < flen:
        x = np.pad(x, (0, flen - x.size), mode="constant")
    n = 1 + (x.size - flen) // hop
    for s in range(0, n, chunk):
        e = min(n, s + chunk)
        idx = np.arange(flen)[None, :] + hop * np.arange(s, e)[:, None]
        yield x[idx]


def mel_filterbank(sr=SR_TARGET, nfft=NFFT, nfilt=N_MEL, fmin=20.0, fmax=8000.0):
    """标准三角 Mel 滤波器组，形状 (nfilt, nfft//2+1)。"""
    def hz2mel(f):
        return 2595.0 * np.log10(1.0 + f / 700.0)

    def mel2hz(m):
        return 700.0 * (10.0 ** (m / 2595.0) - 1.0)

    pts = mel2hz(np.linspace(hz2mel(fmin), hz2mel(fmax), nfilt + 2))
    bins = np.floor((nfft + 1) * pts / sr).astype(int)
    nbins = nfft // 2 + 1
    fb = np.zeros((nfilt, nbins), dtype=np.float64)
    for i in range(nfilt):
        l, c, r = bins[i], bins[i + 1], bins[i + 2]
        if c <= l or r <= c:
            continue
        for j in range(l, min(c, nbins)):
            fb[i, j] = (j - l) / float(c - l)
        for j in range(c, min(r, nbins)):
            fb[i, j] = (r - j) / float(r - c)
    # 归一化每个滤波器的带宽，减小高频能量偏低的影响
    for i in range(nfilt):
        ssum = fb[i].sum()
        if ssum > 0:
            fb[i] /= ssum
    return fb


_HAMMING = np.hamming(FRAME_LEN)
_MELFB = mel_filterbank()
_DCT_MAT = dct(np.eye(N_MEL), type=2, norm="ortho")[:N_MFCC]  # (13, 26)


def frame_features(seg):
    """
    单段音频的帧级特征，返回 (n_frames, 15)：
    13 维 MFCC + 对数能量 + 过零率。
    """
    seg = np.asarray(seg, dtype=np.float64)
    if seg.size < FRAME_LEN:
        seg = np.pad(seg, (0, FRAME_LEN - seg.size), mode="constant")
    raw = frame_signal(seg)
    xp = frame_signal(preemphasis(seg))
    spec = np.abs(np.fft.rfft(xp * _HAMMING, n=NFFT)) ** 2          # (n, 257)
    mel = np.maximum(spec @ _MELFB.T, 1e-10)                        # (n, 26)
    logmel = np.log(mel)
    mfcc = logmel @ _DCT_MAT.T                                      # (n, 13)
    log_e = np.log(np.mean(raw * raw, axis=1) + 1e-10)[:, None]     # (n, 1)
    sign = np.signbit(raw)
    zcr = np.mean(np.abs(np.diff(sign.astype(np.float32), axis=1)), axis=1)[:, None]
    return np.concatenate([mfcc, log_e, zcr], axis=1)


def _l2(v):
    v = np.asarray(v, dtype=np.float64).ravel()
    n = np.linalg.norm(v)
    if not np.isfinite(n) or n < 1e-10:
        return np.zeros_like(v)
    return v / n


def window_feature(x16, start, end):
    """3s 窗口特征：帧特征的均值+标准差，逐维加权后 L2 归一化（30 维）。"""
    a = max(0, int(round(start * SR_TARGET)))
    b = min(len(x16), int(round(end * SR_TARGET)))
    if b - a < int(0.1 * SR_TARGET):
        b = min(len(x16), a + int(0.1 * SR_TARGET))
    seg = x16[a:b].astype(np.float64)
    ff = frame_features(seg)
    feat = np.concatenate([ff.mean(axis=0), ff.std(axis=0)])
    if feat.size != FEAT_DIM:
        raise ValueError("特征维度异常：%d" % feat.size)
    return _l2(feat * _FEAT_W)


# ---------------------------------------------------------------------------
# VAD
# ---------------------------------------------------------------------------
def vad_segments(x16):
    """
    基于短时能量 + 过零率的 VAD。
    返回 [(start_sec, end_sec), ...]，已合并 300ms 静音并过滤 <0.5s。
    """
    x = x16.astype(np.float64)
    energies = []
    zcrs = []
    for fr in _iter_frames(x, FRAME_LEN, FRAME_HOP):
        energies.append(np.mean(fr * fr, axis=1))
        sign = np.signbit(fr)
        zcrs.append(np.mean(np.abs(np.diff(sign.astype(np.float32), axis=1)), axis=1))
    if not energies:
        return []
    e = np.concatenate(energies)
    z = np.concatenate(zcrs)

    noise = float(np.percentile(e, 15))
    high = float(np.percentile(e, 90))
    # 无明显静音（高/低分位比接近）时，按相对峰值取阈值；
    # 否则使用“底噪 4 倍”与“峰值 3%”的较大者。
    if high <= noise * 4.0 or noise <= 0.0:
        thr = max(high * 0.10, 1e-7)
    else:
        thr = max(noise * 4.0, high * 0.03, 1e-7)
    active = (e > thr) & (z < 0.60)
    if active.mean() < 0.02:
        # 过于激进时退化为纯能量判定
        active = e > thr

    # 5 帧平滑，去掉毛刺
    kernel = np.ones(5, dtype=np.float64) / 5.0
    smooth = np.convolve(active.astype(np.float64), kernel, mode="same")
    active = smooth > 0.4

    # 连续段
    runs = []
    i = 0
    n = active.size
    while i < n:
        if not active[i]:
            i += 1
            continue
        j = i
        while j + 1 < n and active[j + 1]:
            j += 1
        runs.append((i, j))
        i = j + 1

    # 合并短静音（<=300ms 即 30 帧）
    merged = []
    for s, e2 in runs:
        if merged and s - merged[-1][1] <= 30:
            merged[-1] = (merged[-1][0], e2)
        else:
            merged.append((s, e2))

    dur = len(x) / float(SR_TARGET)
    segs = []
    for s, e2 in merged:
        t0 = s * FRAME_HOP / float(SR_TARGET)
        t1 = min(dur, (e2 * FRAME_HOP + FRAME_LEN) / float(SR_TARGET))
        if t1 - t0 >= MIN_SEG_SEC:
            segs.append((t0, t1))
    return segs


def windows_from_segments(segs, dur):
    """长片段按 3s / 1.5s 重叠切窗；短片段整体作为一个窗口。"""
    out = []
    for s, e in segs:
        s = max(0.0, s)
        e = min(dur, e)
        if e - s <= WIN_SEC + 0.25:
            out.append((s, e))
            continue
        t = s
        while t + WIN_SEC < e - 0.05:
            out.append((t, t + WIN_SEC))
            t += WIN_HOP_SEC
        last = (max(s, e - WIN_SEC), e)
        if not out or abs(out[-1][0] - last[0]) > 1e-6 or abs(out[-1][1] - last[1]) > 1e-6:
            out.append(last)
    # 去重并排序
    uniq = []
    for w in sorted(out, key=lambda a: (a[0], a[1])):
        if uniq and abs(w[0] - uniq[-1][0]) < 1e-6 and abs(w[1] - uniq[-1][1]) < 1e-6:
            continue
        uniq.append(w)
    return uniq


# ---------------------------------------------------------------------------
# 聚类
# ---------------------------------------------------------------------------
def cluster_windows(F):
    """
    对窗口特征聚类。返回每个窗口的簇标签（int 数组）。
    F: (n, 30) 已 L2 归一化。

    策略（对应接口约定）：
      1) n==1 直接单簇；n==2 用 cosine 相似度阈值 0.75 判定是否同人；
      2) n>=3 时用轮廓系数在 2..min(6,n-1) 选最优簇数；
      3) 轮廓最优分数过低（<0.10，说明结构不清晰）时，退回
         cosine 阈值 0.75 的层次聚类；
      4) 最后把质心相似度 >=0.90 的近似重复簇合并，避免同一人被切碎。
    """
    n = len(F)
    if n <= 1:
        return np.zeros(n, dtype=int)

    sim = np.clip(F @ F.T, -1.0, 1.0)
    dist = 1.0 - sim
    dist = np.clip(dist, 0.0, 2.0)
    np.fill_diagonal(dist, 0.0)
    dist = (dist + dist.T) / 2.0

    if n == 2:
        if float(sim[0, 1]) >= SIM_MERGE:
            labels = np.zeros(2, dtype=int)
        else:
            labels = np.array([0, 1], dtype=int)
    else:
        best = None
        max_k = min(MAX_CLUSTERS, n - 1)
        for kk in range(2, max_k + 1):
            try:
                lab = AgglomerativeClustering(
                    n_clusters=kk, metric="precomputed", linkage="average"
                ).fit_predict(dist)
                if len(set(int(v) for v in lab)) < 2:
                    continue
                sil = float(silhouette_score(dist, lab, metric="precomputed"))
                if best is None or sil > best[0]:
                    best = (sil, lab)
            except Exception:
                continue
        if best is not None and best[0] >= 0.10:
            labels = best[1]
        else:
            # 退回余弦阈值层次聚类
            try:
                labels = AgglomerativeClustering(
                    n_clusters=None,
                    distance_threshold=DIST_THRESHOLD,
                    metric="precomputed",
                    linkage="average",
                ).fit_predict(dist)
            except Exception:
                labels = np.zeros(n, dtype=int)

    # 质心近似重复（>=0.90）的簇合并（union-find）
    uniq = sorted(set(int(v) for v in labels))
    idx = {u: i for i, u in enumerate(uniq)}
    cents = [_l2(F[labels == u].mean(axis=0)) for u in uniq]
    parent = list(range(len(uniq)))

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    def union(a, b):
        ra, rb = find(a), find(b)
        if ra != rb:
            parent[rb] = ra

    for i in range(len(cents)):
        for j in range(i + 1, len(cents)):
            if float(cents[i] @ cents[j]) >= SIM_CENTROID:
                union(i, j)

    remap = {}
    out = np.zeros(n, dtype=int)
    for u in uniq:
        r = find(idx[u])
        if r not in remap:
            remap[r] = len(remap)
        out[labels == u] = remap[r]
    return out


# ---------------------------------------------------------------------------
# 分段 WAV
# ---------------------------------------------------------------------------
def wav_b64(x16, start, end):
    a = max(0, int(round(start * SR_TARGET)))
    b = min(len(x16), int(round(end * SR_TARGET)))
    if b <= a:
        return ""
    pcm = np.clip(x16[a:b], -32768, 32767).astype("<i2")
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SR_TARGET)
        w.writeframes(pcm.tobytes())
    return base64.b64encode(buf.getvalue()).decode("ascii")


# ---------------------------------------------------------------------------
# enroll / analyze
# ---------------------------------------------------------------------------
def do_enroll(wav_path):
    x16 = read_wav_16k(wav_path)
    dur = len(x16) / float(SR_TARGET)
    segs = vad_segments(x16)
    if not segs:
        raise ValueError("未检测到有效语音（VAD 结果为空）")
    wins = windows_from_segments(segs, dur)
    if not wins:
        raise ValueError("未得到可用分析窗口")
    feats = [window_feature(x16, s, e) for (s, e) in wins]
    F = np.asarray(feats, dtype=np.float64)
    emb = _l2(F.mean(axis=0))
    voiced = sum(e - s for (s, e) in segs)
    return {
        "ok": True,
        "embedding": _r6(emb),
        "dim": int(emb.size),
        "duration": round(dur, 3),
        "voiced_seconds": round(voiced, 3),
        "windows": int(len(wins)),
        "sample_rate": SR_TARGET,
        "disclaimer": _disclaimer(),
    }


def _load_profiles(path):
    with open(path, "r", encoding="utf-8") as f:
        raw = json.load(f)
    if isinstance(raw, dict):
        raw = raw.get("profiles", [])
    if not isinstance(raw, list):
        raw = []
    profiles = []
    for p in raw:
        if not isinstance(p, dict):
            continue
        emb = p.get("embedding")
        if emb is None:
            # 兼容直接保存 embedding_json 字符串的情况
            s = p.get("embedding_json")
            if isinstance(s, str):
                try:
                    emb = json.loads(s)
                except Exception:
                    emb = None
        if not isinstance(emb, (list, tuple)):
            continue
        try:
            v = np.asarray(emb, dtype=np.float64).ravel()
        except Exception:
            continue
        if v.size != FEAT_DIM or not np.all(np.isfinite(v)):
            continue
        profiles.append({
            "id": str(p.get("id", "")),
            "person_id": str(p.get("person_id", "")),
            "name": str(p.get("name", "")),
            "embedding": _l2(v),
        })
    return profiles


def _merge_windows_into_segments(wins, labels):
    """把相邻同簇窗口合并为连续段，单段上限 MAX_MERGE_SEC。"""
    segs = []
    for lab in sorted(set(int(v) for v in labels)):
        ws = sorted([w for w, l in zip(wins, labels) if int(l) == lab],
                    key=lambda a: (a[0], a[1]))
        cur = None
        for s, e in ws:
            if cur is None:
                cur = [s, e]
                continue
            if s <= cur[1] + 0.05 and (max(cur[1], e) - cur[0]) <= MAX_MERGE_SEC + 0.01:
                cur[1] = max(cur[1], e)
            else:
                segs.append((lab, cur[0], cur[1]))
                cur = [s, e]
        if cur is not None:
            segs.append((lab, cur[0], cur[1]))
    segs.sort(key=lambda a: (a[1], a[2]))
    return segs


def do_analyze(wav_path, profiles_path):
    x16 = read_wav_16k(wav_path)
    dur = len(x16) / float(SR_TARGET)
    profiles = _load_profiles(profiles_path)
    segs = vad_segments(x16)
    if not segs:
        raise ValueError("未检测到有效语音（VAD 结果为空）")
    wins = windows_from_segments(segs, dur)
    if not wins:
        raise ValueError("未得到可用分析窗口")

    F = np.asarray([window_feature(x16, s, e) for (s, e) in wins], dtype=np.float64)
    labels = cluster_windows(F)

    # 稳定编号：按该簇最早出现时间排序
    order = []
    for lab in set(int(v) for v in labels):
        first = min(wins[i][0] for i in range(len(wins)) if int(labels[i]) == lab)
        order.append((first, lab))
    order.sort()
    lab_to_speaker = {lab: "S%d" % (i + 1) for i, (_, lab) in enumerate(order)}

    speakers = []
    matches = []
    for _, lab in order:
        name = lab_to_speaker[lab]
        member_idx = [i for i in range(len(wins)) if int(labels[i]) == lab]
        cent = _l2(F[member_idx].mean(axis=0))

        seg_list = []
        for (l2, s, e) in _merge_windows_into_segments(wins, labels):
            if l2 != lab:
                continue
            seg_list.append({
                "start": round(float(s), 3),
                "end": round(float(e), 3),
                "wav": wav_b64(x16, s, e),
            })

        speakers.append({
            "speaker": name,
            "centroid": _r6(cent),
            "windows": int(len(member_idx)),
            "segments": seg_list,
        })

        # 与该说话人质心最相似的注册档案（只输出相似度候选）
        best = None
        for p in profiles:
            sim = float(cent @ p["embedding"])
            if best is None or sim > best[2]:
                best = (p["id"], p["person_id"], sim, p["name"])
        if best is not None:
            matches.append({
                "speaker": name,
                "profile_id": best[0],
                "person_id": best[1],
                "name": best[3],
                "similarity": round(best[2], 6),
                "level": _level(best[2]),
            })

    return {
        "ok": True,
        "duration": round(dur, 3),
        "sample_rate": SR_TARGET,
        "profiles": int(len(profiles)),
        "speakers": speakers,
        "matches": matches,
        "disclaimer": _disclaimer(),
    }


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------
def main(argv):
    if len(argv) < 3:
        _fail("用法：voice_analyze.py enroll <wav> | analyze <wav> <profiles_json>")
        return 2
    mode = argv[1].lower()
    try:
        if mode == "enroll":
            res = do_enroll(argv[2])
        elif mode == "analyze":
            if len(argv) < 4:
                _fail("analyze 需要 profiles_json 文件参数")
                return 2
            res = do_analyze(argv[2], argv[3])
        else:
            _fail("未知模式：%s" % mode)
            return 2
    except Exception as e:
        traceback.print_exc(file=sys.stderr)
        _fail("%s: %s" % (type(e).__name__, e))
        return 1
    sys.stdout.write(json.dumps(res, ensure_ascii=False))
    sys.stdout.write("\n")
    sys.stdout.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
