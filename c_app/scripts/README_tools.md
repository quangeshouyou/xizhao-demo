# 离线 OCR / 图像工具说明

本目录新增/升级的工具全部**离线运行、不联网下载模型或依赖**；任何可选库缺失时都会显式检测并报错或降级，**不会伪造识别文本、图片或“成功”状态**。

| 文件 | 作用 |
|---|---|
| `ocr_pages.py` | 卷宗页面级文本解析（PDF 文本层 / pypdfium2 渲染 + RapidOCR/tesseract OCR、图片 OCR、DOCX、纯文本） |
| `ocr_engines.py` | 可选 OCR/渲染引擎适配层：RapidOCR、pypdfium2、tesseract CLI、版本探测、规范化输出 |
| `image_features.py` | 纯标准库 dHash/aHash、汉明距离、近重复聚类；PNG/BMP/PPM/PGM 解码；Pillow 可选支持 JPEG 等 |
| `qrcode_gen.py` | 纯 Python QR Code 编码器（版本 1-10、纠错 M、字节模式 UTF-8），输出 PNG/SVG |
| `perspective_fix.py` | 四角透视校正与自动四边形检测（需要 OpenCV；缺失返回 `cv2_missing`） |
| `stitch.py` | 水平/垂直重叠拼接（模板匹配自动对齐 / 已知重叠比例裁剪；需要 OpenCV） |
| `test_ocr_upgrade.py` | OCR 升级测试（真实材料 + 依赖分支断言） |
| `test_image_features.py` | 图像哈希/解码测试 |
| `test_qrcode.py` | QR 编码测试（公开向量、结构断言、OpenCV 真实解码/逐模块对照） |
| `test_perspective.py` | 透视校正/拼接测试（无 cv2 时 SKIP 功能并验证错误码） |

---

## 1. OCR 引擎升级（`ocr_pages.py` + `ocr_engines.py`）

### 用法

```bash
python scripts/ocr_pages.py <输入文件> <输出JSON> [--engine auto|rapidocr|tesseract|pdfium_rapidocr]
python scripts/ocr_pages.py <输入文件> --out <输出JSON> [--engine ...]
```

旧式调用 `ocr_pages.py <输入> --out <输出>`、`ocr_pages.py <输入> <输出>` 与原有 JSON 字段
（`ok` / `engine` / `pages[].page_no,text,method,needs_ocr,needs_vision` / `total_pages` / `notes` / `error`）保持兼容，仅追加新字段。

### `--engine` 语义

| 取值 | PDF | 图片 |
|---|---|---|
| `auto`（默认） | 先 `pdftotext -layout` 取文本层；有效字符 < 20 的页用 pypdfium2 300dpi 渲染，再按 RapidOCR → tesseract 回退 | RapidOCR → tesseract；都不行则 `needs_vision=true` |
| `rapidocr` | 文本层仍用 pdftotext；低文本页用 pypdfium2 渲染 + **仅 RapidOCR**，不回退 tesseract | **仅 RapidOCR**；缺失/失败则 `needs_vision=true` |
| `tesseract` | 文本层仍用 pdftotext；低文本页用 pypdfium2 渲染 + **仅 tesseract**，不回退 RapidOCR | **仅 tesseract** |
| `pdfium_rapidocr` | 文本层仍用 pdftotext；低文本页 pypdfium2 渲染 + RapidOCR | 直接 RapidOCR |

显式指定的引擎不可用时不会偷偷换用其他引擎：保留 `needs_ocr=true`（PDF 扫描页）或 `needs_vision=true`（图片），并在顶层 `notes` 写明原因。

### 输出字段（新增部分）

```json
{
  "ok": true,
  "engine": "pdftotext+rapidocr",
  "engine_requested": "auto",
  "engines_used": [
    {"name": "pdftotext", "version": "4.00"},
    {"name": "pypdfium2", "version": "4.30.1"},
    {"name": "rapidocr", "version": "1.3.x", "package": "rapidocr_onnxruntime", "onnxruntime": "1.20.1"}
  ],
  "pages": [
    {
      "page_no": 2, "text": "识别出的文本", "method": "rapidocr",
      "needs_ocr": false, "needs_vision": false,
      "conf": 0.9345,
      "lines": [{"text": "第一行", "conf": 0.95}, {"text": "第二行", "conf": 0.919}],
      "notes": "由 pypdfium2 以 300dpi 渲染后经 rapidocr 识别"
    }
  ]
}
```

- `pages[].method`：
  - `pdf_text`：pdftotext 文本层；
  - `rapidocr`：RapidOCR 识别（图片或 PDF 渲染页），带平均置信度 `conf` 与 `lines:[{text,conf}]`；
  - `pdf_ocr`：PDF 页经 pypdfium2 渲染后用 tesseract 识别；
  - `image_ocr`：图片经 tesseract 识别（保持原有命名）；
  - `image_vision`：OCR 不可用/未识别出文本，`needs_vision=true`、`text=""`；
  - `docx` / `plain`：保持原样。
- `engines_used`：顶层记录真实使用到的引擎及版本（能取到则记录，取不到为 `null`）；未实际使用 RapidOCR 时不会出现 rapidocr 条目。
- `notes`：引擎缺失/不可用原因、回退情况、低文本页是否解决等，均以中文明确说明。
- RapidOCR 适配同时兼容：
  - `rapidocr_onnxruntime` 旧接口：`result, elapse = engine(img)`，`result` 为 `[[box, text, score], ...]`；
  - `rapidocr` 新接口：返回带 `txts` / `scores` 属性的对象或 dict。
- `pypdfium2` 渲染仅针对需要 OCR 的页（不是整本 PDF），生成临时 PNG 后交给 OCR 引擎，结束后自动清理临时目录；默认 300dpi。
- 未找到 `pdftotext` 时保持旧行为：`ok=false` 并说明（PDF 文本层优先依赖它）。
- `call_vision_service` 仍是预留桩：仅配置 `OCR_VISION_URL` 时预留，当前不发起网络请求。

### 已知限制

- RapidOCR 的真实模型推理路径在当前开发机**未安装引擎，未实际执行**；适配代码、旧/新输出解析、回退与错误分支已由测试覆盖。安装依赖后可运行 `test_ocr_upgrade.py`，测试会自动切换为真实 RapidOCR 断言（非空文本、`method=rapidocr`、`lines/conf`）。
- tesseract 仅返回纯文本，不提供可信的逐行置信度，因此 tesseract 页面不写 `conf/lines`。
- PDF 文本层“有效字符 < 20”的判断是启发式；OCR 结果即使仍少于 20 字符，只要成功返回非空文本就会写入并清除 `needs_ocr`。
- 每文档最多 200 页，单页文本上限 512KB（原有约束保持不变）。

---

## 2. 图像去重 dHash（`image_features.py`）

纯标准库实现，**不需要 Pillow**；Pillow 存在时自动用于 JPEG 及其他格式/纯解码不支持的 PNG 变体。

```python
from image_features import dhash_file, ahash_file, hamming, find_near_duplicates
h1 = dhash_file("a.png")           # 16 位 hex，64-bit dHash（缩放 9x8，右>左 记 1）
h2 = ahash_file("a.png")           # 16 位 hex，64-bit aHash（缩放 8x8，>均值 记 1）
d = hamming(h1, dhash_file("b.png"))  # 0..64 汉明距离
clusters = find_near_duplicates(paths, threshold=8)  # 仅返回成员数 >=2 的相似簇（并查集两两汉明距离）
```

纯标准库解码范围：
- PNG：8-bit 灰度 / 灰度+Alpha / RGB / RGBA，非隔行；zlib 解 IDAT + 完整反滤波（None/Sub/Up/Average/Paeth）。
  - 调色板（color_type=3）、16-bit、隔行 PNG 在纯路径明确报错；若 Pillow 可用 `load_gray` 会自动回退 Pillow。
- BMP：未压缩 `BI_RGB`，24/32-bit 以及 8-bit 调色板；支持自底向上/自顶向下。
- PNM：PGM/PPM 的 P2/P3（ASCII）与 P5/P6（二进制），即兼容已有 PGM；maxval 1..255 自动缩放。
- JPEG/其他格式：仅 Pillow 已安装时解码；未安装时 `ImageDecodeError` 明确说明缺 Pillow，不伪造结果。

API/错误：
- `ImageDecodeError(ValueError)` 带具体原因（格式不支持、文件损坏、缺少 Pillow 等）。
- `decode_gray_pure(path)` 只走纯标准库路径（诊断/测试用）；`load_gray(path)` 自动回退 Pillow。
- 环境变量 `IMAGE_FEATURES_PURE_ONLY=1` 可强制只用纯标准库。
- `find_near_duplicates` 排序稳定：簇内保持输入顺序，簇按首成员出现位置排序；解码失败直接抛错。

---

## 3. 证据二维码生成（`qrcode_gen.py`）

纯 Python 标准库实现 ISO/IEC 18004 QR Code（无第三方依赖），**真实可扫描**：
版本 1-10、纠错级别 M、字节模式（UTF-8）、8 种标准掩码 + 罚分自动选优、Reed-Solomon GF(256)（0x11D，块拆分与交织）、格式信息 BCH(15,5)⊕0x5412、版本信息 BCH(18,6)（v7+）、PNG（zlib+struct，4 模块静区）/SVG 输出。

```python
from qrcode_gen import make_qr_png, make_qr_svg, encode_qr
info = make_qr_png("（2026）京01刑初123号|E-0001|9F86D081884C7D65", "evidence_qr.png", scale=8)
make_qr_svg("案号|证据ID|SHA256前16位", "evidence_qr.svg", scale=8)
info = encode_qr("HELLO WORLD")   # dict: version/size/mask/modules/data_codewords/ecc_codewords/all_codewords/format_bits
```

打包内容建议：`案号|证据ID|SHA256前16位`（UTF-8 字节模式；示例见 `test_qrcode.py`）。

容量（M 级别、字节模式、UTF-8 字节数）：
版本 1..10 对应 14, 26, 42, 62, 84, 106, 122, 152, 180, **213** 字节；超过 213 字节抛出 `QRCodeError`。版本 10 的字节模式字符计数为 16-bit。

CLI：

```bash
python scripts/qrcode_gen.py "案号|证据ID|SHA256前16位" evidence_qr.png --scale 8
python scripts/qrcode_gen.py "案号|证据ID|SHA256前16位" evidence_qr.svg --scale 8
```

验证（`test_qrcode.py`）：
- 内置公开向量常量：
  - `HELLO WORLD` 1-M（公开教程 alphanumeric 数据码字）→ RS 纠错码字 `C4 23 27 77 EB D7 E7 E2 5D 17`；
  - 字节模式 `AB` 1-M 数据码字 `40 24 14 20` + `EC 11` 交替填充；
  - 格式信息常量 `M/mask0=0x5412`、`M/mask1=0x5125`；版本信息标准表 v7..v10；
- 结构断言：定位图案/分隔符/时序/暗模块、两份格式信息一致且 BCH 合法、版本信息两份副本、版本 1-10 数据/EC 码字长度与块数；
- 本机有 OpenCV 时：`QRCodeDetectorAruco`（或 `QRCodeDetector`）真实解码版本 1-10、8 种掩码、UTF-8 中文证据串、213 字节最大载荷，并可与 OpenCV `QRCodeEncoder` 强制版本+同掩码逐模块对照（仅允许 OpenCV 已知余数位 quirk：单点 `(size-9,1)`）。

限制：
- 仅版本 1-10 / 纠错 M / 字节模式；不支持数字/字母数字/Kanji/ECI/结构化追加/多符号/版本 >10。
- 中文等非 ASCII 文本按 UTF-8 原始字节写入；支持 UTF-8 的扫码器可还原，极老设备可能按其它字符集显示。

---

## 4. 透视校正 / 拼接（OpenCV 可选）

两个脚本均先检测 `cv2` + `numpy`：未安装时函数抛出错误码 `cv2_missing`，CLI 输出 `{"ok": false, "error_code": "cv2_missing", ...}` 并非零退出，**不会生成图片**。

### `perspective_fix.py`

```python
from perspective_fix import perspective_fix, auto_fix, PerspectiveError
res = perspective_fix("scene.png", "fixed.png", [[90,80],[430,50],[470,420],[60,390]])
res = auto_fix("scene.png", "fixed_auto.png")
```

- `corners`：4 个源图像像素坐标 `[x,y]`（顺序任意，内部按顺时针重排为 TL,TR,BR,BL）；退化/非数值/NaN 抛 `invalid_corners`。
- 输出尺寸：对边最大欧氏距离（`max(顶边,底边) × max(左边,右边)` 四舍五入）；`cv2.getPerspectiveTransform` + `cv2.warpPerspective`（线性插值、白色填充）。
- 同时写出同名 JSON（输出路径去扩展名 + `.json`）：`ok/input/output/corners/matrix(3x3)/matrix_shape/output_width/output_height/method/json`。
- `auto_fix`：Otsu 二值（含反相）/ Canny 边缘 + 最大轮廓 `approxPolyDP` 凸四边形近似；纯色/整幅画面边界轮廓会被忽略。失败抛 `auto_detect_failed` 并提示 `--corners` 手填。
- CLI：

```bash
python scripts/perspective_fix.py in.png out.png --corners "90,80;430,50;470,420;60,390"
python scripts/perspective_fix.py in.png out.png --auto
```

- 错误码：`cv2_missing` / `input_not_found` / `read_failed` / `invalid_corners` / `auto_detect_failed` / `write_failed`。
- 限制：自动检测是启发式（最大凸四边形），复杂背景/文档边界不完整时可能失败或选错框，此时请用 `--corners` 手填。

### `stitch.py`

```python
from stitch import stitch, StitchError
res1 = stitch(["left.png", "right.png"], "out_h.png", mode="horizontal")              # 模板匹配自动对齐
res2 = stitch(["left.png", "right.png"], "out_h2.png", mode="horizontal", overlap=0.2)  # 已知重叠比例裁剪
```

- `mode='horizontal' | 'vertical'`。
- `overlap=None`：自动模板匹配（`cv2.matchTemplate` / `TM_CCOEFF_NORMED`，多模板宽度 64/32/16 取最佳）。
  - 水平拼接要求相邻图高度一致；垂直拼接要求宽度一致；相关度阈值 0.80；否则抛 `alignment_failed` 并提示用 `overlap` 提供已知重叠比例（不伪造对齐成功）。返回 `method="template_match"`，含 `overlaps` 和 `scores`。
- `overlap=ratio`（`0<ratio<1`）：重叠像素 = `round(min(相邻图拼接轴边长) * ratio)`，从后一张图裁掉重叠部分后顺序拼接；尺寸不一致时按上/左对齐白底填充。返回 `method="known_overlap_crop"`。
- 输出 PNG（中文路径安全）；返回 `ok/output/method/mode/files/width/height/overlaps/scores/overlap_ratio/placements`。
- CLI：

```bash
python scripts/stitch.py -o stitched.png --mode horizontal left.png right.png
python scripts/stitch.py -o stitched.png --mode vertical --overlap 0.2 top.png bottom.png
```

- 错误码：`cv2_missing` / `invalid_input` / `input_not_found` / `read_failed` / `alignment_failed` / `write_failed`。
- 限制：自动模板匹配适用于相邻切片有足够纹理、无旋转/缩放差异的场景；平面旋转、透视或曝光差异大时需要先校正，或改用已知重叠比例。

---

## 5. 可选依赖与离线安装

### Python 包（按需，不要求联网）

| 能力 | pip 包 | 说明 |
|---|---|---|
| RapidOCR | `rapidocr-onnxruntime` + `onnxruntime`（或 `rapidocr` + `onnxruntime`） | 优先检测 `rapidocr_onnxruntime`，其次 `rapidocr`；二者都需 `onnxruntime` |
| PDF 扫描页渲染 | `pypdfium2` | 300dpi PNG 渲染；PNG 导出优先 Pillow，无 Pillow 时从位图缓冲区纯标准库写 PNG |
| JPEG/任意格式/PNG 变体 | `Pillow` | `image_features` 与 pypdfium2 PNG 导出会优先使用；未装时明确报错 |
| 透视/拼接 + QR 测试解码 | `opencv-python`、`numpy` | `perspective_fix.py`、`stitch.py` 必需；`test_qrcode.py` 有 OpenCV 时做真实解码/独立编码器对照 |

在线安装命令（仅在有网络时；本机当前未要求安装）：

```bash
python -m pip install rapidocr-onnxruntime onnxruntime pypdfium2 Pillow opencv-python numpy
# 或使用新版 rapidocr（模型获取方式见下文）
python -m pip install rapidocr onnxruntime pypdfium2 Pillow opencv-python numpy
```

**离线 wheel 安装提示**（在同平台、同 Python 版本（本机 Python 3.10 x64/Windows）的联网机器下载，再拷贝 `wheels/`）：

```bash
# 联网机器
python -m pip download -d wheels rapidocr-onnxruntime onnxruntime pypdfium2 Pillow opencv-python numpy
# 离线机器（管理员或用户目录均可）
python -m pip install --no-index --find-links wheels rapidocr-onnxruntime onnxruntime pypdfium2 Pillow opencv-python numpy
```

注意 `opencv-python` 与 `rapidocr-onnxruntime`/`onnxruntime` 的 numpy 版本兼容范围，建议同一批 wheel 一起解析。

### RapidOCR 模型与 ModelScope 说明

- `rapidocr_onnxruntime` 的 wheel 通常自带默认 PP-OCR 中英文检测/方向分类/识别 ONNX 模型，安装后可直接离线运行；首次调用会加载模型。
- 新版 `rapidocr` 可能**首次运行尝试联网下载模型**。完全离线部署时请预先准备模型文件（PP-OCR 系列 ONNX：det/cls/rec），可从 **ModelScope（魔搭社区，https://modelscope.cn）** 检索 RapidOCR / PP-OCR 相关模型仓库下载，或使用 RapidOCR 官方发布包；随后在 `rapidocr` 的配置（如 `config.yaml` / 初始化参数）中把模型路径指向本地文件。不同版本配置字段略有差异，以实际安装版本的文档为准。
- 本仓库脚本**不会自动下载模型**；模型缺失导致初始化失败时，`ocr_engines.py` 会捕获异常并把原因写入 notes/错误信息，不伪造识别结果。

### 外部 CLI 工具

| 工具 | 用途 | 获取/配置 |
|---|---|---|
| `pdftotext`（poppler） | PDF 文本层 | PATH 或环境变量 `PDFTOTEXT_EXE` / `OCR_PDFTOTEXT`，或放在 `c_app/tools/pdftotext.exe` 等相对 tools 目录 |
| `tesseract` + 语言数据 | 次选 OCR CLI | PATH 或 `TESSERACT_EXE` / `OCR_TESSERACT`；测试含 `chi_sim+eng` 与默认语言重试；离线部署需带 `tessdata`（`eng.traineddata`、`chi_sim.traineddata` 等） |

本机当前探测（写报告时）：
- 已安装：`Pillow 11.1.0`、`numpy 2.2.6`、`cv2 4.13.0`、`pypdfium2 4.30.1`、`onnxruntime 1.20.1`、Tesseract `5.5.0`（含 chi_sim/eng）、pdftotext `4.00`。
- **未安装**：`rapidocr_onnxruntime`、`rapidocr`（因此 RapidOCR 真实推理未在本机执行，自动回退 tesseract；显式 `--engine rapidocr` 正确降级并说明）。

---

## 6. 测试

```bash
python scripts/test_ocr_upgrade.py
python scripts/test_image_features.py
python scripts/test_qrcode.py
python scripts/test_perspective.py
```

- 每个测试输出 `[PASS]` / `[FAIL]`（透视测试另有 `[SKIP]`）以及 `RESULT: PASS/FAIL`，全部通过退出码 0。
- `test_ocr_upgrade.py`：纯标准库生成点阵文字 PNG、手写 PDF（文本页与整页图像 XObject 扫描页）；按本机实际依赖断言真实识别/回退/错误码/JSON schema；验证 pypdfium2 300dpi 输出尺寸。
- `test_image_features.py`：8x8 图案与微变图、PNG 五种滤波、RGB/RGBA/GA、BMP 24-bit、PGM/PPM、JPEG/Pillow 分支、错误输入。
- `test_qrcode.py`：公开向量常量 + 全部版本/掩码/UTF-8/最大容量 OpenCV 真实解码 + 独立编码器逐模块对照 + PNG/SVG 结构。
- `test_perspective.py`：已知透视场景校正内容/尺寸/JSON、自动检测与失败提示、拼接自动/已知比例/失败分支、CLI；无 cv2 时验证 `cv2_missing` 并 SKIP cv2 功能。

## 7. 总体限制

- 所有处理均为本地离线；OCR 准确率取决于引擎与模型质量，本工具只保证“真实调用/真实失败”，不保证任意低质量扫描件的识别率。
- RapidOCR 模型/推理尚未在本机安装验证（安装后测试会自动覆盖真实推理断言）。
- 透视自动检测、模板匹配拼接为工程近似算法，失败时明确报错或提示手填，不伪造成功。
- QR 仅支持版本 1-10 / M / 字节模式，最大 213 UTF-8 字节。
