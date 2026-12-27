// 现场采集纯函数（无 @kit 依赖，可被离线 Node 测试直接转译加载）：
// 图像亮度/清晰度（拉普拉斯方差）、标尺像素比例测量、朝向角度换算、
// 身份证 18 位校验码、车牌号校验、Code128/EAN13 条形码校验、JPEG 多页 PDF 构造。

export interface Point2 {
  x: number;
  y: number;
}

export interface ImageQualityResult {
  ok: boolean;
  brightness: number;
  sharpness: number;
  width: number;
  height: number;
  warnings: string[];
  summary: string;
  error: string;
}

export interface OrientationDeg {
  azimuth: number;
  pitch: number;
  roll: number;
}

export interface IdCardResult {
  valid: boolean;
  normalized: string;
  reason: string;
  birth: string;
  gender: string;
}

export interface PlateResult {
  valid: boolean;
  normalized: string;
  kind: string;
  reason: string;
}

export interface BarcodeCheck {
  format: string;
  valid: boolean;
  normalized: string;
  checkValue: string;
  detail: string;
}

export interface PdfPageInput {
  jpeg: Uint8Array;
  width: number;
  height: number;
}

function roundTo(v: number, digits: number): number {
  const p: number = Math.pow(10, digits);
  return Math.round(v * p) / p;
}

// ===== 图像质量：平均亮度 + 灰度拉普拉斯方差 =====

/** 阈值：平均亮度 < 45 过暗；> 215 过曝；拉普拉斯方差 < 25 视为可能模糊（降采样后经验阈值） */
export const BRIGHTNESS_DARK: number = 45;
export const BRIGHTNESS_BRIGHT: number = 215;
export const SHARPNESS_BLUR: number = 25;

export function computeImageQuality(rgba: Uint8Array, width: number, height: number): ImageQualityResult {
  const fail: ImageQualityResult = {
    ok: false, brightness: 0, sharpness: 0, width: width, height: height,
    warnings: [], summary: '', error: ''
  };
  if (width < 8 || height < 8) {
    fail.error = `图像尺寸过小（${width}x${height}）`;
    return fail;
  }
  if (rgba.length < width * height * 4) {
    fail.error = `像素缓冲区长度不足（${rgba.length} < ${width * height * 4}）`;
    return fail;
  }
  const gray: Float32Array = new Float32Array(width * height);
  let lumaSum: number = 0;
  for (let y: number = 0; y < height; y++) {
    const row: number = y * width;
    for (let x: number = 0; x < width; x++) {
      const o: number = (row + x) * 4;
      const r: number = rgba[o];
      const g: number = rgba[o + 1];
      const b: number = rgba[o + 2];
      const luma: number = 0.299 * r + 0.587 * g + 0.114 * b;
      gray[row + x] = luma;
      lumaSum += luma;
    }
  }
  const brightness: number = lumaSum / (width * height);
  // 4 邻域拉普拉斯响应方差
  let n: number = 0;
  let sum: number = 0;
  let sumSq: number = 0;
  for (let y: number = 1; y < height - 1; y++) {
    const row: number = y * width;
    for (let x: number = 1; x < width - 1; x++) {
      const idx: number = row + x;
      const lap: number = 4 * gray[idx] - gray[idx - 1] - gray[idx + 1] - gray[idx - width] - gray[idx + width];
      sum += lap;
      sumSq += lap * lap;
      n++;
    }
  }
  let variance: number = 0;
  if (n > 0) {
    const mean: number = sum / n;
    variance = sumSq / n - mean * mean;
    if (variance < 0) {
      variance = 0;
    }
  }
  const warnings: string[] = [];
  if (brightness < BRIGHTNESS_DARK) {
    warnings.push('画面过暗：建议补光或靠近光源重拍');
  } else if (brightness > BRIGHTNESS_BRIGHT) {
    warnings.push('画面过曝：避免强光直射或调整角度');
  }
  if (variance < SHARPNESS_BLUR) {
    warnings.push('画面可能模糊：请保持稳定并对焦后重拍');
  }
  const bVal: number = roundTo(brightness, 1);
  const sVal: number = roundTo(variance, 1);
  let summary: string = `亮度 ${bVal}/255 · 清晰度(拉普拉斯方差) ${sVal}`;
  if (warnings.length === 0) {
    summary += ' · 质量良好';
  }
  return {
    ok: true, brightness: bVal, sharpness: sVal, width: width, height: height,
    warnings: warnings, summary: summary, error: ''
  };
}

// ===== 标尺测量：像素比例 =====

export function distPx(a: Point2, b: Point2): number {
  const dx: number = a.x - b.x;
  const dy: number = a.y - b.y;
  return Math.sqrt(dx * dx + dy * dy);
}

/** 已知参照物长度（cm）/ 参照物像素距离 = 每像素厘米数；非法输入返回 0 */
export function cmPerPixel(refPx: number, knownCm: number): number {
  if (!(refPx > 0) || !(knownCm > 0)) {
    return 0;
  }
  return knownCm / refPx;
}

/** 待测两点真实长度（cm）= dist_px × known_cm / ref_px，非法输入返回 0 */
export function measureDistanceCm(a: Point2, b: Point2, refPx: number, knownCm: number): number {
  const ppm: number = cmPerPixel(refPx, knownCm);
  if (ppm <= 0) {
    return 0;
  }
  return roundTo(distPx(a, b) * ppm, 2);
}

/** 多段/折线累计长度（cm） */
export function polylineLengthCm(points: Point2[], refPx: number, knownCm: number): number {
  const ppm: number = cmPerPixel(refPx, knownCm);
  if (ppm <= 0 || points.length < 2) {
    return 0;
  }
  let totalPx: number = 0;
  for (let i: number = 1; i < points.length; i++) {
    totalPx += distPx(points[i - 1], points[i]);
  }
  return roundTo(totalPx * ppm, 2);
}

// ===== 方向传感器（弧度 → 度） =====

export function normalizeAzimuth(deg: number): number {
  let v: number = deg % 360;
  if (v < 0) {
    v += 360;
  }
  return roundTo(v, 2);
}

export function orientationFromRadians(alpha: number, beta: number, gamma: number): OrientationDeg {
  const k: number = 180 / Math.PI;
  return {
    azimuth: normalizeAzimuth(alpha * k),
    pitch: roundTo(beta * k, 2),
    roll: roundTo(gamma * k, 2)
  };
}

// ===== 身份证号（18 位，GB 11643 ISO 7064 MOD 11-2 校验码） =====

const ID_WEIGHTS: number[] = [7, 9, 10, 5, 8, 4, 2, 1, 6, 3, 7, 9, 10, 5, 8, 4, 2];
const ID_CHECK_CHARS: string = '10X98765432';

function isLeapYear(y: number): boolean {
  return (y % 4 === 0 && y % 100 !== 0) || y % 400 === 0;
}

function daysInMonth(y: number, m: number): number {
  const days: number[] = [31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];
  if (m === 2 && isLeapYear(y)) {
    return 29;
  }
  if (m < 1 || m > 12) {
    return 0;
  }
  return days[m - 1];
}

function isAllDigits(s: string): boolean {
  if (s.length === 0) {
    return false;
  }
  for (let i: number = 0; i < s.length; i++) {
    const c: number = s.charCodeAt(i);
    if (c < 48 || c > 57) {
      return false;
    }
  }
  return true;
}

export function idCardCheckChar(first17: string): string {
  if (first17.length !== 17 || !isAllDigits(first17)) {
    return '';
  }
  let sum: number = 0;
  for (let i: number = 0; i < 17; i++) {
    sum += (first17.charCodeAt(i) - 48) * ID_WEIGHTS[i];
  }
  return ID_CHECK_CHARS.charAt(sum % 11);
}

export function validateIdCard(input: string): IdCardResult {
  let norm: string = '';
  for (let i: number = 0; i < input.length; i++) {
    const ch: string = input.charAt(i);
    if (ch !== ' ' && ch !== '\t' && ch !== '\n' && ch !== '\r') {
      norm += ch.toUpperCase();
    }
  }
  const bad: IdCardResult = { valid: false, normalized: norm, reason: '', birth: '', gender: '' };
  if (norm.length !== 18) {
    bad.reason = `长度应为 18 位（当前 ${norm.length} 位）`;
    return bad;
  }
  const body: string = norm.substring(0, 17);
  if (!isAllDigits(body)) {
    bad.reason = '前 17 位必须为数字';
    return bad;
  }
  const last: string = norm.charAt(17);
  if (!((last >= '0' && last <= '9') || last === 'X')) {
    bad.reason = '第 18 位校验码应为数字或 X';
    return bad;
  }
  const y: number = Number(norm.substring(6, 10));
  const m: number = Number(norm.substring(10, 12));
  const d: number = Number(norm.substring(12, 14));
  if (y < 1900 || y > 2100 || m < 1 || m > 12 || d < 1 || d > daysInMonth(y, m)) {
    bad.reason = '出生日期不合法（第 7-14 位）';
    return bad;
  }
  const expected: string = idCardCheckChar(body);
  if (expected.length === 0) {
    bad.reason = '无法计算校验码';
    return bad;
  }
  const birth: string = `${norm.substring(6, 10)}-${norm.substring(10, 12)}-${norm.substring(12, 14)}`;
  const seq: number = Number(norm.charAt(16)) - 0;
  const gender: string = (seq % 2 === 1) ? '男' : '女';
  if (last !== expected) {
    return {
      valid: false, normalized: norm, birth: birth, gender: gender,
      reason: `校验码不匹配：末位应为 ${expected}，实际为 ${last}`
    };
  }
  return { valid: true, normalized: norm, reason: '18 位校验码正确', birth: birth, gender: gender };
}

export function extractIdCards(text: string): string[] {
  const out: string[] = [];
  const re: RegExp = /[1-9][0-9]{5}(?:19|20)[0-9]{2}(?:0[1-9]|1[0-2])(?:0[1-9]|[12][0-9]|3[01])[0-9]{3}[0-9Xx]/g;
  let m: RegExpExecArray | null = re.exec(text);
  while (m !== null) {
    const s: string = m[0].toUpperCase();
    if (out.indexOf(s) < 0) {
      out.push(s);
    }
    m = re.exec(text);
  }
  return out;
}

// ===== 车牌号（普通 7 位 / 新能源 8 位） =====

const PLATE_PROVINCES: string = '京津沪渝冀豫云辽黑湘皖鲁新苏浙赣鄂桂甘晋蒙陕吉闽贵粤青藏川宁琼';

function isPlateLetter(ch: string): boolean {
  if (ch.length !== 1) {
    return false;
  }
  const c: number = ch.charCodeAt(0);
  return c >= 65 && c <= 90 && ch !== 'I' && ch !== 'O';
}

function isPlateAlnum(ch: string): boolean {
  if (ch.length !== 1) {
    return false;
  }
  const c: number = ch.charCodeAt(0);
  if (c >= 48 && c <= 57) {
    return true;
  }
  return c >= 65 && c <= 90 && ch !== 'I' && ch !== 'O';
}

function normalizePlate(input: string): string {
  let out: string = '';
  for (let i: number = 0; i < input.length; i++) {
    const ch: string = input.charAt(i);
    if (ch === ' ' || ch === '·' || ch === '•' || ch === '.' || ch === '-' || ch === '\t' || ch === '\n') {
      continue;
    }
    out += ch.toUpperCase();
  }
  return out;
}

export function validatePlate(input: string): PlateResult {
  const norm: string = normalizePlate(input);
  const bad: PlateResult = { valid: false, normalized: norm, kind: '', reason: '' };
  if (norm.length !== 7 && norm.length !== 8) {
    bad.reason = `长度应为 7 位（普通）或 8 位（新能源），当前 ${norm.length} 位`;
    return bad;
  }
  if (PLATE_PROVINCES.indexOf(norm.charAt(0)) < 0) {
    bad.reason = '第 1 位应为省份简称汉字';
    return bad;
  }
  if (!isPlateLetter(norm.charAt(1))) {
    bad.reason = '第 2 位应为发牌机关字母（不含 I/O）';
    return bad;
  }
  if (norm.length === 7) {
    for (let i: number = 2; i < 6; i++) {
      if (!isPlateAlnum(norm.charAt(i))) {
        bad.reason = `第 ${i + 1} 位应为数字或字母（不含 I/O）`;
        return bad;
      }
    }
    const last: string = norm.charAt(6);
    const specials: string = '学警港澳挂领';
    if (!isPlateAlnum(last) && specials.indexOf(last) < 0) {
      bad.reason = '第 7 位应为数字/字母或 学警港澳挂领';
      return bad;
    }
    return { valid: true, normalized: norm, kind: '普通车牌', reason: '普通 7 位车牌格式正确' };
  }
  // 新能源 8 位：省 + 字母 + 6 位数字/字母（不含 I/O），且后 6 位需含 D 或 F 标识
  let hasDF: boolean = false;
  for (let i: number = 2; i < 8; i++) {
    const ch: string = norm.charAt(i);
    if (!isPlateAlnum(ch)) {
      bad.reason = `第 ${i + 1} 位应为数字或字母（不含 I/O）`;
      return bad;
    }
    if (ch === 'D' || ch === 'F') {
      hasDF = true;
    }
  }
  if (!hasDF) {
    bad.reason = '新能源 8 位车牌后 6 位应包含 D 或 F';
    return bad;
  }
  return { valid: true, normalized: norm, kind: '新能源车牌', reason: '新能源 8 位车牌格式正确' };
}

export function extractPlates(text: string): string[] {
  const out: string[] = [];
  const re: RegExp = /[京津沪渝冀豫云辽黑湘皖鲁新苏浙赣鄂桂甘晋蒙陕吉闽贵粤青藏川宁琼][A-Za-z][A-Za-z0-9学警港澳挂领]{5,6}/g;
  let m: RegExpExecArray | null = re.exec(text);
  while (m !== null) {
    const raw: string = m[0];
    // 若抓取到 8 位但仅 7 位有效（例如后面紧跟感叹号外的字母），先试 8 位再试 7 位
    let picked: string = '';
    const r8: PlateResult = validatePlate(raw.substring(0, Math.min(8, raw.length)));
    if (r8.valid && raw.length >= 8) {
      picked = r8.normalized;
    } else {
      const r7: PlateResult = validatePlate(raw.substring(0, 7));
      if (r7.valid) {
        picked = r7.normalized;
      } else if (r8.valid) {
        picked = r8.normalized;
      }
    }
    if (picked.length > 0 && out.indexOf(picked) < 0) {
      out.push(picked);
    }
    m = re.exec(text);
  }
  return out;
}

// ===== 条形码校验（EAN-13 / EAN-8 真实校验位；Code128 模 103 校验值） =====

export function ean13CheckDigit(first12: string): string {
  if (first12.length !== 12 || !isAllDigits(first12)) {
    return '';
  }
  let sum: number = 0;
  for (let i: number = 0; i < 12; i++) {
    const d: number = first12.charCodeAt(i) - 48;
    sum += d * ((i % 2 === 0) ? 1 : 3);
  }
  return `${(10 - (sum % 10)) % 10}`;
}

export function ean8CheckDigit(first7: string): string {
  if (first7.length !== 7 || !isAllDigits(first7)) {
    return '';
  }
  let sum: number = 0;
  for (let i: number = 0; i < 7; i++) {
    const d: number = first7.charCodeAt(i) - 48;
    sum += d * ((i % 2 === 0) ? 3 : 1);
  }
  return `${(10 - (sum % 10)) % 10}`;
}

/** Code128（Code Set B，ASCII 32-126）模 103 校验值：起始码 104 + Σ码值×位置 */
export function code128CheckValue(text: string): number {
  let sum: number = 104;
  for (let i: number = 0; i < text.length; i++) {
    const v: number = text.charCodeAt(i) - 32;
    sum += v * (i + 1);
  }
  return sum % 103;
}

export function validateBarcode(input: string): BarcodeCheck {
  const norm: string = input.trim();
  if (norm.length === 0) {
    return { format: 'UNKNOWN', valid: false, normalized: '', checkValue: '', detail: '条码内容为空' };
  }
  if (/^[0-9]{13}$/.test(norm)) {
    const expected: string = ean13CheckDigit(norm.substring(0, 12));
    const last: string = norm.charAt(12);
    const ok: boolean = expected === last;
    return {
      format: 'EAN13', valid: ok, normalized: norm, checkValue: expected,
      detail: ok ? `EAN-13 校验位正确（${expected}）` : `EAN-13 校验位错误：应为 ${expected}，实际 ${last}`
    };
  }
  if (/^[0-9]{8}$/.test(norm)) {
    const expected: string = ean8CheckDigit(norm.substring(0, 7));
    const last: string = norm.charAt(7);
    const ok: boolean = expected === last;
    return {
      format: 'EAN8', valid: ok, normalized: norm, checkValue: expected,
      detail: ok ? `EAN-8 校验位正确（${expected}）` : `EAN-8 校验位错误：应为 ${expected}，实际 ${last}`
    };
  }
  if (norm.length > 80) {
    return { format: 'CODE128', valid: false, normalized: norm, checkValue: '', detail: '长度超过 80 字符，不适合 Code128' };
  }
  for (let i: number = 0; i < norm.length; i++) {
    const c: number = norm.charCodeAt(i);
    if (c < 32 || c > 126) {
      return {
        format: 'CODE128', valid: false, normalized: norm, checkValue: '',
        detail: '包含非 ASCII 可打印字符，Code128(Set B) 不支持'
      };
    }
  }
  const chk: number = code128CheckValue(norm);
  return {
    format: 'CODE128', valid: true, normalized: norm, checkValue: `${chk}`,
    detail: `Code128 ASCII 可编码；模 103 校验值 ${chk}`
  };
}

// ===== 最小 PDF 生成：每页嵌入一张 DCTDecode(JPEG) 图像 =====

class ByteWriter {
  private chunks: Uint8Array[] = [];
  private totalLen: number = 0;

  length(): number {
    return this.totalLen;
  }

  ascii(s: string): void {
    const arr: Uint8Array = new Uint8Array(s.length);
    for (let i: number = 0; i < s.length; i++) {
      arr[i] = s.charCodeAt(i) & 0xff;
    }
    this.raw(arr);
  }

  raw(bytes: Uint8Array): void {
    if (bytes.length === 0) {
      return;
    }
    const copy: Uint8Array = new Uint8Array(bytes.length);
    copy.set(bytes);
    this.chunks.push(copy);
    this.totalLen += copy.length;
  }

  toUint8Array(): Uint8Array {
    const out: Uint8Array = new Uint8Array(this.totalLen);
    let off: number = 0;
    for (let i: number = 0; i < this.chunks.length; i++) {
      out.set(this.chunks[i], off);
      off += this.chunks[i].length;
    }
    return out;
  }
}

function fmtPdfNum(v: number): string {
  return (Math.round(v * 100) / 100).toString();
}

/** 生成真实可打开的 PDF：A4 页内按比例居中绘制每页 JPEG（DCTDecode 直嵌） */
export function buildPdfFromJpegs(pages: PdfPageInput[]): Uint8Array {
  if (pages.length === 0) {
    return new Uint8Array(0);
  }
  const w: ByteWriter = new ByteWriter();
  w.ascii('%PDF-1.4\n');
  w.raw(new Uint8Array([0x25, 0xE2, 0xE3, 0xCF, 0xD3, 0x0A]));
  const offsets: number[] = [];
  const totalObjs: number = 2 + pages.length * 3;
  // 预占位 offsets[0] 未用
  for (let i: number = 0; i <= totalObjs; i++) {
    offsets.push(0);
  }
  // 1: Catalog
  offsets[1] = w.length();
  w.ascii('1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n');
  // 2: Pages
  let kids: string = '';
  for (let i: number = 0; i < pages.length; i++) {
    if (i > 0) {
      kids += ' ';
    }
    kids += `${3 + i * 3} 0 R`;
  }
  offsets[2] = w.length();
  w.ascii(`2 0 obj\n<< /Type /Pages /Kids [ ${kids} ] /Count ${pages.length} >>\nendobj\n`);

  const PAGE_W: number = 595.28;
  const PAGE_H: number = 841.89;
  const MARGIN: number = 24;
  for (let i: number = 0; i < pages.length; i++) {
    const pg: PdfPageInput = pages[i];
    const pageObj: number = 3 + i * 3;
    const imgObj: number = pageObj + 1;
    const contentObj: number = pageObj + 2;
    let iw: number = pg.width > 0 ? pg.width : 1;
    let ih: number = pg.height > 0 ? pg.height : 1;
    const maxW: number = PAGE_W - MARGIN * 2;
    const maxH: number = PAGE_H - MARGIN * 2;
    let scale: number = Math.min(maxW / iw, maxH / ih);
    if (!(scale > 0)) {
      scale = 1;
    }
    const dw: number = iw * scale;
    const dh: number = ih * scale;
    const dx: number = (PAGE_W - dw) / 2;
    const dy: number = (PAGE_H - dh) / 2;
    // Page
    offsets[pageObj] = w.length();
    w.ascii(`${pageObj} 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 ${fmtPdfNum(PAGE_W)} ${fmtPdfNum(PAGE_H)}] ` +
      `/Resources << /XObject << /Im0 ${imgObj} 0 R >> >> /Contents ${contentObj} 0 R >>\nendobj\n`);
    // Image XObject
    offsets[imgObj] = w.length();
    w.ascii(`${imgObj} 0 obj\n<< /Type /XObject /Subtype /Image /Width ${Math.round(iw)} /Height ${Math.round(ih)} ` +
      `/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length ${pg.jpeg.length} >>\nstream\n`);
    w.raw(pg.jpeg);
    w.ascii('\nendstream\nendobj\n');
    // Content stream
    const content: string = `q\n${fmtPdfNum(dw)} 0 0 ${fmtPdfNum(dh)} ${fmtPdfNum(dx)} ${fmtPdfNum(dy)} cm\n/Im0 Do\nQ\n`;
    offsets[contentObj] = w.length();
    w.ascii(`${contentObj} 0 obj\n<< /Length ${content.length} >>\nstream\n${content}endstream\nendobj\n`);
  }
  // xref
  const xrefOffset: number = w.length();
  w.ascii(`xref\n0 ${totalObjs + 1}\n`);
  w.ascii('0000000000 65535 f \n');
  for (let objNum: number = 1; objNum <= totalObjs; objNum++) {
    let s: string = `${offsets[objNum]}`;
    while (s.length < 10) {
      s = '0' + s;
    }
    w.ascii(`${s} 00000 n \n`);
  }
  w.ascii(`trailer\n<< /Size ${totalObjs + 1} /Root 1 0 R >>\nstartxref\n${xrefOffset}\n%%EOF\n`);
  return w.toUint8Array();
}

// ===== 文本格式化辅助 =====

export function pad2(n: number): string {
  return n < 10 ? `0${n}` : `${n}`;
}

export function formatDateTime(ts: number): string {
  const d: Date = new Date(ts);
  return `${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())} ` +
    `${pad2(d.getHours())}:${pad2(d.getMinutes())}:${pad2(d.getSeconds())}`;
}

export function formatBytes(bytes: number): string {
  if (!(bytes > 0)) {
    return '0 B';
  }
  if (bytes < 1024) {
    return `${Math.round(bytes)} B`;
  }
  if (bytes < 1024 * 1024) {
    return `${roundTo(bytes / 1024, 1)} KB`;
  }
  if (bytes < 1024 * 1024 * 1024) {
    return `${roundTo(bytes / (1024 * 1024), 2)} MB`;
  }
  return `${roundTo(bytes / (1024 * 1024 * 1024), 2)} GB`;
}

export function buildWatermarkText(caseLabel: string, title: string, timeText: string, device: string): string {
  const c: string = caseLabel.trim().length > 0 ? caseLabel.trim() : '未关联案件';
  const t: string = title.trim().length > 0 ? title.trim() : '现场采集';
  return `${c} / ${t} / ${timeText} / ${device}`;
}

// ===== VIN 车辆识别代号（17 位，第 9 位校验位，ISO 3779 加权模 11） =====

export interface VinResult {
  valid: boolean;
  normalized: string;
  reason: string;
  checkChar: string;
}

const VIN_LETTERS: string = 'ABCDEFGHJKLMNPRSTUVWXYZ';
const VIN_LETTER_VALUES: number[] = [1, 2, 3, 4, 5, 6, 7, 8, 1, 2, 3, 4, 5, 7, 9, 2, 3, 4, 5, 6, 7, 8, 9];
const VIN_WEIGHTS: number[] = [8, 7, 6, 5, 4, 3, 2, 10, 0, 9, 8, 7, 6, 5, 4, 3, 2];

function vinCharValue(ch: string): number {
  if (ch.length !== 1) {
    return -1;
  }
  const c: number = ch.charCodeAt(0);
  if (c >= 48 && c <= 57) {
    return c - 48;
  }
  const idx: number = VIN_LETTERS.indexOf(ch);
  return idx >= 0 ? VIN_LETTER_VALUES[idx] : -1;
}

/** 计算 17 位 VIN 第 9 位校验字符（'X' 表示 10）；非法输入返回 '' */
export function vinCheckChar(vin17: string): string {
  if (vin17.length !== 17) {
    return '';
  }
  let sum: number = 0;
  for (let i: number = 0; i < 17; i++) {
    const v: number = vinCharValue(vin17.charAt(i));
    if (v < 0) {
      return '';
    }
    sum += v * VIN_WEIGHTS[i];
  }
  const rem: number = sum % 11;
  return rem === 10 ? 'X' : `${rem}`;
}

export function normalizeVin(input: string): string {
  let out: string = '';
  for (let i: number = 0; i < input.length; i++) {
    const ch: string = input.charAt(i);
    if (ch === ' ' || ch === '\t' || ch === '\n' || ch === '\r' || ch === '-' || ch === '·' || ch === '.') {
      continue;
    }
    out += ch.toUpperCase();
  }
  return out;
}

export function validateVin(input: string): VinResult {
  const norm: string = normalizeVin(input);
  const bad: VinResult = { valid: false, normalized: norm, reason: '', checkChar: '' };
  if (norm.length !== 17) {
    bad.reason = `VIN 长度应为 17 位（当前 ${norm.length} 位）`;
    return bad;
  }
  for (let i: number = 0; i < 17; i++) {
    const ch: string = norm.charAt(i);
    if (vinCharValue(ch) < 0) {
      bad.reason = `VIN 第 ${i + 1} 位含非法字符 ${ch}（不允许 I/O/Q）`;
      return bad;
    }
  }
  // 第 9 位（索引 8）为校验位，不参与计算字符有效性之外的判断
  const expected: string = vinCheckChar(norm);
  if (expected.length === 0) {
    bad.reason = 'VIN 无法计算校验位';
    return bad;
  }
  bad.checkChar = expected;
  const actual: string = norm.charAt(8);
  if (actual !== expected) {
    bad.reason = `VIN 校验位不匹配：第 9 位应为 ${expected}，实际为 ${actual}`;
    return bad;
  }
  return { valid: true, normalized: norm, reason: '17 位 VIN 校验位正确', checkChar: expected };
}

export function extractVins(text: string): string[] {
  const out: string[] = [];
  const reLabel: RegExp = /(?:车辆识别代号|车架号|vin)\s*[:：]?\s*([A-HJ-NPR-Za-hj-npr-z0-9]{17})/gi;
  let m: RegExpExecArray | null = reLabel.exec(text);
  while (m !== null) {
    const v: string = m[1].toUpperCase();
    if (out.indexOf(v) < 0) {
      out.push(v);
    }
    m = reLabel.exec(text);
  }
  const reAll: RegExp = /[A-HJ-NPR-Z0-9]{17}/gi;
  let m2: RegExpExecArray | null = reAll.exec(text);
  while (m2 !== null) {
    const raw: string = m2[0].toUpperCase();
    const startIdx: number = m2.index;
    const endIdx: number = startIdx + m2[0].length;
    const prevCh: string = startIdx > 0 ? text.charAt(startIdx - 1) : '';
    const nextCh: string = endIdx < text.length ? text.charAt(endIdx) : '';
    const prevAlnum: boolean = prevCh.length > 0 && /[A-Za-z0-9]/.test(prevCh);
    const nextAlnum: boolean = nextCh.length > 0 && /[A-Za-z0-9]/.test(nextCh);
    const hasLetter: boolean = /[A-Z]/.test(raw);
    // 跳过被更长字母数字串包含的片段（如 18 位身份证号前 17 位）及纯数字片段
    if (!prevAlnum && !nextAlnum && hasLetter && out.indexOf(raw) < 0 && validateVin(raw).valid) {
      out.push(raw);
    }
    m2 = reAll.exec(text);
  }
  return out;
}

// ===== 扫码加入协同会话：加入码解析 =====

export interface JoinCodeParse {
  code: string;
  source: string;
  valid: boolean;
  error: string;
}

function isJoinCodeShape(s: string): boolean {
  return /^[A-Za-z0-9]{6}$/.test(s);
}

/**
 * 支持：纯 6 位加入码、xizhao://scan/join?code=XXXXXX、xizhao-scan:XXXXXX（大小写不敏感）
 */
export function parseJoinCode(raw: string): JoinCodeParse {
  const input: string = (raw ?? '').trim();
  if (input.length === 0) {
    return { code: '', source: '', valid: false, error: '加入码为空' };
  }
  if (isJoinCodeShape(input)) {
    return { code: input.toUpperCase(), source: '纯加入码', valid: true, error: '' };
  }
  const lower: string = input.toLowerCase();
  if (lower.startsWith('xizhao://scan/join')) {
    const q: number = input.indexOf('?');
    let query: string = q >= 0 ? input.substring(q + 1) : '';
    const hash: number = query.indexOf('#');
    if (hash >= 0) {
      query = query.substring(0, hash);
    }
    let codeVal: string = '';
    const parts: string[] = query.split('&');
    for (const p of parts) {
      const eq: number = p.indexOf('=');
      if (eq < 0) {
        continue;
      }
      const k: string = p.substring(0, eq).trim().toLowerCase();
      if (k === 'code') {
        let v: string = p.substring(eq + 1).trim();
        try {
          v = decodeURIComponent(v);
        } catch (e) { /* 保留原值 */ }
        codeVal = v.trim();
        break;
      }
    }
    if (isJoinCodeShape(codeVal)) {
      return { code: codeVal.toUpperCase(), source: '协同链接', valid: true, error: '' };
    }
    return { code: '', source: '协同链接', valid: false, error: '链接中未找到有效 6 位加入码' };
  }
  if (lower.startsWith('xizhao-scan:')) {
    const rest: string = input.substring('xizhao-scan:'.length).trim();
    if (isJoinCodeShape(rest)) {
      return { code: rest.toUpperCase(), source: '扫码 scheme', valid: true, error: '' };
    }
    return { code: '', source: '扫码 scheme', valid: false, error: 'xizhao-scan 后应为 6 位加入码' };
  }
  return {
    code: '', source: '', valid: false,
    error: '无法解析加入码（应为 6 位码、xizhao://scan/join?code=XXXXXX 或 xizhao-scan:XXXXXX）'
  };
}

// ===== 现场照相组照引导模板 =====

export interface TemplateItemDef {
  key: string;
  name: string;
  target: number;
  hint: string;
}

export interface PhotoTemplateDef {
  id: string;
  caseId: string;
  name: string;
  version: number;
  items: TemplateItemDef[];
  isDefault: boolean;
}

export interface TemplateProgressRow {
  key: string;
  name: string;
  target: number;
  count: number;
  done: boolean;
  missing: number;
  hint: string;
  captureType: string;
}

export const DEFAULT_TEMPLATE_ID: string = 'builtin_photo_group';

export function defaultTemplateItems(): TemplateItemDef[] {
  return [
    { key: 'photo_azimuth', name: '方位照', target: 2, hint: '展示现场所处位置与周边关系，至少 2 个方向' },
    { key: 'photo_overview', name: '概貌照', target: 1, hint: '现场整体概貌，覆盖全貌' },
    { key: 'photo_center', name: '中心照', target: 1, hint: '以现场中心/重点目标为中心拍摄' },
    { key: 'photo_detail', name: '细目照', target: 1, hint: '对关键物证/痕迹细节拍摄' }
  ];
}

export function defaultPhotoTemplate(caseId: string): PhotoTemplateDef {
  return {
    id: DEFAULT_TEMPLATE_ID,
    caseId: caseId,
    name: '现场照相组照引导（内置默认）',
    version: 1,
    items: defaultTemplateItems(),
    isDefault: true
  };
}

export function inferTemplateCaptureType(key: string, name: string): string {
  const n: string = (name ?? '').trim();
  const k: string = (key ?? '').trim().toLowerCase();
  if (n.indexOf('方位') >= 0 || k.indexOf('azimuth') >= 0 || k.indexOf('direction') >= 0) {
    return '方位照';
  }
  if (n.indexOf('概貌') >= 0 || k.indexOf('overview') >= 0 || k.indexOf('panorama') >= 0) {
    return '概貌照';
  }
  if (n.indexOf('中心') >= 0 || k.indexOf('center') >= 0 || k.indexOf('central') >= 0) {
    return '中心照';
  }
  if (n.indexOf('细目') >= 0 || n.indexOf('细节') >= 0 || k.indexOf('detail') >= 0 || k.indexOf('close') >= 0) {
    return '细目照';
  }
  const known: string[] = ['物证', '人像', '车辆', '文书', '其他'];
  for (const c of known) {
    if (n.indexOf(c) >= 0) {
      return c;
    }
  }
  return n.length > 0 ? n : key;
}

function parseStrField(o: Record<string, Object>, keys: string[]): string {
  for (const k of keys) {
    const v: Object | undefined = o[k];
    if (typeof v === 'string' && (v as string).trim().length > 0) {
      return (v as string).trim();
    }
  }
  return '';
}

function parseNumField(o: Record<string, Object>, keys: string[], fallback: number): number {
  for (const k of keys) {
    const v: Object | undefined = o[k];
    if (typeof v === 'number') {
      const n: number = v as number;
      if (Number.isFinite(n)) {
        return n;
      }
    }
    if (typeof v === 'string') {
      const n: number = Number(v as string);
      if (Number.isFinite(n)) {
        return n;
      }
    }
  }
  return fallback;
}

/**
 * 解析 GET /capture/templates 响应：兼容
 * {ok, templates:[...]}、{templates:{id: {...}}}、模板数组根、items 数组或对象包裹；
 * 无有效模板时返回内置默认（方位照2/概貌照1/中心照1/细目照1）。
 */
export function parseTemplatesJson(text: string, caseId: string): PhotoTemplateDef[] {
  let root: Object | null = null;
  try {
    root = JSON.parse(text) as Object;
  } catch (e) {
    return [defaultPhotoTemplate(caseId)];
  }
  const rawTemplates: Object[] = [];
  if (Array.isArray(root)) {
    for (const it of root as Object[]) {
      rawTemplates.push(it);
    }
  } else if (typeof root === 'object' && root !== null) {
    const rec: Record<string, Object> = root as Record<string, Object>;
    const t: Object | undefined = rec['templates'];
    if (t !== undefined && t !== null) {
      if (Array.isArray(t)) {
        for (const it of t as Object[]) {
          rawTemplates.push(it);
        }
      } else if (typeof t === 'object') {
        const tro: Record<string, Object> = t as Record<string, Object>;
        if (tro['items'] !== undefined) {
          rawTemplates.push(tro);
        } else {
          const keys: string[] = Object.keys(tro);
          for (const k of keys) {
            const v: Object = tro[k];
            if (typeof v === 'object' && v !== null && !Array.isArray(v)) {
              rawTemplates.push(v);
            }
          }
        }
      }
    } else if (rec['items'] !== undefined) {
      rawTemplates.push(rec);
    }
  }
  const out: PhotoTemplateDef[] = [];
  for (let ti: number = 0; ti < rawTemplates.length; ti++) {
    const tObj: Object = rawTemplates[ti];
    if (typeof tObj !== 'object' || tObj === null || Array.isArray(tObj)) {
      continue;
    }
    const trec: Record<string, Object> = tObj as Record<string, Object>;
    const rawItems: Object | undefined = trec['items'];
    const itemObjs: Object[] = [];
    if (Array.isArray(rawItems)) {
      for (const it of rawItems as Object[]) {
        itemObjs.push(it);
      }
    } else if (rawItems !== undefined && rawItems !== null && typeof rawItems === 'object') {
      const irec: Record<string, Object> = rawItems as Record<string, Object>;
      for (const ik of Object.keys(irec)) {
        const iv: Object = irec[ik];
        if (typeof iv === 'object' && iv !== null && !Array.isArray(iv)) {
          itemObjs.push(iv);
        }
      }
    }
    const items: TemplateItemDef[] = [];
    for (let ii: number = 0; ii < itemObjs.length; ii++) {
      const io: Object = itemObjs[ii];
      if (typeof io !== 'object' || io === null || Array.isArray(io)) {
        continue;
      }
      const irec: Record<string, Object> = io as Record<string, Object>;
      const key: string = parseStrField(irec, ['key', 'id', 'code', 'name', 'label']);
      const name: string = parseStrField(irec, ['name', 'label', 'title', 'key']);
      if (key.length === 0 && name.length === 0) {
        continue;
      }
      let target: number = Math.floor(parseNumField(irec, ['target', 'count', 'required', 'min'], 1));
      if (!(target >= 1)) {
        target = 1;
      }
      const hint: string = parseStrField(irec, ['hint', 'desc', 'description', 'note']);
      items.push({
        key: key.length > 0 ? key : `item_${ii + 1}`,
        name: name.length > 0 ? name : key,
        target: target,
        hint: hint
      });
    }
    if (items.length === 0) {
      continue;
    }
    const id: string = parseStrField(trec, ['id', 'template_id', 'key']);
    const name: string = parseStrField(trec, ['name', 'title']);
    const version: number = Math.max(1, Math.floor(parseNumField(trec, ['version', 'ver'], 1)));
    const cid: string = parseStrField(trec, ['case_id', 'caseId']);
    out.push({
      id: id.length > 0 ? id : `tpl_${ti + 1}`,
      caseId: cid.length > 0 ? cid : caseId,
      name: name.length > 0 ? name : (id.length > 0 ? id : '现场照相组照'),
      version: version,
      items: items,
      isDefault: false
    });
  }
  if (out.length === 0) {
    return [defaultPhotoTemplate(caseId)];
  }
  return out;
}

/** 按 capture_type 计数生成模板进度（与检查表 counts 共用同一份状态，不另建状态） */
export function computeTemplateProgress(tpl: PhotoTemplateDef,
  countsByCaptureType: Record<string, number>): TemplateProgressRow[] {
  const rows: TemplateProgressRow[] = [];
  for (const item of tpl.items) {
    const ct: string = inferTemplateCaptureType(item.key, item.name);
    const raw: number = countsByCaptureType[ct] ?? 0;
    const count: number = Math.min(raw, item.target);
    const done: boolean = raw >= item.target;
    rows.push({
      key: item.key,
      name: item.name,
      target: item.target,
      count: count,
      done: done,
      missing: Math.max(0, item.target - raw),
      hint: item.hint,
      captureType: ct
    });
  }
  return rows;
}

export function nextMissingRow(rows: TemplateProgressRow[]): TemplateProgressRow | null {
  for (const r of rows) {
    if (!r.done) {
      return r;
    }
  }
  return null;
}

export function missingRows(rows: TemplateProgressRow[]): TemplateProgressRow[] {
  const out: TemplateProgressRow[] = [];
  for (const r of rows) {
    if (!r.done) {
      out.push(r);
    }
  }
  return out;
}

export function templateAllDone(rows: TemplateProgressRow[]): boolean {
  if (rows.length === 0) {
    return false;
  }
  for (const r of rows) {
    if (!r.done) {
      return false;
    }
  }
  return true;
}

export function templateProgressText(rows: TemplateProgressRow[]): string {
  const parts: string[] = [];
  for (const r of rows) {
    parts.push(`${r.name} ${r.count}/${r.target}`);
  }
  return parts.join(' · ');
}

export function templateMissingText(rows: TemplateProgressRow[]): string {
  const parts: string[] = [];
  for (const r of rows) {
    if (!r.done) {
      parts.push(`${r.name} 缺 ${r.missing} 张`);
    }
  }
  return parts.length > 0 ? `还缺：${parts.join('、')}` : '已满足组照目标';
}

// ===== OCR 候选字段抽取 + 人工核对 =====

export interface OcrField {
  key: string;
  label: string;
  value: string;
  normalized: string;
  valid: boolean;
  reason: string;
  needsReview: boolean;
}

export interface OcrValueCheck {
  valid: boolean;
  reason: string;
  normalized: string;
}

function normalizeDateToken(raw: string): string {
  const m: RegExpExecArray | null = /^\s*(\d{4})\s*[.\-/年]\s*(\d{1,2})\s*[.\-/月]\s*(\d{1,2})\s*日?\s*$/.exec(raw);
  if (m === null) {
    return '';
  }
  return `${m[1]}-${pad2(Number(m[2]))}-${pad2(Number(m[3]))}`;
}

function isValidYmd(ymd: string): boolean {
  const parts: string[] = ymd.split('-');
  if (parts.length !== 3) {
    return false;
  }
  const y: number = Number(parts[0]);
  const m: number = Number(parts[1]);
  const d: number = Number(parts[2]);
  if (!Number.isFinite(y) || !Number.isFinite(m) || !Number.isFinite(d)) {
    return false;
  }
  if (y < 1900 || y > 2200 || m < 1 || m > 12 || d < 1) {
    return false;
  }
  return d <= daysInMonth(y, m);
}

function checkValidityValue(raw: string): OcrValueCheck {
  const bad: OcrValueCheck = { valid: false, normalized: '', reason: '' };
  const m: RegExpExecArray | null =
    /^\s*([0-9]{4}\s*[.\-/年]\s*[0-9]{1,2}\s*[.\-/月]\s*[0-9]{1,2}\s*日?)\s*(?:至|[-—–~～]+)\s*(长期|[0-9]{4}\s*[.\-/年]\s*[0-9]{1,2}\s*[.\-/月]\s*[0-9]{1,2}\s*日?)\s*$/.exec(raw);
  if (m === null) {
    bad.reason = '有效期格式无法识别（应为 起始日期-截止日期 或 起始日期-长期）';
    return bad;
  }
  const start: string = normalizeDateToken(m[1]);
  if (start.length === 0 || !isValidYmd(start)) {
    bad.reason = '有效期起始日期不合法';
    return bad;
  }
  let end: string = '长期';
  if (m[2].trim() !== '长期') {
    end = normalizeDateToken(m[2]);
    if (end.length === 0 || !isValidYmd(end)) {
      bad.reason = '有效期截止日期不合法';
      return bad;
    }
  }
  const normalized: string = `${start} 至 ${end}`;
  if (end !== '长期' && end < start) {
    return { valid: false, normalized: normalized, reason: '有效期截止日期早于起始日期' };
  }
  return { valid: true, normalized: normalized, reason: '有效期格式正确（需人工核对）' };
}

export function validateOcrValue(key: string, value: string): OcrValueCheck {
  const v: string = (value ?? '').trim();
  if (key.indexOf('id_number') === 0) {
    const r: IdCardResult = validateIdCard(v);
    return { valid: r.valid, reason: r.reason, normalized: r.normalized };
  }
  if (key.indexOf('name') === 0) {
    const ok: boolean = /^[一-龥·]{2,12}$/.test(v);
    return { valid: ok, reason: ok ? '姓名格式正确（需人工核对）' : '姓名应为 2-12 位中文', normalized: v };
  }
  if (key.indexOf('address') === 0) {
    const ok: boolean = v.length >= 2;
    return { valid: ok, reason: ok ? '住址非空（需人工核对）' : '住址过短', normalized: v };
  }
  if (key.indexOf('plate') === 0) {
    const r: PlateResult = validatePlate(v);
    return { valid: r.valid, reason: r.reason, normalized: r.normalized };
  }
  if (key.indexOf('vin') === 0) {
    const r: VinResult = validateVin(v);
    return { valid: r.valid, reason: r.reason, normalized: r.normalized };
  }
  if (key.indexOf('validity') === 0) {
    return checkValidityValue(v);
  }
  return { valid: v.length > 0, reason: '已识别（需人工核对）', normalized: v };
}

export function extractOcrFields(text: string): OcrField[] {
  const out: OcrField[] = [];
  const used: Record<string, number> = {};
  const pushField = (baseKey: string, label: string, value: string, valid: boolean, reason: string,
    normalized: string): void => {
    const n: number = used[baseKey] ?? 0;
    const key: string = n === 0 ? baseKey : `${baseKey}_${n + 1}`;
    used[baseKey] = n + 1;
    out.push({
      key: key, label: label, value: value, normalized: normalized, valid: valid,
      reason: reason, needsReview: true
    });
  };

  // 身份证号
  const ids: string[] = [];
  const rawIds: string[] = extractIdCards(text);
  for (const id of rawIds) {
    if (ids.indexOf(id.toUpperCase()) < 0) {
      ids.push(id.toUpperCase());
    }
  }
  const reIdLabel: RegExp = /(?:公民身份号码|身份证号码|身份证号)\s*[:：]?\s*([0-9]{17}[0-9Xx])/g;
  let mi: RegExpExecArray | null = reIdLabel.exec(text);
  while (mi !== null) {
    const v: string = mi[1].toUpperCase();
    if (ids.indexOf(v) < 0) {
      ids.push(v);
    }
    mi = reIdLabel.exec(text);
  }
  for (const id of ids) {
    const r: IdCardResult = validateIdCard(id);
    pushField('id_number', '身份证号', r.normalized, r.valid, r.reason, r.normalized);
  }

  // 姓名
  const mName: RegExpExecArray | null = /(?:姓名|名字)\s*[:：]?\s*([一-龥·]{2,12})/.exec(text);
  if (mName !== null) {
    const v: string = mName[1].trim();
    const chk: OcrValueCheck = validateOcrValue('name', v);
    pushField('name', '姓名', v, chk.valid, chk.reason, chk.normalized);
  }

  // 住址
  const mAddr: RegExpExecArray | null = /(?:住址|地址)\s*[:：]?\s*([^\n\r]{2,80})/.exec(text);
  if (mAddr !== null) {
    const v: string = mAddr[1].trim();
    const chk: OcrValueCheck = validateOcrValue('address', v);
    pushField('address', '住址', v, chk.valid, chk.reason, chk.normalized);
  }

  // 车牌号
  const plates: string[] = extractPlates(text);
  if (plates.length === 0) {
    const mPlate: RegExpExecArray | null =
      /(?:车牌号码|车牌号|号牌)\s*[:：]?\s*([一-龥][A-Za-z][A-Za-z0-9学警港澳挂领]{5,6})/.exec(text);
    if (mPlate !== null) {
      plates.push(mPlate[1]);
    }
  }
  const seenPlate: string[] = [];
  for (const p of plates) {
    const r: PlateResult = validatePlate(p);
    if (seenPlate.indexOf(r.normalized) >= 0) {
      continue;
    }
    seenPlate.push(r.normalized);
    pushField('plate', '车牌号', r.normalized, r.valid, r.reason, r.normalized);
  }

  // VIN
  const vins: string[] = extractVins(text);
  const seenVin: string[] = [];
  for (const vn of vins) {
    const r: VinResult = validateVin(vn);
    if (seenVin.indexOf(r.normalized) >= 0) {
      continue;
    }
    seenVin.push(r.normalized);
    pushField('vin', 'VIN（车辆识别代号）', r.normalized, r.valid, r.reason, r.normalized);
  }

  // 有效期
  const mVal: RegExpExecArray | null =
    /(?:有效期限|有效日期|有效期|有效时间)\s*[:：]?\s*([0-9]{4}\s*[.\-/年]\s*[0-9]{1,2}\s*[.\-/月]\s*[0-9]{1,2}\s*日?)\s*(?:至|[-—–~～]+)\s*(长期|[0-9]{4}\s*[.\-/年]\s*[0-9]{1,2}\s*[.\-/月]\s*[0-9]{1,2}\s*日?)/.exec(text);
  if (mVal !== null) {
    const raw: string = `${mVal[1].trim()} 至 ${mVal[2].trim()}`;
    const chk: OcrValueCheck = checkValidityValue(raw);
    pushField('validity', '有效期', chk.normalized.length > 0 ? chk.normalized : raw,
      chk.valid, chk.reason, chk.normalized);
  }
  return out;
}

/** 将当前编辑后的字段值打包为 meta.ocr_fields（key → value） */
export function buildOcrFieldsPayload(fields: OcrField[], values: string[]): Record<string, string> {
  const out: Record<string, string> = {};
  for (let i: number = 0; i < fields.length; i++) {
    const v: string = i < values.length ? values[i].trim() : fields[i].value.trim();
    if (v.length > 0) {
      out[fields[i].key] = v;
    }
  }
  return out;
}

/** 是否全部字段已人工核对（无字段视为无需核对） */
export function allOcrFieldsConfirmed(count: number, confirmed: boolean[]): boolean {
  if (count <= 0) {
    return true;
  }
  let seen: number = 0;
  for (let i: number = 0; i < count; i++) {
    if (i < confirmed.length && confirmed[i] === true) {
      seen++;
    }
  }
  return seen >= count;
}

// ===== 封签/扣押清单核对纯逻辑 =====

export interface SealVerifyResult {
  ok: boolean;
  checkId: string;
  expectedCount: number;
  scannedCount: number;
  matched: string[];
  missing: string[];
  unexpected: string[];
  conclusion: string;
  error: string;
}

export interface SealCheckRecord {
  checkId: string;
  createdAt: string;
  expectedCount: number;
  scannedCount: number;
  conclusion: string;
  matched: string[];
  missing: string[];
  unexpected: string[];
  note: string;
}

export interface SealChecksResult {
  ok: boolean;
  checks: SealCheckRecord[];
  error: string;
}

export function normalizeSealCode(raw: string): string {
  return (raw ?? '').trim();
}

export function addSealCode(list: string[], raw: string): string[] {
  const c: string = normalizeSealCode(raw);
  const out: string[] = list.slice();
  if (c.length === 0 || out.indexOf(c) >= 0) {
    return out;
  }
  out.push(c);
  return out;
}

/** 手动输入可包含逗号/分号/空白分隔的多个编号，去重追加 */
export function addCodesFromInput(list: string[], raw: string): string[] {
  let out: string[] = list.slice();
  const parts: string[] = (raw ?? '').split(/[\s,，;；]+/);
  for (const p of parts) {
    out = addSealCode(out, p);
  }
  return out;
}

export function removeSealCode(list: string[], code: string): string[] {
  const c: string = normalizeSealCode(code);
  const out: string[] = [];
  for (const it of list) {
    if (normalizeSealCode(it) !== c) {
      out.push(it);
    }
  }
  return out;
}

function jsonStr(o: Record<string, Object>, keys: string[]): string {
  for (const k of keys) {
    const v: Object | undefined = o[k];
    if (typeof v === 'string' && (v as string).trim().length > 0) {
      return (v as string).trim();
    }
    if (typeof v === 'number') {
      return `${v as number}`;
    }
  }
  return '';
}

function jsonNum(o: Record<string, Object>, keys: string[], fallback: number): number {
  for (const k of keys) {
    const v: Object | undefined = o[k];
    if (typeof v === 'number' && Number.isFinite(v as number)) {
      return v as number;
    }
    if (typeof v === 'string') {
      const n: number = Number(v as string);
      if (Number.isFinite(n)) {
        return n;
      }
    }
  }
  return fallback;
}

function toStringArray(v: Object | undefined): string[] {
  const out: string[] = [];
  if (!Array.isArray(v)) {
    return out;
  }
  for (const item of v as Object[]) {
    if (typeof item === 'string') {
      if ((item as string).trim().length > 0) {
        out.push((item as string).trim());
      }
    } else if (typeof item === 'number') {
      out.push(`${item as number}`);
    } else if (typeof item === 'object' && item !== null) {
      const rec: Record<string, Object> = item as Record<string, Object>;
      const s: string = jsonStr(rec, ['code', 'value', 'scanned_code', 'barcode', 'item_code']);
      if (s.length > 0) {
        out.push(s);
      }
    }
  }
  return out;
}

function normalizeConclusion(raw: string, matched: string[], missing: string[], unexpected: string[]): string {
  const c: string = raw.trim().toLowerCase();
  if (c === 'match' || c === 'consistent' || c === 'ok' || c === '一致') {
    return 'match';
  }
  if (c === 'mismatch' || c === 'inconsistent' || c === 'diff' || c === '不一致') {
    return 'mismatch';
  }
  // 服务端未给出结论且 matched/missing/unexpected 全为空：无法判定，不默认判为一致
  if (matched.length + missing.length + unexpected.length === 0) {
    return 'unknown';
  }
  return (missing.length === 0 && unexpected.length === 0) ? 'match' : 'mismatch';
}

export function parseSealVerifyJson(text: string): SealVerifyResult {
  const fail = (msg: string): SealVerifyResult => {
    return {
      ok: false, checkId: '', expectedCount: 0, scannedCount: 0, matched: [], missing: [],
      unexpected: [], conclusion: '', error: msg
    };
  };
  let root: Object | null = null;
  try {
    root = JSON.parse(text) as Object;
  } catch (e) {
    return fail('封签核对返回不是有效 JSON');
  }
  if (typeof root !== 'object' || root === null || Array.isArray(root)) {
    return fail('封签核对返回格式异常');
  }
  const obj: Record<string, Object> = root as Record<string, Object>;
  if (obj['ok'] === false) {
    const msg: string = jsonStr(obj, ['message', 'error', 'msg', 'detail']);
    return fail(msg.length > 0 ? msg : '服务端拒绝封签核对');
  }
  const matched: string[] = toStringArray(obj['matched']);
  const missing: string[] = toStringArray(obj['missing']);
  const unexpected: string[] = toStringArray(obj['unexpected']);
  const expectedCount: number = Math.floor(jsonNum(obj, ['expected_count', 'expectedCount'], matched.length + missing.length));
  const scannedCount: number = Math.floor(jsonNum(obj, ['scanned_count', 'scannedCount'],
    matched.length + unexpected.length));
  const rawConclusion: string = jsonStr(obj, ['conclusion', 'result', 'verdict']);
  const conclusion: string = normalizeConclusion(rawConclusion, matched, missing, unexpected);
  return {
    ok: true,
    checkId: jsonStr(obj, ['check_id', 'id', 'checkId']),
    expectedCount: expectedCount,
    scannedCount: scannedCount,
    matched: matched,
    missing: missing,
    unexpected: unexpected,
    conclusion: conclusion,
    error: ''
  };
}

export function sealConclusionLabel(conclusion: string): string {
  if (conclusion === 'match') {
    return '一致';
  }
  if (conclusion === 'mismatch') {
    return '不一致';
  }
  return '未判定';
}

export function parseSealChecksJson(text: string): SealChecksResult {
  let root: Object | null = null;
  try {
    root = JSON.parse(text) as Object;
  } catch (e) {
    return { ok: false, checks: [], error: '历史记录返回不是有效 JSON' };
  }
  let rawList: Object[] = [];
  if (Array.isArray(root)) {
    for (const it of root as Object[]) {
      rawList.push(it);
    }
  } else if (typeof root === 'object' && root !== null) {
    const obj: Record<string, Object> = root as Record<string, Object>;
    if (obj['ok'] === false) {
      const msg: string = jsonStr(obj, ['message', 'error', 'msg', 'detail']);
      return { ok: false, checks: [], error: msg.length > 0 ? msg : '服务端拒绝查询核对历史' };
    }
    const raw: Object | undefined = obj['checks'] !== undefined ? obj['checks'] : (obj['items'] !== undefined ? obj['items'] : obj['records']);
    if (Array.isArray(raw)) {
      for (const it of raw as Object[]) {
        rawList.push(it);
      }
    } else if (raw !== undefined && raw !== null && typeof raw === 'object') {
      const rec: Record<string, Object> = raw as Record<string, Object>;
      for (const k of Object.keys(rec)) {
        const v: Object = rec[k];
        if (typeof v === 'object' && v !== null && !Array.isArray(v)) {
          rawList.push(v);
        }
      }
    }
  }
  const checks: SealCheckRecord[] = [];
  for (const it of rawList) {
    if (typeof it !== 'object' || it === null || Array.isArray(it)) {
      continue;
    }
    const rec: Record<string, Object> = it as Record<string, Object>;
    const matched: string[] = toStringArray(rec['matched']);
    const missing: string[] = toStringArray(rec['missing']);
    const unexpected: string[] = toStringArray(rec['unexpected']);
    const conclusion: string = normalizeConclusion(jsonStr(rec, ['conclusion', 'result', 'verdict']),
      matched, missing, unexpected);
    checks.push({
      checkId: jsonStr(rec, ['check_id', 'id', 'checkId']),
      createdAt: jsonStr(rec, ['created_at', 'at', 'time', 'ts']),
      expectedCount: Math.floor(jsonNum(rec, ['expected_count', 'expectedCount'], matched.length + missing.length)),
      scannedCount: Math.floor(jsonNum(rec, ['scanned_count', 'scannedCount'], matched.length + unexpected.length)),
      conclusion: conclusion,
      matched: matched,
      missing: missing,
      unexpected: unexpected,
      note: jsonStr(rec, ['note', 'remark', 'comment'])
    });
  }
  return { ok: true, checks: checks, error: '' };
}
