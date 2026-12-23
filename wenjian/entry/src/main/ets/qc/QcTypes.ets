// 审讯/会议实时质控：类型定义与通用格式化工具。

export type QcRuleType = 'regex' | 'keywords' | 'window' | 'threshold';
export type QcRole = 'officer' | 'suspect' | 'any';
export type QcSeverity = 'info' | 'warn' | 'critical';
export type QcAlertStatus = 'active' | 'dismissed' | 'verified';
export type QcAlertSource = 'deterministic' | 'llm';

/** 单条质控规则（与 rawfile/qc_rules.json 结构一致） */
export interface QcRule {
  id: string;
  name: string;
  type: QcRuleType;
  role: QcRole;
  patterns: string[];
  windowMs?: number;
  threshold?: number;
  cooldownMs?: number;
  severity: QcSeverity;
  requiresHumanReview: boolean;
  suggestion: string;
  /**
   * 该规则生效的会议模板列表：'*' 表示全部模板；
   * 缺省时回退顶层 QcRulesConfig.enabledTemplates（默认仅审讯/询问记录类模板）。
   */
  enabledTemplates?: string[];
}

/** 规则文件顶层结构 */
export interface QcRulesConfig {
  version?: string;
  /** 视为讯问人员(officer)的 speakerIndex 列表，缺省 [0] */
  officerSpeakers?: number[];
  /** 默认启用审讯类规则（P/I/C/R）的会议模板列表；规则自身 enabledTemplates 优先 */
  enabledTemplates?: string[];
  rules: QcRule[];
}

/** 进入质控引擎的 final 段 */
export interface QcFinalUtterance {
  utteranceId: string;
  text: string;
  speakerIndex: number;
  startTimeMs: number;
}

/** 质控告警（UI / 导出 / 回传桌面共用） */
export interface InterrogationQcAlert {
  id: string;
  ruleId: string;
  ruleName: string;
  severity: QcSeverity;
  /** 相对会议开始的毫秒数 */
  timeMs: number;
  utteranceIds: string[];
  title: string;
  detail: string;
  suggestion: string;
  requiresHumanReview: boolean;
  source: QcAlertSource;
  status: QcAlertStatus;
}

export type QcAlert = InterrogationQcAlert;

/** 默认启用审讯类质控规则的模板集合（interrogation=询问记录，audition=审讯记录） */
export const DEFAULT_QC_ENABLED_TEMPLATES: string[] = [
  'interrogation', 'audition', '询问记录', '审讯记录'
];

/**
 * 模板别名归一：同一类模板的 id / 中文名视为等价。
 * 已知两类：interrogation（审讯/询问记录类，启用全部审讯质控规则）、
 * general（通用/例会/案情分析等非审讯会议，仅启用 enabledTemplates 含 '*' 的规则，即 E01）。
 * 其余返回原值（小写），由调用方按“未知模板”处理。
 */
export function qcTemplateFamily(template: string): string {
  const t: string = (template ?? '').trim().toLowerCase();
  if (t.length === 0) {
    return '';
  }
  if (t === 'interrogation' || t === 'audition' || t === '讯问' || t === '审讯' ||
    t === '审讯记录' || t === '询问记录' || t === '询问' || t === '讯问记录' ||
    t === '讯问模板') {
    return 'interrogation';
  }
  if (t === 'general' || t === '通用' || t === 'meeting' || t === '会议' ||
    t === 'police_regular' || t === '公安例会' || t === 'case_analysis' || t === '案情分析会') {
    return 'general';
  }
  return t;
}

/** 是否为已知会议模板族（interrogation / general） */
export function qcIsKnownTemplate(template: string): boolean {
  const f: string = qcTemplateFamily(template);
  return f === 'interrogation' || f === 'general';
}

export function qcTemplateEquals(a: string, b: string): boolean {
  const fa: string = qcTemplateFamily(a);
  const fb: string = qcTemplateFamily(b);
  return fa.length > 0 && fa === fb;
}

/**
 * 判断规则在给定模板下是否启用。
 * - template 为空 / '*' / 'all'：全部启用（兼容自测与无模板旧数据）
 * - template 为未知值（非 interrogation / general 已知族）：全部启用，保证旧数据完整质控
 * - template 为 general 族：仅启用 enabledTemplates 含 '*' 的规则（E01）
 * - template 为 interrogation 族：启用 enabledTemplates 命中审讯族的规则（含 '*' 的 E01）
 */
export function qcRuleEnabled(rule: QcRule, template: string,
  defaultTemplates: string[]): boolean {
  const current: string = (template ?? '').trim();
  if (current.length === 0 || current === '*' || current.toLowerCase() === 'all') {
    return true;
  }
  if (!qcIsKnownTemplate(current)) {
    return true;
  }
  const list: string[] = rule.enabledTemplates !== undefined && rule.enabledTemplates.length > 0
    ? rule.enabledTemplates : defaultTemplates;
  if (list === undefined || list.length === 0) {
    return true;
  }
  for (const item of list) {
    const t: string = (item ?? '').trim();
    if (t.length === 0) {
      continue;
    }
    if (t === '*' || t.toLowerCase() === 'all' || qcTemplateEquals(t, current)) {
      return true;
    }
  }
  return false;
}

/** 告警状态展示（UI/导出/回传共用） */
export function qcStatusText(status: QcAlertStatus): string {
  if (status === 'verified') {
    return '已核实';
  }
  if (status === 'dismissed') {
    return '已忽略';
  }
  return '待复核';
}

/** 导出标记：已核实 [已核实]、忽略 [已忽略]、待复核 [待复核] */
export function qcStatusTag(status: QcAlertStatus): string {
  return `[${qcStatusText(status)}]`;
}

/** 规则表自测样例行 */
export interface QcSelfTestCase {
  name: string;
  utterances: QcFinalUtterance[];
  expectRuleIds: string[];
  forbidRuleIds: string[];
  finalize: boolean;
  /** 可选：该用例使用的会议模板（缺省 interrogation） */
  template?: string;
}

/** 毫秒 → mm:ss */
export function qcFormatTime(ms: number): string {
  const total: number = Math.max(0, Math.floor(ms / 1000));
  const mm: number = Math.floor(total / 60);
  const ss: number = total % 60;
  const mmText: string = mm < 10 ? `0${mm}` : `${mm}`;
  const ssText: string = ss < 10 ? `0${ss}` : `${ss}`;
  return `${mmText}:${ssText}`;
}

export function qcSeverityLabel(sev: QcSeverity): string {
  if (sev === 'critical') {
    return '严重';
  }
  if (sev === 'warn') {
    return '警告';
  }
  return '提示';
}
