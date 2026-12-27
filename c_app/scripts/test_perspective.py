#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_perspective.py - 透视校正与重叠拼接测试（OpenCV 可选）

有 cv2 时：
  * 生成已知透视文档图像，验证 perspective_fix 输出尺寸/内容/四角与 matrix JSON；
  * 验证 auto_fix 自动检测四边形（白纸/彩色块在深色背景上），以及检测失败时
    给出 auto_detect_failed + 手填 corners 提示；
  * 用切片图验证 stitch 水平/垂直模板匹配自动对齐、已知重叠比例裁剪拼接，
    以及无法对齐时明确抛 alignment_failed（提示 overlap 参数）。
无 cv2 时：
  * 明确 SKIP cv2 功能，仅验证 cv2_missing 错误码、不生成伪造文件与参数解析校验。
输出 [PASS]/[FAIL]/[SKIP]，无失败退出码 0。
"""
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import perspective_fix as pf  # noqa: E402
import stitch as st  # noqa: E402

try:
    import cv2  # type: ignore
    import numpy as np  # type: ignore
except Exception:
    cv2 = None
    np = None


class Runner:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.skipped = 0
        self.failures = []

    def section(self, name):
        print("\n=== %s ===" % name)

    def check(self, name, cond, detail=""):
        ok = bool(cond)
        if ok:
            self.passed += 1
            print("[PASS] %s" % name)
        else:
            self.failed += 1
            self.failures.append((name, detail))
            print("[FAIL] %s%s" % (name, (" | " + str(detail)) if detail else ""))
        return ok

    def skip(self, name, reason=""):
        self.skipped += 1
        print("[SKIP] %s%s" % (name, (" | " + reason) if reason else ""))

    def finish(self):
        print("\n=== SUMMARY ===")
        print("passed=%d failed=%d skipped=%d" % (self.passed, self.failed, self.skipped))
        if self.failed:
            for name, detail in self.failures:
                print("  FAILED: %s | %s" % (name, detail))
            print("RESULT: FAIL")
            return 1
        print("RESULT: PASS")
        return 0


def read_png_cv(path):
    data = np.fromfile(path, dtype=np.uint8)
    return cv2.imdecode(data, cv2.IMREAD_COLOR)


def write_png_cv(path, img):
    parent = os.path.dirname(os.path.abspath(path))
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    ok, buf = cv2.imencode(".png", img)
    assert ok
    buf.tofile(path)


def corner_dist(a, b):
    return math.hypot(a[0] - b[0], a[1] - b[1])


def block_mean(img, cx, cy, radius=6):
    h, w = img.shape[:2]
    x0 = max(0, min(w - 1, int(round(cx)) - radius))
    x1 = max(x0 + 1, min(w, int(round(cx)) + radius + 1))
    y0 = max(0, min(h - 1, int(round(cy)) - radius))
    y1 = max(y0 + 1, min(h, int(round(cy)) + radius + 1))
    patch = img[y0:y1, x0:x1].reshape(-1, 3)
    return patch.mean(axis=0)  # BGR


def main():
    r = Runner()
    tmp = tempfile.mkdtemp(prefix="test_perspective_")
    has_cv2 = (cv2 is not None and np is not None and pf.cv2_available() and st.cv2_available())
    print("cv2_available=%s (perspective=%s stitch=%s)" % (has_cv2, pf.cv2_available(), st.cv2_available()))
    try:
        if not has_cv2:
            r.section("cv2 未安装：错误码与参数校验（SKIP cv2 功能）")
            r.skip("透视校正/自动检测/拼接的 cv2 功能", "本机未安装 opencv-python")
            in_fake = os.path.join(tmp, "in.png")
            with open(in_fake, "wb") as f:
                f.write(b"")
            out_fake = os.path.join(tmp, "out.png")
            code_p = ""
            try:
                pf.perspective_fix(in_fake, out_fake, [[0, 0], [100, 0], [100, 100], [0, 100]])
            except pf.PerspectiveError as e:
                code_p = e.code
            r.check("perspective_fix 未装 cv2 返回 cv2_missing 且不生成文件",
                    code_p == "cv2_missing" and not os.path.exists(out_fake), code_p)
            code_a = ""
            try:
                pf.auto_fix(in_fake, out_fake)
            except pf.PerspectiveError as e:
                code_a = e.code
            r.check("auto_fix 未装 cv2 返回 cv2_missing 且不生成文件",
                    code_a == "cv2_missing" and not os.path.exists(out_fake), code_a)
            code_s = ""
            try:
                st.stitch([in_fake, in_fake], out_fake, mode="horizontal")
            except st.StitchError as e:
                code_s = e.code
            r.check("stitch 未装 cv2 返回 cv2_missing 且不生成文件",
                    code_s == "cv2_missing" and not os.path.exists(out_fake), code_s)
            # 参数解析不依赖 cv2
            bad_parse = 0
            for txt in ["", "1,2;3,4", "a,b;c,d;e,f;g,h", "[1,2,3]"]:
                try:
                    pf.parse_corners_text(txt)
                except pf.PerspectiveError as e:
                    if e.code == "invalid_corners":
                        bad_parse += 1
            r.check("parse_corners_text 非法输入返回 invalid_corners", bad_parse == 4, bad_parse)
            bad_ov = 0
            for ov in [0, 1, 1.5, -0.2, "0.2", True]:
                try:
                    st._validate_overlap_param(ov)
                except st.StitchError as e:
                    if e.code == "invalid_input":
                        bad_ov += 1
            r.check("overlap 参数校验非法输入返回 invalid_input", bad_ov == 6, bad_ov)
            # CLI 在 cv2 缺失时输出 JSON error_code=cv2_missing
            p = subprocess.run([sys.executable, os.path.join(SCRIPT_DIR, "perspective_fix.py"),
                                in_fake, out_fake, "--corners", "0,0;100,0;100,100;0,100"],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
            try:
                j = json.loads(p.stdout.decode("utf-8", "replace"))
            except Exception:
                j = {}
            r.check("perspective CLI cv2 缺失返回 JSON error_code=cv2_missing",
                    p.returncode != 0 and j.get("error_code") == "cv2_missing", (p.returncode, j))
            return r.finish()

        r.section("环境")
        print("OpenCV %s, numpy %s" % (cv2.__version__, np.__version__))

        # ---------------- 构造透视文档场景 ----------------
        dw, dh = 300, 200
        doc = np.full((dh, dw, 3), 255, dtype=np.uint8)
        # BGR 色块（留出 30px 白边，便于自动轮廓检测到完整纸张）
        doc[35:90, 35:135] = (0, 0, 255)      # 左上：红
        doc[35:90, 165:265] = (0, 255, 0)     # 右上：绿
        doc[110:165, 35:135] = (255, 0, 0)    # 左下：蓝
        doc[110:165, 165:265] = (0, 255, 255)  # 右下：黄
        # 中心白色底 + 黑色十字
        doc[88:112, 148:152] = 0
        doc[98:102, 138:162] = 0

        sw, sh = 700, 550
        quad = [[90.0, 80.0], [430.0, 50.0], [470.0, 420.0], [60.0, 390.0]]  # TL,TR,BR,BL
        src_doc = np.array([[0, 0], [dw - 1, 0], [dw - 1, dh - 1], [0, dh - 1]], dtype=np.float32)
        dst_quad = np.array(quad, dtype=np.float32)
        H = cv2.getPerspectiveTransform(src_doc, dst_quad)
        scene = cv2.warpPerspective(doc, H, (sw, sh), flags=cv2.INTER_LINEAR,
                                    borderMode=cv2.BORDER_CONSTANT, borderValue=(25, 25, 25))
        # 场景外框也填充深色（warper 已填）
        scene_path = os.path.join(tmp, "场景输入.png")
        write_png_cv(scene_path, scene)
        r.check("生成已知透视文档场景（中文路径 PNG）", os.path.isfile(scene_path) and os.path.getsize(scene_path) > 1000)

        exp_w = int(round(max(corner_dist(quad[0], quad[1]), corner_dist(quad[3], quad[2]))))
        exp_h = int(round(max(corner_dist(quad[0], quad[3]), corner_dist(quad[1], quad[2]))))
        print("期望校正尺寸: %dx%d" % (exp_w, exp_h))

        r.section("perspective_fix 四角透视校正")
        out_path = os.path.join(tmp, "中文输出", "校正结果.png")
        res = pf.perspective_fix(scene_path, out_path, quad)
        r.check("perspective_fix 返回 ok 且输出 PNG/JSON 存在",
                res.get("ok") is True and os.path.isfile(out_path) and os.path.isfile(os.path.splitext(out_path)[0] + ".json"),
                res)
        r.check("返回/JSON 记录 corners 与 3x3 matrix",
                res.get("corners") == [[float(x), float(y)] for x, y in quad]
                and isinstance(res.get("matrix"), list) and len(res["matrix"]) == 3
                and all(len(row) == 3 for row in res["matrix"]),
                {"corners": res.get("corners"), "matrix": res.get("matrix")})
        with open(os.path.splitext(out_path)[0] + ".json", "r", encoding="utf-8") as f:
            side = json.load(f)
        r.check("同名 .json 内容包含 corners/matrix/output_width/output_height/method",
                side.get("corners") == res.get("corners") and side.get("matrix") == res.get("matrix")
                and side.get("method") == "perspective_fix"
                and side.get("output_width") == exp_w and side.get("output_height") == exp_h, side)
        out_img = read_png_cv(out_path)
        r.check("校正输出尺寸与已知四角边长计算一致",
                out_img is not None and out_img.shape[1] == exp_w and out_img.shape[0] == exp_h,
                (None if out_img is None else out_img.shape, (exp_h, exp_w)))
        # 四个色块中心在文档坐标 (85,62),(215,62),(85,137),(215,137) -> 归一化 -> 校正图坐标
        def norm_pt(dx, dy):
            return (dx / (dw - 1) * (exp_w - 1), dy / (dh - 1) * (exp_h - 1))
        samples = {
            "红(左上)": (block_mean(out_img, *norm_pt(85, 62)), "red"),
            "绿(右上)": (block_mean(out_img, *norm_pt(215, 62)), "green"),
            "蓝(左下)": (block_mean(out_img, *norm_pt(85, 137)), "blue"),
            "黄(右下)": (block_mean(out_img, *norm_pt(215, 137)), "yellow"),
        }
        def color_ok(mean, name):
            b, g, rr = mean
            if name == "red":
                return rr > 180 and g < 90 and b < 90
            if name == "green":
                return g > 170 and rr < 100 and b < 100
            if name == "blue":
                return b > 180 and g < 90 and rr < 90
            if name == "yellow":
                return rr > 170 and g > 170 and b < 100
            return False
        r.check("校正后四角色块内容颜色正确（红/绿/蓝/黄）",
                all(color_ok(m, n) for m, n in samples.values()), samples)

        # auto_fix
        r.section("auto_fix 自动检测与失败提示")
        auto_out = os.path.join(tmp, "自动校正.png")
        ares = pf.auto_fix(scene_path, auto_out)
        auto_img = read_png_cv(auto_out) if os.path.isfile(auto_out) else None
        r.check("auto_fix 检测到四边形并生成 auto_perspective 输出",
                ares.get("ok") is True and ares.get("method") == "auto_perspective"
                and auto_img is not None and os.path.isfile(os.path.splitext(auto_out)[0] + ".json"), ares)
        r.check("auto_fix 输出尺寸接近已知四角尺寸（±15px）",
                auto_img is not None and abs(auto_img.shape[1] - exp_w) <= 15 and abs(auto_img.shape[0] - exp_h) <= 15,
                (None if auto_img is None else auto_img.shape, (exp_h, exp_w)))
        if auto_img is not None:
            ah, aw = auto_img.shape[:2]
            auto_samples = {
                "红(左上)": (block_mean(auto_img, 85 / (dw - 1) * (aw - 1), 62 / (dh - 1) * (ah - 1)), "red"),
                "绿(右上)": (block_mean(auto_img, 215 / (dw - 1) * (aw - 1), 62 / (dh - 1) * (ah - 1)), "green"),
                "蓝(左下)": (block_mean(auto_img, 85 / (dw - 1) * (aw - 1), 137 / (dh - 1) * (ah - 1)), "blue"),
                "黄(右下)": (block_mean(auto_img, 215 / (dw - 1) * (aw - 1), 137 / (dh - 1) * (ah - 1)), "yellow"),
            }
            r.check("auto_fix 校正内容颜色正确", all(color_ok(m, n) for m, n in auto_samples.values()), auto_samples)
        # auto detect failure: blank dark image
        blank_path = os.path.join(tmp, "blank_dark.png")
        write_png_cv(blank_path, np.full((320, 420, 3), 25, dtype=np.uint8))
        blank_out = os.path.join(tmp, "blank_out.png")
        auto_err = None
        try:
            pf.auto_fix(blank_path, blank_out)
        except pf.PerspectiveError as e:
            auto_err = e
        r.check("auto_fix 纯色图失败返回 auto_detect_failed 且提示手填 corners、不生成输出",
                auto_err is not None and auto_err.code == "auto_detect_failed"
                and "corners" in str(auto_err) and not os.path.exists(blank_out),
                None if auto_err is None else (auto_err.code, str(auto_err)))

        # 参数与错误码
        r.section("perspective_fix 参数校验/CLI")
        err_cases = []
        for name, corners, expect in [
            ("3points", [[0, 0], [100, 0], [100, 100]], "invalid_corners"),
            ("degenerate", [[0, 0], [0, 0], [100, 100], [100, 100]], "invalid_corners"),
            ("nonnumeric", [["a", 0], [100, 0], [100, 100], [0, 100]], "invalid_corners"),
            ("nan", [[0, 0], [float("nan"), 0], [100, 100], [0, 100]], "invalid_corners"),
        ]:
            outp = os.path.join(tmp, "bad_%s.png" % name)
            got = ""
            try:
                pf.perspective_fix(scene_path, outp, corners)
            except pf.PerspectiveError as e:
                got = e.code
            if got != expect or os.path.exists(outp):
                err_cases.append((name, got, os.path.exists(outp)))
        r.check("非法角点（数量/退化/非数值/NaN）返回 invalid_corners 且不写文件", not err_cases, err_cases)
        got_nf = ""
        try:
            pf.perspective_fix(os.path.join(tmp, "missing.png"), os.path.join(tmp, "nf.png"), quad)
        except pf.PerspectiveError as e:
            got_nf = e.code
        r.check("输入文件不存在返回 input_not_found", got_nf == "input_not_found", got_nf)
        corrupt = os.path.join(tmp, "bad.png")
        with open(corrupt, "wb") as f:
            f.write(b"not an image")
        got_rf = ""
        try:
            pf.perspective_fix(corrupt, os.path.join(tmp, "rf.png"), quad)
        except pf.PerspectiveError as e:
            got_rf = e.code
        r.check("损坏输入图像返回 read_failed", got_rf == "read_failed", got_rf)

        cli_out = os.path.join(tmp, "cli_out.png")
        p = subprocess.run([sys.executable, os.path.join(SCRIPT_DIR, "perspective_fix.py"),
                            scene_path, cli_out, "--corners", "90,80;430,50;470,420;60,390"],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
        try:
            cj = json.loads(p.stdout.decode("utf-8", "replace"))
        except Exception:
            cj = {}
        r.check("CLI --corners 成功生成 PNG+JSON 并输出结果 JSON",
                p.returncode == 0 and cj.get("ok") is True and os.path.isfile(cli_out)
                and os.path.isfile(os.path.splitext(cli_out)[0] + ".json"), (p.returncode, cj, p.stderr.decode("utf-8", "replace")[:200]))
        p2 = subprocess.run([sys.executable, os.path.join(SCRIPT_DIR, "perspective_fix.py"),
                             scene_path, os.path.join(tmp, "cli_bad.png"), "--corners", "1,2;3,4"],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
        try:
            cj2 = json.loads(p2.stdout.decode("utf-8", "replace"))
        except Exception:
            cj2 = {}
        r.check("CLI 非法 corners 返回非零且 error_code=invalid_corners",
                p2.returncode != 0 and cj2.get("error_code") == "invalid_corners"
                and not os.path.exists(os.path.join(tmp, "cli_bad.png")), (p2.returncode, cj2))

        # ---------------- 拼接测试 ----------------
        r.section("stitch 水平/垂直自动对齐与已知重叠比例裁剪")
        rng = np.random.default_rng(20261218)
        base_h = rng.integers(0, 256, size=(220, 500, 3), dtype=np.uint8)
        left = base_h[:, :320].copy()
        right = base_h[:, 180:].copy()  # 重叠 140px，宽 320
        left_p = os.path.join(tmp, "left.png")
        right_p = os.path.join(tmp, "right.png")
        write_png_cv(left_p, left)
        write_png_cv(right_p, right)

        out_h = os.path.join(tmp, "stitch_h.png")
        res_h = st.stitch([left_p, right_p], out_h, mode="horizontal")
        img_h = read_png_cv(out_h) if os.path.isfile(out_h) else None
        r.check("水平自动对齐：method=template_match, overlaps=[140], 尺寸 500x220",
                res_h.get("method") == "template_match" and res_h.get("overlaps") == [140]
                and res_h.get("width") == 500 and res_h.get("height") == 220
                and img_h is not None and img_h.shape == (220, 500, 3),
                {k: res_h.get(k) for k in ("method", "overlaps", "scores", "width", "height")})
        r.check("水平自动对齐：输出像素与原图切片完全一致",
                img_h is not None and np.array_equal(img_h, base_h))
        r.check("水平自动对齐：记录模板相关度 >= 0.8",
                bool(res_h.get("scores")) and res_h["scores"][0] >= 0.8, res_h.get("scores"))

        base_v = rng.integers(0, 256, size=(500, 220, 3), dtype=np.uint8)
        top = base_v[:320, :].copy()
        bottom = base_v[180:, :].copy()
        top_p = os.path.join(tmp, "top.png")
        bottom_p = os.path.join(tmp, "bottom.png")
        write_png_cv(top_p, top)
        write_png_cv(bottom_p, bottom)
        out_v = os.path.join(tmp, "stitch_v.png")
        res_v = st.stitch([top_p, bottom_p], out_v, mode="vertical")
        img_v = read_png_cv(out_v) if os.path.isfile(out_v) else None
        r.check("垂直自动对齐：method=template_match, overlaps=[140], 尺寸 220x500, 像素一致",
                res_v.get("method") == "template_match" and res_v.get("overlaps") == [140]
                and res_v.get("width") == 220 and res_v.get("height") == 500
                and img_v is not None and img_v.shape == (500, 220, 3) and np.array_equal(img_v, base_v),
                {k: res_v.get(k) for k in ("method", "overlaps", "scores", "width", "height")})

        ratio = 140.0 / 320.0
        out_kh = os.path.join(tmp, "stitch_known_h.png")
        res_kh = st.stitch([left_p, right_p], out_kh, mode="horizontal", overlap=ratio)
        img_kh = read_png_cv(out_kh) if os.path.isfile(out_kh) else None
        r.check("已知重叠比例（水平 0.4375）：method=known_overlap_crop, overlaps=[140], 尺寸/像素一致",
                res_kh.get("method") == "known_overlap_crop" and res_kh.get("overlaps") == [140]
                and res_kh.get("width") == 500 and res_kh.get("height") == 220
                and abs(res_kh.get("overlap_ratio", 0) - ratio) < 1e-9
                and img_kh is not None and np.array_equal(img_kh, base_h),
                {k: res_kh.get(k) for k in ("method", "overlaps", "width", "height", "overlap_ratio")})
        out_kv = os.path.join(tmp, "stitch_known_v.png")
        res_kv = st.stitch([top_p, bottom_p], out_kv, mode="vertical", overlap=ratio)
        img_kv = read_png_cv(out_kv) if os.path.isfile(out_kv) else None
        r.check("已知重叠比例（垂直 0.4375）：method=known_overlap_crop, overlaps=[140], 尺寸/像素一致",
                res_kv.get("method") == "known_overlap_crop" and res_kv.get("overlaps") == [140]
                and res_kv.get("width") == 220 and res_kv.get("height") == 500
                and img_kv is not None and np.array_equal(img_kv, base_v),
                {k: res_kv.get(k) for k in ("method", "overlaps", "width", "height")})

        # 自动对齐失败
        other = rng.integers(0, 256, size=(220, 320, 3), dtype=np.uint8)
        other_p = os.path.join(tmp, "other.png")
        write_png_cv(other_p, other)
        fail_out = os.path.join(tmp, "stitch_fail.png")
        align_err = None
        try:
            st.stitch([left_p, other_p], fail_out, mode="horizontal")
        except st.StitchError as e:
            align_err = e
        r.check("无重叠/不相关图自动对齐失败：alignment_failed 且提示 overlap 已知重叠比例，不写文件",
                align_err is not None and align_err.code == "alignment_failed"
                and "overlap" in str(align_err) and "已知重叠比例" in str(align_err)
                and not os.path.exists(fail_out),
                None if align_err is None else (align_err.code, str(align_err)))
        # 高度不一致自动对齐失败
        small_p = os.path.join(tmp, "small.png")
        write_png_cv(small_p, left[:200, :].copy())
        dim_err = None
        try:
            st.stitch([left_p, small_p], os.path.join(tmp, "stitch_dimfail.png"), mode="horizontal")
        except st.StitchError as e:
            dim_err = e
        r.check("自动对齐尺寸不一致：alignment_failed 且提示 overlap",
                dim_err is not None and dim_err.code == "alignment_failed" and "overlap" in str(dim_err),
                None if dim_err is None else (dim_err.code, str(dim_err)))

        # 参数校验
        inv = []
        for label, fn in [
            ("bad_mode", lambda: st.stitch([left_p, right_p], os.path.join(tmp, "x1.png"), mode="diagonal")),
            ("one_file", lambda: st.stitch([left_p], os.path.join(tmp, "x2.png"), mode="horizontal")),
            ("ov0", lambda: st.stitch([left_p, right_p], os.path.join(tmp, "x3.png"), mode="horizontal", overlap=0.0)),
            ("ov1", lambda: st.stitch([left_p, right_p], os.path.join(tmp, "x4.png"), mode="horizontal", overlap=1.2)),
        ]:
            got = ""
            try:
                fn()
            except st.StitchError as e:
                got = e.code
            if got != "invalid_input":
                inv.append((label, got))
        missing_files = [os.path.join(tmp, "x%d.png" % i) for i in (1, 2, 3, 4)]
        r.check("stitch 非法 mode/文件数/overlap 返回 invalid_input 且不写文件",
                not inv and not any(os.path.exists(p) for p in missing_files), inv)
        nf_code = ""
        try:
            st.stitch([left_p, os.path.join(tmp, "nope.png")], os.path.join(tmp, "x5.png"), mode="horizontal")
        except st.StitchError as e:
            nf_code = e.code
        r.check("stitch 输入不存在返回 input_not_found 且不写文件",
                nf_code == "input_not_found" and not os.path.exists(os.path.join(tmp, "x5.png")), nf_code)

        # CLI
        cli_stitch = os.path.join(tmp, "cli_stitch.png")
        pc = subprocess.run([sys.executable, os.path.join(SCRIPT_DIR, "stitch.py"),
                             "-o", cli_stitch, "--mode", "horizontal", left_p, right_p],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
        try:
            sj = json.loads(pc.stdout.decode("utf-8", "replace"))
        except Exception:
            sj = {}
        r.check("stitch CLI 自动拼接成功并输出结果 JSON",
                pc.returncode == 0 and sj.get("ok") is True and sj.get("method") == "template_match"
                and png_file_ok(cli_stitch), (pc.returncode, sj, pc.stderr.decode("utf-8", "replace")[:200]))
        cli_known = os.path.join(tmp, "cli_known.png")
        pk = subprocess.run([sys.executable, os.path.join(SCRIPT_DIR, "stitch.py"),
                             "-o", cli_known, "--mode", "horizontal", "--overlap", "0.4375", left_p, right_p],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
        try:
            kj = json.loads(pk.stdout.decode("utf-8", "replace"))
        except Exception:
            kj = {}
        r.check("stitch CLI --overlap 已知重叠裁剪成功（method=known_overlap_crop）",
                pk.returncode == 0 and kj.get("ok") is True and kj.get("method") == "known_overlap_crop"
                and kj.get("overlaps") == [140] and os.path.isfile(cli_known),
                (pk.returncode, kj, pk.stderr.decode("utf-8", "replace")[:200]))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return r.finish()


def png_file_ok(path):
    """检查输出文件 PNG 文件头。"""
    try:
        with open(path, "rb") as f:
            return f.read(8) == b"\x89PNG\r\n\x1a\n"
    except Exception:
        return False


if __name__ == "__main__":
    sys.exit(main())
