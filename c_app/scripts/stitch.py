#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""stitch.py - 简单水平/垂直重叠拼接（OpenCV 可选）

依赖：opencv-python (cv2) + numpy。未安装时任何处理函数都会抛出
StitchError(code="cv2_missing")，不会生成伪造图片。

两种拼接方式：
  1. overlap=None（自动对齐）：把相邻图当作水平/垂直切片，使用灰度模板匹配
     （cv2.matchTemplate / TM_CCOEFF_NORMED）估计重叠宽度/高度；
     要求相邻图在拼接方向的垂直维度尺寸一致（水平拼接高度一致，垂直拼接宽度一致），
     匹配相关度必须 >= 0.80 且重叠合理，否则抛 alignment_failed，并提示使用
     overlap 参数提供已知重叠比例（不伪造“对齐成功”）。
     返回 method="template_match"。
  2. overlap=ratio（已知重叠比例，0<ratio<1）：按相邻图较短边长 * ratio 计算重叠像素，
     从后一张图裁掉重叠部分后顺序拼接；尺寸不一致时按上/左对齐并填白。
     返回 method="known_overlap_crop"。

公开 API:
    stitch(files, out_path, mode='horizontal', overlap=None) -> dict
    cv2_available() -> bool

错误码:
    cv2_missing / invalid_input / input_not_found / read_failed /
    alignment_failed / write_failed

CLI:
    python stitch.py -o out.png --mode horizontal [--overlap 0.2] a.png b.png ...
"""
import argparse
import json
import math
import os
import sys

try:
    import cv2  # type: ignore
    import numpy as np  # type: ignore
    CV2_AVAILABLE = True
    CV2_IMPORT_ERROR = ""
except Exception as _e:  # pragma: no cover
    cv2 = None
    np = None
    CV2_AVAILABLE = False
    CV2_IMPORT_ERROR = "%s: %s" % (type(_e).__name__, _e)


class StitchError(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code
        self.message = message


def cv2_available():
    return bool(CV2_AVAILABLE)


def _require_cv2():
    if not CV2_AVAILABLE:
        raise StitchError(
            "cv2_missing",
            "未安装 OpenCV（cv2/numpy）：%s；图像拼接功能不可用，未生成任何图片" % CV2_IMPORT_ERROR)


def _read_color(path):
    if not path or not os.path.isfile(path):
        raise StitchError("input_not_found", "输入文件不存在：%s" % path)
    try:
        data = np.fromfile(path, dtype=np.uint8)
        img = cv2.imdecode(data, cv2.IMREAD_COLOR)
    except Exception as e:
        raise StitchError("read_failed", "读取输入图像失败：%s: %s" % (type(e).__name__, e))
    if img is None:
        raise StitchError("read_failed", "无法解码输入图像（不支持或已损坏）：%s" % path)
    return img


def _write_png(path, img):
    try:
        parent = os.path.dirname(os.path.abspath(path))
        if parent and not os.path.isdir(parent):
            os.makedirs(parent, exist_ok=True)
        ok, buf = cv2.imencode(".png", img)
        if not ok:
            raise RuntimeError("cv2.imencode 返回失败")
        buf.tofile(path)
    except Exception as e:
        raise StitchError("write_failed", "写出 PNG 失败：%s: %s" % (type(e).__name__, e))


def _estimate_overlap(prev_gray, curr_gray, mode):
    """用模板匹配估计 prev 与 curr 的重叠尺寸；失败返回 (None, 0.0)。

    水平：curr 左侧 tw 列作为模板，在 prev 中搜索其左上角 x；
          overlap = prev_w - x。
    垂直：curr 顶部 th 行作为模板，在 prev 中搜索其左上角 y；
          overlap = prev_h - y。
    """
    ph, pw = prev_gray.shape[:2]
    ch, cw = curr_gray.shape[:2]
    best = (None, 0.0)
    if mode == "horizontal":
        if ph != ch:
            return None, 0.0
        widths = []
        for w in (min(64, cw // 2, pw), min(32, cw // 2, pw), min(16, cw // 2, pw)):
            if w >= 4 and w < cw and w <= pw and w not in widths:
                widths.append(w)
        for tw in widths:
            tmpl = curr_gray[:, :tw]
            if float(tmpl.std()) < 1e-6:
                continue  # 纯色模板无区分度
            res = cv2.matchTemplate(prev_gray, tmpl, cv2.TM_CCOEFF_NORMED)
            _, maxval, _, maxloc = cv2.minMaxLoc(res)
            if not math.isfinite(maxval):
                continue
            x = int(maxloc[0])
            overlap = pw - x
            if 0 < overlap < min(pw, cw) and maxval > best[1]:
                best = (int(overlap), float(maxval))
        return best
    # vertical
    if pw != cw:
        return None, 0.0
    heights = []
    for h in (min(64, ch // 2, ph), min(32, ch // 2, ph), min(16, ch // 2, ph)):
        if h >= 4 and h < ch and h <= ph and h not in heights:
            heights.append(h)
    for th in heights:
        tmpl = curr_gray[:th, :]
        if float(tmpl.std()) < 1e-6:
            continue
        res = cv2.matchTemplate(prev_gray, tmpl, cv2.TM_CCOEFF_NORMED)
        _, maxval, _, maxloc = cv2.minMaxLoc(res)
        if not math.isfinite(maxval):
            continue
        y = int(maxloc[1])
        overlap = ph - y
        if 0 < overlap < min(ph, ch) and maxval > best[1]:
            best = (int(overlap), float(maxval))
    return best


def _validate_overlap_param(overlap):
    if overlap is None:
        return None
    if isinstance(overlap, bool) or not isinstance(overlap, (int, float)):
        raise StitchError("invalid_input", "overlap 必须为 0 到 1 之间的比例数值（如 0.2）")
    val = float(overlap)
    if not (math.isfinite(val) and 0.0 < val < 1.0):
        raise StitchError("invalid_input", "overlap 比例必须在 (0, 1) 之间（当前 %r）" % (overlap,))
    return val


def stitch(files, out_path, mode="horizontal", overlap=None):
    """拼接图像文件，写出 PNG，返回元数据 dict。

    Args:
        files: 按从左到右（horizontal）或从上到下（vertical）顺序给出的图像路径序列。
        out_path: 输出 PNG 路径。
        mode: 'horizontal' 或 'vertical'。
        overlap: None=自动模板匹配；或 (0,1) 重叠比例，使用已知比例裁剪拼接。
    """
    _require_cv2()
    if mode not in ("horizontal", "vertical"):
        raise StitchError("invalid_input", "mode 必须为 'horizontal' 或 'vertical'（当前 %r）" % (mode,))
    if not isinstance(files, (list, tuple)) or len(files) < 2:
        raise StitchError("invalid_input", "至少需要 2 个输入图像文件")
    if not out_path:
        raise StitchError("invalid_input", "缺少输出路径")
    ratio = _validate_overlap_param(overlap)

    imgs = [_read_color(f) for f in files]
    method = "known_overlap_crop" if ratio is not None else "template_match"
    overlaps = []
    scores = []

    if ratio is None:
        prev_gray = cv2.cvtColor(imgs[0], cv2.COLOR_BGR2GRAY).astype(np.float32)
        for i in range(1, len(imgs)):
            curr = imgs[i]
            if mode == "horizontal" and curr.shape[0] != imgs[0].shape[0]:
                raise StitchError(
                    "alignment_failed",
                    "自动对齐失败：水平拼接要求相邻图高度一致（第 1 张高 %d，第 %d 张高 %d）；"
                    "请改用 overlap 参数提供已知重叠比例进行裁剪拼接"
                    % (imgs[0].shape[0], i + 1, curr.shape[0]))
            if mode == "vertical" and curr.shape[1] != imgs[0].shape[1]:
                raise StitchError(
                    "alignment_failed",
                    "自动对齐失败：垂直拼接要求相邻图宽度一致（第 1 张宽 %d，第 %d 张宽 %d）；"
                    "请改用 overlap 参数提供已知重叠比例进行裁剪拼接"
                    % (imgs[0].shape[1], i + 1, curr.shape[1]))
            curr_gray = cv2.cvtColor(curr, cv2.COLOR_BGR2GRAY).astype(np.float32)
            ov, score = _estimate_overlap(prev_gray, curr_gray, mode)
            if ov is None or score < 0.80:
                raise StitchError(
                    "alignment_failed",
                    "自动对齐失败：第 %d/%d 张图模板相关度不足（score=%.3f）；"
                    "请通过 overlap 参数提供已知重叠比例（0<ratio<1）进行裁剪拼接"
                    % (i, i + 1, score))
            overlaps.append(int(ov))
            scores.append(round(float(score), 4))
            prev_gray = curr_gray
    else:
        for i in range(1, len(imgs)):
            prev = imgs[i - 1]
            curr = imgs[i]
            if mode == "horizontal":
                base = min(prev.shape[1], curr.shape[1])
                ov = int(round(base * ratio))
                if ov <= 0 or ov >= min(prev.shape[1], curr.shape[1]):
                    raise StitchError("invalid_input", "overlap 比例换算出的重叠像素非法（%d）" % ov)
            else:
                base = min(prev.shape[0], curr.shape[0])
                ov = int(round(base * ratio))
                if ov <= 0 or ov >= min(prev.shape[0], curr.shape[0]):
                    raise StitchError("invalid_input", "overlap 比例换算出的重叠像素非法（%d）" % ov)
            overlaps.append(int(ov))

    # 组装画布（白底；按上/左对齐；裁掉后一张图的重叠部分后顺序拼接）
    if mode == "horizontal":
        total_w = imgs[0].shape[1] + sum(im.shape[1] - ov for im, ov in zip(imgs[1:], overlaps))
        total_h = max(im.shape[0] for im in imgs)
        canvas = np.full((total_h, total_w, 3), 255, dtype=np.uint8)
        cursor = 0
        first = imgs[0]
        canvas[0:first.shape[0], 0:first.shape[1]] = first
        cursor = first.shape[1]
        placements = [{"file": os.path.abspath(files[0]), "x": 0, "y": 0, "cropped": 0}]
        for i in range(1, len(imgs)):
            curr = imgs[i]
            ov = overlaps[i - 1]
            piece = curr[:, ov:]
            h, w = piece.shape[:2]
            canvas[0:h, cursor:cursor + w] = piece
            placements.append({"file": os.path.abspath(files[i]), "x": cursor - ov, "y": 0, "cropped": ov})
            cursor += w
        if cursor != total_w:
            raise StitchError("write_failed", "内部错误：水平拼接画布宽度不一致（%d != %d）" % (cursor, total_w))
    else:
        total_h = imgs[0].shape[0] + sum(im.shape[0] - ov for im, ov in zip(imgs[1:], overlaps))
        total_w = max(im.shape[1] for im in imgs)
        canvas = np.full((total_h, total_w, 3), 255, dtype=np.uint8)
        first = imgs[0]
        canvas[0:first.shape[0], 0:first.shape[1]] = first
        cursor = first.shape[0]
        placements = [{"file": os.path.abspath(files[0]), "x": 0, "y": 0, "cropped": 0}]
        for i in range(1, len(imgs)):
            curr = imgs[i]
            ov = overlaps[i - 1]
            piece = curr[ov:, :]
            h, w = piece.shape[:2]
            canvas[cursor:cursor + h, 0:w] = piece
            placements.append({"file": os.path.abspath(files[i]), "x": 0, "y": cursor - ov, "cropped": ov})
            cursor += h
        if cursor != total_h:
            raise StitchError("write_failed", "内部错误：垂直拼接画布高度不一致（%d != %d）" % (cursor, total_h))

    _write_png(out_path, canvas)
    return {
        "ok": True,
        "output": os.path.abspath(out_path),
        "method": method,
        "mode": mode,
        "files": [os.path.abspath(f) for f in files],
        "width": int(total_w),
        "height": int(total_h),
        "overlaps": overlaps,
        "scores": scores,
        "overlap_ratio": ratio,
        "placements": placements,
    }


def _main(argv=None):
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser(description="水平/垂直重叠拼接（需要 OpenCV；未安装返回 cv2_missing）")
    ap.add_argument("files", nargs="+", help="按拼接顺序排列的图像文件")
    ap.add_argument("-o", "--out", required=True, help="输出 PNG 路径")
    ap.add_argument("--mode", default="horizontal", help="horizontal 或 vertical")
    ap.add_argument("--overlap", type=float, default=None, help="已知重叠比例 (0,1)；省略则模板匹配自动对齐")
    args = ap.parse_args(argv)
    try:
        res = stitch(args.files, args.out, mode=args.mode, overlap=args.overlap)
    except StitchError as e:
        print(json.dumps({"ok": False, "error_code": e.code, "error": str(e)}, ensure_ascii=False))
        return 2
    except Exception as e:
        print(json.dumps({"ok": False, "error_code": "unexpected_error", "error": "%s: %s" % (type(e).__name__, e)}, ensure_ascii=False))
        return 2
    print(json.dumps(res, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(_main())
