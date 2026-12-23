// 审讯/会议实时质控引擎（确定性规则：纯字符串/正则，单段同步判定 < 10ms）。
// 规则来自 resources/rawfile/qc_rules.json；读取失败回退 QcRules.ets 内置常量（两处一致）。
// 订阅点：init() 中订阅 eventBus Topics.ASR_FINAL（全应用唯一质控入口，避免重复调用）。
import { common } from '@kit.AbilityKit';
import { util } from '@kit.ArkTS';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { eventBus, Topics } from '../common/EventBus';
import { meetingContext } from '../agents/MeetingContext';
import {
  QcRule, QcRulesConfig, QcRole, QcAlert, QcFinalUtterance, qcFormatTime,
  qcRuleEnabled, qcStatusTag, DEFAULT_QC_ENABLED_TEMPLATES
} from './QcTypes';
import { DEFAULT_QC_RULES_CONFIG } from './QcRules';

const TAG: string = 'XZQC';
const LOG_DOMAIN: number = 0xD000;

interface BufferedUtterance {
  utteranceId: string;
  text: string;
  speakerIndex: number;
  isOfficer: boolean;
  timeMs: number;
}

interface WindowHit {
  timeMs: number;
  utteranceId: string;
}

interface NumericFact {
  category: string;
  categoryLabel: string;
  baseValue: number;
  raw: string;
  utteranceId: string;
}

interface UnitInfo {
  category: string;
  label: string;
  factor: number;
}

export interface SevenHowCat {
  label: string;
  words: string[];
}

export const OPEN_WORDS: string[] = ['怎么', '为什么', '什么', '如何'];

/**
 * 旧版 E01 宽同义词分类表（已停用，仅保留导出以兼容历史调试/对照数据）。
 * E01 现已与桌面端统一：按规则 patterns 字面关键词 + threshold 判定，
 * 见 E01_DEFAULT_PATTERNS 与 evaluateE01Coverage()。
 */
export const SEVEN_HOW_CATS: SevenHowCat[] = [
  { label: '何时', words: ['何时', '什么时间', '几点', '时间', '日期', '年', '月', '日', '号', '上午', '下午', '晚上', '凌晨', '早上', '昨天', '今天', '那天'] },
  { label: '何地', words: ['何地', '哪里', '哪儿', '地点', '现场', '地址', '住址', '地方', '公司', '家'] },
  { label: '何人', words: ['何人', '谁', '姓名', '名字', '身份', '人'] },
  { label: '何事', words: ['何事', '发生', '经过', '干了', '做了', '事情', '拿', '偷', '抢', '打'] },
  { label: '如何', words: ['如何', '怎么', '怎样', '方式', '手段'] },
  { label: '为何', words: ['为何', '为什么', '原因', '动机', '因为'] },
  { label: '何物', words: ['何物', '什么', '东西', '物', '钱', '款', '手机', '车'] }
];

/** E01 双端统一口径：七个字面关键词（与 c_app/qc_rules.c DEF_E01 / qc_rules.json 一致） */
export const E01_DEFAULT_PATTERNS: string[] = ['何时', '何地', '何人', '何事', '如何', '为何', '何物'];
export const E01_DEFAULT_THRESHOLD: number = 7;

export interface E01EvalResult {
  hit: number;
  total: number;
  missing: string[];
  threshold: number;
}

/**
 * E01 七何要素覆盖评估（纯函数，双端同一语义）：
 * 逐一检查规则 patterns 中每个字面关键词是否出现在全部转写文本中；
 * 命中数 < threshold（默认取 patterns 数量/7）即判定缺失，missing 为未命中的模式词。
 */
export function evaluateE01Coverage(patterns: string[], threshold: number, fullText: string): E01EvalResult {
  const pats: string[] = [];
  const src: string[] = patterns !== undefined && patterns !== null ? patterns : [];
  for (const p of src) {
    if (p !== undefined && p !== null && p.length > 0) {
      pats.push(p);
    }
  }
  if (pats.length === 0) {
    for (const p of E01_DEFAULT_PATTERNS) {
      pats.push(p);
    }
  }
  let th: number = threshold !== undefined && threshold > 0 ? Math.floor(threshold) : pats.length;
  if (th > pats.length) {
    th = pats.length;
  }
  const text: string = fullText !== undefined && fullText !== null ? fullText : '';
  let hit: number = 0;
  const missing: string[] = [];
  for (const p of pats) {
    if (text.indexOf(p) >= 0) {
      hit++;
    } else {
      missing.push(p);
    }
  }
  return { hit: hit, total: pats.length, missing: missing, threshold: th };
}

export class QcEngine {
  private static instance: QcEngine = new QcEngine(true);

  static getInstance(): QcEngine {
    return QcEngine.instance;
  }

  private rules: QcRule[] = DEFAULT_QC_RULES_CONFIG.rules;
  private defaultEnabledTemplates: string[] = DEFAULT_QC_ENABLED_TEMPLATES.slice();
  /** 当前会议模板（general/interrogation/audition 等）；为空表示不按模板过滤（自测/兼容） */
  private currentTemplate: string = '';
  private officerSpeakers: number[] = [0];
  private compiled: Map<string, RegExp[]> = new Map();
  private emitEvents: boolean = false;
  private subscribed: boolean = false;
  private listeners: Array<(a: QcAlert) => void> = [];

  private alertsList: QcAlert[] = [];
  private buffer: BufferedUtterance[] = [];
  private utteranceCount: number = 0;
  private seenIds: Set<string> = new Set();
  private startRefMs: number = Date.now();
  private lastElapsed: number = 0;
  private finalized: boolean = false;
  private alertSeq: number = 0;

  private cooldownUntil: Map<string, number> = new Map();
  private windowHits: Map<string, WindowHit[]> = new Map();
  private streakCount: Map<string, number> = new Map();
  private streakIds: Map<string, string[]> = new Map();
  private presenceFound: Map<string, boolean> = new Map();
  private firedOnce: Map<string, boolean> = new Map();
  private finalizeFired: Set<string> = new Set();
  private numericFacts: Map<string, NumericFact[]> = new Map();
  private conflictSeen: Set<string> = new Set();

  private static readonly BUFFER_CAP: number = 500;

  constructor(emitEvents: boolean = false) {
    this.emitEvents = emitEvents;
    this.compileRules();
  }

  /** 加载 rawfile 规则并预编译；失败用内置常量兜底。重复调用幂等。 */
  init(ctx: common.UIAbilityContext): void {
    let loaded: boolean = false;
    try {
      const bytes: Uint8Array = ctx.resourceManager.getRawFileContentSync('qc_rules.json');
      const text: string = util.TextDecoder.create('utf-8').decodeToString(bytes);
      const cfg: QcRulesConfig = JSON.parse(text) as QcRulesConfig;
      if (cfg !== null && cfg !== undefined && cfg.rules !== undefined && cfg.rules.length > 0) {
        this.applyConfig(cfg);
        loaded = true;
      }
    } catch (e) {
      console.error(`[QC] rawfile load failed, fallback builtin: ${JSON.stringify(e)}`);
    }
    if (!loaded) {
      this.applyConfig(DEFAULT_QC_RULES_CONFIG);
    }
    hilog.info(LOG_DOMAIN, TAG, 'rules source=%{public}s count=%{public}d',
      loaded ? 'rawfile' : 'builtin', this.rules.length);
    if (this.emitEvents && !this.subscribed) {
      this.subscribed = true;
      eventBus.on(Topics.ASR_FINAL, this.asrFinalHandler);
    }
  }

  /** eventBus ASR_FINAL 唯一订阅回调 */
  private asrFinalHandler: (p: Record<string, Object>) => void = (p): void => {
    const text: string = (p['text'] as string) ?? '';
    if (text.length === 0) {
      return;
    }
    const uid: string = (p['utteranceId'] as string) ?? '';
    const cid: string = (p['chunkId'] as string) ?? '';
    const spk: number = (p['speakerIndex'] as number) ?? 0;
    const start: number = (p['startTimeMs'] as number) ?? Date.now();
    this.onFinal({
      utteranceId: uid.length > 0 ? uid : cid,
      text: text,
      speakerIndex: spk,
      startTimeMs: start
    });
  };

  private applyConfig(cfg: QcRulesConfig): void {
    this.rules = cfg.rules.slice();
    const sp: number[] | undefined = cfg.officerSpeakers;
    this.officerSpeakers = (sp !== undefined && sp.length > 0) ? sp.slice() : [0];
    const et: string[] | undefined = cfg.enabledTemplates;
    this.defaultEnabledTemplates = (et !== undefined && et.length > 0)
      ? et.slice() : DEFAULT_QC_ENABLED_TEMPLATES.slice();
    this.compileRules();
    this.reset();
  }

  /**
   * 设置当前会议模板：按规则 enabledTemplates 过滤启用规则。
   * 空串 / 未知模板 = 全部规则启用（兼容旧数据）；general 族仅 E01；interrogation 族启用全部审讯规则。
   */
  setTemplate(template: string): void {
    this.currentTemplate = (template ?? '').trim();
  }

  getTemplate(): string {
    return this.currentTemplate;
  }

  private isRuleEnabled(rule: QcRule): boolean {
    return qcRuleEnabled(rule, this.currentTemplate, this.defaultEnabledTemplates);
  }

  private activeRules(): QcRule[] {
    const out: QcRule[] = [];
    for (const r of this.rules) {
      if (this.isRuleEnabled(r)) {
        out.push(r);
      }
    }
    return out;
  }

  /** 当前模板下启用的规则 ID 列表（供调试/自测） */
  activeRuleIds(): string[] {
    const ids: string[] = [];
    for (const r of this.activeRules()) {
      ids.push(r.id);
    }
    return ids;
  }

  private compileRules(): void {
    this.compiled.clear();
    for (const r of this.rules) {
      const list: RegExp[] = [];
      const pats: string[] = r.patterns !== undefined ? r.patterns : [];
      for (const pat of pats) {
        if (pat.length === 0) {
          continue;
        }
        try {
          list.push(new RegExp(pat));
        } catch (e) {
          console.error(`[QC] bad regex ${r.id}: ${pat}`);
        }
      }
      this.compiled.set(r.id, list);
    }
  }

  getRules(): QcRule[] {
    return this.rules.slice();
  }

  getOfficerSpeakers(): number[] {
    return this.officerSpeakers.slice();
  }

  /** 自测用独立实例：共享当前已加载规则，不向 eventBus 发事件 */
  createDetached(): QcEngine {
    const e: QcEngine = new QcEngine(false);
    e.rules = this.rules.slice();
    e.officerSpeakers = this.officerSpeakers.slice();
    e.defaultEnabledTemplates = this.defaultEnabledTemplates.slice();
    e.currentTemplate = this.currentTemplate;
    e.compileRules();
    e.reset();
    return e;
  }

  /** 每场会议重置全部状态 */
  reset(): void {
    this.alertsList = [];
    this.buffer = [];
    this.utteranceCount = 0;
    this.seenIds.clear();
    this.startRefMs = Date.now();
    const m = meetingContext.meeting;
    if (m !== null && m.createdAt > 0) {
      this.startRefMs = m.createdAt;
    }
    this.lastElapsed = 0;
    this.finalized = false;
    this.alertSeq = 0;
    this.cooldownUntil.clear();
    this.windowHits.clear();
    this.streakCount.clear();
    this.streakIds.clear();
    this.presenceFound.clear();
    this.firedOnce.clear();
    this.finalizeFired.clear();
    this.numericFacts.clear();
    this.conflictSeen.clear();
    this.syncAlertsToContext();
    if (this.emitEvents) {
      eventBus.emit(Topics.QC_ALERT, { agentId: 'qc', reset: true });
    }
  }

  /** 把当前告警列表写入黑板快照（仅正式引擎） */
  private syncAlertsToContext(): void {
    if (!this.emitEvents) {
      return;
    }
    const copy: QcAlert[] = [];
    for (const a of this.alertsList) {
      copy.push({
        id: a.id, ruleId: a.ruleId, ruleName: a.ruleName, severity: a.severity,
        timeMs: a.timeMs, utteranceIds: a.utteranceIds.slice(), title: a.title,
        detail: a.detail, suggestion: a.suggestion,
        requiresHumanReview: a.requiresHumanReview, source: a.source, status: a.status
      });
    }
    meetingContext.qcAlerts = copy;
  }

  /** 历史会议回看：从黑板快照恢复告警到引擎并通知 UI 刷新 */
  restoreFromContext(): void {
    const src: QcAlert[] = meetingContext.qcAlerts ?? [];
    const copy: QcAlert[] = [];
    for (const a of src) {
      copy.push({
        id: a.id, ruleId: a.ruleId, ruleName: a.ruleName, severity: a.severity,
        timeMs: a.timeMs, utteranceIds: (a.utteranceIds ?? []).slice(), title: a.title,
        detail: a.detail, suggestion: a.suggestion,
        requiresHumanReview: a.requiresHumanReview, source: a.source,
        status: a.status ?? 'active'
      });
    }
    this.alertsList = copy;
    this.alertSeq = copy.length;
    this.finalized = true;
    if (this.emitEvents) {
      eventBus.emit(Topics.QC_ALERT, { agentId: 'qc', reset: true, restored: true });
    }
  }

  addListener(fn: (a: QcAlert) => void): void {
    this.listeners.push(fn);
  }

  removeListener(fn: (a: QcAlert) => void): void {
    const kept: Array<(a: QcAlert) => void> = [];
    for (const l of this.listeners) {
      if (l !== fn) {
        kept.push(l);
      }
    }
    this.listeners = kept;
  }

  /** 全量告警（含 dismissed，导出/回传用）；UI 过滤 status==='active' */
  alerts(): QcAlert[] {
    return this.alertsList.slice();
  }

  activeCount(): number {
    let n: number = 0;
    for (const a of this.alertsList) {
      if (a.status === 'active') {
        n++;
      }
    }
    return n;
  }

  /** UI 将告警置为 dismissed（忽略；仅会话状态，不改原始告警记录） */
  dismiss(alertId: string): void {
    let changed: boolean = false;
    for (const a of this.alertsList) {
      if (a.id === alertId && a.status !== 'dismissed') {
        a.status = 'dismissed';
        changed = true;
      }
    }
    if (changed) {
      this.syncAlertsToContext();
      if (this.emitEvents) {
        eventBus.emit(Topics.QC_ALERT, { agentId: 'qc', dismissed: alertId, status: 'dismissed' });
      }
    }
  }

  /** 忽略全部 active 告警（仅会话状态）；返回本次忽略条数 */
  dismissAllActive(): number {
    let n: number = 0;
    for (const a of this.alertsList) {
      if (a.status === 'active') {
        a.status = 'dismissed';
        n++;
      }
    }
    if (n > 0) {
      this.syncAlertsToContext();
      if (this.emitEvents) {
        eventBus.emit(Topics.QC_ALERT, { agentId: 'qc', dismissed: 'all', status: 'dismissed', count: n });
      }
    }
    return n;
  }

  /** UI 将告警置为 verified（已核实） */
  verify(alertId: string): void {
    let changed: boolean = false;
    for (const a of this.alertsList) {
      if (a.id === alertId && a.status !== 'verified') {
        a.status = 'verified';
        changed = true;
      }
    }
    if (changed) {
      this.syncAlertsToContext();
      if (this.emitEvents) {
        eventBus.emit(Topics.QC_ALERT, { agentId: 'qc', verified: alertId, status: 'verified' });
      }
    }
  }

  // ===== 实时判定 =====

  onFinal(utt: QcFinalUtterance): QcAlert[] {
    const out: QcAlert[] = [];
    const text: string = this.normalizeText(utt.text ?? '');
    if (text.length === 0) {
      return out;
    }
    let uid: string = utt.utteranceId ?? '';
    if (uid.length === 0) {
      uid = `qc_utt_${this.utteranceCount + 1}`;
    }
    if (this.seenIds.has(uid)) {
      return out;
    }
    this.seenIds.add(uid);
    const speakerIndex: number = utt.speakerIndex ?? 0;
    const isOfficer: boolean = this.officerSpeakers.indexOf(speakerIndex) >= 0;
    const role: QcRole = isOfficer ? 'officer' : 'suspect';

    let elapsed: number = this.lastElapsed;
    const raw: number = utt.startTimeMs ?? 0;
    if (raw >= 1000000000000) {
      elapsed = Math.max(0, raw - this.startRefMs);
    } else if (raw > 0) {
      elapsed = raw;
    }
    if (elapsed < this.lastElapsed) {
      elapsed = this.lastElapsed;
    }
    this.lastElapsed = elapsed;
    this.utteranceCount++;

    const item: BufferedUtterance = {
      utteranceId: uid, text: text, speakerIndex: speakerIndex,
      isOfficer: isOfficer, timeMs: elapsed
    };
    this.buffer.push(item);
    if (this.buffer.length > QcEngine.BUFFER_CAP) {
      this.buffer.shift();
    }

    // 首段窗口类规则（前 N 段/时间窗内是否出现法定告知）
    for (const r of this.rules) {
      if (!this.isRuleEnabled(r)) {
        continue;
      }
      if (r.id === 'P01' || r.id === 'P03' || r.id === 'E02') {
        this.updatePresence(r, item, out);
      }
    }

    for (const r of this.rules) {
      if (!this.isRuleEnabled(r)) {
        continue;
      }
      if (r.id === 'P01' || r.id === 'P03' || r.id === 'E02' || r.id === 'E03' || r.id === 'E01') {
        continue;
      }
      if (r.id === 'C01') {
        this.evalNumeric(r, item, out);
        continue;
      }
      if (r.role !== 'any' && r.role !== role) {
        continue;
      }
      if (r.type === 'regex') {
        this.evalRegex(r, item, out);
      } else if (r.type === 'keywords') {
        this.evalKeywords(r, item, out);
      } else if (r.type === 'window') {
        this.evalWindow(r, item, out);
      } else if (r.type === 'threshold') {
        this.evalStreak(r, item, out);
      }
    }
    return out;
  }

  private normalizeText(input: string): string {
    let s: string = input.trim();
    for (let i: number = 0; i < 3; i++) {
      const next: string = s.replace(/([一-龥])\s+([一-龥])/g, '$1$2');
      if (next === s) {
        break;
      }
      s = next;
    }
    return s;
  }

  private snippet(text: string): string {
    if (text.length <= 48) {
      return text;
    }
    return `${text.substring(0, 48)}…`;
  }

  private canFire(ruleId: string, timeMs: number, cooldownMs: number): boolean {
    if (cooldownMs <= 0) {
      return true;
    }
    const until: number | undefined = this.cooldownUntil.get(ruleId);
    return until === undefined || timeMs >= until;
  }

  private fireAlert(rule: QcRule, timeMs: number, utteranceIds: string[],
    detail: string, out: QcAlert[]): QcAlert {
    this.alertSeq++;
    const id: string = `qc_${rule.id}_${this.alertSeq}_${Date.now().toString(36)}`;
    const uniqIds: string[] = [];
    for (const x of utteranceIds) {
      if (x.length > 0 && uniqIds.indexOf(x) < 0) {
        uniqIds.push(x);
      }
    }
    const alert: QcAlert = {
      id: id,
      ruleId: rule.id,
      ruleName: rule.name,
      severity: rule.severity,
      timeMs: timeMs,
      utteranceIds: uniqIds,
      title: rule.name,
      detail: detail,
      suggestion: rule.suggestion,
      requiresHumanReview: rule.requiresHumanReview,
      source: 'deterministic',
      status: 'active'
    };
    this.alertsList.push(alert);
    out.push(alert);
    this.syncAlertsToContext();
    const cd: number = rule.cooldownMs !== undefined ? rule.cooldownMs : 0;
    if (cd > 0) {
      this.cooldownUntil.set(rule.id, timeMs + cd);
    }
    this.emitAlert(alert);
    return alert;
  }

  private emitAlert(alert: QcAlert): void {
    for (const l of this.listeners.slice()) {
      try {
        l(alert);
      } catch (e) {
        console.error(`[QC] listener error: ${JSON.stringify(e)}`);
      }
    }
    if (this.emitEvents) {
      eventBus.emit(Topics.QC_ALERT, {
        agentId: 'qc',
        ruleId: alert.ruleId,
        ruleName: alert.ruleName,
        severity: alert.severity,
        title: alert.title,
        detail: alert.detail,
        suggestion: alert.suggestion,
        requiresHumanReview: alert.requiresHumanReview,
        timeMs: alert.timeMs,
        utteranceIds: alert.utteranceIds as Object,
        alertId: alert.id,
        source: alert.source,
        status: alert.status
      });
    }
  }

  private matchLiteral(rule: QcRule, text: string): boolean {
    const pats: string[] = rule.patterns !== undefined ? rule.patterns : [];
    for (const p of pats) {
      if (p.length > 0 && text.indexOf(p) >= 0) {
        return true;
      }
    }
    return false;
  }

  private matchRegexAny(rule: QcRule, text: string): boolean {
    const regs: RegExp[] = this.compiled.get(rule.id) ?? [];
    for (const re of regs) {
      re.lastIndex = 0;
      if (re.test(text)) {
        return true;
      }
    }
    return false;
  }

  private evalRegex(rule: QcRule, item: BufferedUtterance, out: QcAlert[]): void {
    const regs: RegExp[] = this.compiled.get(rule.id) ?? [];
    const hits: string[] = [];
    for (const re of regs) {
      re.lastIndex = 0;
      let m: RegExpExecArray | null = re.exec(item.text);
      let guard: number = 0;
      while (m !== null && guard < 5) {
        const s: string = m[0];
        if (s.length > 0 && hits.indexOf(s) < 0) {
          hits.push(s);
        }
        if (m.index === re.lastIndex) {
          re.lastIndex++;
        }
        m = re.exec(item.text);
        guard++;
      }
    }
    if (hits.length === 0) {
      return;
    }
    const cd: number = rule.cooldownMs !== undefined ? rule.cooldownMs : 0;
    if (!this.canFire(rule.id, item.timeMs, cd)) {
      return;
    }
    const detail: string = `命中「${hits.join('、')}」：${this.snippet(item.text)}`;
    this.fireAlert(rule, item.timeMs, [item.utteranceId], detail, out);
  }

  private evalKeywords(rule: QcRule, item: BufferedUtterance, out: QcAlert[]): void {
    const pats: string[] = rule.patterns !== undefined ? rule.patterns : [];
    const hits: string[] = [];
    for (const p of pats) {
      if (p.length > 0 && item.text.indexOf(p) >= 0 && hits.indexOf(p) < 0) {
        hits.push(p);
      }
    }
    if (hits.length === 0) {
      return;
    }
    const cd: number = rule.cooldownMs !== undefined ? rule.cooldownMs : 0;
    if (!this.canFire(rule.id, item.timeMs, cd)) {
      return;
    }
    const detail: string = `命中关键词「${hits.join('、')}」：${this.snippet(item.text)}`;
    this.fireAlert(rule, item.timeMs, [item.utteranceId], detail, out);
  }

  private evalWindow(rule: QcRule, item: BufferedUtterance, out: QcAlert[]): void {
    let hits: WindowHit[] | undefined = this.windowHits.get(rule.id);
    if (hits === undefined) {
      hits = [];
      this.windowHits.set(rule.id, hits);
    }
    const matched: boolean = this.matchRegexAny(rule, item.text);
    if (matched) {
      hits.push({ timeMs: item.timeMs, utteranceId: item.utteranceId });
    }
    const windowMs: number = rule.windowMs !== undefined ? rule.windowMs : 20000;
    const kept: WindowHit[] = [];
    for (const h of hits) {
      if (item.timeMs - h.timeMs <= windowMs) {
        kept.push(h);
      }
    }
    this.windowHits.set(rule.id, kept);
    const threshold: number = rule.threshold !== undefined ? rule.threshold : 3;
    if (kept.length < threshold) {
      return;
    }
    const cd: number = rule.cooldownMs !== undefined ? rule.cooldownMs : 0;
    if (!this.canFire(rule.id, item.timeMs, cd)) {
      return;
    }
    const ids: string[] = [];
    for (const h of kept) {
      ids.push(h.utteranceId);
    }
    const spanSec: number = Math.max(1, Math.round((item.timeMs - kept[0].timeMs) / 1000));
    const detail: string = `${Math.round(windowMs / 1000)}秒内连续发问 ${kept.length} 次（约 ${spanSec} 秒）`;
    this.windowHits.set(rule.id, []);
    this.fireAlert(rule, item.timeMs, ids, detail, out);
  }

  private evalStreak(rule: QcRule, item: BufferedUtterance, out: QcAlert[]): void {
    let matched: boolean = false;
    if (rule.id === 'R01') {
      matched = this.matchLiteral(rule, item.text);
    } else {
      matched = this.matchRegexAny(rule, item.text);
      if (matched && rule.id === 'I06') {
        for (const w of OPEN_WORDS) {
          if (item.text.indexOf(w) >= 0) {
            matched = false;
            break;
          }
        }
      }
    }
    if (!matched) {
      this.streakCount.set(rule.id, 0);
      this.streakIds.set(rule.id, []);
      return;
    }
    let count: number = this.streakCount.get(rule.id) ?? 0;
    let ids: string[] = this.streakIds.get(rule.id) ?? [];
    count++;
    if (ids.indexOf(item.utteranceId) < 0) {
      ids.push(item.utteranceId);
    }
    const threshold: number = rule.threshold !== undefined ? rule.threshold : 3;
    const cd: number = rule.cooldownMs !== undefined ? rule.cooldownMs : 0;
    if (count < threshold || !this.canFire(rule.id, item.timeMs, cd)) {
      this.streakCount.set(rule.id, count);
      this.streakIds.set(rule.id, ids);
      return;
    }
    const detail: string = rule.id === 'R01'
      ? `陈述人连续 ${count} 段表示拒答/沉默`
      : `连续 ${count} 句封闭式提问（以吗/吧/对吗结尾且无开放式疑问词）`;
    this.streakCount.set(rule.id, 0);
    this.streakIds.set(rule.id, []);
    this.fireAlert(rule, item.timeMs, ids, detail, out);
  }

  private updatePresence(rule: QcRule, item: BufferedUtterance, out: QcAlert[]): void {
    const threshold: number = rule.threshold !== undefined ? rule.threshold : 10;
    const windowMs: number = rule.windowMs !== undefined ? rule.windowMs : 120000;
    const inWindow: boolean = this.utteranceCount <= threshold || item.timeMs <= windowMs;
    if (inWindow && this.matchLiteral(rule, item.text)) {
      this.presenceFound.set(rule.id, true);
    }
    if (this.presenceFound.get(rule.id) === true) {
      return;
    }
    if (this.firedOnce.get(rule.id) === true) {
      return;
    }
    if (this.utteranceCount >= threshold || item.timeMs >= windowMs) {
      this.firedOnce.set(rule.id, true);
      let detail: string = '';
      if (rule.id === 'P01') {
        detail = `前 ${threshold} 段/120 秒内未发现权利义务告知`;
      } else if (rule.id === 'P03') {
        detail = `前 ${threshold} 段/180 秒内未发现同步录音录像告知`;
      } else {
        detail = `前 ${threshold} 段/120 秒内未发现身份核验信息`;
      }
      this.fireAlert(rule, item.timeMs, [item.utteranceId], detail, out);
    }
  }

  // ===== C01 数值抽取与矛盾检测 =====

  private evalNumeric(rule: QcRule, item: BufferedUtterance, out: QcAlert[]): void {
    const regs: RegExp[] = this.compiled.get(rule.id) ?? [];
    if (regs.length === 0) {
      return;
    }
    const re: RegExp = regs[0];
    re.lastIndex = 0;
    let m: RegExpExecArray | null = re.exec(item.text);
    let guard: number = 0;
    while (m !== null && guard < 20) {
      const rawFull: string = m[0];
      const numToken: string = m[1] !== undefined ? m[1] : '';
      const unit: string = m[2] !== undefined ? m[2] : '';
      const num: number = this.parseNumberToken(numToken);
      const info: UnitInfo | null = this.unitInfo(unit);
      if (!isNaN(num) && num > 0 && info !== null) {
        const baseValue: number = num * info.factor;
        const rounded: number = this.roundValue(baseValue);
        const key: string = `${item.speakerIndex}|${info.category}`;
        let list: NumericFact[] | undefined = this.numericFacts.get(key);
        if (list === undefined) {
          list = [];
          this.numericFacts.set(key, list);
        }
        let conflictWith: NumericFact | null = null;
        for (const fact of list) {
          if (this.roundValue(fact.baseValue) !== rounded) {
            conflictWith = fact;
            break;
          }
        }
        if (conflictWith !== null) {
          const lo: number = Math.min(this.roundValue(conflictWith.baseValue), rounded);
          const hi: number = Math.max(this.roundValue(conflictWith.baseValue), rounded);
          const ckey: string = `${key}|${lo}|${hi}`;
          if (!this.conflictSeen.has(ckey)) {
            this.conflictSeen.add(ckey);
            const detail: string = `同一陈述人对「${info.label}」的陈述不一致：先说「${conflictWith.raw}」，后说「${rawFull}」`;
            this.fireAlert(rule, item.timeMs, [conflictWith.utteranceId, item.utteranceId], detail, out);
          }
        }
        let exists: boolean = false;
        for (const fact of list) {
          if (this.roundValue(fact.baseValue) === rounded) {
            exists = true;
            break;
          }
        }
        if (!exists) {
          list.push({
            category: info.category, categoryLabel: info.label,
            baseValue: baseValue, raw: rawFull, utteranceId: item.utteranceId
          });
        }
      }
      if (m.index === re.lastIndex) {
        re.lastIndex++;
      }
      m = re.exec(item.text);
      guard++;
    }
  }

  private roundValue(v: number): number {
    return Math.round(v * 1000) / 1000;
  }

  private parseNumberToken(token: string): number {
    if (token.length === 0) {
      return NaN;
    }
    const c: string = token.charAt(0);
    if (c >= '0' && c <= '9') {
      return parseFloat(token);
    }
    return this.chineseToNumber(token);
  }

  private chineseToNumber(s: string): number {
    const digits: Map<string, number> = new Map<string, number>();
    digits.set('零', 0);
    digits.set('一', 1);
    digits.set('二', 2);
    digits.set('两', 2);
    digits.set('三', 3);
    digits.set('四', 4);
    digits.set('五', 5);
    digits.set('六', 6);
    digits.set('七', 7);
    digits.set('八', 8);
    digits.set('九', 9);
    let total: number = 0;
    let section: number = 0;
    let number: number = 0;
    let sawAny: boolean = false;
    for (let i: number = 0; i < s.length; i++) {
      const ch: string = s.charAt(i);
      const d: number | undefined = digits.get(ch);
      if (d !== undefined) {
        number = d;
        sawAny = true;
      } else if (ch === '十') {
        if (number === 0) {
          number = 1;
        }
        section += number * 10;
        number = 0;
        sawAny = true;
      } else if (ch === '百') {
        if (number === 0) {
          number = 1;
        }
        section += number * 100;
        number = 0;
        sawAny = true;
      } else if (ch === '千') {
        if (number === 0) {
          number = 1;
        }
        section += number * 1000;
        number = 0;
        sawAny = true;
      } else if (ch === '万') {
        section += number;
        if (section === 0) {
          section = 1;
        }
        total += section * 10000;
        section = 0;
        number = 0;
        sawAny = true;
      } else if (ch === '亿') {
        section += number;
        if (section === 0) {
          section = 1;
        }
        total += section * 100000000;
        section = 0;
        number = 0;
        sawAny = true;
      }
    }
    if (!sawAny) {
      return NaN;
    }
    return total + section + number;
  }

  private unitInfo(unit: string): UnitInfo | null {
    if (unit === '万元' || unit === '万块' || unit === '万') {
      return { category: 'amount', label: '金额', factor: 10000 };
    }
    if (unit === '千元') {
      return { category: 'amount', label: '金额', factor: 1000 };
    }
    if (unit === '百元') {
      return { category: 'amount', label: '金额', factor: 100 };
    }
    if (unit === '元' || unit === '块钱' || unit === '块') {
      return { category: 'amount', label: '金额', factor: 1 };
    }
    if (unit === '年') {
      return { category: 'duration', label: '时长', factor: 31536000 };
    }
    if (unit === '个月' || unit === '月') {
      return { category: 'duration', label: '时长', factor: 2592000 };
    }
    if (unit === '周') {
      return { category: 'duration', label: '时长', factor: 604800 };
    }
    if (unit === '天' || unit === '日') {
      return { category: 'duration', label: '时长', factor: 86400 };
    }
    if (unit === '小时') {
      return { category: 'duration', label: '时长', factor: 3600 };
    }
    if (unit === '分钟') {
      return { category: 'duration', label: '时长', factor: 60 };
    }
    if (unit === '秒') {
      return { category: 'duration', label: '时长', factor: 1 };
    }
    if (unit === '岁') {
      return { category: 'age', label: '年龄', factor: 1 };
    }
    if (unit === '次' || unit === '回' || unit === '遍' || unit === '趟') {
      return { category: 'times', label: '次数', factor: 1 };
    }
    if (unit === '吨') {
      return { category: 'weight', label: '重量', factor: 1000000 };
    }
    if (unit === '公斤' || unit === '千克') {
      return { category: 'weight', label: '重量', factor: 1000 };
    }
    if (unit === '斤') {
      return { category: 'weight', label: '重量', factor: 500 };
    }
    if (unit === '克') {
      return { category: 'weight', label: '重量', factor: 1 };
    }
    if (unit === '人' || unit === '名' || unit === '位') {
      return { category: 'people', label: '人数', factor: 1 };
    }
    if (unit === '个' || unit === '件' || unit === '条' || unit === '支' || unit === '瓶' || unit === '包') {
      return { category: 'count', label: '数量', factor: 1 };
    }
    if (unit === '公里') {
      return { category: 'distance', label: '距离', factor: 1000 };
    }
    if (unit === '米') {
      return { category: 'distance', label: '距离', factor: 1 };
    }
    return null;
  }

  // ===== 会末最终判定 =====

  evaluateFinal(): QcAlert[] {
    if (this.finalized) {
      return this.alertsList.slice();
    }
    this.finalized = true;
    const out: QcAlert[] = [];
    const last: BufferedUtterance | null =
      this.buffer.length > 0 ? this.buffer[this.buffer.length - 1] : null;
    const lastTime: number = last !== null ? last.timeMs : this.lastElapsed;
    const lastIds: string[] = last !== null ? [last.utteranceId] : [];

    for (const r of this.rules) {
      if (!this.isRuleEnabled(r)) {
        continue;
      }
      if (r.id === 'P01' || r.id === 'P03' || r.id === 'E02') {
        if (this.utteranceCount > 0 && this.presenceFound.get(r.id) !== true &&
          this.firedOnce.get(r.id) !== true) {
          this.firedOnce.set(r.id, true);
          let detail: string = '';
          if (r.id === 'P01') {
            detail = '会末检查：全程未发现权利义务告知';
          } else if (r.id === 'P03') {
            detail = '会末检查：未发现同步录音录像告知';
          } else {
            detail = '会末检查：未发现身份核验信息';
          }
          this.fireAlert(r, lastTime, lastIds, detail, out);
        }
      } else if (r.id === 'E03') {
        if (last !== null && this.firedOnce.get(r.id) !== true && !this.matchLiteral(r, last.text)) {
          this.firedOnce.set(r.id, true);
          const detail: string = `末段未发现笔录核对确认表述：${this.snippet(last.text)}`;
          this.fireAlert(r, lastTime, [last.utteranceId], detail, out);
        }
      } else if (r.id === 'E01') {
        // E01 双端统一语义（与桌面 QcRuleE01 一致）：按规则 patterns 字面关键词 + threshold 判定。
        // 全部转写文本中命中的模式词数量 < threshold 即告警，missing 为未命中的模式词。
        if (this.utteranceCount > 0 && this.firedOnce.get(r.id) !== true) {
          const full: string = this.bufferText();
          const pats: string[] = r.patterns !== undefined ? r.patterns : [];
          const th: number = r.threshold !== undefined ? r.threshold : E01_DEFAULT_THRESHOLD;
          const res: E01EvalResult = evaluateE01Coverage(pats, th, full);
          if (res.hit < res.threshold) {
            this.firedOnce.set(r.id, true);
            const ids: string[] = [];
            const start: number = Math.max(0, this.buffer.length - 3);
            for (let i: number = start; i < this.buffer.length; i++) {
              ids.push(this.buffer[i].utteranceId);
            }
            const missText: string = res.missing.length > 0 ? res.missing.join('、') : '无';
            const detail: string =
              `会末聚合：七何要素已覆盖 ${res.hit}/${res.total}，缺少 ${res.missing.length} 项：${missText}。`;
            this.fireAlert(r, lastTime, ids, detail, out);
          }
        }
      } else if (r.id === 'R01') {
        const count: number = this.streakCount.get(r.id) ?? 0;
        const threshold: number = r.threshold !== undefined ? r.threshold : 3;
        if (count >= threshold && !this.finalizeFired.has(r.id)) {
          this.finalizeFired.add(r.id);
          const ids: string[] = this.streakIds.get(r.id) ?? [];
          this.fireAlert(r, lastTime, ids, `陈述人连续 ${count} 段表示拒答/沉默`, out);
          this.streakCount.set(r.id, 0);
          this.streakIds.set(r.id, []);
        }
      }
    }
    return this.alertsList.slice();
  }

  /** 兼容命名：finalize() 与 evaluateFinal() 等价 */
  finalize(): QcAlert[] {
    return this.evaluateFinal();
  }

  /** 全部缓冲转写文本拼接（E01 会末聚合检查用） */
  private bufferText(): string {
    let full: string = '';
    for (const item of this.buffer) {
      full += item.text;
    }
    return full;
  }

  // ===== 导出 / 回传 =====

  /** 纯文本清单（DOCX/PPTX/PDF 内嵌用） */
  formatPlainLines(): string {
    if (this.alertsList.length === 0) {
      return '未发现质控提示';
    }
    const lines: string[] = [];
    for (const a of this.alertsList) {
      const st: string = ` ${qcStatusTag(a.status)}`;
      const sug: string = a.suggestion.length > 0 ? `；建议：${a.suggestion}` : '';
      lines.push(`• [${a.severity}] ${a.ruleId} ${a.ruleName}（${qcFormatTime(a.timeMs)}）${a.detail}${sug}${st}`);
    }
    return lines.join('\n');
  }

  /** Markdown 章节（Markdown 导出用） */
  formatMarkdownSection(): string {
    const heading: string = '## 质控审查提示';
    if (this.alertsList.length === 0) {
      return `${heading}\n\n未发现质控提示`;
    }
    const lines: string[] = [heading, ''];
    for (const a of this.alertsList) {
      const st: string = ` ${qcStatusTag(a.status)}`;
      const sug: string = a.suggestion.length > 0 ? `；建议：${a.suggestion}` : '';
      lines.push(`- **[${a.severity}] ${a.ruleId} ${a.ruleName}**（${qcFormatTime(a.timeMs)}）：${a.detail}${sug}${st}`);
    }
    return lines.join('\n');
  }

  /** 回传桌面 payload 的 qc_alerts 数组 */
  exportAlerts(): Record<string, Object>[] {
    const list: Record<string, Object>[] = [];
    for (const a of this.alertsList) {
      list.push({
        'id': a.id,
        'ruleId': a.ruleId,
        'rule_id': a.ruleId,
        'ruleName': a.ruleName,
        'rule_name': a.ruleName,
        'severity': a.severity,
        'timeMs': a.timeMs,
        'time_ms': a.timeMs,
        'utteranceIds': a.utteranceIds as Object,
        'utterance_ids': a.utteranceIds as Object,
        'title': a.title,
        'detail': a.detail,
        'suggestion': a.suggestion,
        'requiresHumanReview': a.requiresHumanReview,
        'requires_human_review': a.requiresHumanReview,
        'source': a.source,
        'status': a.status,
        'status_text': qcStatusTag(a.status)
      });
    }
    return list;
  }
}

export const qcEngine: QcEngine = QcEngine.getInstance();
