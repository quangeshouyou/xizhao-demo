// 现场采集多媒体与协作增强纯函数（无 @kit 依赖，可被离线 Node 测试直接转译加载）：
// 全景组 manifest / 微距组照角色校验 / 文书四角与亮度均匀性 / EXIF 剥离决策 /
// WAV 头与电平 RMS / 低端机性能档位 / 执法记录仪分段命名与状态机 / 同步队列损坏恢复解析。

// ===== 1. 全景采集（引导式多图） =====

export const PANORAMA_MIN: number = 3;
export const PANORAMA_MAX: number = 8;
export const PANORAMA_OVERLAP_HINT: number = 0.3;

export interface CountCheck {
  ok: boolean;
  message: string;
}

export function validatePanoramaCount(n: number): CountCheck {
  if (n < PANORAMA_MIN) {
    return { ok: false, message: `还需至少 ${PANORAMA_MIN - n} 张（全景每组 ${PANORAMA_MIN}-${PANORAMA_MAX} 张）` };
  }
  if (n > PANORAMA_MAX) {
    return { ok: false, message: `全景最多 ${PANORAMA_MAX} 张，请删除多余照片` };
  }
  return { ok: true, message: `已满足全景张数（${n} 张）` };
}

export function newPanoramaGroupId(ts: number, rand: number): string {
  return `pano_${ts}_${Math.floor(Math.abs(rand)) % 1000000}`;
}

export function panoramaGuideStep(index0: number, total: number): string {
  const idx: number = index0 + 1;
  if (idx <= 1) {
    return '第 1 张：正对场景起点，保持水平稳定后拍摄';
  }
  if (idx >= total) {
    return `第 ${idx}/${total} 张：拍完场景终点，与上一张保持约 30% 重叠`;
  }
  return `第 ${idx}/${total} 张：水平移动手机，与上一张保持约 30% 重叠，保持水平稳定`;
}

/** 单张全景图元数据（index 为 1 起始；最后一张 complete=true） */
export function buildPanoramaMeta(groupId: string, index: number, total: number): Record<string, Object> {
  const safeTotal: number = Math.max(PANORAMA_MIN, Math.min(PANORAMA_MAX, Math.floor(total)));
  const safeIndex: number = Math.max(1, Math.min(safeTotal, Math.floor(index)));
  const pano: Record<string, Object> = {
    'group_id': groupId,
    'index': safeIndex,
    'total': safeTotal,
    'method': 'manual_overlap_guide',
    'overlap_hint': PANORAMA_OVERLAP_HINT,
    'complete': safeIndex === safeTotal,
    'stitch': 'desktop'
  };
  return {
    'group_id': groupId,
    'index': safeIndex,
    'total': safeTotal,
    'method': 'manual_overlap_guide',
    'overlap_hint': PANORAMA_OVERLAP_HINT,
    'complete': safeIndex === safeTotal,
    'stitch': 'desktop',
    'panorama': pano
  };
}

export interface PanoramaManifestItem {
  index: number;
  file_name: string;
  sha256: string;
}

/** 全景组 manifest JSON（记录每张文件/sha，供桌面端后续拼接；手机端不做拼接） */
export function buildPanoramaManifestJson(groupId: string, items: PanoramaManifestItem[]): string {
  const arr: Record<string, Object>[] = [];
  for (let i: number = 0; i < items.length; i++) {
    const it: PanoramaManifestItem = items[i];
    const o: Record<string, Object> = {
      'index': it.index,
      'file_name': it.file_name,
      'sha256': it.sha256
    };
    arr.push(o);
  }
  const root: Record<string, Object> = {
    'group_id': groupId,
    'method': 'manual_overlap_guide',
    'overlap_hint': PANORAMA_OVERLAP_HINT,
    'total': arr.length,
    'desktop_stitch_required': true,
    'items': arr
  };
  return JSON.stringify(root);
}

// ===== 2. 物证微距组照 =====

export const MICRO_ROLES: string[] = ['id', 'scale', 'angle', 'colorcard'];
export const MICRO_MIN: number = 3;
export const MICRO_MAX: number = 6;

export function isMicroRole(role: string): boolean {
  return MICRO_ROLES.indexOf(role) >= 0;
}

export function microRoleLabel(role: string): string {
  if (role === 'id') {
    return '编号照';
  }
  if (role === 'scale') {
    return '比例尺照';
  }
  if (role === 'angle') {
    return '多角度照';
  }
  if (role === 'colorcard') {
    return '色卡照';
  }
  return role;
}

export interface MicroShotLike {
  role: string;
}

export interface MicroValidation {
  ok: boolean;
  total: number;
  count_id: number;
  count_scale: number;
  count_angle: number;
  count_colorcard: number;
  scale_present: boolean;
  errors: string[];
  warnings: string[];
}

export function validateMicroShots(shots: MicroShotLike[]): MicroValidation {
  let cId: number = 0;
  let cScale: number = 0;
  let cAngle: number = 0;
  let cColor: number = 0;
  let bad: number = 0;
  for (let i: number = 0; i < shots.length; i++) {
    const r: string = shots[i].role;
    if (r === 'id') {
      cId++;
    } else if (r === 'scale') {
      cScale++;
    } else if (r === 'angle') {
      cAngle++;
    } else if (r === 'colorcard') {
      cColor++;
    } else {
      bad++;
    }
  }
  const errors: string[] = [];
  const warnings: string[] = [];
  const total: number = shots.length;
  if (total < MICRO_MIN) {
    errors.push(`至少需要 ${MICRO_MIN} 张（当前 ${total} 张）`);
  }
  if (total > MICRO_MAX) {
    errors.push(`最多 ${MICRO_MAX} 张（当前 ${total} 张）`);
  }
  if (bad > 0) {
    errors.push(`存在 ${bad} 张未知角色照片`);
  }
  if (cId < 1) {
    errors.push('缺少编号照（物证编号/标签入镜）');
  }
  if (cScale < 1) {
    errors.push('缺少比例尺照（比例尺/标尺与物证同框）');
  }
  if (cAngle < 2) {
    errors.push('多角度照至少 2 张');
  }
  if (cAngle > 4) {
    errors.push('多角度照最多 4 张');
  }
  if (cColor > 1) {
    errors.push('色卡照最多 1 张');
  }
  if (cColor === 0 && errors.length === 0) {
    warnings.push('未拍色卡（可选）：如有色卡建议补拍 1 张');
  }
  if (cId > 1) {
    warnings.push('编号照多于 1 张：请确认是否重复');
  }
  return {
    ok: errors.length === 0,
    total: total,
    count_id: cId,
    count_scale: cScale,
    count_angle: cAngle,
    count_colorcard: cColor,
    scale_present: cScale > 0,
    errors: errors,
    warnings: warnings
  };
}

/** 根据已有照片推荐下一张角色；全部满足返回空串 */
export function recommendedMicroRole(shots: MicroShotLike[]): string {
  const v: MicroValidation = validateMicroShots(shots);
  if (v.count_id < 1) {
    return 'id';
  }
  if (v.count_scale < 1) {
    return 'scale';
  }
  if (v.count_angle < 2) {
    return 'angle';
  }
  if (v.count_colorcard < 1 && v.total < MICRO_MAX) {
    return 'colorcard';
  }
  return '';
}

export interface MicroShotMeta {
  role: string;
  file_name: string;
  sha256: string;
  quality_ok: boolean;
}

/** 单张微距上传的 meta.micro 结构 */
export function buildMicroMeta(groupId: string, shots: MicroShotMeta[], currentIndex0: number): Record<string, Object> {
  const arr: Record<string, Object>[] = [];
  for (let i: number = 0; i < shots.length; i++) {
    const s: MicroShotMeta = shots[i];
    const o: Record<string, Object> = {
      'index': i + 1,
      'role': s.role,
      'role_label': microRoleLabel(s.role),
      'file_name': s.file_name,
      'sha256': s.sha256,
      'quality_ok': s.quality_ok
    };
    arr.push(o);
  }
  const v: MicroValidation = validateMicroShots(shots);
  const micro: Record<string, Object> = {
    'group_id': groupId,
    'shot_index': currentIndex0 + 1,
    'total': shots.length,
    'shots': arr,
    'scale_present': v.scale_present,
    'roles_complete': v.ok,
    'errors': v.errors
  };
  return { 'group_id': groupId, 'shots': arr, 'scale_present': v.scale_present, 'micro': micro };
}

export function newMicroGroupId(ts: number, rand: number): string {
  return `micro_${ts}_${Math.floor(Math.abs(rand)) % 1000000}`;
}

// ===== 3. 文书透视校正：四角与亮度均匀性 =====

export interface QuadPoint {
  x: number;
  y: number;
}

export interface QuadCheck {
  ok: boolean;
  error: string;
}

/** 按 TL,TR,BR,BL 排序 4 个角点（以质心为参考 + x+y / x-y 极值） */
export function normalizeQuadCorners(points: QuadPoint[]): QuadPoint[] | null {
  if (points.length !== 4) {
    return null;
  }
  let tl: QuadPoint = points[0];
  let br: QuadPoint = points[0];
  let tr: QuadPoint = points[0];
  let bl: QuadPoint = points[0];
  for (let i: number = 1; i < 4; i++) {
    const p: QuadPoint = points[i];
    if (p.x + p.y < tl.x + tl.y) {
      tl = p;
    }
    if (p.x + p.y > br.x + br.y) {
      br = p;
    }
    if (p.x - p.y > tr.x - tr.y) {
      tr = p;
    }
    if (p.x - p.y < bl.x - bl.y) {
      bl = p;
    }
  }
  // 四个角点必须互不相同
  const out: QuadPoint[] = [tl, tr, br, bl];
  for (let i: number = 0; i < 4; i++) {
    for (let j: number = i + 1; j < 4; j++) {
      if (out[i].x === out[j].x && out[i].y === out[j].y) {
        return null;
      }
    }
  }
  return out;
}

export function isValidQuad(points: QuadPoint[], width: number, height: number): QuadCheck {
  if (points.length !== 4) {
    return { ok: false, error: `需要 4 个角点（当前 ${points.length} 个）` };
  }
  const sorted: QuadPoint[] | null = normalizeQuadCorners(points);
  if (sorted === null) {
    return { ok: false, error: '角点重复或共线，请重新点选四角' };
  }
  for (let i: number = 0; i < 4; i++) {
    const p: QuadPoint = sorted[i];
    if (p.x < 0 || p.y < 0 || p.x > width || p.y > height) {
      return { ok: false, error: '角点超出图像范围' };
    }
  }
  // 以像素计的面积至少占图像 1%
  let area2: number = 0;
  for (let i: number = 0; i < 4; i++) {
    const a: QuadPoint = sorted[i];
    const b: QuadPoint = sorted[(i + 1) % 4];
    area2 += a.x * b.y - b.x * a.y;
  }
  const area: number = Math.abs(area2) / 2;
  if (width > 0 && height > 0 && area < width * height * 0.01) {
    return { ok: false, error: '四角围成的区域过小，请点选文书四角' };
  }
  return { ok: true, error: '' };
}

export interface CornerRecordPoint {
  x: number;
  y: number;
  nx: number;
  ny: number;
}

/** 生成上传 meta 中的四角校正记录（桌面端据此做透视校正） */
export function buildCornersMeta(points: QuadPoint[], width: number, height: number): Record<string, Object> {
  const sorted: QuadPoint[] | null = normalizeQuadCorners(points);
  if (sorted === null) {
    return { 'perspective_candidate': false, 'corner_error': '角点无效（需要 4 个不同角点）' };
  }
  const w: number = width > 0 ? width : 1;
  const h: number = height > 0 ? height : 1;
  const arr: Record<string, Object>[] = [];
  for (let i: number = 0; i < 4; i++) {
    const p: QuadPoint = sorted[i];
    const o: Record<string, Object> = {
      'x': Math.round(p.x * 100) / 100,
      'y': Math.round(p.y * 100) / 100,
      'nx': Math.round((p.x / w) * 10000) / 10000,
      'ny': Math.round((p.y / h) * 10000) / 10000
    };
    arr.push(o);
  }
  return {
    'perspective_candidate': true,
    'corner_order': 'TL,TR,BR,BL',
    'corners': arr,
    'image_width': width,
    'image_height': height,
    'correction_on_device': false,
    'correction_note': '手机端仅记录四角，透视校正由桌面端完成'
  };
}

export interface DocUniformityResult {
  ok: boolean;
  mean: number;
  stddev: number;
  cell_range: number;
  dark_cell_ratio: number;
  glare_ratio: number;
  uniformity: number;
  warnings: string[];
  summary: string;
  error: string;
}

/** 文书启发式：全局亮度均值/标准差、4x4 网格亮度极差与暗格比、高光像素比（反光/过曝） */
export function analyzeDocumentUniformity(rgba: Uint8Array, width: number, height: number): DocUniformityResult {
  const fail: DocUniformityResult = {
    ok: false, mean: 0, stddev: 0, cell_range: 0, dark_cell_ratio: 0, glare_ratio: 0, uniformity: 0,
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
  let sum: number = 0;
  let glare: number = 0;
  for (let y: number = 0; y < height; y++) {
    const row: number = y * width;
    for (let x: number = 0; x < width; x++) {
      const o: number = (row + x) * 4;
      const g: number = 0.299 * rgba[o] + 0.587 * rgba[o + 1] + 0.114 * rgba[o + 2];
      gray[row + x] = g;
      sum += g;
      if (g >= 245) {
        glare++;
      }
    }
  }
  const n: number = width * height;
  const mean: number = sum / n;
  let varSum: number = 0;
  for (let i: number = 0; i < n; i++) {
    const d: number = gray[i] - mean;
    varSum += d * d;
  }
  const stddev: number = Math.sqrt(varSum / n);
  // 4x4 网格亮度
  const cells: number = 16;
  const cellMeans: number[] = [];
  let minCell: number = 256;
  let maxCell: number = -1;
  for (let cy: number = 0; cy < 4; cy++) {
    for (let cx: number = 0; cx < 4; cx++) {
      const x0: number = Math.floor(cx * width / 4);
      const x1: number = Math.max(x0 + 1, Math.floor((cx + 1) * width / 4));
      const y0: number = Math.floor(cy * height / 4);
      const y1: number = Math.max(y0 + 1, Math.floor((cy + 1) * height / 4));
      let csum: number = 0;
      let ccount: number = 0;
      for (let y: number = y0; y < y1 && y < height; y++) {
        for (let x: number = x0; x < x1 && x < width; x++) {
          csum += gray[y * width + x];
          ccount++;
        }
      }
      const cm: number = ccount > 0 ? csum / ccount : mean;
      cellMeans.push(cm);
      if (cm < minCell) {
        minCell = cm;
      }
      if (cm > maxCell) {
        maxCell = cm;
      }
    }
  }
  const cellRange: number = maxCell - minCell;
  let darkCells: number = 0;
  for (let i: number = 0; i < cells; i++) {
    const cm: number = cellMeans[i];
    if (cm < 60 || (mean > 80 && cm < mean * 0.6)) {
      darkCells++;
    }
  }
  const darkCellRatio: number = darkCells / cells;
  const glareRatio: number = glare / n;
  const uniformity: number = Math.max(0, Math.min(1, 1 - cellRange / 160));

  const warnings: string[] = [];
  if (mean < 50) {
    warnings.push('画面过暗：请增加照明，避免阴影遮挡');
  } else if (mean > 215) {
    warnings.push('画面过曝：请降低曝光或避开强光');
  }
  if (glareRatio > 0.08) {
    warnings.push(`高光/反光像素占 ${Math.round(glareRatio * 100)}%，请调整角度避开反光`);
  }
  if (cellRange > 85 || darkCellRatio > 0.25) {
    warnings.push(`亮度不均匀（网格极差 ${Math.round(cellRange)}，暗区 ${Math.round(darkCellRatio * 100)}%）：可能有阴影/遮挡`);
  }
  const summary: string = warnings.length === 0
    ? `亮度均匀（均值 ${Math.round(mean)}，极差 ${Math.round(cellRange)}，反光比 ${(glareRatio * 100).toFixed(1)}%）`
    : warnings.join('；');
  return {
    ok: true, mean: Math.round(mean * 100) / 100, stddev: Math.round(stddev * 100) / 100,
    cell_range: Math.round(cellRange * 100) / 100, dark_cell_ratio: Math.round(darkCellRatio * 1000) / 1000,
    glare_ratio: Math.round(glareRatio * 10000) / 10000, uniformity: Math.round(uniformity * 1000) / 1000,
    warnings: warnings, summary: summary, error: ''
  };
}

export const PERSPECTIVE_GUIDE_TEXT: string =
  '透视校正引导：正对文书拍摄（镜头与纸面平行）、四边完整入镜；避免阴影遮挡与灯光反光；可点选四角由桌面端校正。';

// ===== 4. 环境声：WAV 与电平 =====

export function buildWavHeader(dataBytes: number, sampleRate: number, channels: number, bitsPerSample: number): Uint8Array {
  const out: Uint8Array = new Uint8Array(44);
  const byteRate: number = sampleRate * channels * Math.floor(bitsPerSample / 8);
  const blockAlign: number = channels * Math.floor(bitsPerSample / 8);
  const writeStr = (off: number, s: string): void => {
    for (let i: number = 0; i < s.length; i++) {
      out[off + i] = s.charCodeAt(i) & 0xff;
    }
  };
  const writeU32 = (off: number, v: number): void => {
    out[off] = v & 0xff;
    out[off + 1] = (v >>> 8) & 0xff;
    out[off + 2] = (v >>> 16) & 0xff;
    out[off + 3] = (v >>> 24) & 0xff;
  };
  const writeU16 = (off: number, v: number): void => {
    out[off] = v & 0xff;
    out[off + 1] = (v >>> 8) & 0xff;
  };
  writeStr(0, 'RIFF');
  writeU32(4, 36 + dataBytes);
  writeStr(8, 'WAVE');
  writeStr(12, 'fmt ');
  writeU32(16, 16);
  writeU16(20, 1); // PCM
  writeU16(22, channels);
  writeU32(24, sampleRate);
  writeU32(28, byteRate);
  writeU16(32, blockAlign);
  writeU16(34, bitsPerSample);
  writeStr(36, 'data');
  writeU32(40, dataBytes);
  return out;
}

export function wrapPcmAsWav(pcm: Uint8Array, sampleRate: number, channels: number): Uint8Array {
  const header: Uint8Array = buildWavHeader(pcm.length, sampleRate, channels, 16);
  const out: Uint8Array = new Uint8Array(44 + pcm.length);
  out.set(header, 0);
  out.set(pcm, 44);
  return out;
}

/** int16 小端 PCM 的 RMS 振幅（0..1） */
export function computePcmRms(pcm: Uint8Array): number {
  const frames: number = Math.floor(pcm.length / 2);
  if (frames <= 0) {
    return 0;
  }
  let sum: number = 0;
  for (let i: number = 0; i < frames; i++) {
    let v: number = pcm[i * 2] | (pcm[i * 2 + 1] << 8);
    if (v >= 32768) {
      v = v - 65536;
    }
    const f: number = v / 32768;
    sum += f * f;
  }
  return Math.sqrt(sum / frames);
}

/** RMS 转 dBFS（静音钳制到 -120） */
export function computePcmRmsDbfs(pcm: Uint8Array): number {
  const rms: number = computePcmRms(pcm);
  if (rms <= 0.000001) {
    return -120;
  }
  const db: number = 20 * Math.log10(rms);
  return Math.round(Math.max(-120, Math.min(0, db)) * 100) / 100;
}

/** 电平百分比（-60..0 dBFS → 0..100） */
export function audioLevelPercent(dbfs: number): number {
  if (dbfs <= -60) {
    return 0;
  }
  if (dbfs >= 0) {
    return 100;
  }
  return Math.round((dbfs + 60) / 60 * 100);
}

// ===== 5. 低端机性能模式参数 =====

export interface PerfProfile {
  low_mode: boolean;
  analysis_max_side: number;
  jpeg_quality: number;
  encode_max_side_cap: number;
  scan_tick_ms: number;
  brightness_sample_ms: number;
  preview_enabled: boolean;
  label: string;
}

export function normalizePerfChoice(choice: string): string {
  if (choice === 'on' || choice === 'off' || choice === 'auto') {
    return choice;
  }
  return 'auto';
}

/** devicePerfClass: 'low'|'medium'|'high'|'unknown'；totalMemMb 可选（<=0 表示未知） */
export function resolveLowMode(choice: string, devicePerfClass: string, totalMemMb: number): boolean {
  const c: string = normalizePerfChoice(choice);
  if (c === 'on') {
    return true;
  }
  if (c === 'off') {
    return false;
  }
  if (devicePerfClass === 'low') {
    return true;
  }
  if (totalMemMb > 0 && totalMemMb < 4096) {
    return true;
  }
  return false;
}

export function devicePerfSuggestion(perfClass: string, totalMemMb: number): Record<string, Object> {
  let tier: string = 'unknown';
  if (perfClass === 'low' || perfClass === 'medium' || perfClass === 'high') {
    tier = perfClass;
  }
  let reason: string = '';
  if (tier === 'low') {
    reason = '系统性能等级为低端（PerformanceClassLevel LOW），建议开启省电/低端机模式';
  } else if (totalMemMb > 0 && totalMemMb < 4096) {
    reason = `设备内存约 ${totalMemMb} MB，建议开启省电/低端机模式`;
  } else if (tier === 'high') {
    reason = '系统性能等级为高端，无需开启';
  } else {
    reason = '系统性能等级未知/中等，默认关闭；可手动开启省电/低端机模式';
  }
  return {
    'tier': tier,
    'suggested_low': tier === 'low' || (totalMemMb > 0 && totalMemMb < 4096),
    'reason': reason
  };
}

export function perfProfile(low: boolean): PerfProfile {
  if (low) {
    return {
      low_mode: true,
      analysis_max_side: 128,
      jpeg_quality: 65,
      encode_max_side_cap: 1600,
      scan_tick_ms: 1000,
      brightness_sample_ms: 2000,
      preview_enabled: false,
      label: '省电/低端机模式：质量分析降采样 128px、JPEG 质量 65、编码最长边≤1600、降低扫描状态刷新'
    };
  }
  return {
    low_mode: false,
    analysis_max_side: 200,
    jpeg_quality: 85,
    encode_max_side_cap: 4096,
    scan_tick_ms: 500,
    brightness_sample_ms: 1000,
    preview_enabled: true,
    label: '标准模式'
  };
}

// ===== 6. 执法记录仪分段 =====

export const RECORDER_SEGMENT_MS_DEFAULT: number = 60000;

export function newRecorderSessionId(ts: number, rand: number): string {
  return `duty_${ts}_${Math.floor(Math.abs(rand)) % 100000}`;
}

function pad3(n: number): string {
  if (n < 10) {
    return `00${n}`;
  }
  if (n < 100) {
    return `0${n}`;
  }
  return `${n}`;
}

export function recorderSegmentFileName(sessionId: string, index: number): string {
  return `${sessionId}_seg${pad3(index)}.mp4`;
}

export function parseRecorderSegmentName(name: string): Record<string, Object> | null {
  const m: RegExpExecArray | null = /^(duty_\d+_\d+)_seg(\d{3,})\.mp4$/.exec(name);
  if (m === null) {
    return null;
  }
  return { 'session_id': m[1], 'index': Number(m[2]) };
}

/** 分段时长（毫秒）：累计已录制时间在 60s 分段边界下的段内时长 */
export function recorderSegmentDurationMs(elapsedMs: number, segmentMs: number): number {
  const seg: number = segmentMs > 0 ? segmentMs : RECORDER_SEGMENT_MS_DEFAULT;
  if (elapsedMs <= 0) {
    return 0;
  }
  const mod: number = elapsedMs % seg;
  return mod === 0 ? seg : mod;
}

export function formatDurationText(ms: number): string {
  if (!(ms > 0)) {
    return '00:00';
  }
  const totalSec: number = Math.floor(ms / 1000);
  const h: number = Math.floor(totalSec / 3600);
  const m: number = Math.floor((totalSec % 3600) / 60);
  const s: number = totalSec % 60;
  const mm: string = m < 10 ? `0${m}` : `${m}`;
  const ss: string = s < 10 ? `0${s}` : `${s}`;
  return h > 0 ? `${h}:${mm}:${ss}` : `${mm}:${ss}`;
}

export interface DutyRecorderMeta {
  session_id: string;
  segment_index: number;
  segment_total: number;
  duration_ms: number;
  sha256: string;
  complete: boolean;
  segment_ms: number;
}

export function buildDutyRecorderMeta(sessionId: string, index: number, total: number, durationMs: number,
  sha256: string, complete: boolean, segmentMs: number): Record<string, Object> {
  const idx: number = Math.max(1, Math.floor(index));
  const tot: number = Math.max(idx, Math.floor(total));
  const duty: Record<string, Object> = {
    'session_id': sessionId,
    'segment_index': idx,
    'segment_total': tot,
    'duration_ms': Math.max(0, Math.floor(durationMs)),
    'sha256': sha256,
    'complete': complete,
    'segment_ms': segmentMs > 0 ? segmentMs : RECORDER_SEGMENT_MS_DEFAULT
  };
  return {
    'session_id': sessionId,
    'segment_index': idx,
    'segment_total': tot,
    'duration_ms': Math.max(0, Math.floor(durationMs)),
    'sha256': sha256,
    'complete': complete,
    'duty_recorder': duty
  };
}

/** 状态机：idle/recording/stopping/done/error；事件 start/rotate/stop/stopped/error/reset */
export function nextRecorderPhase(phase: string, event: string): string {
  if (event === 'reset') {
    return 'idle';
  }
  if (event === 'error') {
    return 'error';
  }
  if (phase === 'idle') {
    return event === 'start' ? 'recording' : phase;
  }
  if (phase === 'recording') {
    if (event === 'rotate') {
      return 'recording';
    }
    if (event === 'stop') {
      return 'stopping';
    }
    return phase;
  }
  if (phase === 'stopping') {
    return event === 'stopped' ? 'done' : phase;
  }
  return phase;
}

/** 结束记录上传顺序：按段号升序 */
export function sortRecorderSegmentsByIndex(indices: number[]): number[] {
  const arr: number[] = indices.slice();
  arr.sort((a: number, b: number): number => a - b);
  return arr;
}

// ===== 7. EXIF/GPS 隐私剥离决策 =====

export function isImageMime(mime: string): boolean {
  return mime.toLowerCase().startsWith('image/');
}

export function decideExifStrip(stripEnabled: boolean, mime: string, alreadyStripped: boolean): Record<string, Object> {
  if (alreadyStripped) {
    return { 'strip': false, 'reason': 'already_stripped' };
  }
  if (!stripEnabled) {
    return { 'strip': false, 'reason': 'disabled_by_user' };
  }
  if (!isImageMime(mime)) {
    return { 'strip': false, 'reason': 'not_image' };
  }
  return { 'strip': true, 'reason': 'reencode_jpeg_no_metadata' };
}

/** 根据 EXIF 属性键值判断是否含 GPS（键名为 Exif PropertyKey 字符串） */
export function hasExifGps(props: Record<string, string>): boolean {
  const lat: string = props['GPSLatitude'] !== undefined ? props['GPSLatitude'] : '';
  const lng: string = props['GPSLongitude'] !== undefined ? props['GPSLongitude'] : '';
  const lat2: string = props['GPSLatitudeRef'] !== undefined ? props['GPSLatitudeRef'] : '';
  const lng2: string = props['GPSLongitudeRef'] !== undefined ? props['GPSLongitudeRef'] : '';
  return lat.trim().length > 0 || lng.trim().length > 0 || lat2.trim().length > 0 || lng2.trim().length > 0;
}

export interface ExifStripMetaInput {
  stripEnabled: boolean;
  mime: string;
  gpsDetected: boolean;
  stripSucceeded: boolean;
  fallbackReason: string;
}

export function buildExifStripMeta(input: ExifStripMetaInput): Record<string, Object> {
  const meta: Record<string, Object> = {};
  const image: boolean = isImageMime(input.mime);
  meta['exif_applicable'] = image;
  meta['exif_gps_detected'] = input.gpsDetected;
  if (!image) {
    meta['exif_stripped'] = false;
    meta['exif_strip_policy'] = 'not_image';
    return meta;
  }
  if (!input.stripEnabled) {
    meta['exif_stripped'] = false;
    meta['exif_strip_policy'] = 'disabled_by_user';
    return meta;
  }
  if (input.stripSucceeded) {
    meta['exif_stripped'] = true;
    meta['exif_strip_policy'] = 'reencoded_jpeg';
  } else {
    meta['exif_stripped'] = false;
    meta['exif_strip_policy'] = 'failed';
    meta['exif_strip_error'] = input.fallbackReason;
  }
  return meta;
}

// ===== 8. 离线队列文件恢复解析 =====

export interface QueueTaskLike {
  id: string;
  kind: string;
  payload: Record<string, Object>;
  createdAt: number;
  retries: number;
  nextRetryAt: number;
  status: string;
  lastError: string;
}

export interface QueueParseResult {
  ok: boolean;
  tasks: QueueTaskLike[];
  error: string;
  encrypted: boolean;
  skipped: number;
}

const QUEUE_ENC_PREFIX: string = 'enc:v1:';

function strVal(o: Record<string, Object>, key: string): string {
  const v: Object | undefined = o[key];
  if (typeof v === 'string') {
    return v as string;
  }
  if (typeof v === 'number') {
    return `${v as number}`;
  }
  return '';
}

function numVal(o: Record<string, Object>, key: string, fallback: number): number {
  const v: Object | undefined = o[key];
  if (typeof v === 'number') {
    const n: number = v as number;
    if (!isNaN(n) && isFinite(n)) {
      return n;
    }
  }
  if (typeof v === 'string') {
    const n: number = Number((v as string).trim());
    if (!isNaN(n) && isFinite(n)) {
      return n;
    }
  }
  return fallback;
}

export function normalizeQueueTaskLike(item: Object): QueueTaskLike | null {
  if (typeof item !== 'object' || item === null || Array.isArray(item)) {
    return null;
  }
  const o: Record<string, Object> = item as Record<string, Object>;
  const id: string = strVal(o, 'id');
  const kind: string = strVal(o, 'kind');
  if (id.length === 0 || kind.length === 0) {
    return null;
  }
  let payload: Record<string, Object> = {};
  const rawPayload: Object | undefined = o['payload'];
  if (typeof rawPayload === 'object' && rawPayload !== null && !Array.isArray(rawPayload)) {
    payload = rawPayload as Record<string, Object>;
  }
  let status: string = strVal(o, 'status');
  if (status.length === 0 || status === 'syncing') {
    status = 'pending';
  }
  return {
    id: id,
    kind: kind,
    payload: payload,
    createdAt: numVal(o, 'createdAt', 0),
    retries: Math.max(0, Math.floor(numVal(o, 'retries', 0))),
    nextRetryAt: numVal(o, 'nextRetryAt', 0),
    status: status,
    lastError: strVal(o, 'lastError')
  };
}

/** 解析明文字符串为任务数组；非数组/JSON 损坏返回 ok=false */
export function parseQueuePlainText(text: string): QueueParseResult {
  const t: string = text.trim();
  if (t.length === 0) {
    return { ok: true, tasks: [], error: '', encrypted: false, skipped: 0 };
  }
  let raw: Object | null = null;
  try {
    raw = JSON.parse(t) as Object;
  } catch (e) {
    return { ok: false, tasks: [], error: 'JSON 解析失败', encrypted: false, skipped: 0 };
  }
  if (!Array.isArray(raw)) {
    return { ok: false, tasks: [], error: '队列内容不是数组', encrypted: false, skipped: 0 };
  }
  const arr: Object[] = raw as Object[];
  const out: QueueTaskLike[] = [];
  let skipped: number = 0;
  for (let i: number = 0; i < arr.length; i++) {
    const t2: QueueTaskLike | null = normalizeQueueTaskLike(arr[i]);
    if (t2 === null) {
      skipped++;
    } else {
      out.push(t2);
    }
  }
  return { ok: true, tasks: out, error: '', encrypted: false, skipped: skipped };
}

/** 解析队列文件文本（支持 enc:v1: 密文；decrypt 返回 null 表示解密失败） */
export function decodeQueueText(raw: string, decrypt: (enc: string) => string | null): QueueParseResult {
  const t: string = raw.trim();
  if (t.length === 0) {
    return { ok: true, tasks: [], error: '', encrypted: false, skipped: 0 };
  }
  if (t.startsWith(QUEUE_ENC_PREFIX)) {
    let plain: string | null = null;
    try {
      plain = decrypt(t);
    } catch (e) {
      plain = null;
    }
    if (plain === null) {
      return { ok: false, tasks: [], error: '队列密文解密失败', encrypted: true, skipped: 0 };
    }
    const r: QueueParseResult = parseQueuePlainText(plain);
    r.encrypted = true;
    return r;
  }
  return parseQueuePlainText(t);
}

export interface QueueRecoveryResult {
  source: string;
  tasks: QueueTaskLike[];
  damaged_main: boolean;
  reason: string;
  recovered: boolean;
  encrypted: boolean;
  skipped: number;
}

/** 主文件损坏时备份 damaged 并从 .bak 恢复；都不可用返回空队列（不覆盖磁盘） */
export function recoverQueueFromTexts(mainRaw: string, backupRaw: string,
  decrypt: (enc: string) => string | null): QueueRecoveryResult {
  const mainTrim: string = (mainRaw ?? '').trim();
  if (mainTrim.length > 0) {
    const mainRes: QueueParseResult = decodeQueueText(mainTrim, decrypt);
    if (mainRes.ok) {
      return {
        source: 'main', tasks: mainRes.tasks, damaged_main: false, reason: '',
        recovered: false, encrypted: mainRes.encrypted, skipped: mainRes.skipped
      };
    }
    // 主文件损坏：尝试备份
    const bakTrim: string = (backupRaw ?? '').trim();
    if (bakTrim.length > 0) {
      const bakRes: QueueParseResult = decodeQueueText(bakTrim, decrypt);
      if (bakRes.ok) {
        return {
          source: 'backup', tasks: bakRes.tasks, damaged_main: true, reason: mainRes.error,
          recovered: true, encrypted: bakRes.encrypted, skipped: bakRes.skipped
        };
      }
    }
    return {
      source: 'none', tasks: [], damaged_main: true, reason: mainRes.error,
      recovered: false, encrypted: false, skipped: 0
    };
  }
  // 主文件为空/不存在：若有备份可恢复
  const bakTrim2: string = (backupRaw ?? '').trim();
  if (bakTrim2.length > 0) {
    const bakRes2: QueueParseResult = decodeQueueText(bakTrim2, decrypt);
    if (bakRes2.ok && bakRes2.tasks.length > 0) {
      return {
        source: 'backup', tasks: bakRes2.tasks, damaged_main: false, reason: '主队列文件缺失',
        recovered: true, encrypted: bakRes2.encrypted, skipped: bakRes2.skipped
      };
    }
  }
  return { source: 'empty', tasks: [], damaged_main: false, reason: '', recovered: false, encrypted: false, skipped: 0 };
}

export function damagedFileName(base: string, ts: number): string {
  return `${base}.damaged-${ts}`;
}
