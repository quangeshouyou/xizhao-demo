// 辨认列队纯逻辑（无 @kit 依赖，可离线 Node 转译自测）：
// 仅规范化人像采集记录：2-8 张、编号 1..N 顺序、标签映射、SHA256、列队布局预览。
// 不做任何自动人脸识别/比对。

export const LINEUP_MIN: number = 2;
export const LINEUP_MAX: number = 8;

export interface LineupEntryInput {
  group_id?: string;
  position: number;
  label: string;
  file_name: string;
  sha256: string;
  marked_target?: boolean;
  quality_ok?: boolean;
  quality_warnings?: string[];
}

export interface LineupValidation {
  ok: boolean;
  errors: string[];
  warnings: string[];
}

export interface LineupMeta {
  group_id: string;
  position: number;
  label: string;
  total: number;
  purpose: string;
  file_name: string;
  sha256: string;
  marked_target: boolean;
  group_created_at: number;
}

export interface LineupCell {
  position: number;
  x: number;
  y: number;
  w: number;
  h: number;
}

export function newLineupGroupId(now: number, rand: number): string {
  return `lu_${now}_${Math.abs(Math.floor(rand)) % 1000000}`;
}

export function normalizeLineupLabel(raw: string, position: number): string {
  const t: string = (raw ?? '').trim();
  if (t.length === 0) {
    return `${position}号`;
  }
  return t.substring(0, 40);
}

export function isHexSha256(s: string): boolean {
  if (s === undefined || s === null || s.length !== 64) {
    return false;
  }
  const lower: string = s.toLowerCase();
  for (let i: number = 0; i < lower.length; i++) {
    const c: number = lower.charCodeAt(i);
    const digit: boolean = c >= 48 && c <= 57;
    const hex: boolean = c >= 97 && c <= 102;
    if (!digit && !hex) {
      return false;
    }
  }
  return true;
}

/**
 * 校验辨认列队记录：
 * - 张数 2..8；
 * - 顺序必须严格为 1..N（数组顺序即列队顺序，position 与下标 +1 一致，不重复不跳号）；
 * - 每张需有标签、文件名与 64 位十六进制 SHA256；
 * - 同一 group_id（若提供）必须一致；
 * - 质量告警作为 warnings 返回但不阻断（统一背景/光照提示）。
 */
export function validateLineupEntries(entries: LineupEntryInput[], groupId?: string): LineupValidation {
  const errors: string[] = [];
  const warnings: string[] = [];
  const list: LineupEntryInput[] = entries !== undefined && entries !== null ? entries : [];
  if (list.length < LINEUP_MIN) {
    errors.push(`人数不足：至少 ${LINEUP_MIN} 张，当前 ${list.length} 张`);
  }
  if (list.length > LINEUP_MAX) {
    errors.push(`人数过多：最多 ${LINEUP_MAX} 张，当前 ${list.length} 张`);
  }
  const seenPos: number[] = [];
  const groupId0: string = groupId !== undefined && groupId !== null ? groupId.trim()
    : (list.length > 0 && list[0].group_id !== undefined ? list[0].group_id : '');
  if (list.length > 0 && groupId0.length === 0) {
    errors.push('缺少列队 group_id');
  }
  for (let i: number = 0; i < list.length; i++) {
    const e: LineupEntryInput = list[i];
    const expectPos: number = i + 1;
    if (e.position !== expectPos) {
      errors.push(`第 ${expectPos} 张顺序错误：position=${e.position}`);
    }
    if (seenPos.indexOf(e.position) >= 0) {
      errors.push(`编号重复：position=${e.position}`);
    } else {
      seenPos.push(e.position);
    }
    if (e.label === undefined || e.label.trim().length === 0) {
      errors.push(`${expectPos}号缺少身份标签`);
    }
    if (e.file_name === undefined || e.file_name.length === 0) {
      errors.push(`${expectPos}号缺少文件名`);
    }
    if (!isHexSha256(e.sha256)) {
      errors.push(`${expectPos}号 SHA256 非法`);
    }
    if (e.group_id !== undefined && e.group_id !== groupId0) {
      errors.push(`${expectPos}号 group_id 不一致`);
    }
    if (e.quality_ok === false) {
      const w: string = e.quality_warnings !== undefined && e.quality_warnings.length > 0
        ? e.quality_warnings.join('；') : '质量分析提示异常';
      warnings.push(`${expectPos}号：${w}`);
    }
  }
  return { ok: errors.length === 0, errors: errors, warnings: warnings };
}

export function buildLineupMeta(groupId: string, position: number, label: string, total: number,
  purpose: string, fileName: string, sha256: string, markedTarget: boolean, groupCreatedAt: number): LineupMeta {
  return {
    group_id: groupId,
    position: position,
    label: label,
    total: total,
    purpose: (purpose ?? '').trim(),
    file_name: fileName,
    sha256: sha256,
    marked_target: markedTarget === true,
    group_created_at: groupCreatedAt
  };
}

export function lineupMetaToRecord(m: LineupMeta): Record<string, Object> {
  const out: Record<string, Object> = {
    'group_id': m.group_id,
    'position': m.position,
    'label': m.label,
    'total': m.total,
    'purpose': m.purpose,
    'file_name': m.file_name,
    'sha256': m.sha256,
    'marked_target': m.marked_target,
    'group_created_at': m.group_created_at
  };
  return out;
}

export function lineupSummary(labels: string[]): string {
  if (labels.length === 0) {
    return '尚未添加人像';
  }
  const shown: string[] = [];
  for (let i: number = 0; i < labels.length && i < LINEUP_MAX; i++) {
    shown.push(`${i + 1}号 ${labels[i]}`);
  }
  return `列队 ${labels.length} 人：${shown.join('、')}`;
}

/**
 * 列队预览布局（纯函数）：grid=网格（列数 ceil(sqrt(n))），row=横排单行。
 * 返回每张照片在给定画布内的矩形区域（留给 Canvas 预览绘制）。
 */
export function lineupLayout(count: number, width: number, height: number, mode: string): LineupCell[] {
  const out: LineupCell[] = [];
  if (count <= 0 || width <= 0 || height <= 0) {
    return out;
  }
  const n: number = Math.min(count, LINEUP_MAX);
  const gap: number = 6;
  let cols: number;
  let rows: number;
  if (mode === 'row') {
    cols = n;
    rows = 1;
  } else {
    cols = Math.ceil(Math.sqrt(n));
    rows = Math.ceil(n / cols);
  }
  const cw: number = Math.max(1, (width - gap * (cols + 1)) / cols);
  const ch: number = Math.max(1, (height - gap * (rows + 1)) / rows);
  for (let i: number = 0; i < n; i++) {
    const r: number = Math.floor(i / cols);
    const c: number = i % cols;
    const inRow: number = Math.min(cols, n - r * cols);
    // 行内居中（横排/不满行时更整齐）
    const rowOffset: number = (width - (inRow * cw + (inRow + 1) * gap)) / 2;
    out.push({
      position: i + 1,
      x: Math.round(rowOffset + gap + c * (cw + gap)),
      y: Math.round(gap + r * (ch + gap)),
      w: Math.round(cw),
      h: Math.round(ch)
    });
  }
  return out;
}
