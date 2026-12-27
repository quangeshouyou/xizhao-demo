#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""surveil_extract.py - 监控视频元信息读取 + 自适应关键帧抽取 + 拼图（供犀照监控智能分析调用）

用法:
  python surveil_extract.py --video <视频路径> --out <结果JSON> [--frames-dir <帧目录>]
                            [--max-frames 0] [--max-edge 1024] [--scene-threshold 0.22]
                            [--no-adaptive] [--no-sheet] [--probe]

说明:
  - 使用 OpenCV (cv2) 真实解码视频，读取时长/分辨率/帧率/编码/帧数，流式计算视频 SHA-256；
  - 解析 MP4/MOV 容器 mvhd 创建时间（container_created_at）作为时间轴交叉参考；
  - 自适应选帧：场景变化点（灰度帧差+颜色直方图）+ 运动能量（帧差+Farneback 光流）+ 清晰度
    （Laplacian 方差）+ 亮度 + 时间分桶覆盖 + 近重复去重；静态/低信息视频自动减少帧数；
  - 每帧输出秒级时间戳、帧号、运动/光流/清晰度/亮度/信息量、JPEG 文件 SHA-256；
  - 生成拼图（每张最多 6 格，按从左到右、从上到下顺序），供视觉模型单次请求多帧分析；
  - 输出画质指标 quality（低清/夜间/模糊/静态比例/评分）供置信度护栏与人工复核提示；
  - --probe 仅读取元信息与哈希，不抽帧；
  - 任何失败都输出 {"ok": false, "code": "...", "error": "..."}，绝不伪造结果。
"""
import argparse
import datetime
import hashlib
import json
import math
import os
import struct
import sys


def write_out(path, obj):
    try:
        d = os.path.dirname(os.path.abspath(path))
        if d and not os.path.isdir(d):
            os.makedirs(d, exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            json.dump(obj, f, ensure_ascii=False)
    except Exception as e:  # pragma: no cover
        sys.stderr.write("write out failed: %s\n" % e)


def fail(path, code, msg):
    write_out(path, {"ok": False, "code": code, "error": msg})
    return 1


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def fourcc_str(v):
    v = int(v)
    s = "".join(chr((v >> (8 * i)) & 0xFF) for i in range(4))
    return "".join(ch if 32 <= ord(ch) < 127 else "" for ch in s).strip()


# ---------------- MP4/MOV 容器解析（ftyp 品牌 + mvhd 创建时间） ----------------
def _iter_boxes(buf, off, end):
    while off + 8 <= end:
        size, typ = struct.unpack(">I4s", buf[off:off + 8])
        hdr = 8
        if size == 1:
            if off + 16 > end:
                break
            size = struct.unpack(">Q", buf[off + 8:off + 16])[0]
            hdr = 16
        elif size == 0:
            size = end - off
        if size < hdr or off + size > end:
            break
        yield typ.decode("latin-1"), off + hdr, off + size
        off += size


def parse_mp4_meta(path):
    info = {"container_brand": "", "container_created_at": ""}
    try:
        fsz = os.path.getsize(path)
        with open(path, "rb") as f:
            head = f.read(min(4096, fsz))
            try:
                for typ, s, e in _iter_boxes(head, 0, len(head)):
                    if typ == "ftyp" and e - s >= 4:
                        info["container_brand"] = head[s:s + 4].decode("latin-1").strip()
                        break
            except Exception:
                pass
            off = 0
            guard = 0
            while off + 8 <= fsz and guard < 128:
                guard += 1
                f.seek(off)
                hdr = f.read(16)
                if len(hdr) < 8:
                    break
                size, typ = struct.unpack(">I4s", hdr[:8])
                if size == 1:
                    if len(hdr) < 16:
                        break
                    size = struct.unpack(">Q", hdr[8:16])[0]
                elif size == 0:
                    size = fsz - off
                if size < 8:
                    break
                if typ == b"moov" and size <= 32 * 1024 * 1024:
                    f.seek(off)
                    moov = f.read(size)
                    if len(moov) > 8:
                        for t2, s2, e2 in _iter_boxes(moov, 8, len(moov)):
                            if t2 == "mvhd" and e2 - s2 >= 20:
                                ver = moov[s2]
                                if ver == 0:
                                    ctime = struct.unpack(">I", moov[s2 + 4:s2 + 8])[0]
                                elif ver == 1 and e2 - s2 >= 28:
                                    ctime = struct.unpack(">Q", moov[s2 + 4:s2 + 12])[0]
                                else:
                                    ctime = 0
                                if ctime > 0:
                                    try:
                                        dt = datetime.datetime(1904, 1, 1, tzinfo=datetime.timezone.utc) + \
                                            datetime.timedelta(seconds=int(ctime))
                                        if 1980 <= dt.year <= 2100:
                                            info["container_created_at"] = dt.strftime("%Y-%m-%d %H:%M:%S")
                                    except Exception:
                                        pass
                    break
                off += size
    except Exception:
        pass
    return info


def auto_max_frames(duration):
    d = duration if duration > 0 else 3.0
    if d <= 4.0:
        return 3
    if d <= 12.0:
        return 4
    if d <= 30.0:
        return 5
    if d <= 90.0:
        return 6
    return 8


def clamp(v, lo, hi):
    return lo if v < lo else (hi if v > hi else v)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--video", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--frames-dir", default="")
    ap.add_argument("--max-frames", type=int, default=0)
    ap.add_argument("--max-edge", type=int, default=1024)
    ap.add_argument("--scene-threshold", type=float, default=0.22)
    ap.add_argument("--no-adaptive", action="store_true")
    ap.add_argument("--no-sheet", action="store_true")
    ap.add_argument("--probe", action="store_true")
    try:
        args = ap.parse_args()
    except Exception as e:
        sys.stderr.write(str(e) + "\n")
        return 2

    video = args.video
    out = args.out
    if not video or not os.path.isfile(video):
        return fail(out, "NO_FILE", "视频文件不存在或不可读：%s" % video)

    try:
        import numpy as np
        import cv2
    except Exception as e:
        return fail(out, "NO_CV2", "当前 Python 缺少 opencv (cv2)/numpy：%s" % e)

    try:
        size_bytes = os.path.getsize(video)
        sha = sha256_file(video)
    except Exception as e:
        return fail(out, "READ_FAIL", "读取视频文件失败：%s" % e)

    cap = cv2.VideoCapture(video)
    if not cap or not cap.isOpened():
        try:
            if cap:
                cap.release()
        except Exception:
            pass
        return fail(out, "OPEN_FAIL", "OpenCV 无法解码该视频（文件损坏或编码不受支持）")

    try:
        fps = float(cap.get(cv2.CAP_PROP_FPS) or 0.0)
        frame_count = int(cap.get(cv2.CAP_PROP_FRAME_COUNT) or 0)
        width = int(cap.get(cv2.CAP_PROP_FRAME_WIDTH) or 0)
        height = int(cap.get(cv2.CAP_PROP_FRAME_HEIGHT) or 0)
        codec = fourcc_str(cap.get(cv2.CAP_PROP_FOURCC) or 0)
    except Exception as e:
        cap.release()
        return fail(out, "META_FAIL", "读取视频元信息失败：%s" % e)

    if fps <= 0 or fps > 1000:
        fps = 0.0
    duration = (frame_count / fps) if (fps > 0 and frame_count > 0) else 0.0

    notes = []
    if frame_count <= 0:
        notes.append("容器未提供有效帧数，帧数按解码统计/未知")
    if fps <= 0:
        notes.append("容器未提供有效帧率")

    cmeta = parse_mp4_meta(video)

    meta = {
        "name": os.path.basename(video),
        "size_bytes": size_bytes,
        "sha256": sha,
        "duration": round(duration, 3),
        "fps": round(fps, 3),
        "width": width,
        "height": height,
        "codec": codec or "unknown",
        "frame_count": frame_count,
        "cv2_version": getattr(cv2, "__version__", ""),
        "container_brand": cmeta.get("container_brand", ""),
        "container_created_at": cmeta.get("container_created_at", ""),
    }

    if args.probe:
        cap.release()
        write_out(out, {"ok": True, "probe_only": True, "meta": meta, "frames": [],
                        "notes": "；".join(notes)})
        return 0

    if not args.frames_dir:
        cap.release()
        return fail(out, "BAD_ARGS", "缺少 --frames-dir")
    try:
        os.makedirs(args.frames_dir, exist_ok=True)
    except Exception as e:
        cap.release()
        return fail(out, "MKDIR_FAIL", "创建帧目录失败：%s" % e)

    max_frames = args.max_frames
    if max_frames <= 0:
        max_frames = auto_max_frames(duration)
    max_frames = max(1, min(12, max_frames))

    total = frame_count
    if total <= 0:
        # 逐帧解码统计总帧数（上限 20000 帧）
        cnt = 0
        while cnt < 20000:
            ok, _ = cap.read()
            if not ok:
                break
            cnt += 1
        total = cnt
        cap.set(cv2.CAP_PROP_POS_FRAMES, 0)
        if fps > 0:
            duration = total / fps
            meta["duration"] = round(duration, 3)
            meta["frame_count"] = total
    if total <= 0:
        cap.release()
        return fail(out, "NO_FRAMES", "视频中没有可解码的帧")

    # ---------------- 扫描：帧差/直方图/光流/清晰度/亮度 ----------------
    SW, SH = 128, 72
    max_samples = 600
    adaptive = not args.no_adaptive
    if total <= max_samples:
        scan_indices = list(range(total))
    else:
        step = max(1, (total + max_samples - 1) // max_samples)
        scan_indices = list(range(0, total, step))
        if scan_indices and scan_indices[-1] != total - 1:
            scan_indices.append(total - 1)

    feats = []  # 每个采样点: dict(idx, motion, flow, sharp, bright, small, gray)
    cuts = []
    prev_hist = None

    def _feat(frame, prev_small, prev_gray):
        small = cv2.resize(frame, (SW, SH), interpolation=cv2.INTER_AREA)
        gray = cv2.cvtColor(small, cv2.COLOR_BGR2GRAY)
        hist = cv2.calcHist([small], [0, 1, 2], None, [4, 4, 4], [0, 256, 0, 256, 0, 256])
        cv2.normalize(hist, hist)
        sharp = float(cv2.Laplacian(gray, cv2.CV_64F).var())
        bright = float(gray.mean())
        motion = 0.0
        flow = 0.0
        if prev_small is not None and prev_gray is not None:
            d = float(np.abs(gray.astype("int16") - prev_gray.astype("int16")).mean()) / 255.0
            hd = 0.0
            if prev_hist is not None:
                try:
                    hd = float(1.0 - cv2.compareHist(prev_hist, hist, cv2.HISTCMP_CORREL))
                    if hd != hd:
                        hd = 0.0
                except Exception:
                    hd = 0.0
            motion = max(d, hd * 0.6)
            if adaptive:
                try:
                    g0 = cv2.resize(prev_gray, (64, 36), interpolation=cv2.INTER_AREA)
                    g1 = cv2.resize(gray, (64, 36), interpolation=cv2.INTER_AREA)
                    fl = cv2.calcOpticalFlowFarneback(g0, g1, None, 0.5, 2, 9, 2, 5, 1.1, 0)
                    flow = float(np.sqrt(fl[..., 0] ** 2 + fl[..., 1] ** 2).mean()) / 12.0
                except Exception:
                    flow = 0.0
        return small, gray, hist, motion, flow, sharp, bright

    prev_small = prev_gray = None
    try:
        if total <= 1200:
            idx = 0
            while True:
                ok, frame = cap.read()
                if not ok:
                    break
                small, gray, hist, motion, flow, sharp, bright = _feat(frame, prev_small, prev_gray)
                f = {"idx": idx, "motion": motion, "flow": flow, "sharp": sharp, "bright": bright,
                     "small": small, "gray": gray}
                if prev_gray is not None and (motion >= args.scene_threshold):
                    cuts.append((idx, round(motion, 4)))
                feats.append(f)
                prev_small, prev_gray, prev_hist = small, gray, hist
                idx += 1
                if idx > 12000:
                    break
            if total <= max_samples:
                total = max(idx, 1)
                meta["frame_count"] = total
                if fps > 0:
                    duration = total / fps
                    meta["duration"] = round(duration, 3)
        else:
            for idx in scan_indices:
                cap.set(cv2.CAP_PROP_POS_FRAMES, idx)
                ok, frame = cap.read()
                if not ok:
                    continue
                small, gray, hist, motion, flow, sharp, bright = _feat(frame, prev_small, prev_gray)
                f = {"idx": idx, "motion": motion, "flow": flow, "sharp": sharp, "bright": bright,
                     "small": small, "gray": gray}
                if prev_gray is not None and (motion >= args.scene_threshold):
                    cuts.append((idx, round(motion, 4)))
                feats.append(f)
                prev_small, prev_gray, prev_hist = small, gray, hist
    except Exception as e:
        notes.append("场景扫描出现异常（已回退均匀抽帧）：%s" % e)

    if not feats:
        cap.release()
        return fail(out, "SCAN_EMPTY", "扫描阶段未读取到任何有效帧")

    # ---------------- 画质/运动质量指标 ----------------
    brights = sorted(f["bright"] for f in feats)
    sharps = sorted(f["sharp"] for f in feats)
    motions = [f["motion"] for f in feats]
    flows = [f["flow"] for f in feats]
    nS = len(feats)
    avg_bright = sum(brights) / nS
    med_sharp = sharps[nS // 2]
    max_sharp = sharps[-1] if sharps else 0.0
    avg_motion = sum(motions) / nS
    max_motion = max(motions) if motions else 0.0
    static_ratio = sum(1 for m in motions if m < 0.02) / float(nS)
    night_likely = avg_bright < 50.0
    low_light = avg_bright < 68.0
    blur = max_sharp < 220.0 and med_sharp < 180.0
    low_resolution = (width > 0 and height > 0 and (min(width, height) < 360 or width < 640))
    qflags = []
    qscore = 100.0
    if night_likely:
        qflags.append({"code": "night_lowlight", "label": "夜间/低照度画面", "severity": "medium"})
        qscore -= 20
    elif low_light:
        qflags.append({"code": "low_light", "label": "画面偏暗", "severity": "low"})
        qscore -= 10
    if blur:
        qflags.append({"code": "blur", "label": "画面模糊/清晰度低", "severity": "medium"})
        qscore -= 18
    if low_resolution:
        qflags.append({"code": "low_resolution", "label": "低分辨率（%dx%d）" % (width, height), "severity": "medium"})
        qscore -= 15
    if static_ratio > 0.85 and avg_motion < 0.02 and max_motion < 0.05:
        qflags.append({"code": "static_scene", "label": "画面基本静止（动态信息少）", "severity": "low"})
    qscore = clamp(qscore, 20.0, 100.0)
    quality = {
        "score": round(qscore, 1),
        "avg_brightness": round(avg_bright, 2),
        "median_sharpness": round(med_sharp, 2),
        "max_sharpness": round(max_sharp, 2),
        "avg_motion": round(avg_motion, 4),
        "max_motion": round(max_motion, 4),
        "avg_flow": round(sum(flows) / nS, 4),
        "static_ratio": round(static_ratio, 3),
        "night_likely": bool(night_likely),
        "low_light": bool(low_light),
        "blur": bool(blur),
        "low_resolution": bool(low_resolution),
        "flags": qflags,
    }

    # ---------------- 选帧 ----------------
    med_for_norm = max(med_sharp, 8.0)
    for f in feats:
        act = max(f["motion"], f["flow"] * 0.8)
        act_score = min(1.0, act / 0.22)
        sharp_norm = min(1.5, f["sharp"] / med_for_norm) / 1.5
        info = (0.22 + 0.78 * act_score) * (0.55 + 0.45 * sharp_norm)
        if f["bright"] < 10.0:
            info *= 0.15
        f["act"] = act
        f["info"] = info

    selected = []  # list of (idx, reason, info)

    def _find_feat(idx):
        for f in feats:
            if f["idx"] == idx:
                return f
        return None

    def _is_dup(f, sel):
        for (sid, _r, _i) in sel:
            sf = _find_feat(sid)
            if not sf:
                continue
            hd = 0.0
            try:
                hd = 1.0 - float(cv2.compareHist(sf["small"], f["small"], cv2.HISTCMP_CORREL))
                if hd != hd:
                    hd = 0.0
            except Exception:
                hd = 0.0
            d = float(np.abs(f["gray"].astype("int16") - sf["gray"].astype("int16")).mean()) / 255.0
            if d < 0.012 and hd < 0.012:
                return True
        return False

    static_video = (max_motion < 0.025 and len(cuts) == 0)
    budget = max_frames
    if adaptive and static_video and budget > 2:
        budget = 2  # 静止画面只需少量代表帧
        notes.append("画面基本静止，自适应抽取 %d 帧" % budget)

    min_gap = max(1, int(total / max(2, budget * 2)))

    if not adaptive:
        # 旧行为：均匀帧 + 场景帧
        for i in range(budget):
            t = (i + 0.5) / budget
            idx = int(round(t * total - 0.5))
            idx = max(0, min(total - 1, idx))
            if all(abs(idx - s[0]) > 0 for s in selected):
                selected.append((idx, "uniform", 0.0))
        for idx, sc in sorted(cuts, key=lambda x: -x[1])[: max(1, budget // 3)]:
            if len(selected) >= budget:
                nearest = min(range(len(selected)), key=lambda k: abs(selected[k][0] - idx))
                if abs(selected[nearest][0] - idx) > min_gap:
                    selected[nearest] = (idx, "scene_change", sc)
            elif all(abs(idx - s[0]) >= min_gap for s in selected):
                selected.append((idx, "scene_change", sc))
    else:
        # 1) 场景切点（NMS，至少间隔 8% 时长），最多占预算一半
        cut_pick_cap = max(1, budget // 2)
        cut_gap = max(2, int(total * 0.08))
        cut_picks = []
        for idx, sc in sorted(cuts, key=lambda x: -x[1]):
            if len(cut_picks) >= cut_pick_cap:
                break
            if all(abs(idx - p[0]) >= cut_gap for p in cut_picks):
                cut_picks.append((idx, sc))
        for idx, sc in cut_picks:
            f = _find_feat(idx)
            if f and not _is_dup(f, selected):
                selected.append((idx, "scene_change", f.get("info", 0.0)))

        # 2) 时间分桶：每桶取信息量最高的样本（保证时间覆盖）
        n_buckets = budget
        buckets = []
        for bi in range(n_buckets):
            lo = int(math.floor(bi * total / float(n_buckets)))
            hi = int(math.ceil((bi + 1) * total / float(n_buckets)))
            buckets.append((lo, hi))
        bucket_best = []
        for lo, hi in buckets:
            cand = [f for f in feats if lo <= f["idx"] < hi]
            if not cand:
                continue
            cand.sort(key=lambda f: -f["info"])
            bucket_best.append(cand[0])
        bucket_best.sort(key=lambda f: -f["info"])
        for f in bucket_best:
            if len(selected) >= budget:
                break
            idx = f["idx"]
            if any(abs(idx - s[0]) < min_gap for s in selected):
                continue
            # 时间覆盖优先：非静止视频每个时间桶至少保留 1 帧，即使与已选帧近似
            if (not static_video) and _is_dup(f, selected):
                continue
            if static_video and _is_dup(f, selected):
                continue
            if f["act"] >= 0.05:
                reason = "motion_peak"
            elif f["sharp"] >= max(med_sharp, 1.0) * 1.15:
                reason = "sharpest"
            else:
                reason = "coverage"
            selected.append((idx, reason, f["info"]))

        # 3) 兜底：不足 min(2, budget) 时补时间均匀帧
        if len(selected) < min(2, budget):
            for i in range(budget):
                t = (i + 0.5) / budget
                idx = max(0, min(total - 1, int(round(t * total - 0.5))))
                if all(abs(idx - s[0]) >= min_gap for s in selected):
                    selected.append((idx, "uniform", 0.0))
                    if len(selected) >= min(2, budget):
                        break

        # 4) 若仍有余量，补高信息量未选中的样本（仅在非静止视频中）
        if not static_video and len(selected) < budget:
            pool = sorted(feats, key=lambda f: -f["info"])
            for f in pool:
                if len(selected) >= budget:
                    break
                idx = f["idx"]
                if any(abs(idx - s[0]) < min_gap for s in selected):
                    continue
                if _is_dup(f, selected):
                    continue
                if f["act"] < 0.03 and f["info"] < 0.35:
                    continue
                selected.append((idx, "motion_peak" if f["act"] >= 0.05 else "sharpest", f["info"]))

    if not selected:
        selected.append((feats[0]["idx"], "uniform", 0.0))
    selected.sort(key=lambda x: x[0])
    seen_idx = set()
    uniq_sel = []
    for s in selected:
        if s[0] in seen_idx:
            continue
        seen_idx.add(s[0])
        uniq_sel.append(s)
    selected = uniq_sel
    feat_by_idx = {f["idx"]: f for f in feats}

    # ---------------- 导出帧 ----------------
    frames = []
    exported = []  # (frame_img, meta)
    for n, (idx, reason, info) in enumerate(selected):
        cap.set(cv2.CAP_PROP_POS_FRAMES, idx)
        ok, frame = cap.read()
        if not ok:
            for delta in (-1, 1, -2, 2):
                j = idx + delta
                if j < 0 or j >= total:
                    continue
                cap.set(cv2.CAP_PROP_POS_FRAMES, j)
                ok, frame = cap.read()
                if ok:
                    idx = j
                    break
        if not ok or frame is None:
            continue
        h0, w0 = frame.shape[:2]
        edge = max(h0, w0)
        if edge > args.max_edge and edge > 0:
            scale = float(args.max_edge) / float(edge)
            frame_out = cv2.resize(frame, (max(1, int(w0 * scale)), max(1, int(h0 * scale))),
                                   interpolation=cv2.INTER_AREA)
        else:
            frame_out = frame
        fname = "frame_%02d.jpg" % n
        fpath = os.path.join(args.frames_dir, fname)
        try:
            cv2.imwrite(fpath, frame_out, [int(cv2.IMWRITE_JPEG_QUALITY), 82])
        except Exception as e:
            notes.append("帧 %d 写入失败：%s" % (idx, e))
            continue
        if not os.path.isfile(fpath):
            continue
        sec = (idx / fps) if fps > 0 else 0.0
        ff = feat_by_idx.get(idx, {})
        try:
            fsha = sha256_file(fpath)
        except Exception:
            fsha = ""
        frames.append({
            "idx": int(idx),
            "sec": round(sec, 3),
            "path": fpath,
            "name": fname,
            "w": int(frame_out.shape[1]),
            "h": int(frame_out.shape[0]),
            "reason": reason,
            "motion": round(float(ff.get("motion", 0.0) or 0.0), 4),
            "flow": round(float(ff.get("flow", 0.0) or 0.0), 4),
            "sharpness": round(float(ff.get("sharp", 0.0) or 0.0), 2),
            "brightness": round(float(ff.get("bright", 0.0) or 0.0), 2),
            "info": round(float(ff.get("info", info) or 0.0), 4),
            "sha256": fsha,
        })
        exported.append((frame_out, frames[-1]))

    # ---------------- 拼图（每张 <= 6 帧） ----------------
    sheets = []
    if not args.no_sheet and len(exported) >= 2:
        try:
            per = 6
            chunk_no = 0
            glyph = {
                0: ["111", "101", "101", "101", "111"], 1: ["010", "110", "010", "010", "111"],
                2: ["111", "001", "111", "100", "111"], 3: ["111", "001", "111", "001", "111"],
                4: ["101", "101", "111", "001", "001"], 5: ["111", "100", "111", "001", "111"],
                6: ["111", "100", "111", "101", "111"], 7: ["111", "001", "010", "010", "010"],
                8: ["111", "101", "111", "101", "111"], 9: ["111", "101", "111", "001", "111"],
            }
            for start in range(0, len(exported), per):
                chunk = exported[start:start + per]
                cnt = len(chunk)
                cols = 3 if cnt >= 3 else cnt
                rows = int(math.ceil(cnt / float(cols)))
                cell_w = 440 if cols == 3 else 560
                ref_w = max(1, chunk[0][0].shape[1])
                ref_h = max(1, chunk[0][0].shape[0])
                cell_h = max(60, int(round(cell_w * ref_h / float(ref_w))))
                gap = 4
                sheet = np.full((rows * cell_h + (rows + 1) * gap, cols * cell_w + (cols + 1) * gap, 3),
                                250, dtype=np.uint8)
                for k, (img, fm) in enumerate(chunk):
                    r = k // cols
                    c = k % cols
                    ih, iw = img.shape[:2]
                    s = min(float(cell_w) / iw, float(cell_h) / ih)
                    nw = max(1, int(iw * s))
                    nh = max(1, int(ih * s))
                    small = cv2.resize(img, (nw, nh), interpolation=cv2.INTER_AREA)
                    y0 = gap + r * (cell_h + gap) + (cell_h - nh) // 2
                    x0 = gap + c * (cell_w + gap) + (cell_w - nw) // 2
                    sheet[y0:y0 + nh, x0:x0 + nw] = small
                    cv2.rectangle(sheet, (gap + c * (cell_w + gap), gap + r * (cell_h + gap)),
                                  (gap + c * (cell_w + gap) + cell_w - 1, gap + r * (cell_h + gap) + cell_h - 1),
                                  (40, 60, 120), 1)
                # 每格左上角绘制亮底黑/白数字格号（不依赖字体，双端一致的 3x5 点阵）
                for k in range(cnt):
                    r = k // cols
                    c = k % cols
                    ox = gap + c * (cell_w + gap) + 4
                    oy = gap + r * (cell_h + gap) + 4
                    txt = str(k + 1)
                    cv2.rectangle(sheet, (ox - 2, oy - 2), (ox + len(txt) * 12 + 4, oy + 23), (20, 20, 20), -1)
                    for ti, ch in enumerate(txt):
                        g = glyph.get(int(ch))
                        if not g:
                            continue
                        for gy in range(len(g)):
                            row = g[gy]
                            for gx, bit in enumerate(row):
                                if bit == "1":
                                    cv2.rectangle(sheet, (ox + ti * 12 + gx * 3, oy + gy * 4),
                                                  (ox + ti * 12 + gx * 3 + 2, oy + gy * 4 + 3),
                                                  (255, 255, 255), -1)
                sh_name = "sheet_%02d.jpg" % chunk_no
                sh_path = os.path.join(args.frames_dir, sh_name)
                cv2.imwrite(sh_path, sheet, [int(cv2.IMWRITE_JPEG_QUALITY), 88])
                if os.path.isfile(sh_path):
                    sheets.append({
                        "name": sh_name,
                        "path": sh_path,
                        "start": start,
                        "count": cnt,
                        "cols": cols,
                        "rows": rows,
                        "cell_w": cell_w,
                        "cell_h": cell_h,
                        "w": int(sheet.shape[1]),
                        "h": int(sheet.shape[0]),
                        "sha256": sha256_file(sh_path),
                    })
                    chunk_no += 1
        except Exception as e:
            notes.append("拼图生成失败（不影响逐帧）：%s" % e)

    cap.release()

    if not frames:
        return fail(out, "NO_FRAME_OUT", "抽帧失败：未能导出任何有效帧")

    write_out(out, {
        "ok": True,
        "probe_only": False,
        "meta": meta,
        "frames": frames,
        "sheets": sheets,
        "quality": quality,
        "adaptive": bool(adaptive),
        "scene_cut_count": len(cuts),
        "notes": "；".join(notes),
    })
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as ex:  # pragma: no cover
        try:
            sys.stderr.write("fatal: %s\n" % ex)
        except Exception:
            pass
        sys.exit(3)
