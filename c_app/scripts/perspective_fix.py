#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""perspective_fix.py - 四角透视校正 / 自动文档四角检测（OpenCV 可选）

依赖：opencv-python (cv2) + numpy。未安装时任何处理函数都会抛出
PerspectiveError(code="cv2_missing")，不会生成伪造图片。

公开 API:
    perspective_fix(in_path, out_path, corners) -> dict
        corners: 4 个源图像像素坐标 [x, y]（顺序任意，内部按顺时针重排为 TL,TR,BR,BL）
        输出校正后的 PNG 到 out_path，并在同名 .json（out_path 去扩展名 + .json）
        记录 corners、3x3 matrix、输出宽高、method。
    auto_fix(in_path, out_path) -> dict
        自动阈值/边缘 + 最大四边形轮廓近似；失败抛 PerspectiveError(
        code="auto_detect_failed")，提示使用 --corners 手填四角。
    order_corners(corners) -> list[[x,y],...]
    cv2_available() -> bool

错误码:
    cv2_missing / input_not_found / read_failed / invalid_corners /
    auto_detect_failed / invalid_output / write_failed

CLI:
    python perspective_fix.py <in> <out> --corners "x1,y1;x2,y2;x3,y3;x4,y4"
    python perspective_fix.py <in> <out> --auto
    成功输出 JSON（含 matrix/corners/...）退出码 0；失败输出
    {"ok": false, "error_code": "...", "error": "..."} 退出码 2。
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
except Exception as _e:  # pragma: no cover - 视部署环境而定
    cv2 = None
    np = None
    CV2_AVAILABLE = False
    CV2_IMPORT_ERROR = "%s: %s" % (type(_e).__name__, _e)


class PerspectiveError(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code
        self.message = message


def cv2_available():
    return bool(CV2_AVAILABLE)


def _require_cv2():
    if not CV2_AVAILABLE:
        raise PerspectiveError(
            "cv2_missing",
            "未安装 OpenCV（cv2/numpy）：%s；透视校正功能不可用，未生成任何图片" % CV2_IMPORT_ERROR)


def _read_color(path):
    if not path or not os.path.isfile(path):
        raise PerspectiveError("input_not_found", "输入文件不存在：%s" % path)
    try:
        data = np.fromfile(path, dtype=np.uint8)
        img = cv2.imdecode(data, cv2.IMREAD_COLOR)
    except Exception as e:
        raise PerspectiveError("read_failed", "读取输入图像失败：%s: %s" % (type(e).__name__, e))
    if img is None:
        raise PerspectiveError("read_failed", "无法解码输入图像（不支持或已损坏）：%s" % path)
    return img


def _write_png(path, img):
    if not path:
        raise PerspectiveError("invalid_output", "缺少输出路径")
    try:
        parent = os.path.dirname(os.path.abspath(path))
        if parent and not os.path.isdir(parent):
            os.makedirs(parent, exist_ok=True)
        ok, buf = cv2.imencode(".png", img)
        if not ok:
            raise RuntimeError("cv2.imencode 返回失败")
        buf.tofile(path)
    except PerspectiveError:
        raise
    except Exception as e:
        raise PerspectiveError("write_failed", "写出 PNG 失败：%s: %s" % (type(e).__name__, e))


def order_corners(corners):
    """把 4 个点按顺时针排序并旋转到 TL,TR,BR,BL；非法输入抛 invalid_corners。"""
    if not isinstance(corners, (list, tuple)) or len(corners) != 4:
        raise PerspectiveError("invalid_corners", "corners 必须为 4 个 [x, y] 像素坐标")
    pts = []
    for p in corners:
        if not isinstance(p, (list, tuple)) or len(p) != 2:
            raise PerspectiveError("invalid_corners", "每个角点必须为 [x, y] 两个数值：%r" % (p,))
        try:
            x = float(p[0])
            y = float(p[1])
        except Exception:
            raise PerspectiveError("invalid_corners", "角点坐标不是数值：%r" % (p,))
        if not (math.isfinite(x) and math.isfinite(y)):
            raise PerspectiveError("invalid_corners", "角点坐标包含 NaN/Inf：%r" % (p,))
        pts.append((x, y))
    # 退化多边形面积检查（鞋带公式）
    area2 = 0.0
    for i in range(4):
        x1, y1 = pts[i]
        x2, y2 = pts[(i + 1) % 4]
        area2 += x1 * y2 - x2 * y1
    area = abs(area2) / 2.0
    if area < 1.0:
        raise PerspectiveError("invalid_corners", "四角退化（多边形面积≈0），请检查角点顺序/坐标")
    # 按质心角度排序（图像坐标 y 向下，角度递增为顺时针），再旋转到 TL（x+y 最小）
    if np is not None:
        arr = np.array(pts, dtype=np.float64)
        cx, cy = arr[:, 0].mean(), arr[:, 1].mean()
        angles = np.arctan2(arr[:, 1] - cy, arr[:, 0] - cx)
        order = np.argsort(angles)
        ordered = arr[order]
        k = int(np.argmin(ordered[:, 0] + ordered[:, 1]))
        ordered = np.roll(ordered, -k, axis=0)
        return [[float(x), float(y)] for x, y in ordered]
    # 无 numpy 的纯 Python 回退（理论上不可达，因为先要求 cv2/numpy）
    cx = sum(p[0] for p in pts) / 4.0
    cy = sum(p[1] for p in pts) / 4.0
    ordered = sorted(pts, key=lambda p: math.atan2(p[1] - cy, p[0] - cx))
    k = min(range(4), key=lambda i: ordered[i][0] + ordered[i][1])
    ordered = ordered[k:] + ordered[:k]
    return [[x, y] for x, y in ordered]


def _sidecar_path(out_path):
    return os.path.splitext(out_path)[0] + ".json"


def _fix_with_ordered_corners(in_path, out_path, ordered, method):
    img = _read_color(in_path)
    src = np.array(ordered, dtype=np.float32)
    # 输出尺寸：对边最大欧氏距离（保证四边形完整落入矩形）
    def dist(a, b):
        return math.hypot(float(a[0] - b[0]), float(a[1] - b[1]))
    width = int(round(max(dist(ordered[0], ordered[1]), dist(ordered[3], ordered[2]))))
    height = int(round(max(dist(ordered[0], ordered[3]), dist(ordered[1], ordered[2]))))
    if width < 2 or height < 2:
        raise PerspectiveError("invalid_corners", "四角计算出的输出尺寸过小（%dx%d），无法校正" % (width, height))
    dst = np.array([[0, 0], [width - 1, 0], [width - 1, height - 1], [0, height - 1]], dtype=np.float32)
    matrix = cv2.getPerspectiveTransform(src, dst)
    try:
        warped = cv2.warpPerspective(
            img, matrix, (width, height),
            flags=cv2.INTER_LINEAR,
            borderMode=cv2.BORDER_CONSTANT,
            borderValue=(255, 255, 255),
        )
    except Exception as e:
        raise PerspectiveError("write_failed", "透视变换失败：%s: %s" % (type(e).__name__, e))
    _write_png(out_path, warped)
    result = {
        "ok": True,
        "input": os.path.abspath(in_path),
        "output": os.path.abspath(out_path),
        "corners": [[float(x), float(y)] for x, y in ordered],
        "matrix": [[float(v) for v in row] for row in matrix.tolist()],
        "matrix_shape": [3, 3],
        "output_width": width,
        "output_height": height,
        "method": method,
        "json": os.path.abspath(_sidecar_path(out_path)),
    }
    try:
        with open(_sidecar_path(out_path), "w", encoding="utf-8") as f:
            json.dump(result, f, ensure_ascii=False, indent=2)
    except Exception as e:
        raise PerspectiveError("write_failed", "写出元数据 JSON 失败：%s: %s" % (type(e).__name__, e))
    return result


def perspective_fix(in_path, out_path, corners):
    """四角透视校正：输入源图像四个像素角点，输出校正 PNG 及同名 .json。"""
    _require_cv2()
    ordered = order_corners(corners)
    return _fix_with_ordered_corners(in_path, out_path, ordered, method="perspective_fix")


def _detect_quad(img):
    """尝试从图像中检测最大四边形轮廓，返回有序四角或 None。"""
    gray = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY)
    blur = cv2.GaussianBlur(gray, (5, 5), 0)
    h, w = gray.shape[:2]
    min_area = h * w * 0.03
    candidates = []
    # 1) Otsu 二值（含反相）；2) Canny 边缘 + 膨胀；3) 简单阈值
    masks = []
    try:
        _, otsu = cv2.threshold(blur, 0, 255, cv2.THRESH_BINARY + cv2.THRESH_OTSU)
        masks.append(otsu)
        masks.append(cv2.bitwise_not(otsu))
    except Exception:
        pass
    try:
        edges = cv2.Canny(blur, 50, 150)
        kernel = np.ones((3, 3), np.uint8)
        masks.append(cv2.dilate(edges, kernel, iterations=1))
        masks.append(edges)
    except Exception:
        pass
    for mask in masks:
        try:
            contours, _ = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
        except Exception:
            continue
        contours = sorted(contours, key=cv2.contourArea, reverse=True)[:8]
        for cnt in contours:
            area = cv2.contourArea(cnt)
            if area < min_area:
                continue
            # 整幅图像边界（纯色/噪声图的伪轮廓）不算文档四边形，避免“假装检测成功”
            bx, by, bw, bh = cv2.boundingRect(cnt)
            if area > 0.985 * w * h or (bw >= w - 1 and bh >= h - 1):
                continue
            peri = cv2.arcLength(cnt, True)
            if peri <= 0:
                continue
            for eps in (0.015, 0.02, 0.03, 0.04, 0.05):
                approx = cv2.approxPolyDP(cnt, eps * peri, True)
                if len(approx) == 4 and cv2.isContourConvex(approx):
                    # 排除几乎占满整幅图且没有明显透视/留边的整图轮廓？保留，但要求面积 < 0.999*w*h 时优先
                    pts = [[float(p[0][0]), float(p[0][1])] for p in approx]
                    candidates.append((area, pts))
                    break
    if not candidates:
        return None
    # 优先选择面积最大的四边形；若最大轮廓就是整幅图像边界而存在稍小的内部四边形，仍以最大为准
    candidates.sort(key=lambda x: x[0], reverse=True)
    return candidates[0][1]


def auto_fix(in_path, out_path):
    """自动检测图像中最大四边形并透视校正；失败提示手填 corners。"""
    _require_cv2()
    img = _read_color(in_path)
    quad = _detect_quad(img)
    if not quad:
        raise PerspectiveError(
            "auto_detect_failed",
            "自动检测文档四角失败（未找到有效凸四边形轮廓）；请使用 --corners \"x1,y1;x2,y2;x3,y3;x4,y4\" 手填四角像素坐标")
    ordered = order_corners(quad)
    return _fix_with_ordered_corners(in_path, out_path, ordered, method="auto_perspective")


def parse_corners_text(text):
    """解析 CLI --corners：'x1,y1;x2,y2;x3,y3;x4,y4' 或 JSON 数组。"""
    if not isinstance(text, str) or not text.strip():
        raise PerspectiveError("invalid_corners", "缺少 --corners 参数")
    s = text.strip()
    try:
        if s.startswith("["):
            data = json.loads(s)
            return [[float(p[0]), float(p[1])] for p in data]
    except Exception as e:
        raise PerspectiveError("invalid_corners", "解析 JSON corners 失败：%s" % e)
    parts = [p for p in s.replace(";", " ").split() if p]
    if len(parts) != 4:
        raise PerspectiveError("invalid_corners", "corners 需要 4 组 x,y，用分号或空格分隔：%r" % text)
    pts = []
    for p in parts:
        xy = p.split(",")
        if len(xy) != 2:
            raise PerspectiveError("invalid_corners", "角点格式应为 x,y：%r" % p)
        try:
            pts.append([float(xy[0]), float(xy[1])])
        except ValueError:
            raise PerspectiveError("invalid_corners", "角点坐标不是数值：%r" % p)
    return pts


def _main(argv=None):
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser(description="四角透视校正（需要 OpenCV；未安装返回 cv2_missing）")
    ap.add_argument("input", help="输入图像路径")
    ap.add_argument("output", help="输出校正 PNG 路径")
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--corners", help="四个角点像素坐标：x1,y1;x2,y2;x3,y3;x4,y4")
    g.add_argument("--auto", action="store_true", help="自动检测最大四边形（失败时提示手填）")
    args = ap.parse_args(argv)
    try:
        if args.auto:
            res = auto_fix(args.input, args.output)
        else:
            res = perspective_fix(args.input, args.output, parse_corners_text(args.corners))
    except PerspectiveError as e:
        print(json.dumps({"ok": False, "error_code": e.code, "error": str(e)}, ensure_ascii=False))
        return 2
    except Exception as e:
        print(json.dumps({"ok": False, "error_code": "unexpected_error", "error": "%s: %s" % (type(e).__name__, e)}, ensure_ascii=False))
        return 2
    print(json.dumps(res, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(_main())
