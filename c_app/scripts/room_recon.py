#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Offline photo -> 3D room reconstruction for E:\\yixiang\\照片\\IMG_*.jpg
Stages:
  1) SIFT + ratio matching + essential-matrix verification + feature tracks
  2) Incremental SfM (seed + PnP + chain fallback) + sparse bundle adjustment
  3) RANSAC planes + gravity-aligned room box (6 textured planes)
  4) Multi-view texture baking at original photo resolution
  5) Similarity + 3DGS bbox alignment, final canonical room model

Only cv2 / numpy / scipy / skimage (optional) / PIL are used. No network, torch,
COLMAP or open3d. All outputs go to E:\\yixiang\\room_recon\\.
"""
import argparse
import glob
import json
import math
import os
import pickle
import sys
import time
from collections import defaultdict
from pathlib import Path

import cv2
import numpy as np
from PIL import Image, ImageDraw
from scipy.ndimage import distance_transform_edt
from scipy.optimize import least_squares
from scipy.sparse import csr_matrix
from scipy.spatial import cKDTree

ROOT = Path(__file__).resolve().parent
DEFAULT_PHOTO_DIR = ROOT / "照片"
DEFAULT_PLY = ROOT / "c_app" / "data" / "models" / "case_demo_1" / "upl_6b2a2b3d3fdbfb5367e6ed3a.ply"
DEFAULT_OUT = ROOT / "room_recon"

FEAT_LONG = 1600
RATIO = 0.75
MIN_PAIR_MATCHES = 15
SIFT_MAX = 6000

# Known approximate intrinsics from HUAWEI Mate 90 Pro Max, 4096x3072:
# 35mm-equivalent 24mm -> fx = fy = 2731 px, cx = 2048, cy = 1536.
ORIG_FX = 2731.0
ORIG_CX = 2048.0
ORIG_CY = 1536.0


# ----------------------------------------------------------------------------
# Small utilities
# ----------------------------------------------------------------------------
def log(msg):
    print(msg, flush=True)


def imread_color(path):
    """Unicode-safe cv2 image reader (Windows cv2.imread fails on Chinese paths)."""
    data = np.fromfile(str(path), dtype=np.uint8)
    return cv2.imdecode(data, cv2.IMREAD_COLOR)


def save_json(path, obj):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(obj, f, ensure_ascii=False, indent=2)
    os.replace(tmp, path)


def load_json(path):
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def save_png_rgb(path, rgb):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(np.ascontiguousarray(rgb.astype(np.uint8))).save(str(path))


def normalize(v, eps=1e-12):
    v = np.asarray(v, dtype=np.float64)
    n = float(np.linalg.norm(v))
    return v / (n + eps) if n > eps else v


def K_for_original(K_feat, feat_w, feat_h, orig_w, orig_h):
    sx = orig_w / float(feat_w)
    sy = orig_h / float(feat_h)
    return np.array([[K_feat[0, 0] * sx, 0.0, K_feat[0, 2] * sx],
                     [0.0, K_feat[1, 1] * sy, K_feat[1, 2] * sy],
                     [0.0, 0.0, 1.0]], dtype=np.float64)


def feature_intrinsics():
    # feature image is 1600x1200 for 4:3 source; derive from ORIG/long side
    s = FEAT_LONG / 4096.0
    K = np.array([[ORIG_FX * s, 0.0, ORIG_CX * s],
                  [0.0, ORIG_FX * s, ORIG_CY * s],
                  [0.0, 0.0, 1.0]], dtype=np.float64)
    return K, 1600, 1200


# ============================================================================
# STAGE 1 : features, pair matching, tracks
# ============================================================================
def stage1_features(photo_dir, out_dir):
    t_all = time.time()
    out_dir.mkdir(parents=True, exist_ok=True)
    files = sorted(glob.glob(str(Path(photo_dir) / "IMG_*.jpg")))
    if len(files) < 2:
        raise RuntimeError("Not enough IMG_*.jpg files in %s" % photo_dir)
    K, Wf, Hf = feature_intrinsics()
    log("[stage1] %d images, feature long side=%d, ratio=%.2f, K.fx=%.2f" % (len(files), FEAT_LONG, RATIO, K[0, 0]))

    sift = cv2.SIFT_create(nfeatures=SIFT_MAX, contrastThreshold=0.025, edgeThreshold=12, sigma=1.6)
    clahe = cv2.createCLAHE(clipLimit=2.0, tileGridSize=(8, 8))
    feats = []
    for i, f in enumerate(files):
        bgr = imread_color(f)
        if bgr is None:
            raise RuntimeError("Cannot decode image: " + f)
        oh, ow = bgr.shape[:2]
        s = FEAT_LONG / float(max(oh, ow))
        nw, nh = int(round(ow * s)), int(round(oh * s))
        small = cv2.resize(bgr, (nw, nh), interpolation=cv2.INTER_AREA)
        gray = cv2.cvtColor(small, cv2.COLOR_BGR2GRAY)
        gray = clahe.apply(gray)
        kps, desc = sift.detectAndCompute(gray, None)
        if desc is None or len(kps) == 0:
            pts = np.zeros((0, 2), np.float32)
            desc = np.zeros((0, 128), np.float32)
        else:
            pts = np.array([k.pt for k in kps], dtype=np.float32)
            # RootSIFT for more reliable L2 ratio matching
            desc = desc.astype(np.float32)
            desc = desc / (desc.sum(axis=1, keepdims=True) + 1e-7)
            desc = np.sqrt(desc)
            desc = desc / (np.linalg.norm(desc, axis=1, keepdims=True) + 1e-7)
        feats.append({"file": os.path.basename(f), "pts": pts, "desc": desc.astype(np.float32),
                      "size": (int(nw), int(nh)), "orig_size": (int(ow), int(oh))})
        log("[stage1] feat %2d/%d %s: %d keypoints (%dx%d)" % (i + 1, len(files), os.path.basename(f), len(pts), nw, nh))

    n = len(files)
    bf = cv2.BFMatcher(cv2.NORM_L2)
    pairs = {}
    pair_rows = []
    for i in range(n):
        for j in range(i + 1, n):
            di, dj = feats[i]["desc"], feats[j]["desc"]
            if len(di) < 2 or len(dj) < 2:
                continue
            knn = bf.knnMatch(di, dj, k=2)
            good = [m for m, mm in knn if m.distance < RATIO * mm.distance]
            if len(good) < MIN_PAIR_MATCHES:
                continue
            p1 = np.float32([feats[i]["pts"][m.queryIdx] for m in good])
            p2 = np.float32([feats[j]["pts"][m.trainIdx] for m in good])
            try:
                E, mask = cv2.findEssentialMat(p1, p2, K, method=cv2.RANSAC, prob=0.999, threshold=1.2)
            except cv2.error:
                continue
            if E is None or mask is None:
                continue
            mask = mask.ravel().astype(bool)
            if int(mask.sum()) < MIN_PAIR_MATCHES:
                continue
            # Cheirality check (also gives relative pose used later); OpenCV 4.13 returns (n, R, t, mask)
            try:
                res = cv2.recoverPose(E, p1[mask], p2[mask], K)
            except cv2.error:
                continue
            if res is None:
                continue
            matches = np.array([[int(m.queryIdx), int(m.trainIdx)] for m, ok in zip(good, mask) if ok], dtype=np.int32)
            if len(matches) < MIN_PAIR_MATCHES:
                continue
            pairs[(i, j)] = {"ratio_matches": int(len(good)), "e_inliers": int(len(matches)), "matches": matches}
            pair_rows.append({"i": i, "j": j, "ratio_matches": int(len(good)), "e_inliers": int(len(matches)),
                              "matches": matches.tolist()})
    log("[stage1] verified pairs=%d, total E-inlier matches=%d, elapsed=%.1fs" % (
        len(pairs), sum(len(v["matches"]) for v in pairs.values()), time.time() - t_all))

    # Tracks via union-find over E-inlier matches (one keypoint belongs to one track)
    parent = {}

    def find(a):
        parent.setdefault(a, a)
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    def union(a, b):
        ra, rb = find(a), find(b)
        if ra != rb:
            parent[rb] = ra

    for (i, j), v in pairs.items():
        for qi, ti in v["matches"]:
            union((i, int(qi)), (j, int(ti)))
    groups = defaultdict(list)
    for node in parent:
        groups[find(node)].append(node)
    tracks = []
    kp2track = {}
    for g in groups.values():
        obs = sorted(set(g))
        if len({a[0] for a in obs}) >= 2:
            tid = len(tracks)
            tracks.append(obs)
            for im, kp in obs:
                kp2track[(im, kp)] = tid
    track_len_hist = {"2": 0, "3-4": 0, "5+": 0}
    for t in tracks:
        k = len(t)
        track_len_hist["2" if k == 2 else ("3-4" if k <= 4 else "5+")] += 1

    # pickle for SfM stage (descriptors no longer needed after matching; detach them)
    feats_light = [{"file": f["file"], "pts": f["pts"], "size": f["size"], "orig_size": f["orig_size"]} for f in feats]
    pkl = {"files": files, "feats": feats_light, "K": K, "Wf": Wf, "Hf": Hf,
           "pairs": pairs, "tracks": tracks, "kp2track": kp2track,
           "meta": {"ratio": RATIO, "sift_features": SIFT_MAX, "long_side": FEAT_LONG}}
    with open(out_dir / "stage1_features.pkl", "wb") as f:
        pickle.dump(pkl, f, protocol=4)
    save_json(out_dir / "stage1_matches.json", {
        "meta": {"num_images": n, "num_pairs": len(pairs), "ratio": RATIO, "long_side": FEAT_LONG,
                 "intrinsics_feature": {"K": K.tolist(), "width": Wf, "height": Hf},
                 "track_count": len(tracks), "track_lengths": track_len_hist,
                 "total_track_observations": int(sum(len(t) for t in tracks))},
        "images": [{"id": i, "file": feats[i]["file"], "keypoints": int(len(feats[i]["pts"])),
                    "feature_size": list(feats[i]["size"]), "orig_size": list(feats[i]["orig_size"])} for i in range(n)],
        "pairs": pair_rows,
    })
    log("[stage1] tracks=%d (len2=%d, 3-4=%d, 5+=%d)" % (
        len(tracks), track_len_hist["2"], track_len_hist["3-4"], track_len_hist["5+"]))
    return pkl


def load_stage1(out_dir):
    with open(Path(out_dir) / "stage1_features.pkl", "rb") as f:
        return pickle.load(f)


# ============================================================================
# STAGE 2 : incremental SfM + sparse BA
# ============================================================================
def triangulate_dlt(Ps, xs):
    A = []
    for P, x in zip(Ps, xs):
        A.append(x[0] * P[2] - P[0])
        A.append(x[1] * P[2] - P[1])
    A = np.asarray(A, dtype=np.float64)
    try:
        _, _, Vt = np.linalg.svd(A, full_matrices=False)
    except np.linalg.LinAlgError:
        return None
    Xh = Vt[-1]
    if abs(Xh[3]) < 1e-12:
        return None
    X = Xh[:3] / Xh[3]
    return X if np.all(np.isfinite(X)) else None


def project_point(R, t, X, K):
    Xc = R @ X + t
    z = float(Xc[2])
    if z <= 1e-8:
        return None, z
    uv = np.array([K[0, 0] * Xc[0] / z + K[0, 2], K[1, 1] * Xc[1] / z + K[1, 2]])
    return uv, z


def ray_dir_world(R, t, x, Kinv):
    d = Kinv @ np.array([x[0], x[1], 1.0], dtype=np.float64)
    d = R.T @ d
    return d / (np.linalg.norm(d) + 1e-12)


def evaluate_seed_pair(i, j, pair, feats, K):
    """Essential matrix + recoverPose + triangulation for a candidate seed pair."""
    good = pair["matches"]
    p1 = feats[i]["pts"][good[:, 0]].astype(np.float64)
    p2 = feats[j]["pts"][good[:, 1]].astype(np.float64)
    if len(good) < 20:
        return None
    E, mask = cv2.findEssentialMat(p1.astype(np.float32), p2.astype(np.float32), K,
                                   method=cv2.RANSAC, prob=0.999, threshold=1.2)
    if E is None or mask is None:
        return None
    mask = mask.ravel() > 0
    if int(mask.sum()) < 20:
        return None
    res = cv2.recoverPose(E, p1[mask].astype(np.float32), p2[mask].astype(np.float32), K)
    if res is None:
        return None
    if len(res) == 4:
        _, R, t, _ = res
    else:
        R, t, _ = res
    R = np.asarray(R, dtype=np.float64)
    t = np.asarray(t, dtype=np.float64).ravel()
    if not np.isfinite(t).all() or np.linalg.norm(t) < 1e-9:
        return None
    R1 = np.eye(3); t1 = np.zeros(3)
    P1 = K @ np.hstack([R1, t1[:, None]])
    P2 = K @ np.hstack([R, t[:, None]])
    pts, angles, errs = [], [], []
    for (qi, ti), ok in zip(good, mask):
        if not ok:
            continue
        x1 = feats[i]["pts"][int(qi)].astype(np.float64)
        x2 = feats[j]["pts"][int(ti)].astype(np.float64)
        X = triangulate_dlt([P1, P2], [x1, x2])
        if X is None:
            continue
        uv1, z1 = project_point(R1, t1, X, K)
        uv2, z2 = project_point(R, t, X, K)
        if uv1 is None or uv2 is None or z1 <= 0 or z2 <= 0:
            continue
        e = max(np.linalg.norm(uv1 - x1), np.linalg.norm(uv2 - x2))
        if e > 4.0:
            continue
        d1 = ray_dir_world(R1, t1, x1, np.linalg.inv(K))
        d2 = R.T @ (np.linalg.inv(K) @ np.r_[x2, 1.0])
        d2 /= np.linalg.norm(d2) + 1e-12
        ang = float(np.degrees(np.arccos(np.clip(d1 @ d2, -1.0, 1.0))))
        pts.append(X); angles.append(ang); errs.append(float(e))
    if len(pts) < 25:
        return None
    parr = np.asarray(pts, dtype=np.float64)
    lo, hi = np.percentile(parr, [5, 95], axis=0)
    rng = hi - lo
    sv = np.linalg.svd(parr - parr.mean(axis=0), compute_uv=False)
    return {"R": R, "t": t, "n": len(pts), "med_ang": float(np.median(angles)),
            "med_err": float(np.median(errs)), "inliers": int(mask.sum()),
            "planarity": float(sv[2] / (sv[1] + 1e-9)), "rng": rng.tolist(),
            "sv": sv.tolist()}


def register_from_seed(seed_i, seed_j, seed_res, feats, tracks, kp2track, K, pairs, n, verbose=False):
    """Incremental PnP registration + chain relative-pose fallback from one seed."""
    Kinv = np.linalg.inv(K)
    poses = {seed_i: (np.eye(3), np.zeros(3)), seed_j: (seed_res["R"].copy(), seed_res["t"].copy())}
    points = {}
    logs = {"pnp": [], "chain": [], "up_rejects": 0, "failed_skips": []}
    reg_order = [seed_i, seed_j]
    chain_used = False

    def mean_up():
        u = np.mean([-poses[k][0][1, :] for k in poses], axis=0)
        nn = np.linalg.norm(u)
        return u / nn if nn > 1e-9 else np.array([0.0, -1.0, 0.0])

    def triangulate_tracks(min_angle=1.2, max_err=4.0):
        reg = list(poses.keys())
        added = 0
        cand = set()
        for im in reg:
            for kp in range(len(feats[im]["pts"])):
                tid = kp2track.get((im, kp))
                if tid is not None and tid not in points:
                    nobs = 0
                    for ii, kk in tracks[tid]:
                        if ii in poses:
                            nobs += 1
                    if nobs >= 2:
                        cand.add(tid)
        for tid in cand:
            obs = [(im, kp) for (im, kp) in tracks[tid] if im in poses]
            if len(obs) < 2:
                continue
            best = None
            for a in range(len(obs)):
                for b in range(a + 1, len(obs)):
                    ia, ka = obs[a]; ib, kb = obs[b]
                    d1 = ray_dir_world(poses[ia][0], poses[ia][1], feats[ia]["pts"][ka], Kinv)
                    d2 = ray_dir_world(poses[ib][0], poses[ib][1], feats[ib]["pts"][kb], Kinv)
                    ang = float(np.degrees(np.arccos(np.clip(d1 @ d2, -1.0, 1.0))))
                    if best is None or ang > best[0]:
                        best = (ang, a, b)
            ang, a, b = best
            if ang < min_angle:
                continue
            ia, ka = obs[a]; ib, kb = obs[b]
            P1 = K @ np.hstack([poses[ia][0], poses[ia][1][:, None]])
            P2 = K @ np.hstack([poses[ib][0], poses[ib][1][:, None]])
            X = triangulate_dlt([P1, P2], [feats[ia]["pts"][ka], feats[ib]["pts"][kb]])
            if X is None:
                continue
            good = []
            for im, kp in obs:
                R, t = poses[im]
                uv, z = project_point(R, t, X, K)
                if uv is None or z <= 0 or z > 1e4:
                    continue
                e = float(np.linalg.norm(uv - feats[im]["pts"][kp]))
                if e < max_err:
                    good.append((im, kp, e))
            if len(good) < 2 or len({g[0] for g in good}) < 2:
                continue
            dgood = [ray_dir_world(poses[im][0], poses[im][1], feats[im]["pts"][kp], Kinv) for im, kp, e in good]
            maxang = 0.0
            for aa in range(len(dgood)):
                for bb in range(aa + 1, len(dgood)):
                    maxang = max(maxang, float(np.degrees(np.arccos(np.clip(dgood[aa] @ dgood[bb], -1.0, 1.0)))))
            if maxang < min_angle:
                continue
            points[tid] = {"X": X, "good": [(im, kp) for im, kp, e in good],
                           "err": float(np.median([e for _, _, e in good]))}
            added += 1
        return added

    def add_new_obs(tid):
        X = points[tid]["X"]
        cur = set(points[tid]["good"])
        for im, kp in tracks[tid]:
            if im in poses and (im, kp) not in cur:
                uv, z = project_point(poses[im][0], poses[im][1], X, K)
                if uv is not None and z > 0 and float(np.linalg.norm(uv - feats[im]["pts"][kp])) < 4.0:
                    cur.add((im, kp))
        points[tid]["good"] = list(cur)

    def get_corresp(im):
        obj = []; img = []; tids = []
        for kp in range(len(feats[im]["pts"])):
            tid = kp2track.get((im, kp))
            if tid is None or tid not in points:
                continue
            if not any(ii != im for ii, kk in points[tid]["good"]):
                continue
            obj.append(points[tid]["X"]); img.append(feats[im]["pts"][kp]); tids.append(tid)
        return (np.asarray(obj, dtype=np.float64).reshape(-1, 3),
                np.asarray(img, dtype=np.float64).reshape(-1, 2), tids)

    def try_register(im, obj, img):
        cnt = len(obj)
        if cnt < 12:
            return None
        up_now = mean_up()
        for flags in (cv2.SOLVEPNP_EPNP, cv2.SOLVEPNP_ITERATIVE):
            try:
                ok, rvec, tvec, inl = cv2.solvePnPRansac(
                    obj, img, K, None, iterationsCount=4000, reprojectionError=4.0,
                    confidence=0.999, flags=flags)
            except cv2.error:
                continue
            if not ok or inl is None or len(inl) < 10:
                continue
            inl = inl.ravel()
            try:
                rvec, tvec = cv2.solvePnPRefineLM(obj[inl], img[inl], K, None, rvec, tvec)
            except cv2.error:
                pass
            R, _ = cv2.Rodrigues(rvec)
            R = np.asarray(R, dtype=np.float64)
            t = np.asarray(tvec, dtype=np.float64).ravel()
            uv = (K @ (obj @ R.T + t).T).T
            if np.any(uv[:, 2] <= 0):
                continue
            uv = uv[:, :2] / uv[:, 2:3]
            err = np.linalg.norm(uv - img, axis=1)
            ninl = int((err < 4.0).sum())
            if ninl < 10:
                continue
            C = -R.T @ t
            Cs = np.array([-poses[k][0].T @ poses[k][1] for k in poses])
            if np.linalg.norm(C - np.median(Cs, axis=0)) > 8 * max(1.0, float(np.std(Cs)) + 1.0):
                continue
            # camera roll / up consistency (rejects planar PnP Necker/twisted alternatives)
            upi = -R[1, :] / (np.linalg.norm(R[1, :]) + 1e-9)
            if float(upi @ up_now) < 0.45:
                logs["up_rejects"] += 1
                continue
            return R, t, ninl, float(np.median(err[err < 4.0]))
        return None

    def pnp_round(tag="pnp"):
        any_added = False
        while True:
            cands = []
            for im in range(n):
                if im in poses:
                    continue
                obj, img, _ = get_corresp(im)
                if len(obj) >= 12:
                    cands.append((len(obj), im, obj, img))
            cands.sort(key=lambda x: -x[0])
            reg_one = False
            for cnt, im, obj, img in cands:
                r = try_register(im, obj, img)
                if r is None:
                    logs["failed_skips"].append([tag, int(im), int(cnt)])
                    continue
                R, t, ninl, mederr = r
                poses[im] = (R, t); reg_order.append(im)
                for kp in range(len(feats[im]["pts"])):
                    tid = kp2track.get((im, kp))
                    if tid in points:
                        add_new_obs(tid)
                add = triangulate_tracks()
                logs["pnp"].append({"image": int(im), "candidates": int(cnt), "inliers": int(ninl),
                                    "median_err_px": round(mederr, 3), "new_points": int(add),
                                    "total_points": len(points), "registered": len(poses)})
                reg_one = True; any_added = True
                break
            if not reg_one:
                break
        return any_added

    def relative_pose(i, j):
        """R,t with X_j = R X_i + t from verified pair edge."""
        if i < j:
            key = (i, j); a, b = i, j; rev = False
        else:
            key = (j, i); a, b = j, i; rev = True
        if key not in pairs:
            return None
        good = pairs[key]["matches"]
        pa = feats[a]["pts"][good[:, 0]].astype(np.float32)
        pb = feats[b]["pts"][good[:, 1]].astype(np.float32)
        E, mask = cv2.findEssentialMat(pa, pb, K, method=cv2.RANSAC, prob=0.999, threshold=1.2)
        if E is None or mask is None or int(mask.sum()) < MIN_PAIR_MATCHES:
            return None
        mask = mask.ravel() > 0
        res = cv2.recoverPose(E, pa[mask], pb[mask], K)
        if res is None:
            return None
        if len(res) == 4:
            _, R, t, _ = res
        else:
            R, t, _ = res
        R = np.asarray(R, dtype=np.float64)
        t = np.asarray(t, dtype=np.float64).ravel()
        if rev:
            R = R.T
            t = -R.T @ t
        return R, t, int(mask.sum())

    def chain_fill(tag="chain"):
        nonlocal chain_used
        any_added = False
        failed = set()
        while len(poses) < n:
            best = None
            for im in range(n):
                if im in poses:
                    continue
                for k in poses:
                    key = (min(im, k), max(im, k))
                    if key not in pairs or key in failed:
                        continue
                    sc = pairs[key]["e_inliers"]
                    if sc < 15:
                        continue
                    if best is None or sc > best[0]:
                        best = (sc, im, k)
            if best is None:
                break
            sc, im, k = best
            rp = relative_pose(k, im)
            if rp is None:
                failed.add((min(im, k), max(im, k)))
                continue
            Rrel, trel, _ = rp
            Rk, tk = poses[k]
            R = Rrel @ Rk; t = Rrel @ tk + trel
            obj, img, _ = get_corresp(im)
            refined = False
            if len(obj) >= 12:
                r = try_register(im, obj, img)
                if r is not None:
                    R, t, ninl, mederr = r
                    refined = True
            # up consistency check before acceptance
            up_now = mean_up()
            upi = -R[1, :] / (np.linalg.norm(R[1, :]) + 1e-9)
            if float(upi @ up_now) < 0.45:
                failed.add((min(im, k), max(im, k)))
                logs["up_rejects"] += 1
                if verbose:
                    log("[%s] reject up image %d (edge %d->%d, e=%.2f)" % (tag, im, k, im, float(upi @ up_now)))
                continue
            C = -R.T @ t
            Cs = np.array([-poses[q][0].T @ poses[q][1] for q in poses])
            if np.linalg.norm(C - np.median(Cs, axis=0)) > 10 * max(1.0, float(np.std(Cs)) + 1.0):
                failed.add((min(im, k), max(im, k)))
                continue
            poses[im] = (R, t); reg_order.append(im)
            for kp in range(len(feats[im]["pts"])):
                tid = kp2track.get((im, kp))
                if tid in points:
                    add_new_obs(tid)
            add = triangulate_tracks()
            chain_used = True
            failed.clear()
            any_added = True
            logs["chain"].append({"image": int(im), "from_image": int(k), "edge_inliers": int(sc),
                                  "pnp_refined": bool(refined), "new_points": int(add),
                                  "total_points": len(points), "registered": len(poses)})
            if verbose:
                log("[%s] chain %d -> %d (edge E=%d, pnp_refined=%s), new_pts=%d, regs=%d" % (
                    tag, k, im, sc, refined, add, len(poses)))
        return any_added

    triangulate_tracks()
    seed_points = len(points)
    for rnd in range(6):
        a = pnp_round("pnp%d" % rnd)
        b = chain_fill("chain%d" % rnd)
        if len(poses) >= n:
            break
        if not b and not a:
            break
    # final PnP pass can improve poses added by chain without PnP
    pnp_round("pnp_final")
    return {"poses": poses, "points": points, "logs": logs, "seed_points": seed_points,
            "reg_order": reg_order, "chain_used": bool(chain_used)}


def run_sparse_ba(poses, points, feats, K, max_nfev=70, loss="soft_l1", f_scale=2.0,
                  max_obs_err=8.0, min_obs_after=2, keep_err=4.0, verbose=0):
    """Sparse bundle adjustment with fixed intrinsics. Optimizes all registered poses + points."""
    fx, fy, cx, cy = K[0, 0], K[1, 1], K[0, 2], K[1, 2]
    cams = sorted(poses.keys())
    cam_idx = {c: k for k, c in enumerate(cams)}
    pids = []
    for tid, p in points.items():
        good = p["good"]
        if len(good) < 2:
            continue
        valid = 0
        for im, kp in good:
            if im not in cam_idx:
                continue
            uv, z = project_point(poses[im][0], poses[im][1], p["X"], K)
            if uv is not None and z > 0 and float(np.linalg.norm(uv - feats[im]["pts"][kp])) < max_obs_err:
                valid += 1
        if valid >= 2:
            pids.append(tid)
    if not pids:
        return poses, points, {"skipped": True}
    pts_xyz = np.array([points[t]["X"] for t in pids], dtype=np.float64)
    cam_rt = []
    for c in cams:
        R, t = poses[c]
        rv, _ = cv2.Rodrigues(R)
        cam_rt.append(np.r_[rv.ravel(), t])
    cam_rt = np.asarray(cam_rt, dtype=np.float64)
    obs_c, obs_p, obs_uv, obs_tid, obs_kp = [], [], [], [], []
    for pi, tid in enumerate(pids):
        for im, kp in points[tid]["good"]:
            if im not in cam_idx:
                continue
            uv, z = project_point(poses[im][0], poses[im][1], points[tid]["X"], K)
            if uv is not None and z > 0 and float(np.linalg.norm(uv - feats[im]["pts"][kp])) < max_obs_err:
                obs_c.append(cam_idx[im]); obs_p.append(pi); obs_uv.append(feats[im]["pts"][kp])
                obs_tid.append(tid); obs_kp.append(kp)
    obs_c = np.asarray(obs_c, dtype=np.int32); obs_p = np.asarray(obs_p, dtype=np.int32)
    obs_uv = np.asarray(obs_uv, dtype=np.float64)
    nc = len(cams); npnt = len(pids); N = len(obs_c)
    x0 = np.r_[cam_rt.ravel(), pts_xyz.ravel()]
    r = np.arange(N)
    row_ids = np.empty((2 * N, 9), np.int32); col_ids = np.empty((2 * N, 9), np.int32)
    for k in range(2):
        rr = 2 * r + k
        sl = slice(k * N, (k + 1) * N)
        row_ids[sl, 0:6] = rr[:, None]
        col_ids[sl, 0:6] = 6 * obs_c[:, None] + np.arange(6, dtype=np.int32)[None, :]
        row_ids[sl, 6:9] = rr[:, None]
        col_ids[sl, 6:9] = 6 * nc + 3 * obs_p[:, None] + np.arange(3, dtype=np.int32)[None, :]
    S = csr_matrix((np.ones(row_ids.size, dtype=np.int8), (row_ids.ravel(), col_ids.ravel())),
                   shape=(2 * N, len(x0)))
    groups = [np.where(obs_c == ci)[0] for ci in range(nc)]

    def fun(x):
        cam = x[:6 * nc].reshape(nc, 6)
        pts = x[6 * nc:].reshape(npnt, 3)
        res = np.empty((2 * N,), dtype=np.float64)
        for ci, idx in enumerate(groups):
            if len(idx) == 0:
                continue
            R, _ = cv2.Rodrigues(cam[ci, :3])
            t = cam[ci, 3:]
            Xc = pts[obs_p[idx]] @ R.T + t
            z = Xc[:, 2]
            ok = z > 1e-4
            uv = np.empty((len(idx), 2), dtype=np.float64)
            uv[ok, 0] = fx * Xc[ok, 0] / z[ok] + cx
            uv[ok, 1] = fy * Xc[ok, 1] / z[ok] + cy
            uv[~ok] = 1e4
            rr = uv - obs_uv[idx]
            rr[~ok] = 1e4
            res[2 * idx] = rr[:, 0]
            res[2 * idx + 1] = rr[:, 1]
        return res

    r0 = fun(x0).reshape(-1, 2)
    e0 = np.linalg.norm(r0, axis=1)
    result = least_squares(fun, x0, jac_sparsity=S, method="trf", loss=loss, f_scale=f_scale,
                           x_scale="jac", max_nfev=max_nfev, ftol=1e-5, xtol=1e-7, gtol=1e-7,
                           verbose=verbose)
    x = result.x
    cam = x[:6 * nc].reshape(nc, 6)
    pts = x[6 * nc:].reshape(npnt, 3)
    e1 = np.linalg.norm(fun(x).reshape(-1, 2), axis=1)
    new_poses = {}
    for ci, c in enumerate(cams):
        R, _ = cv2.Rodrigues(cam[ci, :3])
        new_poses[c] = (np.asarray(R, dtype=np.float64), cam[ci, 3:].copy())
    new_points = {tid: {"X": pts[pi].copy(), "good": []} for pi, tid in enumerate(pids)}
    for k in range(N):
        if e1[k] < keep_err:
            new_points[obs_tid[k]]["good"].append((cams[obs_c[k]], int(obs_kp[k])))
    new_points = {tid: p for tid, p in new_points.items() if len(p["good"]) >= min_obs_after}
    # recompute per-point median error
    for tid, p in new_points.items():
        errs = []
        for im, kp in p["good"]:
            uv, z = project_point(new_poses[im][0], new_poses[im][1], p["X"], K)
            if uv is not None and z > 0:
                errs.append(float(np.linalg.norm(uv - feats[im]["pts"][kp])))
        p["err"] = float(np.median(errs)) if errs else 1e9
    report = {
        "success": bool(result.success), "message": str(result.message),
        "nfev": int(result.nfev), "cost_initial": float(result.cost), "cost_final": float(result.cost),
        "initial_median_px": float(np.median(e0)), "initial_mean_px": float(np.mean(e0)),
        "median_px": float(np.median(e1)), "mean_px": float(np.mean(e1)),
        "p95_px": float(np.percentile(e1, 95)), "inliers_before": int(N),
        "inliers_kept": int(sum(len(p["good"]) for p in new_points.values())),
        "points_in": int(npnt), "points_out": int(len(new_points)),
        "cameras": int(nc),
    }
    return new_poses, new_points, report


def stage2_sfm(stage1, out_dir, photo_dir):
    t_all = time.time()
    feats = stage1["feats"]; K = stage1["K"]; pairs = stage1["pairs"]
    tracks = stage1["tracks"]; kp2track = stage1["kp2track"]; n = len(feats)
    log("[stage2] tracks=%d, pairs=%d, images=%d" % (len(tracks), len(pairs), n))

    # --- seed candidates evaluated from strongest verified pairs
    top_pairs = sorted(pairs.items(), key=lambda kv: -kv[1]["e_inliers"])[:45]
    strict, relaxed = [], []
    for (i, j), v in top_pairs:
        try:
            r = evaluate_seed_pair(i, j, v, feats, K)
        except Exception:
            r = None
        if r is None:
            continue
        info = (i, j, r)
        ok_strict = (8.0 <= r["med_ang"] <= 65.0 and r["R"][1, 1] >= 0.85 and r["planarity"] >= 0.2
                     and max(r["rng"]) <= 12.0 and np.linalg.norm(r["rng"]) >= 0.6 and r["sv"][0] <= 60.0)
        score = r["n"] * (0.5 + min(r["med_ang"], 25.0) / 25.0) * (0.5 + min(r["planarity"], 0.5) / 0.5)
        if ok_strict:
            strict.append((score, i, j, r))
        if r["planarity"] >= 0.08 and max(r["rng"]) <= 30.0 and r["sv"][0] <= 150.0:
            relaxed.append((score, i, j, r))
    strict.sort(key=lambda x: -x[0]); relaxed.sort(key=lambda x: -x[0])
    seed_mode = "strict"
    cands = strict
    if not cands:
        cands = relaxed; seed_mode = "relaxed"
    if not cands:
        # last-resort: use pair with largest E inliers, no triangulation-based validation
        for (i, j), v in top_pairs:
            good = v["matches"]
            p1 = feats[i]["pts"][good[:, 0]].astype(np.float32); p2 = feats[j]["pts"][good[:, 1]].astype(np.float32)
            E, mask = cv2.findEssentialMat(p1, p2, K, method=cv2.RANSAC, prob=0.999, threshold=1.2)
            if E is None or mask is None:
                continue
            mask = mask.ravel() > 0
            res = cv2.recoverPose(E, p1[mask], p2[mask], K)
            if res is None:
                continue
            _, R, t, _ = res if len(res) == 4 else (None, res[0], res[1], res[2])
            r = {"R": np.asarray(R), "t": np.asarray(t).ravel(), "n": int(mask.sum()), "med_ang": 0.0,
                 "med_err": 0.0, "inliers": int(mask.sum()), "planarity": 0.0, "rng": [0, 0, 0], "sv": [0, 0, 0]}
            cands = [(float(mask.sum()), i, j, r)]; seed_mode = "last_resort_chain"
            break
    if not cands:
        raise RuntimeError("SfM failed: no usable seed pair")
    log("[stage2] seed mode=%s, candidates=%d; top: %s" % (
        seed_mode, len(cands), ", ".join("%d-%d(n=%d,plan=%.2f)" % (c[1], c[2], c[3]["n"], c[3]["planarity"]) for c in cands[:5])))

    # --- try a few seeds, select best registration result
    attempts = []
    for score, si, sj, sr in cands[:3]:
        reg = register_from_seed(si, sj, sr, feats, tracks, kp2track, K, pairs, n, verbose=False)
        key = (len(reg["poses"]), -len(reg["logs"]["chain"]), len(reg["points"]))
        attempts.append({"seed": [int(si), int(sj)], "score": float(score), "registered": len(reg["poses"]),
                         "chain_events": len(reg["logs"]["chain"]), "points": len(reg["points"]),
                         "up_rejects": reg["logs"]["up_rejects"], "key": key})
        log("[stage2] seed attempt %d-%d: registered=%d, points=%d, chain_events=%d, up_rejects=%d" % (
            si, sj, len(reg["poses"]), len(reg["points"]), len(reg["logs"]["chain"]), reg["logs"]["up_rejects"]))
        if attempts[-1] is not None and len(reg["poses"]) >= n:
            best = (key, reg, (si, sj, sr), score)
            break
        if "best" not in locals() or key > best[0]:
            best = (key, reg, (si, sj, sr), score)
    _, reg, seed_choice, seed_score = best
    si, sj, sr = seed_choice
    poses = reg["poses"]; points = reg["points"]
    log("[stage2] selected seed %d-%d; registered=%d/%d, raw points=%d, chain_used=%s" % (
        si, sj, len(poses), n, len(points), reg["chain_used"]))

    # --- sparse BA, two rounds
    ba_reports = []
    poses, points, rep = run_sparse_ba(poses, points, feats, K, max_nfev=75, loss="soft_l1",
                                       f_scale=2.0, max_obs_err=8.0, keep_err=4.0, verbose=0)
    ba_reports.append(rep)
    log("[stage2] BA#1 cam=%d pts=%d obs=%d: median=%.3fpx mean=%.3fpx (%s)" % (
        rep.get("cameras", 0), rep.get("points_out", 0), rep.get("inliers_kept", 0),
        rep.get("median_px", -1), rep.get("mean_px", -1), rep.get("message", "")))
    if len(points) >= 20:
        poses, points, rep2 = run_sparse_ba(poses, points, feats, K, max_nfev=55, loss="soft_l1",
                                            f_scale=1.5, max_obs_err=5.0, keep_err=4.0, verbose=0)
        ba_reports.append(rep2)
        log("[stage2] BA#2 cam=%d pts=%d obs=%d: median=%.3fpx mean=%.3fpx (%s)" % (
            rep2.get("cameras", 0), rep2.get("points_out", 0), rep2.get("inliers_kept", 0),
            rep2.get("median_px", -1), rep2.get("mean_px", -1), rep2.get("message", "")))

    if len(poses) < 12:
        raise RuntimeError("SfM registered only %d images (<12)" % len(poses))

    # --- colors: sample full-resolution original photos (median of valid observations)
    files = stage1["files"]
    ordered_imgs = sorted(poses.keys())
    img_index = {im: k for k, im in enumerate(ordered_imgs)}
    pts_items = sorted(points.items(), key=lambda kv: kv[0])
    P = len(pts_items)
    cols = [[] for _ in range(P)]
    tid_to_pi = {tid: pi for pi, (tid, p) in enumerate(pts_items)}
    for im in ordered_imgs:
        bgr = imread_color(files[im])
        oh, ow = bgr.shape[:2]
        wf, hf = feats[im]["size"]
        sx = ow / float(wf); sy = oh / float(hf)
        for pi, (tid, p) in enumerate(pts_items):
            for im2, kp in p["good"]:
                if im2 != im:
                    continue
                x = int(round(float(feats[im]["pts"][kp][0]) * sx))
                y = int(round(float(feats[im]["pts"][kp][1]) * sy))
                x = min(max(x, 0), ow - 1); y = min(max(y, 0), oh - 1)
                b, g, r = bgr[y, x]
                cols[pi].append((int(r), int(g), int(b)))
    pts_out = []
    err_all = []
    for pi, (tid, p) in enumerate(pts_items):
        obs_good = [o for o in p["good"] if o[0] in poses]
        if len(obs_good) < 2:
            continue
        col = np.median(np.asarray(cols[pi], dtype=np.float32), axis=0) if cols[pi] else np.array([128, 128, 128])
        Rg, tg = poses[obs_good[0][0]]
        uv, z = project_point(Rg, tg, p["X"], K)
        err_all.append(float(p.get("err", 0.0)))
        pts_out.append({"id": int(tid), "xyz": [float(v) for v in p["X"]],
                        "rgb": [int(round(float(v))) for v in col],
                        "obs_count": int(len(obs_good)),
                        "reproj_err_px": float(p.get("err", 0.0)),
                        "observations": [[int(im), int(kp)] for im, kp in obs_good]})
    # final reprojection stats over kept obs
    all_errs = []
    for (tid, p) in pts_items:
        for im, kp in p["good"]:
            if im in poses:
                uv, z = project_point(poses[im][0], poses[im][1], p["X"], K)
                if uv is not None and z > 0:
                    all_errs.append(float(np.linalg.norm(uv - feats[im]["pts"][kp])))
    all_errs = np.asarray(all_errs)
    Cams = {im: -poses[im][0].T @ poses[im][1] for im in ordered_imgs}

    images_json = []
    for im in ordered_imgs:
        R, t = poses[im]
        C = Cams[im]
        rec = {"id": int(im), "file": os.path.basename(files[im]), "registered": True,
               "R_world_to_cam": R.tolist(), "t_world_to_cam": t.tolist(),
               "center_world": C.tolist(),
               "up_world": (-R[1, :]).tolist(),
               "forward_world": R[2, :].tolist(),
               "feature_points": int(len(feats[im]["pts"]))}
        images_json.append(rec)
    registered_ids = set(ordered_imgs)
    for im in range(n):
        if im not in registered_ids:
            images_json.append({"id": int(im), "file": os.path.basename(files[im]), "registered": False})
    images_json.sort(key=lambda x: x["id"])

    # feature-space -> original-space intrinsics for each used original size
    orig_sizes = {}
    for im in ordered_imgs:
        oh, ow = feats[im]["orig_size"]
        orig_sizes[(ow, oh)] = K_for_original(K, stage1["Wf"], stage1["Hf"], ow, oh).tolist()

    quality = {
        "registered_images": int(len(ordered_imgs)), "total_images": int(n),
        "failed_images": [int(i) for i in range(n) if i not in registered_ids],
        "sparse_points": int(len(pts_out)), "observations_kept": int(len(all_errs)),
        "mean_reproj_error_px": float(np.mean(all_errs)) if len(all_errs) else None,
        "median_reproj_error_px": float(np.median(all_errs)) if len(all_errs) else None,
        "p95_reproj_error_px": float(np.percentile(all_errs, 95)) if len(all_errs) else None,
        "inlier_ratio_lt4px": float(np.mean(all_errs < 4.0)) if len(all_errs) else None,
        "ba_rounds": len(ba_reports),
    }
    sfm_json = {
        "coordinate_convention": {
            "camera_model": "pinhole, zero distortion; X_cam = R_world_to_cam @ X_world + t_world_to_cam",
            "camera_center_world": "C = -R_world_to_cam^T @ t_world_to_cam",
            "camera_axes": "R rows are camera right(+x), down(+y), forward(+z) in world; camera up = -R[1,:]",
            "world_scale": "arbitrary SfM units (seed camera baseline normalized to 1); aligned to 3DGS meters in stage 5",
        },
        "intrinsics_feature": {"width": stage1["Wf"], "height": stage1["Hf"], "K": K.tolist(),
                               "fx_approx_original_4096": ORIG_FX, "cx_original_4096": ORIG_CX, "cy_original_3072": ORIG_CY},
        "intrinsics_original_by_size": {("%dx%d" % k): v for k, v in orig_sizes.items()},
        "seed": {"pair": [int(si), int(sj)], "mode": seed_mode, "score": float(seed_score),
                 "e_inliers": int(sr.get("inliers", 0)), "seed_points": int(reg["seed_points"]),
                 "relative_R_seed_to_second": sr["R"].tolist(), "relative_t_seed_to_second": sr["t"].tolist()},
        "registration": {"chain_fallback_used": bool(reg["chain_used"]),
                         "attempts": [{k: v for k, v in a.items() if k != "key"} for a in attempts],
                         "pnp_events": reg["logs"]["pnp"], "chain_events": reg["logs"]["chain"],
                         "up_rejects": int(reg["logs"]["up_rejects"]),
                         "failed_pnp_skips": reg["logs"]["failed_skips"][:60],
                         "registration_order": [int(v) for v in reg["reg_order"]]},
        "bundle_adjustment": ba_reports,
        "quality": quality,
        "images": images_json,
        "points": pts_out,
    }
    save_json(out_dir / "sfm_result.json", sfm_json)
    # binary PLY sparse cloud (x,y,z float32; r,g,b uint8) for convenience
    try:
        write_sparse_ply(out_dir / "sparse_points.ply", np.array([p["xyz"] for p in pts_out], np.float32),
                         np.array([p["rgb"] for p in pts_out], np.uint8))
    except Exception as e:
        log("[stage2] sparse PLY write skipped: %s" % e)
    pkl = {"poses": poses, "points": {int(p["id"]): {"X": np.asarray(p["xyz"], np.float64),
                                                         "rgb": np.asarray(p["rgb"], np.float64),
                                                         "good": [tuple(o) for o in p["observations"]],
                                                         "err": p["reproj_err_px"]} for p in pts_out},
           "quality": quality, "seed": [int(si), int(sj)], "registered_ids": ordered_imgs,
           "K": K, "Wf": stage1["Wf"], "Hf": stage1["Hf"]}
    with open(out_dir / "stage2_sfm.pkl", "wb") as f:
        pickle.dump(pkl, f, protocol=4)
    log("[stage2] DONE registered=%d/%d points=%d obs=%d median=%.3fpx mean=%.3fpx p95=%.3fpx elapsed=%.1fs" % (
        len(ordered_imgs), n, len(pts_out), len(all_errs), quality["median_reproj_error_px"],
        quality["mean_reproj_error_px"], quality["p95_reproj_error_px"], time.time() - t_all))
    return sfm_json, pkl


def write_sparse_ply(path, xyz, rgb):
    xyz = np.asarray(xyz, np.float32); rgb = np.asarray(rgb, np.uint8)
    header = ("ply\nformat binary_little_endian 1.0\n"
              "element vertex %d\n"
              "property float x\nproperty float y\nproperty float z\n"
              "property uchar red\nproperty uchar green\nproperty uchar blue\n"
              "end_header\n" % len(xyz)).encode("ascii")
    dt = np.dtype([("x", "<f4"), ("y", "<f4"), ("z", "<f4"), ("r", "u1"), ("g", "u1"), ("b", "u1")])
    arr = np.empty(len(xyz), dtype=dt)
    arr["x"], arr["y"], arr["z"] = xyz[:, 0], xyz[:, 1], xyz[:, 2]
    arr["r"], arr["g"], arr["b"] = rgb[:, 0], rgb[:, 1], rgb[:, 2]
    with open(path, "wb") as f:
        f.write(header)
        f.write(arr.tobytes())


# ============================================================================
# STAGE 3 : gravity aligned room geometry (RANSAC planes + robust box)
# ============================================================================
def ransac_planes(Apts, rng, thresh=0.06, nplanes=12, iters=6000, min_in=25):
    rem = np.arange(len(Apts))
    out = []
    per_batch = max(500, iters // 4)
    for _ in range(nplanes):
        Q = Apts[rem]
        if len(Q) < min_in:
            break
        best = None
        for _b in range(4):
            idx = rng.integers(0, len(Q), size=(per_batch, 3))
            p0 = Q[idx[:, 0]]; p1 = Q[idx[:, 1]]; p2 = Q[idx[:, 2]]
            n = np.cross(p1 - p0, p2 - p0)
            nn = np.linalg.norm(n, axis=1)
            ok = nn > 1e-7
            if not np.any(ok):
                continue
            n = n[ok] / nn[ok, None]; p0 = p0[ok]
            d = -np.einsum("ij,ij->i", n, p0)
            dist = np.abs(Q @ n.T + d[None, :])
            cnt = (dist < thresh).sum(axis=0)
            bi = int(np.argmax(cnt))
            if best is None or int(cnt[bi]) > best[0]:
                best = (int(cnt[bi]), n[bi].copy(), float(d[bi]))
        if best is None or best[0] < min_in:
            break
        _, n, d = best
        inl = rem[np.abs(Q @ n + d) < thresh]
        # refit with SVD on inliers
        Pin = Apts[inl]; cen = Pin.mean(axis=0)
        _, _, vt = np.linalg.svd(Pin - cen, full_matrices=False)
        n = vt[-1]
        if n[np.argmax(np.abs(n))] < 0:
            n = -n
        d = -float(n @ cen)
        inl = rem[np.abs(Q @ n + d) < thresh]
        Pin = Apts[inl]
        out.append({"n": n, "d": float(d), "cen": Pin.mean(axis=0), "ninl": int(len(inl)),
                    "lo": np.percentile(Pin, 2, axis=0), "hi": np.percentile(Pin, 98, axis=0),
                    "inlier_idx": inl.copy()})
        rem = np.setdiff1d(rem, inl)
    return out


def room_side_bounds(cam_vals, pt_vals, min_margin=0.35, frac=0.10, qlo_pct=1.5, qhi_pct=98.5):
    cmin, cmax = float(np.min(cam_vals)), float(np.max(cam_vals))
    span = max(cmax - cmin, 1e-6)
    margin = max(min_margin, frac * span)
    qlo = float(np.percentile(pt_vals, qlo_pct))
    qhi = float(np.percentile(pt_vals, qhi_pct))
    lower = cmin - margin
    if qlo < lower:
        lower = max(qlo, cmin - 2.0 * margin)
    upper = cmax + margin
    if qhi > upper:
        upper = min(qhi, cmax + 2.0 * margin)
    elif qhi > cmax:
        upper = min(upper, qhi + 0.15 * margin)
    # room must contain the cameras
    lower = min(lower, cmin - 0.15 * margin)
    upper = max(upper, cmax + 0.15 * margin)
    return float(lower), float(upper)


def stage3_geometry(sfm, out_dir):
    t0 = time.time()
    poses = sfm["poses"]; pts_dict = sfm["points"]
    ks = sorted(poses.keys())
    Xall = np.array([pts_dict[t]["X"] for t in sorted(pts_dict.keys())], dtype=np.float64)
    Tall = sorted(pts_dict.keys())
    Call = np.array([-poses[k][0].T @ poses[k][1] for k in ks], dtype=np.float64)
    Rr = np.array([poses[k][0][0, :] for k in ks], dtype=np.float64)
    # Camera-up average (requested) and robust gravity from right-vector nullspace
    mean_up = np.mean([-poses[k][0][1, :] for k in ks], axis=0)
    mean_up = normalize(mean_up)
    _, _, vt = np.linalg.svd(Rr, full_matrices=False)
    up = normalize(vt[-1])
    if float(up @ mean_up) < 0:
        up = -up
    # initial horizontal basis e1,e2 with e1 x e2 = up
    ref = np.array([1.0, 0.0, 0.0])
    e1 = ref - float(ref @ up) * up
    if np.linalg.norm(e1) < 0.2:
        ref = np.array([0.0, 0.0, 1.0]); e1 = ref - float(ref @ up) * up
    e1 = normalize(e1)
    e2 = normalize(np.cross(up, e1))
    D0 = np.stack([e1, e2, up], axis=0)  # aligned coords = world @ D0.T
    Aall = Xall @ D0.T
    CA0 = Call @ D0.T

    # ROI around the cameras (drops huge far triangulation outliers)
    lo_c, hi_c = CA0.min(axis=0), CA0.max(axis=0)
    span0 = hi_c - lo_c
    ext = np.array([0.60 * max(span0[0], 1.0), 0.75 * max(span0[1], 1.0),
                    0.85 * max(span0[0], span0[1], 0.7)])
    roi_lo, roi_hi = lo_c - ext, hi_c + ext
    roi_mask = np.all((Aall >= roi_lo) & (Aall <= roi_hi), axis=1)
    Ain = Aall[roi_mask]
    log("[stage3] points=%d roi=%d; camera-up mean=%s, refined gravity=%s dot=%.3f" % (
        len(Aall), len(Ain), np.round(mean_up, 3).tolist(), np.round(up, 3).tolist(), float(up @ mean_up)))

    # General RANSAC plane detection
    rng = np.random.default_rng(20261222)
    min_in = max(20, int(0.012 * len(Ain)))
    planes_det = ransac_planes(Ain, rng, thresh=0.06, nplanes=12, iters=6000, min_in=min_in)
    planes_info = []
    vertical_cands = []
    horizontal_cands = []
    for pi, pl in enumerate(planes_det):
        n = pl["n"]; d = pl["d"]; nz = float(abs(n[2]))
        cls = "horizontal" if nz > 0.93 else ("vertical" if nz < 0.38 else "oblique")
        lo, hi = pl["lo"], pl["hi"]
        rec = {"id": pi, "normal": n.tolist(), "d": float(d), "inliers": int(pl["ninl"]),
               "class": cls, "center": pl["cen"].tolist(), "lo": lo.tolist(), "hi": hi.tolist(),
               "extent": (hi - lo).tolist()}
        if cls == "vertical":
            nh = n[:2] / (np.linalg.norm(n[:2]) + 1e-12)
            dh = d / (np.linalg.norm(n[:2]) + 1e-12)
            s = CA0[:, :2] @ nh + dh
            if np.median(s) < 0:
                nh = -nh; dh = -dh; s = -s
            Pin = Ain[pl["inlier_idx"]]
            tvec = np.array([-nh[1], nh[0]])
            t_proj = Pin[:, :2] @ tvec
            span_t = float(np.percentile(t_proj, 96) - np.percentile(t_proj, 4))
            span_h = float(np.percentile(Pin[:, 2], 96) - np.percentile(Pin[:, 2], 4))
            frac_pos = float(np.mean(s > -0.06)); min_s = float(np.min(s))
            valid_wall = (pl["ninl"] >= min_in and frac_pos >= 0.88 and min_s > -0.15
                          and span_t >= 0.75 and span_h >= 0.70)
            rec["wall_metrics"] = {"inward_normal_h": nh.tolist(), "offset_h": float(dh),
                                   "tangent_span": span_t, "height_span": span_h,
                                   "frac_cameras_inside": frac_pos, "min_camera_distance": min_s,
                                   "valid_wall": bool(valid_wall)}
            if valid_wall:
                rec["wall_score"] = float(pl["ninl"] * (0.5 + min(span_h, 2.5)) * (0.5 + min(span_t, 2.0)))
                vertical_cands.append(rec)
        elif cls == "horizontal":
            mh = float(np.median(Ain[pl["inlier_idx"], 2]))
            rec["height"] = mh
            horizontal_cands.append(rec)
        planes_info.append(rec)
    vertical_cands.sort(key=lambda r: -r["wall_score"])

    # Horizontal room axes: align B with wall normal (toward wall, i.e. opposite inward normal)
    primary_wall = vertical_cands[0] if vertical_cands else None
    if primary_wall is not None:
        nh_in = np.array(primary_wall["wall_metrics"]["inward_normal_h"], dtype=np.float64)
        eb2 = -nh_in
        if eb2[1] < 0:
            eb2 = -eb2
    else:
        eb2 = np.array([0.0, 1.0])
    ea2 = np.array([eb2[1], -eb2[0]])
    A_axis = normalize(ea2[0] * e1 + ea2[1] * e2)
    B_axis = normalize(eb2[0] * e1 + eb2[1] * e2)
    Enew = np.stack([A_axis, B_axis, up], axis=0)  # room coords = world @ Enew.T
    # Transform RANSAC planes into room coords
    def plane_to_room(pl):
        # pl['n'], pl['d'] are in initial aligned coordinates (Aall = world @ D0.T);
        # aligned->room coordinate map for column vectors is Enew @ D0.T.
        M_ar = Enew @ D0.T
        nr = M_ar @ pl["n"]; dr = float(pl["d"])
        return nr, dr
    Room = Xall @ Enew.T
    Rcam = Call @ Enew.T
    # ROI in room coords
    lo_cr, hi_cr = Rcam.min(axis=0), Rcam.max(axis=0)
    span_r = hi_cr - lo_cr
    ext_r = np.array([0.60 * max(span_r[0], 1.0), 0.60 * max(span_r[1], 1.0),
                      0.85 * max(span_r[0], span_r[1], 0.7)])
    roi_r = np.all((Room >= lo_cr - ext_r) & (Room <= hi_cr + ext_r), axis=1)
    Qr = Room[roi_r]
    Qcam = Rcam
    a_lo, a_hi = room_side_bounds(Qcam[:, 0], Qr[:, 0])
    b_lo, b_hi = room_side_bounds(Qcam[:, 1], Qr[:, 1])
    # vertical bounds
    ch_min, ch_max = float(Qcam[:, 2].min()), float(Qcam[:, 2].max())
    ph = Qr[:, 2]
    q_floor = float(np.percentile(ph, 1.5)); q_ceil = float(np.percentile(ph, 99.5))
    floor_h = q_floor if q_floor < ch_min - 0.5 else ch_min - 0.8
    floor_h = max(floor_h, ch_min - 2.2 * max(0.6, (ch_max - ch_min)))
    ceil_h = max(q_ceil + 0.15, ch_max + 0.40)
    if ceil_h - floor_h < 1.2 * max(a_hi - a_lo, b_hi - b_lo, 1.0) * 0.35:
        ceil_h = floor_h + 0.55 * max(a_hi - a_lo, b_hi - b_lo, 1.0)

    # Snap box side(s) to strong vertical RANSAC planes when consistent
    snapped = []
    bounds0 = [a_lo, a_hi, b_lo, b_hi]
    for rec in vertical_cands:
        nr, dr = plane_to_room(planes_det[rec["id"]])
        nrm = np.linalg.norm(nr[:2])
        if nrm < 1e-9:
            continue
        nh = nr[:2] / nrm; dh = dr / nrm
        s = Qcam[:, :2] @ nh + dh
        if np.median(s) < 0:
            nh = -nh; dh = -dh; s = -s
        axis = int(np.argmax(np.abs(nh)))
        if abs(nh[axis]) < 0.88:
            continue
        c0 = -dh / nh[axis]
        # interior side is coordinate > c0 if nh[axis] > 0, else < c0
        is_low = nh[axis] > 0
        bi = axis * 2 + (0 if is_low else 1)
        size_axis = (bounds0[axis * 2 + 1] - bounds0[axis * 2])
        # recompute distance to the possibly already snapped bound
        cur = bounds0[bi]
        if abs(c0 - cur) < 0.22 * size_axis and (not is_low or s.min() > -0.15) and (is_low or s.min() > -0.15):
            bounds0[bi] = float(c0)
            snapped.append({"plane_id": rec["id"], "axis": "a" if axis == 0 else "b",
                            "side": "low" if is_low else "high", "coord": float(c0),
                            "inliers": rec["inliers"]})
    a_lo, a_hi, b_lo, b_hi = bounds0
    # geometry sanity / orientation constraints
    if a_hi - a_lo < 0.35 * max(span_r[0], 1.0):
        mid = 0.5 * (a_lo + a_hi); a_lo, a_hi = mid - 0.5, mid + 0.5
    if b_hi - b_lo < 0.35 * max(span_r[1], 1.0):
        mid = 0.5 * (b_lo + b_hi); b_lo, b_hi = mid - 0.5, mid + 0.5
    Wa, Db, Hh = float(a_hi - a_lo), float(b_hi - b_lo), float(ceil_h - floor_h)
    amid, bmid, hmid = 0.5 * (a_lo + a_hi), 0.5 * (b_lo + b_hi), 0.5 * (floor_h + ceil_h)

    planes = []
    def add_plane(pid, kind, tex, center_r, u_r, v_r, w_full, h_full):
        u = normalize(u_r); v = normalize(v_r)
        n_r = normalize(np.cross(u, v))
        c = np.asarray(center_r, float)
        # TL is physically top-left when [u, v, n] = [right, up, inward] is right-handed:
        # v points UP, so TL uses +v and BL uses -v; (BL-TL) x (TR-TL) = (-v) x u = u x v = inward normal.
        TLr = c - u * (w_full / 2) + v * (h_full / 2)
        TRr = c + u * (w_full / 2) + v * (h_full / 2)
        BRr = c + u * (w_full / 2) - v * (h_full / 2)
        BLr = c - u * (w_full / 2) - v * (h_full / 2)
        cr = np.stack([TLr, TRr, BRr, BLr], axis=0)
        cw = cr @ Enew; cen_w = c @ Enew; u_w = u @ Enew; v_w = v @ Enew; n_w = n_r @ Enew
        n_check = normalize(np.cross(cw[3] - cw[0], cw[1] - cw[0]))
        planes.append({
            "id": pid, "kind": kind, "tex": tex, "resolution": [1024, 768],
            "center_room": c.tolist(), "u_axis_room": u.tolist(), "v_axis_room": v.tolist(),
            "normal_inward_room": n_r.tolist(), "size_units": [float(w_full), float(h_full), 0.0],
            "center_world": cen_w.tolist(), "u_axis_world": u_w.tolist(), "v_axis_world": v_w.tolist(),
            "normal_inward_world": n_w.tolist(), "normal_from_corners_world": n_check.tolist(),
            "quad_corners_world": cw.tolist(),
            "quad_corners_world_order": ["TL", "TR", "BR", "BL"],
            "quad_corners_room": cr.tolist(),
        })
    add_plane("floor", "floor", "tex_floor.png", [amid, bmid, floor_h], [1, 0, 0], [0, 1, 0], Wa, Db)
    add_plane("ceiling", "ceiling", "tex_ceiling.png", [amid, bmid, ceil_h], [1, 0, 0], [0, -1, 0], Wa, Db)
    add_plane("wall_0", "wall", "tex_wall_0.png", [a_lo, bmid, hmid], [0, 1, 0], [0, 0, 1], Db, Hh)   # a=a_lo, n=+A
    add_plane("wall_1", "wall", "tex_wall_1.png", [a_hi, bmid, hmid], [0, -1, 0], [0, 0, 1], Db, Hh)  # a=a_hi, n=-A
    add_plane("wall_2", "wall", "tex_wall_2.png", [amid, b_lo, hmid], [-1, 0, 0], [0, 0, 1], Wa, Hh)  # b=b_lo, n=+B
    add_plane("wall_3", "wall", "tex_wall_3.png", [amid, b_hi, hmid], [1, 0, 0], [0, 0, 1], Wa, Hh)  # b=b_hi, n=-B

    # metric estimate prior (before 3DGS alignment): assume typical handheld height 1.45 m
    cam_mid_h = float(np.median(Qcam[:, 2]))
    cam_above_floor = max(cam_mid_h - floor_h, 0.3)
    scale_prior = 1.45 / cam_above_floor
    size_m_prior = {"width_a": Wa * scale_prior, "depth_b": Db * scale_prior, "height": Hh * scale_prior}
    geo_pkl = {"Enew": Enew, "D0": D0, "up": up, "mean_camera_up": mean_up,
               "bounds": {"a": [a_lo, a_hi], "b": [b_lo, b_hi], "h": [floor_h, ceil_h]},
               "size_units": {"width_a": Wa, "depth_b": Db, "height": Hh},
               "planes": planes, "scale_prior": scale_prior,
               "roi_mask": roi_mask, "roi_r": roi_r}
    with open(out_dir / "stage3_geometry.pkl", "wb") as f:
        pickle.dump(geo_pkl, f, protocol=4)

    def clean_det(rec):
        r = {k: v for k, v in rec.items() if k not in ("inlier_idx",)}
        return r
    geo_json = {
        "coordinate_system": {
            "frame": "SfM world recovered from the seed camera (arbitrary metric scale)",
            "room_axes": {"A": A_axis.tolist(), "B": B_axis.tolist(), "up": up.tolist()},
            "room_coords_from_world": "room = [A,B,up] @ world ; world = room @ [A;B;up]",
            "world_to_room_matrix_rows": Enew.tolist(),
            "right_handed": "A x B = up",
        },
        "gravity": {
            "mean_camera_up_requested": mean_up.tolist(),
            "camera_up_average": np.mean([-poses[k][0][1, :] for k in ks], axis=0).tolist(),
            "refined_gravity_up": up.tolist(),
            "dot_mean_camera_up_vs_refined": float(up @ mean_up),
            "refinement": "initial mean of camera up vectors, refined as the unit vector orthogonal to all camera right vectors (SVD nullspace), sign chosen by the mean",
        },
        "room_bounds_room_coords": {"a": [a_lo, a_hi], "b": [b_lo, b_hi], "h": [floor_h, ceil_h]},
        "room_size_units": {"width_a": Wa, "depth_b": Db, "height": Hh, "unit": "SfM arbitrary units"},
        "room_size_m_estimate": {**size_m_prior, "estimated": True,
                                 "assumption": "median camera height above floor = 1.45 m; final metric dimensions come from stage-5 3DGS alignment",
                                 "scale_prior_units_to_m": float(scale_prior)},
        "room_center_world": (np.array([amid, bmid, hmid]) @ Enew).tolist(),
        "planes": planes,
        "plane_detection": {
            "method": "sequential RANSAC plane extraction on gravity-aligned sparse cloud, then robust quantile/camera-constrained box; valid vertical walls optionally snap box sides",
            "ransac_threshold_units": 0.06, "ransac_iterations": 6000,
            "num_ransac_planes": len(planes_info), "candidates": [clean_det(r) for r in planes_info],
            "selected_primary_wall_plane": primary_wall["id"] if primary_wall is not None else None,
            "valid_vertical_wall_plane_ids": [r["id"] for r in vertical_cands],
            "horizontal_plane_ids": [r["id"] for r in horizontal_cands],
            "snapped_box_sides": snapped,
            "fallback_used": len(vertical_cands) < 4,
            "plane_counts_in_box": {"floor": 1, "ceiling": 1, "walls": 4},
            "note": "Sparse SfM points concentrate on the bed/furniture; untextured wall/floor/ceiling areas are completed by the robust camera-constrained box, then axis-calibrated to the dense 3DGS bbox in stage 5.",
        },
        "camera_centers_world": {str(k): (-poses[k][0].T @ poses[k][1]).tolist() for k in ks},
        "camera_centers_room": {str(k): (-poses[k][0].T @ poses[k][1] @ Enew.T).tolist() for k in ks},
        "floor_ceiling_estimates": {"floor_h": floor_h, "ceiling_h": ceil_h, "point_h_q1.5": q_floor,
                                    "point_h_q99.5": q_ceil, "camera_h_min": ch_min, "camera_h_max": ch_max},
    }
    save_json(out_dir / "room_geometry.json", geo_json)
    log("[stage3] axes A=%s B=%s up=%s" % (np.round(A_axis, 3).tolist(), np.round(B_axis, 3).tolist(), np.round(up, 3).tolist()))
    log("[stage3] box a=[%.2f,%.2f] b=[%.2f,%.2f] h=[%.2f,%.2f] units; size W=%.2f D=%.2f H=%.2f; wall_planes=%d snapped=%d elapsed=%.1fs" % (
        a_lo, a_hi, b_lo, b_hi, floor_h, ceil_h, Wa, Db, Hh, len(vertical_cands), len(snapped), time.time() - t0))
    return geo_json, geo_pkl


# ============================================================================
# STAGE 4 : multi-view texture baking from original photos
# ============================================================================
def build_camera_depth_buffers(sfm, stage1, gw=80, gh=60):
    feats = stage1["feats"]; K = sfm["K"]; Wf, Hf = stage1["Wf"], stage1["Hf"]
    Xall = np.array([p["X"] for p in sfm["points"].values()], dtype=np.float64)
    bufs = {}
    for im, (R, t) in sfm["poses"].items():
        Xc = Xall @ R.T + t
        z = Xc[:, 2]
        ok = z > 1e-4
        uv = np.empty((len(Xall), 2)); uv[:] = -1
        uv[ok, 0] = K[0, 0] * Xc[ok, 0] / z[ok] + K[0, 2]
        uv[ok, 1] = K[1, 1] * Xc[ok, 1] / z[ok] + K[1, 2]
        ok &= (uv[:, 0] >= 0) & (uv[:, 0] < Wf) & (uv[:, 1] >= 0) & (uv[:, 1] < Hf)
        cx = np.clip((uv[ok, 0] / Wf * gw).astype(int), 0, gw - 1)
        cy = np.clip((uv[ok, 1] / Hf * gh).astype(int), 0, gh - 1)
        cell_min = np.full(gw * gh, np.inf, np.float64)
        cell_cnt = np.zeros(gw * gh, np.int32)
        idx = cy * gw + cx
        np.minimum.at(cell_min, idx, z[ok])
        np.add.at(cell_cnt, idx, 1)
        zbuf = np.zeros(gw * gh, np.float32)
        good = cell_cnt >= 2
        zbuf[good] = cell_min[good].astype(np.float32)
        bufs[im] = zbuf.reshape(gh, gw)
    return bufs, gw, gh


def bilinear_rgb(bgr, u, v):
    """Bilinear RGB sample from full-resolution BGR image; u,v in pixel coordinates."""
    h, w = bgr.shape[:2]
    x0 = np.floor(u).astype(np.int32); y0 = np.floor(v).astype(np.int32)
    fx = (u - x0).astype(np.float32)[:, None]; fy = (v - y0).astype(np.float32)[:, None]
    x1 = np.clip(x0 + 1, 0, w - 1); y1 = np.clip(y0 + 1, 0, h - 1)
    x0 = np.clip(x0, 0, w - 1); y0 = np.clip(y0, 0, h - 1)
    c00 = bgr[y0, x0][:, ::-1].astype(np.float32)
    c10 = bgr[y0, x1][:, ::-1].astype(np.float32)
    c01 = bgr[y1, x0][:, ::-1].astype(np.float32)
    c11 = bgr[y1, x1][:, ::-1].astype(np.float32)
    out = (c00 * (1 - fx) + c10 * fx) * (1 - fy) + (c01 * (1 - fx) + c11 * fx) * fy
    return np.clip(out + 0.5, 0, 255).astype(np.uint8)


def bake_plane_texture(plane, sfm, stage1, depth_bufs, gw, gh, photo_dir, tex_dir, max_cameras=16):
    K = sfm["K"]; Wf, Hf = stage1["Wf"], stage1["Hf"]
    feats = stage1["feats"]; files = stage1["files"]
    poses = sfm["poses"]
    W, H = int(plane["resolution"][0]), int(plane["resolution"][1])
    TL = np.asarray(plane["quad_corners_world"][0], np.float64)
    TR = np.asarray(plane["quad_corners_world"][1], np.float64)
    BL = np.asarray(plane["quad_corners_world"][3], np.float64)
    n = normalize(plane["normal_inward_world"])
    Pc = np.asarray(plane["center_world"], np.float64)
    U = TR - TL; D = BL - TL
    s = (np.arange(W, dtype=np.float32) + 0.5) / W
    t = (np.arange(H, dtype=np.float32) + 0.5) / H
    ss, tt = np.meshgrid(s, t)
    X = (TL[None, None, :] + ss[..., None].astype(np.float64) * U[None, None, :]
         + tt[..., None].astype(np.float64) * D[None, None, :]).reshape(-1, 3)
    N = X.shape[0]
    s1 = np.zeros(N, np.float32); s2 = np.zeros(N, np.float32); s3 = np.zeros(N, np.float32)
    c1 = np.zeros((N, 3), np.uint8); c2 = np.zeros((N, 3), np.uint8); c3 = np.zeros((N, 3), np.uint8)
    cam1 = np.full(N, -1, np.int16); cam2 = np.full(N, -1, np.int16); cam3 = np.full(N, -1, np.int16)

    # cameras on the interior side of the plane, front-facing plane center
    cam_candidates = []
    for im, (R, t) in poses.items():
        C = -R.T @ t
        v = C - Pc; dist = float(np.linalg.norm(v))
        ds = float(n @ (C - Pc))
        if ds <= 0.05 or dist < 1e-6:
            continue
        cos0 = ds / dist
        if cos0 < 0.10:
            continue
        cam_candidates.append((cos0, dist, im))
    cam_candidates.sort(key=lambda x: -x[0])
    cam_candidates = cam_candidates[:max_cameras]
    cam_log = []
    for cos0, dist0, im in cam_candidates:
        R, t = poses[im]
        C = -R.T @ t
        orig_w, orig_h = feats[im]["orig_size"]
        Ko = K_for_original(K, Wf, Hf, orig_w, orig_h)
        Xc = X @ R.T + t
        z = Xc[:, 2]
        valid = z > 0.03
        if not np.any(valid):
            continue
        uv = np.empty((N, 2), np.float64)
        uv[:, 0] = Ko[0, 0] * Xc[:, 0] / np.where(valid, z, 1.0) + Ko[0, 2]
        uv[:, 1] = Ko[1, 1] * Xc[:, 1] / np.where(valid, z, 1.0) + Ko[1, 2]
        margin = 6.0
        valid &= (uv[:, 0] >= margin) & (uv[:, 0] <= orig_w - 1 - margin) & (uv[:, 1] >= margin) & (uv[:, 1] <= orig_h - 1 - margin)
        # front-facing angle at each texel
        V = C[None, :] - X
        vd = np.linalg.norm(V, axis=1)
        cosv = (V @ n) / np.maximum(vd, 1e-9)
        valid &= (cosv > 0.12)
        if not np.any(valid):
            continue
        # sparse SfM depth-buffer occlusion test (coarse angular cells, conservative)
        uf = uv[:, 0] * (Wf / float(orig_w)); vf = uv[:, 1] * (Hf / float(orig_h))
        cx = np.clip((uf / Wf * gw).astype(np.int32), 0, gw - 1)
        cy = np.clip((vf / Hf * gh).astype(np.int32), 0, gh - 1)
        zb = depth_bufs[im][cy, cx]
        occ = (zb > 0) & (zb.astype(np.float64) < z * 0.72 - 0.10)
        valid &= ~occ
        if not np.any(valid):
            continue
        score = np.zeros(N, np.float32)
        score[valid] = (cosv[valid].astype(np.float32) ** 2) * (1.0 / (0.6 + vd[valid].astype(np.float32)))
        imp1 = score > s1
        imp2 = (~imp1) & (score > s2)
        imp3 = (~imp1) & (~imp2) & (score > s3)
        improve = imp1 | imp2 | imp3
        if not np.any(improve):
            continue
        bgr = imread_color(files[im])
        if bgr is None:
            continue
        if bgr.shape[1] != orig_w or bgr.shape[0] != orig_h:
            bgr = cv2.resize(bgr, (int(orig_w), int(orig_h)), interpolation=cv2.INTER_AREA)
        idx_imp = np.nonzero(improve)[0]
        cols = bilinear_rgb(bgr, uv[idx_imp, 0], uv[idx_imp, 1])
        # insert into top-3
        ii1 = np.nonzero(imp1)[0]
        if len(ii1):
            # find their positions in idx_imp
            pos = np.searchsorted(idx_imp, ii1)
            c3[ii1] = c2[ii1]; s3[ii1] = s2[ii1]; cam3[ii1] = cam2[ii1]
            c2[ii1] = c1[ii1]; s2[ii1] = s1[ii1]; cam2[ii1] = cam1[ii1]
            c1[ii1] = cols[pos]; s1[ii1] = score[ii1]; cam1[ii1] = im
        ii2 = np.nonzero(imp2)[0]
        if len(ii2):
            pos = np.searchsorted(idx_imp, ii2)
            c3[ii2] = c2[ii2]; s3[ii2] = s2[ii2]; cam3[ii2] = cam2[ii2]
            c2[ii2] = cols[pos]; s2[ii2] = score[ii2]; cam2[ii2] = im
        ii3 = np.nonzero(imp3)[0]
        if len(ii3):
            pos = np.searchsorted(idx_imp, ii3)
            c3[ii3] = cols[pos]; s3[ii3] = score[ii3]; cam3[ii3] = im
        cam_log.append({"image": int(im), "center_cos": round(float(cos0), 3), "distance_units": round(float(dist0), 3),
                        "texels_improved": int(len(idx_imp))})
        del bgr

    valid = s1 > 0
    nvalid = int(valid.sum())
    out = c1.astype(np.float32)
    if nvalid > 0:
        has2 = s2 > 0
        if np.any(has2):
            d12 = np.max(np.abs(c1.astype(np.int16) - c2.astype(np.int16)), axis=1)
            use2 = has2 & (d12 < 55)
            if np.any(use2):
                w1 = s1[use2][:, None].astype(np.float32); w2 = (s2[use2] * 0.7)[:, None].astype(np.float32)
                out[use2] = (c1[use2].astype(np.float32) * w1 + c2[use2].astype(np.float32) * w2) / (w1 + w2)
            has3 = s3 > 0
            conf3 = has2 & (~use2) & has3
            if np.any(conf3):
                d13 = np.max(np.abs(c1.astype(np.int16) - c3.astype(np.int16)), axis=1)
                use3 = conf3 & (d13 < 50)
                if np.any(use3):
                    w1 = s1[use3][:, None].astype(np.float32); w3 = (s3[use3] * 0.5)[:, None].astype(np.float32)
                    out[use3] = (c1[use3].astype(np.float32) * w1 + c3[use3].astype(np.float32) * w3) / (w1 + w3)
        out_u8 = np.clip(out + 0.5, 0, 255).astype(np.uint8).reshape(H, W, 3)
        # fill invalid texels with nearest valid color (extend boundary; no black seams)
        if nvalid < N:
            inv = (~valid).reshape(H, W)
            inds = distance_transform_edt(inv, return_distances=False, return_indices=True)
            out_u8 = out_u8[inds[0], inds[1]]
    else:
        out_u8 = np.full((H, W, 3), 128, np.uint8)
    save_png_rgb(tex_dir / plane["tex"], out_u8)
    meta = {"plane_id": plane["id"], "tex": plane["tex"], "resolution": [W, H],
            "coverage_valid_ratio": float(nvalid) / float(N),
            "valid_texels": nvalid, "total_texels": int(N),
            "cameras_used": cam_log,
            "combine": "top-3 frontal/visible cameras per texel; top-2 weighted blend when colors agree (max channel diff <55); 3rd used only if it agrees with top-1 when top-2 disagrees; invalid texels filled by nearest valid",
            "occlusion_test": "per-camera 80x60 sparse SfM depth buffer; texel rejected if nearest cloud depth in its angular cell < 0.72*texel_depth - 0.10"}
    return out_u8, meta


def make_uv_layout(tex_dir, out_path):
    # floor top row (V=0) is b=b_hi -> wall_3; floor bottom edge is b=b_lo -> wall_2
    names = [("ceiling", 0, 1), ("wall_3", 1, 1), ("wall_0", 2, 0), ("floor", 2, 1),
             ("wall_1", 2, 2), ("wall_2", 3, 1)]
    cw, ch = 520, 390
    gap = 22
    margin = 30
    header = 64
    cols, rows = 3, 4
    Wc = cols * cw + (cols + 1) * gap + margin * 2
    Hc = header + rows * ch + (rows + 1) * gap + margin
    canvas = Image.new("RGB", (Wc, Hc), (24, 26, 30))
    dr = ImageDraw.Draw(canvas)
    dr.text((margin, 16), "Room UV texture layout  (floor/wall net; textures mapped TL-TR-BR-BL)", fill=(240, 240, 240))
    for pid, r, c in names:
        fn = tex_dir / ("tex_%s.png" % pid)
        x0 = margin + gap + c * (cw + gap)
        y0 = header + gap + r * (ch + gap)
        if fn.exists():
            im = Image.open(str(fn)).convert("RGB").resize((cw, ch), Image.LANCZOS)
            canvas.paste(im, (x0, y0))
        dr.rectangle([x0 - 2, y0 - 2, x0 + cw + 1, y0 + ch + 1], outline=(140, 150, 165), width=2)
        dr.rectangle([x0, y0, x0 + 235, y0 + 24], fill=(0, 0, 0))
        dr.text((x0 + 6, y0 + 5), "%s  (%s)" % (pid, "tex_%s.png" % pid), fill=(255, 255, 255))
        dr.text((x0 + 4, y0 + 6), "TL", fill=(255, 255, 90))
        dr.text((x0 + cw - 62, y0 + 6), "TR", fill=(255, 255, 90))
        dr.text((x0 + cw - 62, y0 + ch - 16), "BR", fill=(255, 255, 90))
        dr.text((x0 + 4, y0 + ch - 16), "BL", fill=(255, 255, 90))
    # simple adjacency arrows
    for txt in ["ceiling", "wall_3", "wall_0  |  floor  |  wall_1", "wall_2"]:
        pass
    canvas.save(str(out_path))


def stage4_textures(sfm, stage1, geo, out_dir, photo_dir):
    t0 = time.time()
    tex_dir = out_dir
    log("[stage4] baking %d planes..." % len(geo["planes"]))
    depth_bufs, gw, gh = build_camera_depth_buffers(sfm, stage1)
    metas = []
    for pl in geo["planes"]:
        t1 = time.time()
        img, meta = bake_plane_texture(pl, sfm, stage1, depth_bufs, gw, gh, photo_dir, tex_dir)
        metas.append(meta)
        log("[stage4] %-8s -> %-15s coverage=%.2f cameras_improved=%d elapsed=%.1fs" % (
            pl["id"], pl["tex"], meta["coverage_valid_ratio"], len(meta["cameras_used"]), time.time() - t1))
    make_uv_layout(out_dir, out_dir / "room_uv_layout.png")
    tex_meta = {"planes": metas, "note": "Textures are RGB PNG 1024x768, top-left texel maps to TL corner; corners order [TL,TR,BR,BL]."}
    save_json(out_dir / "stage4_textures.json", tex_meta)
    log("[stage4] DONE elapsed=%.1fs" % (time.time() - t0))
    return tex_meta


# ============================================================================
# STAGE 5 : 3DGS alignment, canonical model, preview
# ============================================================================
PLY_TYPES = {"char": "i1", "int8": "i1", "uchar": "u1", "uint8": "u1", "short": "<i2", "int16": "<i2",
             "ushort": "<u2", "uint16": "<u2", "int": "<i4", "int32": "<i4", "uint": "<u4", "uint32": "<u4",
             "float": "<f4", "float32": "<f4", "double": "<f8", "float64": "<f8"}


def read_ply_xyz(path):
    """Read binary_little_endian / ascii PLY vertex positions (and f_dc if present)."""
    with open(path, "rb") as f:
        fmt = None; nvert = 0; props = []
        while True:
            raw = f.readline()
            if not raw:
                raise RuntimeError("Bad PLY header")
            line = raw.decode("ascii", errors="ignore").strip()
            if line.startswith("format "):
                fmt = line.split()[1]
            elif line.startswith("element vertex"):
                nvert = int(line.split()[-1])
            elif line.startswith("property") and len(props) < 40:
                parts = line.split()
                if len(parts) == 3 and parts[1] != "list":
                    props.append((parts[1], parts[2]))
            elif line == "end_header":
                break
        if fmt != "binary_little_endian":
            raise RuntimeError("Only binary_little_endian PLY supported, got %s" % fmt)
        fields = []
        for typ, name in props:
            if typ not in PLY_TYPES:
                raise RuntimeError("Unsupported PLY type: " + typ)
            fields.append((name, PLY_TYPES[typ]))
        dt = np.dtype(fields)
        data = np.frombuffer(f.read(nvert * dt.itemsize), dtype=dt, count=nvert)
    xyz = np.column_stack([data["x"], data["y"], data["z"]]).astype(np.float64)
    fdc = None
    if all(k in data.dtype.names for k in ("f_dc_0", "f_dc_1", "f_dc_2")):
        fdc = np.column_stack([data["f_dc_0"], data["f_dc_1"], data["f_dc_2"]]).astype(np.float32)
    return xyz, fdc, nvert


def rmat_z(k):
    ang = k * math.pi / 2.0
    c, s = math.cos(ang), math.sin(ang)
    return np.array([[c, -s, 0.0], [s, c, 0.0], [0.0, 0.0, 1.0]], dtype=np.float64)


def stage5_align(sfm, geo, geo_pkl, out_dir, ply_path):
    t0 = time.time()
    log("[stage5] reading 3DGS PLY: %s" % ply_path)
    xyz_raw, fdc, n_raw = read_ply_xyz(ply_path)
    m_finite = np.all(np.isfinite(xyz_raw), axis=1)
    m20 = np.all(np.abs(xyz_raw) < 20.0, axis=1) & m_finite
    X20 = xyz_raw[m20]
    if len(X20) < 1000:
        raise RuntimeError("3DGS PLY has too few inliers")
    # large-gap / quantile filter: remove sparse floater tails, then robust 0.5..99.5 bbox
    q002 = np.percentile(X20, 0.2, axis=0); q998 = np.percentile(X20, 99.8, axis=0)
    m_core = np.all((X20 >= q002) & (X20 <= q998), axis=1)
    Xcore = X20[m_core]
    bmin = np.percentile(Xcore, 0.5, axis=0)
    bmax = np.percentile(Xcore, 99.5, axis=0)
    X3 = Xcore[np.all((Xcore >= bmin) & (Xcore <= bmax), axis=1)]
    dims_3dgs = bmax - bmin  # [dx, dy, dz], y up
    dx, dy, dz = [float(v) for v in dims_3dgs]
    xmin, ymin, zmin = [float(v) for v in bmin]
    xmax, ymax, zmax = [float(v) for v in bmax]
    log("[stage5] PLY raw=%d, |coord|<20=%d, core=%d, robust-inliers=%d" % (n_raw, int(m20.sum()), int(len(Xcore)), int(len(X3))))
    log("[stage5] 3DGS robust bbox x=[%.3f,%.3f] y=[%.3f,%.3f] z=[%.3f,%.3f]; dims x=%.3f y(up)=%.3f z=%.3f m" % (
        xmin, xmax, ymin, ymax, zmin, zmax, dx, dy, dz))

    Enew = np.asarray(geo_pkl["Enew"], np.float64)  # rows A,B,up world
    bounds = geo["room_bounds_room_coords"]
    a_lo, a_hi = bounds["a"]; b_lo, b_hi = bounds["b"]; floor_h, ceil_h = bounds["h"]
    Wa, Db, Hh = a_hi - a_lo, b_hi - b_lo, ceil_h - floor_h
    c_mid_r = np.array([(a_lo + a_hi) / 2, (b_lo + b_hi) / 2, (floor_h + ceil_h) / 2], np.float64)
    Cw = Enew.T @ c_mid_r
    d_photo = np.array([Wa, Db, Hh], np.float64)

    # Canonical 0..1 normalized coordinates (right-handed): x=(X-xmin)/dx, y=(zmax-Z)/dz, z=(Y-ymin)/dy
    def canon_from_3dgs(P):
        P = np.asarray(P, np.float64)
        return np.stack([(P[..., 0] - xmin) / dx, (zmax - P[..., 2]) / dz, (P[..., 1] - ymin) / dy], axis=-1)

    rng = np.random.default_rng(123)
    sub_n = min(35000, len(X3))
    sub_idx = rng.choice(len(X3), size=sub_n, replace=False)
    cloud_can = canon_from_3dgs(X3[sub_idx])
    tree = cKDTree(cloud_can)

    # photo sparse points in room coords -> normalized photo-box coords
    Xall = np.array([p["X"] for p in sfm["points"].values()], np.float64)
    Room_pts = Xall @ Enew.T
    roi_mask = np.asarray(geo_pkl["roi_mask"], bool)
    if len(roi_mask) != len(Room_pts):
        roi_mask = np.ones(len(Room_pts), bool)
    pn = np.column_stack([(Room_pts[:, 0] - a_lo) / Wa, (Room_pts[:, 1] - b_lo) / Db,
                          (Room_pts[:, 2] - floor_h) / Hh])
    # for density scoring use ROI points (ignore far triangulation outliers)
    pn_score = pn[roi_mask]

    # Choose one of 4 proper 90-degree yaw rotations mapping photo (A,B,up) -> canonical (X,Y,Z).
    # Primary score: top-view occupancy correlation (layout of bed/furniture is highly asymmetric),
    # with a nearest-neighbour density term as tie-breaker.
    from scipy.ndimage import gaussian_filter
    def occ2d(Q, bins=25):
        m = (Q[:, 0] >= 0) & (Q[:, 0] < 1) & (Q[:, 1] >= 0) & (Q[:, 1] < 1)
        h, _, _ = np.histogram2d(Q[m, 0], Q[m, 1], bins=bins, range=[[0.0, 1.0], [0.0, 1.0]])
        return gaussian_filter(h.astype(np.float64), 1.2).ravel()
    occ_cloud = occ2d(cloud_can)
    orientation_candidates = []
    for kk in range(4):
        Rzk = rmat_z(kk)
        mapped = (pn_score - 0.5) @ Rzk.T + 0.5
        d, _ = tree.query(mapped)
        occ_p = occ2d(mapped)
        corr2 = float(np.corrcoef(occ_p, occ_cloud)[0, 1])
        rec = {"k": kk, "yaw_deg": 90 * kk, "topview_occupancy_corr": corr2,
               "mean_nn_canonical": float(np.mean(d)), "median_nn_canonical": float(np.median(d)),
               "p90_nn_canonical": float(np.percentile(d, 90))}
        rec["orientation_score"] = float(corr2)
        orientation_candidates.append(rec)
    best_o = max(orientation_candidates, key=lambda r: r["orientation_score"])
    k = int(best_o["k"]); Rz = rmat_z(k)
    log("[stage5] orientation scores (top-view occupancy corr, mean NN): %s -> selected k=%d (%d deg)" % (
        [("%ddeg" % c["yaw_deg"], round(c["topview_occupancy_corr"], 3), round(c["mean_nn_canonical"], 4)) for c in orientation_candidates], k, 90 * k))

    # Canonical axes physical directions in 3DGS coords: Cx=+X, Cy=-Z, Cz=+Y
    Tcols = np.column_stack([np.array([1.0, 0, 0]), np.array([0.0, 0, -1.0]), np.array([0.0, 1.0, 0])])
    Ecols = Enew.T
    Rg = Tcols @ Rz @ Ecols.T  # world SfM -> 3DGS physical rotation
    Ct3 = np.array([(xmin + xmax) / 2, (ymin + ymax) / 2, (zmin + zmax) / 2], np.float64)
    target_dims_can = np.array([dx, dz, dy], np.float64)  # canonical X,Y,Z extents
    s0 = float(np.linalg.norm(target_dims_can) / np.linalg.norm(d_photo))
    ts = Ct3 - s0 * (Rg @ Cw)
    M_sim = np.eye(4); M_sim[:3, :3] = s0 * Rg; M_sim[:3, 3] = ts
    # dimensions under similarity, in canonical axis order
    mapped_photo_dims_can = np.abs(Rz) @ d_photo
    sim_dims_can = s0 * mapped_photo_dims_can
    dim_residual_sim = sim_dims_can - target_dims_can
    corner_rms_sim = 0.5 * float(np.linalg.norm(dim_residual_sim))
    corner_max_sim = 0.5 * float(np.max(np.abs(dim_residual_sim)))
    # axis-aligned bbox correction in canonical axes -> 3DGS coords
    S_t = target_dims_can / sim_dims_can
    D3 = Tcols @ np.diag(S_t) @ Tcols.T
    M_corr = np.eye(4); M_corr[:3, :3] = D3; M_corr[:3, 3] = Ct3 - D3 @ Ct3
    M_aff = M_corr @ M_sim
    A_aff = M_aff[:3, :3]; b_aff = M_aff[:3, 3]
    log("[stage5] similarity scale=%.4f; sim dims(canonical X,Y,Z)=%s target=%s" % (
        s0, np.round(sim_dims_can, 3).tolist(), np.round(target_dims_can, 3).tolist()))
    log("[stage5] bbox correction canonical axis scale=%s" % np.round(S_t, 4).tolist())

    # Verification on box corners
    photo_box_corners_w = np.array([Cw + Ecols @ np.array([sx * Wa / 2, sy * Db / 2, sz * Hh / 2])
                                    for sx in (-1, 1) for sy in (-1, 1) for sz in (-1, 1)], np.float64)
    sim_corners = photo_box_corners_w @ (s0 * Rg).T + ts
    fin_corners = photo_box_corners_w @ A_aff.T + b_aff
    target_corner_set = np.array([[x, y, z] for x in (xmin, xmax) for y in (ymin, ymax) for z in (zmin, zmax)], np.float64)
    # nearest target-corner residual (should pair one-to-one for final)
    d_sim_c = np.min(np.linalg.norm(sim_corners[:, None, :] - target_corner_set[None, :, :], axis=2), axis=1)
    d_fin_c = np.min(np.linalg.norm(fin_corners[:, None, :] - target_corner_set[None, :, :], axis=2), axis=1)
    log("[stage5] box corner residuals: similarity rms=%.4f max=%.4f m; final rms=%.6f max=%.6f m" % (
        math.sqrt(float(np.mean(d_sim_c ** 2))), float(np.max(d_sim_c)),
        math.sqrt(float(np.mean(d_fin_c ** 2))), float(np.max(d_fin_c))))

    def affine_world(P):
        P = np.asarray(P, np.float64)
        return P @ A_aff.T + b_aff

    # canonicalize photo points after final affine; scoring after orientation
    photo_can = canon_from_3dgs(affine_world(Xall))
    pn_roi_can = photo_can[roi_mask]
    d_after, _ = tree.query(pn_roi_can)
    inside_target = np.all((photo_can >= -0.05) & (photo_can <= 1.05), axis=1)
    in_roi_inside = float(np.mean(inside_target[roi_mask]))

    # final canonical planes from stage-4 textured planes
    final_planes = []
    for pl in geo["planes"]:
        cw = np.asarray(pl["quad_corners_world"], np.float64)
        c3 = affine_world(cw)
        cc = canon_from_3dgs(c3)
        # snap tiny numerical residuals to the exact unit-cube faces
        for ax in range(3):
            cc[np.abs(cc[:, ax]) < 1e-7, ax] = 0.0
            cc[np.abs(cc[:, ax] - 1.0) < 1e-7, ax] = 1.0
        TL, TR, BR, BL = cc
        center = cc.mean(axis=0)
        u = normalize(TR - TL); v_up = normalize(TL - BL); n = normalize(np.cross(u, v_up))
        w = float(np.linalg.norm(TR - TL) / 2); h = float(np.linalg.norm(TL - BL) / 2)
        # clean axis-aligned rot vectors (avoid -0.0 / tiny noise)
        def clean_vec(vec):
            out = np.where(np.abs(vec) < 1e-8, 0.0, vec)
            idx = int(np.argmax(np.abs(out)))
            out = np.zeros(3); out[idx] = 1.0 if vec[idx] > 0 else -1.0
            return out
        u = clean_vec(u); v_up = clean_vec(v_up); n = clean_vec(n)
        rot = np.column_stack([u, v_up, n])
        if np.linalg.det(rot) < 0:
            # should not happen; preserve feasible orientation if tiny numerical issue
            log("[stage5] WARNING plane %s rot det<0, fixing" % pl["id"])
            u = -u; rot = np.column_stack([u, v_up, n])
        stds = cc.std(axis=0); ax = int(np.argmin(stds)); val = float(center[ax])
        if ax == 2:
            fid = "floor" if val < 0.5 else "ceiling"
            face = "z=0" if val < 0.5 else "z=1"
        elif ax == 0:
            fid = "wall_x0" if val < 0.5 else "wall_x1"
            face = "x=0" if val < 0.5 else "x=1"
        else:
            fid = "wall_y0" if val < 0.5 else "wall_y1"
            face = "y=0" if val < 0.5 else "y=1"
        # exact canonical corners from center + local axes for float cleanliness
        quad = np.stack([center - u * w + v_up * h, center + u * w + v_up * h,
                         center + u * w - v_up * h, center - u * w - v_up * h], axis=0)
        width_m = float(np.linalg.norm(c3[1] - c3[0])); height_m = float(np.linalg.norm(c3[0] - c3[3]))
        inward = float(n @ (center - 0.5))
        final_planes.append({
            "id": fid, "face": face, "normal_inward_canonical": n.tolist(),
            "pos": center.tolist(), "rot": rot.tolist(), "rot_columns_convention": "[u_right, v_up, n_inward] in canonical 0..1 coords, right-handed",
            "size": [float(round(2 * w, 8)), float(round(2 * h, 8)), 0.0],
            "size_m": [width_m, height_m, 0.0],
            "width_m": width_m, "height_m": height_m,
            "quad_corners_canonical": quad.tolist(), "quad_corners_order": ["TL", "TR", "BR", "BL"],
            "quad_corners_3dgs": c3.tolist(),
            "tex": pl["tex"], "texture_resolution": [int(pl["resolution"][0]), int(pl["resolution"][1])],
            "source_plane_id": pl["id"], "source_kind": pl["kind"],
            "inward_dot_center_minus_half": inward,
            "uv_note": "texel (0,0) is TL, U=Tl->TR along u_right, V=TL->BL along -v_up; local rot columns = [u_right, v_up, n_inward]",
        })
    # verify six unique faces
    order = {"floor": 0, "ceiling": 1, "wall_x0": 2, "wall_x1": 3, "wall_y0": 4, "wall_y1": 5}
    final_planes.sort(key=lambda p: order.get(p["id"], 99))
    face_ids = [p["id"] for p in final_planes]
    if len(set(face_ids)) != len(final_planes):
        log("[stage5] WARNING duplicate canonical faces: %s" % face_ids)

    # cameras in 3DGS and canonical coordinates
    K = sfm["K"]; Wf, Hf = sfm["Wf"], sfm["Hf"]
    cams_out = []
    for im in sorted(sfm["poses"].keys()):
        R, t = sfm["poses"][im]
        C = -R.T @ t
        C3 = affine_world(C[None, :])[0]
        Ccan = canon_from_3dgs(C3)
        fwd_w = R[2, :]  # camera forward in SfM world
        fwd_3 = normalize(A_aff @ fwd_w)
        fwd_can = normalize(np.array([fwd_3[0] / dx, -fwd_3[2] / dz, fwd_3[1] / dy]))
        cams_out.append({"id": int(im), "center_3dgs": C3.tolist(), "center_canonical": Ccan.tolist(),
                         "forward_3dgs": fwd_3.tolist(), "forward_canonical": fwd_can.tolist(),
                         "forward_canonical_scale_note": "unit direction in canonical numeric coordinates"})

    # 3DGS summary and alignment report
    dims_after_sim_physical = {"x": float(sim_dims_can[0]), "height_y": float(sim_dims_can[2]), "depth_z": float(sim_dims_can[1])}
    target_dims_physical = {"x": dx, "height_y": dy, "depth_z": dz}
    final_dims_physical = {"x": float(abs(fin_corners[:, 0].max() - fin_corners[:, 0].min())),
                           "height_y": float(abs(fin_corners[:, 1].max() - fin_corners[:, 1].min())),
                           "depth_z": float(abs(fin_corners[:, 2].max() - fin_corners[:, 2].min()))}
    align_report = {
        "ply": {
            "path": str(ply_path), "format": "binary_little_endian PLY, y-up 3DGS (x,y,z, f_dc_*, opacity, scale_*, rot_*)",
            "raw_vertices": int(n_raw), "inside_abs20": int(m20.sum()), "core_0.2_99.8": int(len(Xcore)),
            "robust_inliers_0.5_99.5": int(len(X3)), "rejected_outliers": int(n_raw - len(X3)),
            "robust_bbox_min_xyz": [xmin, ymin, zmin], "robust_bbox_max_xyz": [xmax, ymax, zmax],
            "robust_dims_m": {"x": dx, "y_up": dy, "z": dz},
            "filtering": ["finite", "|x|,|y|,|z|<20", "0.2..99.8 percentile core", "robust bbox = 0.5..99.5 percentile per axis"],
        },
        "photo_model": {
            "size_units": {"width_a": Wa, "depth_b": Db, "height": Hh},
            "center_world": Cw.tolist(), "axes_rows_world": Enew.tolist(),
            "scale_prior_units_to_m": geo.get("room_size_m_estimate", {}).get("scale_prior_units_to_m"),
        },
        "orientation": {
            "method": "4 proper 90-degree yaw rotations (photo A,B,up -> canonical X,Y,Z); primary score = correlation of Gaussian-smoothed 25x25 top-view occupancy histograms (photo sparse points vs 3DGS points in canonical 0..1 space); mean nearest-neighbor distance recorded as auxiliary density check",
            "selected_k": k, "selected_yaw_deg": 90 * k,
            "selected_topview_occupancy_corr": best_o["topview_occupancy_corr"],
            "selected_mean_nn_canonical": best_o["mean_nn_canonical"],
            "candidates": orientation_candidates,
        },
        "similarity": {
            "note": "initial similarity (rotation + single uniform scale + translation), world SfM -> 3DGS coordinates; p_3dgs = scale*R*p_world + t",
            "scale": s0, "R": Rg.tolist(), "t": ts.tolist(), "matrix_4x4": M_sim.tolist(),
            "photo_dims_photo_axes": d_photo.tolist(),
            "photo_dims_mapped_to_canonical_axes": mapped_photo_dims_can.tolist(),
            "target_dims_canonical_XYZ": target_dims_can.tolist(),
            "dims_after_similarity_canonical_XYZ": sim_dims_can.tolist(),
            "dims_after_similarity_physical_xyz": dims_after_sim_physical,
            "dims_target_physical_xyz": target_dims_physical,
            "dimension_residual_canonical_XYZ_m": dim_residual_sim.tolist(),
            "dimension_residual_physical_xyz_m": {"x": float(sim_dims_can[0] - dx), "height_y": float(sim_dims_can[2] - dy), "depth_z": float(sim_dims_can[1] - dz)},
            "corner_rms_residual_m": float(math.sqrt(float(np.mean(d_sim_c ** 2)))),
            "corner_max_residual_m": float(np.max(d_sim_c)),
        },
        "bbox_correction": {
            "note": "axis-aligned scale correction in canonical axes applied about 3DGS robust bbox center, so floor/ceiling/walls meet 3DGS inlier bbox exactly",
            "axis_scale_canonical_XYZ": S_t.tolist(), "D_3dgs": D3.tolist(), "center_3dgs": Ct3.tolist(),
            "matrix_4x4": M_corr.tolist(),
        },
        "final_affine": {
            "note": "final = bbox_correction @ similarity; p_3dgs = A @ p_sfm_world + b",
            "matrix_4x4": M_aff.tolist(), "A": A_aff.tolist(), "b": b_aff.tolist(),
            "determinant_A": float(np.linalg.det(A_aff)),
            "canonical_conversion": "x_c=(X-xmin)/dx, y_c=(zmax-Z)/dz, z_c=(Y-ymin)/dy (right-handed; Z_3dgs is flipped for y_c)",
        },
        "residual": {
            "box_corner_rms_after_final_m": float(math.sqrt(float(np.mean(d_fin_c ** 2)))),
            "box_corner_max_after_final_m": float(np.max(d_fin_c)),
            "dimension_residual_after_final_m": {kk: float(final_dims_physical[kk] - target_dims_physical[kk]) for kk in target_dims_physical},
            "photo_sparse_points_inside_target_box_ratio_roi": in_roi_inside,
            "nn_mean_distance_canonical_photo_to_3dgs_after_orientation": float(np.mean(d_after)),
            "nn_median_distance_canonical_photo_to_3dgs_after_orientation": float(np.median(d_after)),
        },
    }

    final_model = {
        "schema": "room_recon.final_room_model.v1",
        "coordinate_system": {
            "canonical": "0..1 normalized right-handed room cube: X_c in [0,1] along +X_3dgs (width), Y_c in [0,1] along -Z_3dgs (depth), Z_c in [0,1] along +Y_3dgs (up)",
            "canonical_from_3dgs": "X_c=(X-xmin)/dx; Y_c=(zmax-Z)/dz; Z_c=(Y-ymin)/dy",
            "canonical_box": {"min": [0, 0, 0], "max": [1, 1, 1]},
            "plane_pos_rot_size_units": "canonical 0..1 coordinates (pos=center, rot columns=[u_right,v_up,n_inward], size=[width,height,0])",
            "size_m": "metric meters after 3DGS alignment",
            "quad_corners_order": ["TL", "TR", "BR", "BL"] ,
            "texture_mapping": "pixel (col,row)/resolution -> TL + (col/W)*(TR-TL) + (row/H)*(BL-TL); RGBA/RGB PNG, no alpha, invalid areas extended",
        },
        "room": {
            "dimensions_m": {"width_x": dx, "height_y": dy, "depth_z": dz},
            "dimensions_canonical_axes_m": {"X": dx, "Y": dz, "Z": dy},
            "dimensions_3dgs_m": [dx, dy, dz],
            "center_3dgs_m": Ct3.tolist(),
            "bbox_3dgs_min": [xmin, ymin, zmin], "bbox_3dgs_max": [xmax, ymax, zmax],
            "volume_m3": float(dx * dy * dz),
            "floor_area_m2": float(dx * dz),
            "up_axis_3dgs": "+Y",
        },
        "planes": final_planes,
        "plane_count": len(final_planes),
        "textures": {p["id"]: p["tex"] for p in final_planes},
        "cameras": cams_out,
        "camera_count": len(cams_out),
        "photo_sfm": {"registered_images": sfm["quality"]["registered_images"], "total_images": sfm["quality"]["total_images"],
                      "sparse_points": sfm["quality"]["sparse_points"],
                      "mean_reproj_error_px": sfm["quality"]["mean_reproj_error_px"],
                      "median_reproj_error_px": sfm["quality"]["median_reproj_error_px"]},
        "alignment": align_report,
    }
    save_json(out_dir / "final_room_model.json", final_model)
    save_json(out_dir / "alignment_report.json", align_report)

    # update room_geometry.json with final aligned metric info (keep SfM-world geometry intact)
    try:
        gj = load_json(out_dir / "room_geometry.json")
        gj["aligned_to_3dgs"] = {
            "dimensions_m": final_model["room"]["dimensions_m"],
            "dimensions_canonical_axes_m": final_model["room"]["dimensions_canonical_axes_m"],
            "similarity_scale": s0, "bbox_correction_axis_scale_canonical_XYZ": S_t.tolist(),
            "final_affine_matrix_4x4_world_to_3dgs": M_aff.tolist(),
            "note": "room_geometry planes/centers remain in SfM world coordinates; final_room_model.json holds 3DGS-aligned canonical 0..1 planes",
        }
        gj["room_size_m"] = final_model["room"]["dimensions_m"]
        save_json(out_dir / "room_geometry.json", gj)
    except Exception as e:
        log("[stage5] could not update room_geometry.json: %s" % e)

    # internal pkl for preview/diagnostics
    align_pkl = {
        "final_planes": final_planes, "cams": cams_out, "align_report": align_report,
        "photo_can": photo_can, "photo_rgb": np.array([p["rgb"] for p in sfm["points"].values()], np.uint8),
        "photo_roi_mask": roi_mask, "cloud_can": cloud_can, "dims_m": [dx, dy, dz],
        "target_bbox": [bmin.tolist(), bmax.tolist()], "A_aff": A_aff, "Rg": Rg,
    }
    with open(out_dir / "stage5_alignment.pkl", "wb") as f:
        pickle.dump(align_pkl, f, protocol=4)
    log("[stage5] DONE planes=%d dims_m=W %.3f x H %.3f x D %.3f; elapsed=%.1fs" % (
        len(final_planes), dx, dy, dz, time.time() - t0))
    return final_model, align_pkl


def make_preview(out_dir, stage1, sfm, final_model, align_pkl, sfm_json):
    """PIL overview: top/side orthographic views + metrics card."""
    Wc, Hc = 1860, 1250
    canvas = Image.new("RGB", (Wc, Hc), (16, 18, 22))
    dr = ImageDraw.Draw(canvas)
    f_title = "Reconstructed room overview (canonical 0..1, aligned to 3DGS)"
    dr.text((30, 18), f_title, fill=(245, 245, 245))
    dr.text((30, 42), "left: top view X-Y  |  right: side elevation X-Z(up)  |  blue=3DGS sample, colored=photo SfM points, green cameras",
            fill=(170, 180, 195))

    def panel(rect, title, h_axis, v_axis, photo_xy, photo_z, cam_xy, cam_z, cloud_xy, planes_axes):
        x0, y0, x1, y1 = rect
        dr.rectangle(rect, fill=(22, 25, 31), outline=(70, 78, 92), width=2)
        dr.text((x0 + 14, y0 + 10), title, fill=(230, 235, 240))
        pad_l, pad_r, pad_t, pad_b = 70, 30, 50, 60
        pw, plot_h = x1 - x0 - pad_l - pad_r, y1 - y0 - pad_t - pad_b

        def mp(u, v):
            u = float(u); v = float(v)
            return (float(x0 + pad_l + u * pw), float(y1 - pad_b - v * plot_h))

        # grid 0..1
        for g in [0.0, 0.25, 0.5, 0.75, 1.0]:
            gx, gy = mp(g, 0); dr.line([(gx, y0 + pad_t), (gx, y1 - pad_b)], fill=(45, 50, 60), width=1)
            gx, gy2 = mp(0, g); dr.line([(x0 + pad_l, gy2), (x1 - pad_r, gy2)], fill=(45, 50, 60), width=1)
            dr.text((gx - 10, y1 - pad_b + 12), "%.2f" % g, fill=(150, 160, 175))
            dr.text((x0 + 18, gy2 - 6), "%.2f" % g, fill=(150, 160, 175))
        # room box
        for (a, b) in [((0, 0), (1, 0)), ((1, 0), (1, 1)), ((1, 1), (0, 1)), ((0, 1), (0, 0))]:
            dr.line([mp(*a), mp(*b)], fill=(95, 200, 255), width=3)
        # 3DGS cloud (subsample)
        cl = cloud_xy
        step = max(1, len(cl) // 14000)
        for u, v in cl[::step]:
            if -0.05 <= u <= 1.05 and -0.05 <= v <= 1.05:
                px, py = mp(u, v); dr.ellipse([px - 1, py - 1, px + 1, py + 1], fill=(55, 85, 130))
        # photo points
        ppts = photo_xy; rgb = photo_z
        step = max(1, len(ppts) // 3200)
        for (u, v), c in zip(ppts[::step], rgb[::step]):
            if 0 <= u <= 1 and 0 <= v <= 1:
                px, py = mp(u, v); col = (min(255, int(c[0]) + 30), min(255, int(c[1]) + 30), min(255, int(c[2]) + 30))
                dr.ellipse([px - 2, py - 2, px + 2, py + 2], fill=col)
        # cameras with forward rays
        for cxy, f3 in zip(cam_xy, cam_z):
            px, py = mp(cxy[0], cxy[1])
            ex, ey = float(cxy[0]) + 0.045 * float(f3[0]), float(cxy[1]) + 0.045 * float(f3[1])
            qx, qy = mp(ex, ey)
            dr.line([(px, py), (qx, qy)], fill=(80, 255, 120), width=2)
            dr.ellipse([px - 5, py - 5, px + 5, py + 5], fill=(30, 230, 100), outline=(255, 255, 255))
        # labels / axes
        dr.text((x0 + pad_l + pw / 2 - 50, y1 - 28), "canonical " + h_axis, fill=(210, 220, 235))
        dr.text((x0 + 10, y0 + pad_t - 24), "canonical " + v_axis, fill=(210, 220, 235))

    # align_pkl photo_can (N,3), rgb
    pc = align_pkl["photo_can"]; prgb = align_pkl["photo_rgb"]
    cams = align_pkl["cams"]
    cam_can = np.array([c["center_canonical"] for c in cams], np.float64)
    cam_fwd = np.array([c["forward_canonical"] for c in cams], np.float64)
    cloud_can = align_pkl["cloud_can"]
    # top view: X horizontal, Y vertical; forward canonical (x,y)
    panel((30, 80, 885, 880), "TOP VIEW  (X-Y floor plane)", "X", "Y",
          pc[:, [0, 1]], prgb, cam_can[:, [0, 1]], cam_fwd[:, [0, 1]], cloud_can[:, [0, 1]], None)
    # side view: X horizontal, Z(up) vertical; forward canonical (x,z)
    panel((935, 80, 1830, 880), "SIDE ELEVATION  (X-Z, Z = up)", "X", "Z up",
          pc[:, [0, 2]], prgb, cam_can[:, [0, 2]], cam_fwd[:, [0, 2]], cloud_can[:, [0, 2]], None)
    # bottom metrics panel
    dr.rectangle((30, 910, 1830, 1220), fill=(22, 25, 31), outline=(70, 78, 92), width=2)
    q = sfm["quality"]; dims = final_model["room"]["dimensions_m"]; ar = final_model["alignment"]
    lines = [
        "Registered images: %d / %d    Sparse points: %d    Reprojection error: median %.3f px, mean %.3f px, p95 %.3f px" % (
            q["registered_images"], q["total_images"], q["sparse_points"], q["median_reproj_error_px"], q["mean_reproj_error_px"], q["p95_reproj_error_px"]),
        "Room dimensions (3DGS-aligned): width X %.3f m  x  depth Z %.3f m  x  height Y %.3f m    floor area %.2f m2" % (
            dims["width_x"], dims["depth_z"], dims["height_y"], final_model["room"]["floor_area_m2"]),
        "Textured planes: %d  (%s)" % (final_model["plane_count"], ", ".join("%s->%s" % (p["id"], p["tex"]) for p in final_model["planes"])),
        "Alignment: similarity scale %.4f, selected yaw %d deg, similarity corner RMS %.3f m -> after bbox axis calibration %.2e m" % (
            ar["similarity"]["scale"], ar["orientation"]["selected_yaw_deg"], ar["similarity"]["corner_rms_residual_m"], ar["residual"]["box_corner_rms_after_final_m"]),
        "Final affine canonical axis scales: %s    photo SfM points inside target box (ROI): %.1f%%" % (
            str([round(v, 3) for v in ar["bbox_correction"]["axis_scale_canonical_XYZ"]]), 100.0 * ar["residual"]["photo_sparse_points_inside_target_box_ratio_roi"]),
        "Seed pair: %s    chain fallback used: %s    BA rounds: %d    SfM world scale normalized by seed baseline (=1)" % (
            sfm_json["seed"]["pair"], sfm_json["registration"]["chain_fallback_used"], len(sfm_json["bundle_adjustment"])),
        "Outputs: final_room_model.json, room_geometry.json, sfm_result.json, room_uv_layout.png, tex_floor/ceiling/wall_*.png",
    ]
    yy = 928
    for k, line in enumerate(lines):
        dr.text((50, yy), line, fill=(220, 228, 238) if k < 5 else (160, 175, 190))
        yy += 37
    canvas.save(str(Path(out_dir) / "preview.png"))


# ============================================================================
# main
# ============================================================================
def update_diagnostics(out_dir, extra=None):
    out_dir = Path(out_dir)
    diag = {"generator": "room_recon.py", "artifacts_dir": str(out_dir)}
    try:
        diag["sfm_result_summary"] = load_json(out_dir / "sfm_result.json")["quality"]
    except Exception:
        pass
    try:
        g = load_json(out_dir / "room_geometry.json")
        diag["room_geometry"] = {"room_size_units": g.get("room_size_units"),
                                 "room_size_m_estimate": g.get("room_size_m_estimate"),
                                 "room_size_m": g.get("room_size_m"),
                                 "bounds": g.get("room_bounds_room_coords"),
                                 "plane_count": len(g.get("planes", [])),
                                 "plane_detection_summary": {k: g["plane_detection"].get(k) for k in
                                                             ("num_ransac_planes", "valid_vertical_wall_plane_ids", "horizontal_plane_ids",
                                                              "selected_primary_wall_plane", "snapped_box_sides", "fallback_used")}}
    except Exception:
        pass
    try:
        tm = load_json(out_dir / "stage4_textures.json")
        diag["textures"] = [{"plane": m["plane_id"], "tex": m["tex"], "resolution": m["resolution"],
                             "coverage": round(m["coverage_valid_ratio"], 4), "cameras": len(m["cameras_used"])} for m in tm["planes"]]
    except Exception:
        pass
    try:
        fm = load_json(out_dir / "final_room_model.json")
        diag["final_model"] = {"plane_count": fm["plane_count"], "textures": fm["textures"],
                               "room_dimensions_m": fm["room"]["dimensions_m"],
                               "residual": fm["alignment"]["residual"],
                               "orientation": {k: fm["alignment"]["orientation"].get(k) for k in ("selected_k", "selected_yaw_deg", "selected_mean_nn_canonical")}}
    except Exception:
        pass
    try:
        if extra:
            diag.update(extra)
    except Exception:
        pass
    diag["limitations"] = [
        "SfM uses approximate fixed pinhole intrinsics (no distortion/PnP extrinsics calibration); scale is arbitrary until stage 5.",
        "Sparse points concentrate on textured furniture/bed; untextured wall/floor/ceiling planes rely on the robust camera-constrained box and vertical-plane snapping, then 3DGS bbox axis calibration.",
        "Photo-derived SfM box dimensions are noticeably anisotropic relative to 3DGS (only one true full-height wall plane was confirmed by RANSAC; room box is camera-constrained quantile fallback snapped to that wall). Final bbox correction therefore applies per-canonical-axis scale to meet 3DGS dimensions, so photo textures are stretched/compressed accordingly.",
        "Texture baking has no dense depth/MVS; occlusion uses sparse SfM depth cells and top-2 color consistency, so moving objects or untextured occluders can leave localized artifacts.",
        "No 3DGS rendering or texture fusion is performed; 3DGS is used only for outlier-filtered bbox/density alignment.",
    ]
    save_json(out_dir / "diagnostics.json", diag)


def main():
    ap = argparse.ArgumentParser(description="Offline photo 3D room reconstruction (cv2/numpy/scipy/PIL)")
    ap.add_argument("--stage", default="all", choices=["all", "features", "sfm", "geometry", "textures", "align"])
    ap.add_argument("--photos", default=str(DEFAULT_PHOTO_DIR))
    ap.add_argument("--ply", default=str(DEFAULT_PLY))
    ap.add_argument("--out", default=str(DEFAULT_OUT))
    args = ap.parse_args()
    out_dir = Path(args.out); out_dir.mkdir(parents=True, exist_ok=True)
    photo_dir = Path(args.photos)
    t_start = time.time()
    timings = {}

    def need(stage_name, fn):
        t0 = time.time(); res = fn(); timings[stage_name] = round(time.time() - t0, 2); log("[time] %s: %.1fs" % (stage_name, timings[stage_name])); return res

    stage = args.stage
    stage1 = None
    if stage in ("all", "features"):
        stage1 = need("stage1_features", lambda: stage1_features(photo_dir, out_dir))
    else:
        stage1 = load_stage1(out_dir)
    sfm_json = sfm = geo = geo_pkl = tex_meta = final_model = align_pkl = None
    if stage in ("all", "sfm"):
        sfm_json, sfm = need("stage2_sfm", lambda: stage2_sfm(stage1, out_dir, photo_dir))
    elif stage in ("geometry", "textures", "align"):
        with open(out_dir / "stage2_sfm.pkl", "rb") as f:
            sfm = pickle.load(f)
        sfm_json = load_json(out_dir / "sfm_result.json")
    if stage in ("all", "geometry"):
        geo_json, geo_pkl = need("stage3_geometry", lambda: stage3_geometry(sfm, out_dir))
        geo = geo_json
    elif stage in ("textures", "align"):
        with open(out_dir / "stage3_geometry.pkl", "rb") as f:
            geo_pkl = pickle.load(f)
        geo = load_json(out_dir / "room_geometry.json")
    if stage in ("all", "textures"):
        tex_meta = need("stage4_textures", lambda: stage4_textures(sfm, stage1, geo, out_dir, photo_dir))
    elif stage == "align":
        tex_meta = load_json(out_dir / "stage4_textures.json")
    if stage in ("all", "align"):
        final_model, align_pkl = need("stage5_align", lambda: stage5_align(sfm, geo, geo_pkl, out_dir, Path(args.ply)))
        try:
            need("preview", lambda: make_preview(out_dir, stage1, sfm, final_model, align_pkl, sfm_json))
        except Exception as e:
            log("[preview] error: %s" % e)
    # persist timings in existing diagnostics
    try:
        diag = load_json(out_dir / "diagnostics.json") if (out_dir / "diagnostics.json").exists() else {}
    except Exception:
        diag = {}
    old_times = diag.get("stage_timings_seconds", {}) if isinstance(diag, dict) else {}
    old_times.update(timings)
    update_diagnostics(out_dir, {"stage_timings_seconds": old_times,
                                 "last_invocation_elapsed_seconds": round(time.time() - t_start, 2),
                                 "total_elapsed_seconds": round(float(sum(old_times.values())), 2)})
    log("[main] stage=%s finished in %.1fs; outputs in %s" % (stage, time.time() - t_start, out_dir))


if __name__ == "__main__":
    main()

