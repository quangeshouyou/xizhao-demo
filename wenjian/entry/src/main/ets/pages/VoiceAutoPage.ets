// 全局语音助手 Auto-Pilot（闻简端，第 29 轮方向 C）：
// 1) 全双工实时语音交互（豆包 Seeduplex 3.0，复用 speech/DuplexRealtimeVoice，无任何 TTS / 系统语音合成）：
//    点击开始/停止实时语音；实时显示用户转写（partial/final）与助手字幕；用户说完的一句话自动填入输入框，
//    可手动点击「用这句话编排」，也可开启「说完自动编排」。
// 2) 文字输入（可选案件 ID）→「规划并执行」：
//    POST {犀照base}/autopilot/plan {text, case_id?} → 展示 steps（label/capability/reason）
//    → 自动 POST {base}/autopilot/run {text, case_id?, steps, actor:"wenjian"} → 展示每步状态/耗时/摘要/错误码/引用、
//    overall、report、highlights、next_actions、ai_summary_used、audited、warnings、requires_human_review。
// 3) 规划失败策略（写清）：不做任何静默降级——/autopilot/plan 不可用（如 HTTP 404/405）或失败时如实显示真实错误；
//    此时页面提供明确的「直接执行（后端自行规划）」按钮，调用 /autopilot/run {text, case_id?, actor}（不带 steps，契约允许），
//    若 /autopilot/run 也不存在或失败则如实显示错误，绝不假装成功。
// 4) 执行完成后把 report（截断到合理长度）交给全双工实时模型语音播报（duplexRealtimeVoice.commitText，非 TTS）；
//    全双工不可用/未授权时如实提示错误，不伪造播报成功。
// 5) 未配置 baseUrl/令牌、HTTP 错误、后端 ok:false 的真实 message 均如实展示；页面由 Index 以浮层嵌入：
//    VoiceAutoPage({ onClose: () => void })。
import { common } from '@kit.AbilityKit';
import { http } from '@kit.NetworkKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { PermissionService } from '../common/PermissionService';
import { agentRepo } from '../agent/AgentRepository';
import {
  AGENT_TOKEN_REQUIRED_MESSAGE,
  AgentConfig,
  AgentError,
  agentBackendMessage,
  agentErrorMessage,
  agentGetString,
  agentHttpMessage
} from '../agent/AgentTypes';
import {
  duplexRealtimeVoice,
  DuplexStartResult,
  DuplexVoiceEvent
} from '../speech/DuplexRealtimeVoice';

const EXAMPLE_TEXT: string = '帮我做期限督办、重建质检和案件终检';
const ACTOR_VALUE: string = 'wenjian';
const MAX_STEPS: number = 32;
const MAX_CITATIONS: number = 60;
const MAX_SPEAK_LEN: number = 360;
const MAX_ITEMS: number = 20;
const REVIEW_LINE: string = '本结果由 AI 辅助编排并基于本案真实数据执行，仅作办案辅助，须办案人员人工复核';

/* ================= 解析后的数据结构 ================= */

interface PlanStep {
  step: number;
  capability: string;
  label: string;
  reason: string;
  args: Record<string, Object>;
}

interface ParsedPlan {
  tool: string;
  text: string;
  caseId: string;
  steps: PlanStep[];
  summary: string;
  warnings: string[];
  requiresHumanReview: boolean;
}

interface RunCitation {
  refId: string;
  type: string;
  title: string;
  snippet: string;
}

interface RunStep {
  step: number;
  capability: string;
  label: string;
  status: string;
  elapsedMs: number;
  resultExcerpt: string;
  errorCode: string;
  citations: RunCitation[];
}

interface ParsedRun {
  tool: string;
  text: string;
  caseId: string;
  steps: RunStep[];
  overall: string;
  report: string;
  highlights: string[];
  nextActions: string[];
  aiSummaryUsed: boolean;
  audited: boolean;
  warnings: string[];
  requiresHumanReview: boolean;
}

interface HttpOutcome {
  ok: boolean;
  code: number;
  text: string;
  error: string;
}

/* ================= 通用小工具 ================= */

function trimSlash(url: string): string {
  let end: number = url.length;
  while (end > 0 && url.charAt(end - 1) === '/') {
    end--;
  }
  return url.substring(0, end);
}

function readNum(rec: Record<string, Object>, keys: string[], fallback: number): number {
  for (let i: number = 0; i < keys.length; i++) {
    const v: Object = rec[keys[i]];
    if (v === undefined || v === null) {
      continue;
    }
    if (typeof v === 'number') {
      return v as number;
    }
    if (typeof v === 'string') {
      const n: number = Number((v as string).trim());
      if (!isNaN(n)) {
        return n;
      }
    }
  }
  return fallback;
}

function readBoolDefault(rec: Record<string, Object>, keys: string[], fallback: boolean): boolean {
  for (let i: number = 0; i < keys.length; i++) {
    const v: Object = rec[keys[i]];
    if (v === true || v === false) {
      return v as boolean;
    }
    if (typeof v === 'string') {
      const s: string = (v as string).trim().toLowerCase();
      if (s === 'true' || s === '1') {
        return true;
      }
      if (s === 'false' || s === '0') {
        return false;
      }
    }
  }
  return fallback;
}

function valueToText(v: Object, maxLen: number): string {
  if (v === undefined || v === null) {
    return '';
  }
  let s: string = '';
  if (typeof v === 'string') {
    s = (v as string).trim();
  } else if (typeof v === 'number' || typeof v === 'boolean') {
    s = String(v);
  } else {
    try {
      const j: string = JSON.stringify(v);
      s = j !== undefined && j !== null ? j : '';
    } catch (e) {
      s = '';
    }
  }
  if (s.length > maxLen) {
    return `${s.substring(0, maxLen)}…（内容过长已截断）`;
  }
  return s;
}

function stringArray(v: Object, maxN: number): string[] {
  const out: string[] = [];
  if (!Array.isArray(v)) {
    return out;
  }
  const arr: Object[] = v as Object[];
  for (let i: number = 0; i < arr.length; i++) {
    const s: string = valueToText(arr[i], 400);
    if (s.length > 0) {
      out.push(s);
      if (out.length >= maxN) {
        break;
      }
    }
  }
  return out;
}

function parseCitations(v: Object): RunCitation[] {
  const out: RunCitation[] = [];
  if (!Array.isArray(v)) {
    return out;
  }
  const seen: string[] = [];
  const arr: Object[] = v as Object[];
  for (let i: number = 0; i < arr.length; i++) {
    const item: Object = arr[i];
    if (typeof item !== 'object' || item === null) {
      continue;
    }
    const rec: Record<string, Object> = item as Record<string, Object>;
    const refId: string = agentGetString(rec, 'ref_id');
    if (refId.length === 0 || seen.indexOf(refId) >= 0) {
      continue;
    }
    seen.push(refId);
    const title: string = agentGetString(rec, 'title');
    out.push({
      refId: refId,
      type: agentGetString(rec, 'type').length > 0 ? agentGetString(rec, 'type') : 'item',
      title: title.length > 0 ? title : refId,
      snippet: valueToText(rec['snippet'], 300)
    });
    if (out.length >= MAX_CITATIONS) {
      break;
    }
  }
  return out;
}

function overallLabel(v: string): string {
  const s: string = v.trim().toLowerCase();
  if (s === 'ok') {
    return '成功';
  }
  if (s === 'partial') {
    return '部分成功';
  }
  if (s === 'error') {
    return '失败';
  }
  return '未知';
}

function overallColor(v: string): string {
  const s: string = v.trim().toLowerCase();
  if (s === 'ok') {
    return Theme.SUCCESS;
  }
  if (s === 'partial') {
    return Theme.WARNING;
  }
  if (s === 'error') {
    return Theme.ERROR;
  }
  return Theme.TEXT_SECONDARY;
}

function stepStatusLabel(v: string): string {
  const s: string = v.trim().toLowerCase();
  if (s === 'ok') {
    return '成功';
  }
  if (s === 'error') {
    return '失败';
  }
  return s.length > 0 ? s : '未知';
}

function stepStatusColor(v: string): string {
  const s: string = v.trim().toLowerCase();
  if (s === 'ok') {
    return Theme.SUCCESS;
  }
  if (s === 'error') {
    return Theme.ERROR;
  }
  return Theme.TEXT_SECONDARY;
}

/** 解析 POST /autopilot/plan 响应（ok:false 抛 AgentError 携带真实 message） */
function parsePlanResponse(text: string): ParsedPlan {
  let obj: Record<string, Object>;
  try {
    obj = JSON.parse(text) as Record<string, Object>;
  } catch (e) {
    throw new AgentError('AUTOPILOT_BAD_RESPONSE', '规划接口（/autopilot/plan）返回了无法解析的 JSON');
  }
  if (obj === null || typeof obj !== 'object') {
    throw new AgentError('AUTOPILOT_BAD_RESPONSE', '规划接口返回格式异常');
  }
  if (obj['ok'] === false) {
    const m: string = agentBackendMessage(text);
    const code: string = agentGetString(obj, 'code');
    const baseMsg: string = m.length > 0 ? m : 'Autopilot 规划失败';
    throw new AgentError('AUTOPILOT_PLAN_REJECTED', code.length > 0 ? `${baseMsg}（${code}）` : baseMsg);
  }
  const steps: PlanStep[] = [];
  const rawSteps: Object = obj['steps'];
  if (Array.isArray(rawSteps)) {
    const arr: Object[] = rawSteps as Object[];
    for (let i: number = 0; i < arr.length; i++) {
      const item: Object = arr[i];
      if (typeof item !== 'object' || item === null) {
        continue;
      }
      const rec: Record<string, Object> = item as Record<string, Object>;
      const capability: string = agentGetString(rec, 'capability');
      const label: string = agentGetString(rec, 'label');
      const reason: string = agentGetString(rec, 'reason');
      if (capability.length === 0 && label.length === 0 && reason.length === 0) {
        continue;
      }
      const rawArgs: Object = rec['args'];
      let args: Record<string, Object> = {};
      if (rawArgs !== undefined && rawArgs !== null && typeof rawArgs === 'object' && !Array.isArray(rawArgs)) {
        args = rawArgs as Record<string, Object>;
      }
      const stepNo: number = readNum(rec, ['step'], steps.length + 1);
      steps.push({
        step: stepNo > 0 ? stepNo : steps.length + 1,
        capability: capability,
        label: label.length > 0 ? label : (capability.length > 0 ? capability : `步骤 ${steps.length + 1}`),
        reason: reason,
        args: args
      });
      if (steps.length >= MAX_STEPS) {
        break;
      }
    }
  }
  return {
    tool: agentGetString(obj, 'tool').length > 0 ? agentGetString(obj, 'tool') : 'autopilot_plan',
    text: valueToText(obj['text'], 1200),
    caseId: agentGetString(obj, 'case_id'),
    steps: steps,
    summary: valueToText(obj['summary'], 1200),
    warnings: stringArray(obj['warnings'], MAX_ITEMS),
    requiresHumanReview: readBoolDefault(obj, ['requires_human_review'], true)
  };
}

/** 解析 POST /autopilot/run 响应（ok:false 抛 AgentError 携带真实 message） */
function parseRunResponse(text: string): ParsedRun {
  let obj: Record<string, Object>;
  try {
    obj = JSON.parse(text) as Record<string, Object>;
  } catch (e) {
    throw new AgentError('AUTOPILOT_BAD_RESPONSE', '执行接口（/autopilot/run）返回了无法解析的 JSON');
  }
  if (obj === null || typeof obj !== 'object') {
    throw new AgentError('AUTOPILOT_BAD_RESPONSE', '执行接口返回格式异常');
  }
  if (obj['ok'] === false) {
    const m: string = agentBackendMessage(text);
    const code: string = agentGetString(obj, 'code');
    const baseMsg: string = m.length > 0 ? m : 'Autopilot 执行失败';
    throw new AgentError('AUTOPILOT_RUN_REJECTED', code.length > 0 ? `${baseMsg}（${code}）` : baseMsg);
  }
  const steps: RunStep[] = [];
  const rawSteps: Object = obj['steps'];
  if (Array.isArray(rawSteps)) {
    const arr: Object[] = rawSteps as Object[];
    for (let i: number = 0; i < arr.length; i++) {
      const item: Object = arr[i];
      if (typeof item !== 'object' || item === null) {
        continue;
      }
      const rec: Record<string, Object> = item as Record<string, Object>;
      const capability: string = agentGetString(rec, 'capability');
      const label: string = agentGetString(rec, 'label');
      const rawStatus: string = agentGetString(rec, 'status').trim().toLowerCase();
      const status: string = rawStatus === 'ok' || rawStatus === 'error' ? rawStatus : (rawStatus.length > 0 ? rawStatus : 'unknown');
      const ms: number = readNum(rec, ['elapsed_ms'], 0);
      const stepNo: number = readNum(rec, ['step'], steps.length + 1);
      steps.push({
        step: stepNo > 0 ? stepNo : steps.length + 1,
        capability: capability,
        label: label.length > 0 ? label : (capability.length > 0 ? capability : `步骤 ${steps.length + 1}`),
        status: status,
        elapsedMs: ms >= 0 ? ms : 0,
        resultExcerpt: valueToText(rec['result_excerpt'], 2000),
        errorCode: agentGetString(rec, 'error_code'),
        citations: parseCitations(rec['citations'])
      });
      if (steps.length >= MAX_STEPS) {
        break;
      }
    }
  }
  let overall: string = agentGetString(obj, 'overall').trim().toLowerCase();
  if (overall !== 'ok' && overall !== 'partial' && overall !== 'error') {
    // 后端未给出合法 overall 时按真实步骤状态派生（不编造）
    let okN: number = 0;
    let errN: number = 0;
    for (let i: number = 0; i < steps.length; i++) {
      if (steps[i].status === 'ok') {
        okN++;
      } else if (steps[i].status === 'error') {
        errN++;
      }
    }
    if (errN === 0 && okN > 0) {
      overall = 'ok';
    } else if (okN > 0 && errN > 0) {
      overall = 'partial';
    } else if (errN > 0) {
      overall = 'error';
    } else {
      overall = overall.length > 0 ? overall : 'unknown';
    }
  }
  return {
    tool: agentGetString(obj, 'tool').length > 0 ? agentGetString(obj, 'tool') : 'autopilot_run',
    text: valueToText(obj['text'], 1200),
    caseId: agentGetString(obj, 'case_id'),
    steps: steps,
    overall: overall,
    report: valueToText(obj['report'], 12000),
    highlights: stringArray(obj['highlights'], MAX_ITEMS),
    nextActions: stringArray(obj['next_actions'], MAX_ITEMS),
    aiSummaryUsed: readBoolDefault(obj, ['ai_summary_used'], false),
    audited: readBoolDefault(obj, ['audited'], false),
    warnings: stringArray(obj['warnings'], MAX_ITEMS),
    requiresHumanReview: readBoolDefault(obj, ['requires_human_review'], true)
  };
}

/** 由执行结果构造全双工语音播报文本：优先 report，其次 text；去 markdown 装饰；截断到 MAX_SPEAK_LEN */
function buildSpeakTextFromRun(run: ParsedRun | null): string {
  if (run === null) {
    return '';
  }
  let src: string = run.report.trim();
  if (src.length === 0) {
    src = run.text.trim();
  }
  if (src.length === 0) {
    return '';
  }
  const lines: string[] = src.replace(/\r\n?/g, '\n').split('\n');
  const kept: string[] = [];
  for (let i: number = 0; i < lines.length; i++) {
    let ln: string = lines[i].trim();
    if (ln.length === 0) {
      continue;
    }
    // 去掉行首 markdown 标题/列表标记与行内装饰符号
    while (ln.startsWith('#')) {
      ln = ln.substring(1).trim();
    }
    if (ln.startsWith('- ') || ln.startsWith('* ') || ln.startsWith('• ')) {
      ln = ln.substring(2).trim();
    }
    ln = ln.replace(/[*#`>]+/g, '');
    ln = ln.trim();
    if (ln.length > 0) {
      kept.push(ln);
    }
  }
  let s: string = kept.join('\n').trim();
  if (s.length === 0) {
    return '';
  }
  if (s.length > MAX_SPEAK_LEN) {
    s = s.substring(0, MAX_SPEAK_LEN) + '……完整内容请查看屏幕。';
  }
  return s;
}

@Component
export struct VoiceAutoPage {
  /** 关闭回调：由 Index 浮层传入（返回上一页） */
  onClose: () => void = (): void => {};

  /* ================= 配置 ================= */
  @State private cfgBase: string = '';
  @State private cfgTokenSet: boolean = false;

  /* ================= 输入与请求状态 ================= */
  @State private inputText: string = '';
  @State private caseInput: string = '';
  @State private busy: boolean = false;
  @State private phase: string = '';
  @State private errorText: string = '';
  @State private planError: string = '';
  @State private planRouteMissing: boolean = false;
  @State private planTool: string = '';
  @State private planSummary: string = '';
  @State private planSteps: PlanStep[] = [];
  @State private planWarnings: string[] = [];
  @State private planRequiresReview: boolean = false;

  /* ================= 执行结果 ================= */
  @State private hasRun: boolean = false;
  @State private runText: string = '';
  @State private runOverall: string = '';
  @State private runSteps: RunStep[] = [];
  @State private runReport: string = '';
  @State private runHighlights: string[] = [];
  @State private runNextActions: string[] = [];
  @State private runWarnings: string[] = [];
  @State private aiSummaryUsed: boolean = false;
  @State private audited: boolean = false;
  @State private runRequiresReview: boolean = false;
  @State private spokenText: string = '';
  @State private speakError: string = '';

  /* ================= 全双工实时语音 ================= */
  @State private voiceStatus: string = '实时语音：未开启';
  @State private voiceRunning: boolean = false;
  @State private voiceBusy: boolean = false;
  @State private voiceError: string = '';
  @State private userFinal: string = '';
  @State private userPartial: string = '';
  @State private aiFinal: string = '';
  @State private aiPartial: string = '';
  @State private autoDispatch: boolean = false;

  private lastDispatchedText: string = '';
  private voiceStartedByPage: boolean = false;
  private disposed: boolean = false;
  private gen: number = 0;
  private scroller: Scroller = new Scroller();

  aboutToAppear(): void {
    this.disposed = false;
    duplexRealtimeVoice.onEvent((ev: DuplexVoiceEvent): void => {
      this.handleVoiceEvent(ev);
    });
    this.refreshConfig();
  }

  aboutToDisappear(): void {
    this.disposed = true;
    this.gen++;
    duplexRealtimeVoice.onEvent(null);
    if (this.voiceStartedByPage || this.voiceRunning) {
      void duplexRealtimeVoice.stop();
    }
    this.voiceRunning = false;
    this.voiceBusy = false;
    this.busy = false;
  }

  /* ================= 配置 ================= */

  private async ensureRepo(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
    } catch (e) {
      console.error(`[VoiceAuto] agentRepo init: ${JSON.stringify(e)}`);
    }
  }

  private refreshConfig(): void {
    const cfg: AgentConfig = agentRepo.getConfig();
    this.cfgBase = cfg.baseUrl.trim();
    this.cfgTokenSet = cfg.token.trim().length > 0;
  }

  private configError(cfg: AgentConfig): string {
    const base: string = trimSlash(cfg.baseUrl.trim());
    if (base.length === 0) {
      return '未配置犀照基础地址：请在「更多 → 设置 → 同步与令牌」填写并保存后重试';
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      return '犀照基础地址必须以 http:// 或 https:// 开头';
    }
    if (cfg.token.trim().length === 0) {
      return AGENT_TOKEN_REQUIRED_MESSAGE;
    }
    return '';
  }

  private configLine(): string {
    if (this.cfgBase.length === 0) {
      return '犀照服务：未配置基础地址（请到「更多 → 设置 → 同步与令牌」填写）';
    }
    const tokenPart: string = this.cfgTokenSet ? 'X-Sync-Token 已配置' : '未配置同步令牌（请到「更多 → 设置 → 同步与令牌」填写）';
    return `犀照服务：${this.cfgBase} · ${tokenPart}`;
  }

  /** 真实 HTTP POST（带 X-Sync-Token）；返回真实响应或真实错误原因 */
  private async callJson(path: string, bodyText: string): Promise<HttpOutcome> {
    await this.ensureRepo();
    const cfg: AgentConfig = agentRepo.getConfig();
    this.cfgBase = cfg.baseUrl.trim();
    this.cfgTokenSet = cfg.token.trim().length > 0;
    const cfgErr: string = this.configError(cfg);
    if (cfgErr.length > 0) {
      return { ok: false, code: 0, text: '', error: cfgErr };
    }
    const base: string = trimSlash(cfg.baseUrl.trim());
    const header: Record<string, string> = {
      'Accept': 'application/json',
      'Content-Type': 'application/json',
      'X-Sync-Token': cfg.token.trim()
    };
    const req: http.HttpRequest = http.createHttp();
    try {
      const url: string = `${base}${path}`;
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.POST,
        header: header,
        extraData: bodyText,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 30000
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode !== 200) {
        const detail: string = agentBackendMessage(text);
        return {
          ok: false,
          code: res.responseCode,
          text: text,
          error: agentHttpMessage(res.responseCode, detail)
        };
      }
      return { ok: true, code: res.responseCode, text: text, error: '' };
    } catch (e) {
      return {
        ok: false,
        code: 0,
        text: '',
        error: `网络请求失败：${agentErrorMessage(e)}。请检查网络连接、犀照基础地址与证书。`
      };
    } finally {
      req.destroy();
    }
  }

  /* ================= 全双工实时语音（豆包 Seeduplex 3.0，无 TTS） ================= */

  private handleVoiceEvent(ev: DuplexVoiceEvent): void {
    if (this.disposed) {
      return;
    }
    if (ev.type === 'status') {
      if (ev.text.length > 0) {
        this.voiceStatus = ev.text;
      }
      return;
    }
    if (ev.type === 'user') {
      if (ev.final) {
        const t: string = ev.text.trim();
        if (t.length > 0) {
          this.userFinal = this.userFinal.length > 0 ? (this.userFinal + '\n' + t) : t;
          // 语音说的一句话自动填入输入框；若开启自动编排则直接送入规划并执行
          this.inputText = t;
          if (this.autoDispatch && !this.busy && t !== this.lastDispatchedText) {
            this.lastDispatchedText = t;
            void this.planAndRun();
          }
        }
        this.userPartial = '';
      } else if (ev.text.length > 0) {
        this.userPartial = ev.text;
      }
      return;
    }
    if (ev.type === 'assistant') {
      if (ev.final) {
        this.aiPartial += ev.text;
        const t: string = this.aiPartial.trim();
        if (t.length > 0) {
          this.aiFinal = this.aiFinal.length > 0 ? (this.aiFinal + '\n' + t) : t;
        }
        this.aiPartial = '';
      } else if (ev.text.length > 0) {
        this.aiPartial += ev.text;
      }
      return;
    }
    if (ev.type === 'error') {
      this.voiceError = ev.text;
      this.voiceStatus = '实时语音：发生错误';
      return;
    }
    if (ev.type === 'ended') {
      this.voiceRunning = false;
      this.voiceBusy = false;
      this.voiceStartedByPage = false;
      this.voiceStatus = ev.text.length > 0 ? ev.text : '实时语音：已结束';
      this.userPartial = '';
      this.aiPartial = '';
    }
  }

  /** 确保全双工实时会话已启动（先申请麦克风权限，再连接豆包全双工） */
  private async ensureVoiceStarted(): Promise<boolean> {
    if (this.voiceRunning && duplexRealtimeVoice.isActive()) {
      return true;
    }
    if (this.voiceBusy) {
      return false;
    }
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    const micOk: boolean = await PermissionService.microphone(ctx);
    if (this.disposed) {
      return false;
    }
    if (!micOk) {
      this.voiceStatus = '实时语音：麦克风权限未授权';
      this.voiceError = '麦克风权限未授权（请到 设置 → 应用 → 闻简 → 权限 开启）';
      promptAction.showToast({ message: '麦克风未授权，无法开启全双工实时语音' });
      return false;
    }
    this.voiceBusy = true;
    this.voiceError = '';
    this.voiceStatus = '实时语音：正在连接豆包全双工…';
    const r: DuplexStartResult = await duplexRealtimeVoice.start();
    this.voiceBusy = false;
    if (this.disposed) {
      return false;
    }
    if (!r.ok) {
      this.voiceRunning = false;
      this.voiceStatus = '实时语音：启动失败';
      this.voiceError = r.error;
      promptAction.showToast({ message: r.error });
      return false;
    }
    this.voiceRunning = true;
    this.voiceStartedByPage = true;
    this.voiceStatus = '实时语音中 · 直接说话即可';
    if (r.warning.length > 0) {
      this.voiceError = r.warning;
    }
    return true;
  }

  private async toggleVoice(): Promise<void> {
    if (this.voiceRunning) {
      this.voiceBusy = true;
      await duplexRealtimeVoice.stop();
      this.voiceBusy = false;
      if (this.disposed) {
        return;
      }
      this.voiceRunning = false;
      this.voiceStartedByPage = false;
      this.voiceStatus = '实时语音：已结束';
      this.voiceError = '';
      this.userPartial = '';
      this.aiPartial = '';
      return;
    }
    await this.ensureVoiceStarted();
  }

  /** 把文字送入全双工实时模型，由模型直接实时语音回答（不是 TTS） */
  private async speakText(text: string): Promise<boolean> {
    const clean: string = text.trim();
    if (clean.length === 0) {
      this.speakError = '没有可播报的文字';
      return false;
    }
    const started: boolean = await this.ensureVoiceStarted();
    if (!started || this.disposed) {
      this.speakError = this.voiceError.length > 0 ? this.voiceError : '全双工实时语音未就绪，无法语音播报';
      return false;
    }
    this.voiceBusy = true;
    const r: DuplexStartResult = await duplexRealtimeVoice.commitText(clean);
    this.voiceBusy = false;
    if (this.disposed) {
      return false;
    }
    if (!r.ok) {
      this.voiceError = r.error;
      this.voiceStatus = '实时语音：发送失败';
      this.speakError = r.error;
      return false;
    }
    this.speakError = '';
    this.voiceStatus = '正在全双工语音播报执行结果…';
    return true;
  }

  /** 执行结果 → 全双工实时语音播报（非 TTS；不可用如实报错） */
  private async broadcastRun(run: ParsedRun): Promise<void> {
    const txt: string = buildSpeakTextFromRun(run);
    if (txt.length === 0) {
      this.spokenText = '';
      this.speakError = '执行结果缺少 report/text，没有可播报的文字';
      return;
    }
    this.spokenText = txt;
    if (this.disposed) {
      return;
    }
    const ok: boolean = await this.speakText(txt);
    if (this.disposed) {
      return;
    }
    if (!ok) {
      const em: string = this.speakError.length > 0 ? this.speakError : '全双工实时语音播报失败';
      promptAction.showToast({ message: '语音播报失败，已显示真实原因' });
      this.phase = `执行完成，但语音播报失败：${em}`;
    } else {
      this.phase = '执行完成，已交由豆包全双工实时语音播报（非 TTS）';
    }
  }

  /* ================= 规划并执行 ================= */

  private isPlanRouteMissingCode(code: number): boolean {
    return code === 404 || code === 405;
  }

  private buildPlanBody(text: string, cid: string): Record<string, Object> {
    const body: Record<string, Object> = {};
    body['text'] = text;
    if (cid.length > 0) {
      body['case_id'] = cid;
    }
    return body;
  }

  private buildRunBody(text: string, cid: string, steps: PlanStep[]): Record<string, Object> {
    const body: Record<string, Object> = {};
    if (text.length > 0) {
      body['text'] = text;
    }
    if (cid.length > 0) {
      body['case_id'] = cid;
    }
    body['actor'] = ACTOR_VALUE;
    if (steps.length > 0) {
      const outSteps: PlanStep[] = [];
      for (let i: number = 0; i < steps.length; i++) {
        outSteps.push({
          step: steps[i].step,
          capability: steps[i].capability,
          label: steps[i].label,
          reason: steps[i].reason,
          args: steps[i].args
        });
      }
      body['steps'] = outSteps as Object;
    }
    return body;
  }

  private resetRunResult(): void {
    this.hasRun = false;
    this.runText = '';
    this.runOverall = '';
    this.runSteps = [];
    this.runReport = '';
    this.runHighlights = [];
    this.runNextActions = [];
    this.runWarnings = [];
    this.aiSummaryUsed = false;
    this.audited = false;
    this.runRequiresReview = false;
    this.spokenText = '';
    this.speakError = '';
  }

  private resetPlanResult(): void {
    this.planError = '';
    this.planRouteMissing = false;
    this.planTool = '';
    this.planSummary = '';
    this.planSteps = [];
    this.planWarnings = [];
    this.planRequiresReview = false;
  }

  private applyPlan(plan: ParsedPlan): void {
    this.planTool = plan.tool;
    this.planSummary = plan.summary;
    this.planSteps = plan.steps.slice();
    this.planWarnings = plan.warnings.slice();
    this.planRequiresReview = plan.requiresHumanReview;
  }

  private applyRun(run: ParsedRun): void {
    this.hasRun = true;
    this.runText = run.text;
    this.runOverall = run.overall;
    this.runSteps = run.steps.slice();
    this.runReport = run.report;
    this.runHighlights = run.highlights.slice();
    this.runNextActions = run.nextActions.slice();
    this.runWarnings = run.warnings.slice();
    this.aiSummaryUsed = run.aiSummaryUsed;
    this.audited = run.audited;
    this.runRequiresReview = run.requiresHumanReview;
  }

  /** 规划并执行：/autopilot/plan → 展示步骤 → 自动 /autopilot/run → 展示结果 → 全双工语音播报 */
  private async planAndRun(): Promise<void> {
    if (this.busy || this.disposed) {
      return;
    }
    const text: string = this.inputText.trim();
    if (text.length === 0) {
      this.errorText = `请输入一句话指令（例如：${EXAMPLE_TEXT}）`;
      promptAction.showToast({ message: '请先输入一句话指令' });
      return;
    }
    const cid: string = this.caseInput.trim();
    this.busy = true;
    this.gen++;
    const gen: number = this.gen;
    this.errorText = '';
    this.resetPlanResult();
    this.resetRunResult();
    this.phase = '正在调用 /autopilot/plan 规划（大模型意图编排）…';

    const planBody: Record<string, Object> = this.buildPlanBody(text, cid);
    const planOutcome: HttpOutcome = await this.callJson('/autopilot/plan', JSON.stringify(planBody));
    if (this.disposed || gen !== this.gen) {
      return;
    }
    if (!planOutcome.ok) {
      this.busy = false;
      this.planError = planOutcome.error;
      this.planRouteMissing = this.isPlanRouteMissingCode(planOutcome.code);
      this.errorText = `规划失败：${planOutcome.error}`;
      this.phase = this.planRouteMissing
        ? '规划接口不可用（后端可能尚未集成 /autopilot/plan）；可点击「直接执行（后端自行规划）」调用 /autopilot/run'
        : '规划失败（已显示真实原因）';
      promptAction.showToast({ message: '规划失败，已显示真实原因' });
      return;
    }
    let plan: ParsedPlan;
    try {
      plan = parsePlanResponse(planOutcome.text);
    } catch (e) {
      this.busy = false;
      const em: string = agentErrorMessage(e);
      this.planError = em;
      this.errorText = `规划失败：${em}`;
      this.phase = '规划失败（已显示真实原因）';
      promptAction.showToast({ message: '规划失败，已显示真实原因' });
      return;
    }
    this.applyPlan(plan);
    this.phase = `规划完成：${plan.steps.length} 步；正在调用 /autopilot/run 执行…`;

    await this.runWithPlan(text, cid, plan.steps, gen);
  }

  /** 执行（带规划步骤或由后端自行规划） */
  private async runWithPlan(text: string, cid: string, steps: PlanStep[], gen: number): Promise<void> {
    this.resetRunResult();
    const runBody: Record<string, Object> = this.buildRunBody(text, cid, steps);
    const extra: string = steps.length > 0 ? `（${steps.length} 步）` : '（不带 steps，由后端自行规划）';
    this.phase = `正在调用 /autopilot/run 执行${extra}…`;
    const runOutcome: HttpOutcome = await this.callJson('/autopilot/run', JSON.stringify(runBody));
    if (this.disposed || gen !== this.gen) {
      return;
    }
    this.busy = false;
    if (!runOutcome.ok) {
      this.errorText = `执行失败：${runOutcome.error}`;
      this.phase = '执行失败（已显示真实原因）';
      promptAction.showToast({ message: '执行失败，已显示真实原因' });
      return;
    }
    let run: ParsedRun;
    try {
      run = parseRunResponse(runOutcome.text);
    } catch (e) {
      const em: string = agentErrorMessage(e);
      this.errorText = `执行失败：${em}`;
      this.phase = '执行失败（已显示真实原因）';
      promptAction.showToast({ message: '执行失败，已显示真实原因' });
      return;
    }
    this.applyRun(run);
    this.errorText = '';
    this.phase = `执行完成：总体 ${run.overall}（${overallLabel(run.overall)}）· ${run.steps.length} 步` +
      (run.audited ? ' · 已审计留痕' : '') + (run.aiSummaryUsed ? ' · 已用 AI 总结' : '');
    await this.broadcastRun(run);
  }

  /** 直接执行（明确按钮）：不带 steps 调用 /autopilot/run，由后端自行规划（仅在规划失败后显示） */
  private async directRun(): Promise<void> {
    if (this.busy || this.disposed) {
      return;
    }
    const text: string = this.inputText.trim();
    if (text.length === 0) {
      this.errorText = `请输入一句话指令（例如：${EXAMPLE_TEXT}）`;
      promptAction.showToast({ message: '请先输入一句话指令' });
      return;
    }
    const cid: string = this.caseInput.trim();
    this.busy = true;
    this.gen++;
    const gen: number = this.gen;
    this.errorText = '';
    this.resetRunResult();
    await this.runWithPlan(text, cid, [], gen);
  }

  /** 语音已填入输入框的一句话 → 编排（手动按钮） */
  private dispatchFromVoice(): void {
    if (this.inputText.trim().length === 0) {
      promptAction.showToast({ message: '还没有语音识别到的话语，请先开启语音或输入文字' });
      return;
    }
    void this.planAndRun();
  }

  private clearAll(): void {
    if (this.busy) {
      return;
    }
    this.gen++;
    this.inputText = '';
    this.caseInput = '';
    this.phase = '';
    this.errorText = '';
    this.resetPlanResult();
    this.resetRunResult();
    this.userFinal = '';
    this.userPartial = '';
    this.aiFinal = '';
    this.aiPartial = '';
    this.lastDispatchedText = '';
  }

  private userLine(): string {
    if (this.userPartial.length > 0) {
      return this.userPartial;
    }
    return this.userFinal.length > 0 ? this.userFinal : '用户说话内容将实时显示在这里，并自动填入下方输入框。';
  }

  private aiLine(): string {
    if (this.aiPartial.length > 0) {
      return this.aiPartial;
    }
    return this.aiFinal.length > 0 ? this.aiFinal : '助手语音字幕将实时显示在这里。';
  }

  private statusIsError(): boolean {
    return this.voiceStatus.indexOf('失败') >= 0 || this.voiceStatus.indexOf('错误') >= 0
      || this.voiceStatus.indexOf('未授权') >= 0 || this.voiceStatus.indexOf('不可用') >= 0;
  }

  /* ================= UI ================= */

  @Builder
  topBar() {
    Row({ space: 10 }) {
      Button('返回')
        .fontSize(13)
        .height(34)
        .fontColor(Theme.TEXT_PRIMARY)
        .backgroundColor('rgba(255,255,255,0.8)')
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .borderRadius(12)
        .onClick((): void => {
          this.onClose();
        })
      Column({ space: 1 }) {
        Text('语音助手')
          .fontSize(21)
          .fontWeight(FontWeight.Bold)
          .fontColor(Theme.TEXT_PRIMARY)
        Text('一句话 → 规划 → 多步执行 → 全双工语音播报（AI 辅助，须人工复核）')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)
      Button('清空')
        .fontSize(13)
        .height(34)
        .fontColor(Theme.TEXT_PRIMARY)
        .backgroundColor('rgba(255,255,255,0.8)')
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .borderRadius(12)
        .enabled(!this.busy)
        .onClick((): void => {
          this.clearAll();
        })
    }
    .width('100%')
    .padding({ top: 6 })
    .alignItems(VerticalAlign.Center)
  }

  @Builder
  voiceCard() {
    Column({ space: 8 }) {
      Text('全双工实时语音（豆包 Seeduplex · 非 TTS）')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
      Text(this.configLine())
        .fontSize(10)
        .fontColor(this.cfgBase.length > 0 && this.cfgTokenSet ? Theme.TEXT_SECONDARY : Theme.WARNING)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      Row({ space: 8 }) {
        Button(this.voiceRunning ? '结束实时语音' : (this.voiceBusy ? '连接中…' : '开始实时语音'))
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')
          .backgroundColor(this.voiceRunning ? Theme.ERROR : Theme.ENERGY_CYAN)
          .borderRadius(14)
          .height(38)
          .enabled(!this.voiceBusy)
          .onClick((): void => {
            void this.toggleVoice();
          })
        Button(this.autoDispatch ? '说完自动编排：开' : '说完自动编排：关')
          .fontSize(12)
          .fontColor(this.autoDispatch ? Theme.SUCCESS : Theme.TEXT_SECONDARY)
          .backgroundColor(this.autoDispatch ? 'rgba(16,185,129,0.12)' : '#FFFFFF')
          .border({ width: 1, color: this.autoDispatch ? 'rgba(16,185,129,0.5)' : Theme.GLASS_BORDER })
          .borderRadius(14)
          .height(38)
          .onClick((): void => {
            this.autoDispatch = !this.autoDispatch;
          })
      }
      .width('100%')

      Text(this.voiceStatus)
        .fontSize(11)
        .fontColor(this.statusIsError() ? Theme.ERROR : Theme.TEXT_SECONDARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      if (this.voiceError.length > 0) {
        Text(this.voiceError)
          .fontSize(11)
          .fontColor(Theme.ERROR)
          .width('100%')
          .maxLines(4)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }

      Text('用户转写（语音 final 自动填入输入框）')
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
      Text(this.userLine())
        .fontSize(14)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.userFinal.length > 0 || this.userPartial.length > 0 ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
        .width('100%')
        .padding(9)
        .backgroundColor('#FFFFFF')
        .borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .maxLines(4)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      Text('助手字幕')
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
      Text(this.aiLine())
        .fontSize(14)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.aiFinal.length > 0 || this.aiPartial.length > 0 ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
        .width('100%')
        .padding(9)
        .backgroundColor('#FFFFFF')
        .borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .maxLines(4)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      Text('全双工实时语音由豆包实时模型直接语音应答（不使用系统语音合成）；需配置豆包 API Key 并授予麦克风权限。')
        .fontSize(10)
        .fontColor(Theme.TEXT_TERTIARY)
        .width('100%')
    }
    .width('100%')
    .padding(12)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(18)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  inputCard() {
    Column({ space: 8 }) {
      Text('一句话指令（文字 / 语音）')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
      TextArea({ placeholder: `输入一句话，例如：${EXAMPLE_TEXT}`, text: this.inputText })
        .fontSize(15)
        .height(66)
        .backgroundColor('#FFFFFF')
        .borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .onChange((value: string): void => {
          this.inputText = value;
        })
      TextInput({ placeholder: '案件 ID（可选，建议填写以便绑定案件）', text: this.caseInput })
        .fontSize(13)
        .height(42)
        .backgroundColor('#FFFFFF')
        .borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .onChange((value: string): void => {
          this.caseInput = value;
        })
      Row({ space: 8 }) {
        Button(this.busy ? '处理中…' : '规划并执行')
          .fontSize(14)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.QUANTUM_BLUE)
          .borderRadius(14)
          .height(40)
          .enabled(!this.busy)
          .onClick((): void => {
            void this.planAndRun();
          })
        Button('示例')
          .fontSize(13)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor('#FFFFFF')
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .borderRadius(14)
          .height(40)
          .enabled(!this.busy)
          .onClick((): void => {
            this.inputText = EXAMPLE_TEXT;
          })
        Button('用这句话编排')
          .fontSize(13)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor('#FFFFFF')
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .borderRadius(14)
          .height(40)
          .enabled(!this.busy)
          .onClick((): void => {
            this.dispatchFromVoice();
          })
      }
      .width('100%')

      if (this.planError.length > 0) {
        Column({ space: 6 }) {
          Text(`规划失败：${this.planError}`)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .maxLines(4)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          if (this.planRouteMissing) {
            Text('规划接口不可用（HTTP 404/405）：后端可能尚未集成 /autopilot/plan。可点击下方按钮直接调用 /autopilot/run（不带 steps，由后端自行规划）。')
              .fontSize(10)
              .fontColor(Theme.WARNING)
              .width('100%')
              .maxLines(4)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          Button(this.busy ? '执行中…' : '直接执行（后端自行规划）')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(Theme.ACCENT_PURPLE)
            .borderRadius(12)
            .height(38)
            .enabled(!this.busy)
            .onClick((): void => {
              void this.directRun();
            })
        }
        .width('100%')
        .padding(9)
        .backgroundColor('rgba(239,68,68,0.06)')
        .borderRadius(12)
        .border({ width: 1, color: 'rgba(239,68,68,0.22)' })
      }

      if (this.phase.length > 0) {
        Text(this.phase)
          .fontSize(11)
          .fontColor(this.errorText.length > 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(4)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.errorText.length > 0) {
        Text(this.errorText)
          .fontSize(11.5)
          .fontColor(Theme.ERROR)
          .width('100%')
          .padding(8)
          .backgroundColor('rgba(239,68,68,0.08)')
          .borderRadius(10)
          .border({ width: 1, color: 'rgba(239,68,68,0.25)' })
          .maxLines(6)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .width('100%')
    .padding(12)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(18)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  planCard() {
    Column({ space: 6 }) {
      Row({ space: 6 }) {
        Text(`规划结果（${this.planTool} · ${this.planSteps.length} 步）`)
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        if (this.planRequiresReview) {
          Text('须人工复核')
            .fontSize(10)
            .fontColor(Theme.WARNING)
            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .backgroundColor('rgba(245,158,11,0.16)')
            .borderRadius(8)
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      if (this.planSummary.length > 0) {
        Text(this.planSummary)
          .fontSize(11.5)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
      }
      if (this.planSteps.length === 0) {
        Text('规划未返回步骤：可直接调用 /autopilot/run（不带 steps，由后端自行规划）。')
          .fontSize(11)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      } else {
        ForEach(this.planSteps, (s: PlanStep, index: number) => {
          Column({ space: 2 }) {
            Row({ space: 6 }) {
              Text(`#${s.step}`)
                .fontSize(11)
                .fontWeight(FontWeight.Bold)
                .fontColor(Theme.QUANTUM_BLUE)
              Text(s.label)
                .fontSize(12.5)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
                .layoutWeight(1)
              if (s.capability.length > 0) {
                Text(s.capability)
                  .fontSize(9.5)
                  .fontColor(Theme.TEXT_SECONDARY)
                  .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                  .backgroundColor('rgba(15,23,42,0.05)')
                  .borderRadius(6)
              }
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)
            if (s.reason.length > 0) {
              Text(`理由：${s.reason}`)
                .fontSize(10.5)
                .fontColor(Theme.TEXT_SECONDARY)
                .width('100%')
            }
          }
          .width('100%')
          .padding(8)
          .backgroundColor('#FFFFFF')
          .borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }, (s: PlanStep, index: number): string => `${index}_${s.step}_${s.capability}`)
      }
      if (this.planWarnings.length > 0) {
        Text(`规划警告：${this.planWarnings.join('；')}`)
          .fontSize(10.5)
          .fontColor(Theme.WARNING)
          .width('100%')
      }
    }
    .width('100%')
    .padding(12)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(18)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  runCard() {
    Column({ space: 8 }) {
      Row({ space: 6 }) {
        Text('执行结果')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        Text(`总体：${this.runOverall}（${overallLabel(this.runOverall)}）`)
          .fontSize(11)
          .fontWeight(FontWeight.Bold)
          .fontColor(overallColor(this.runOverall))
          .padding({ left: 7, right: 7, top: 2, bottom: 2 })
          .backgroundColor('rgba(15,23,42,0.05)')
          .borderRadius(8)
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
        Text(this.aiSummaryUsed ? 'AI 总结：已使用' : 'AI 总结：未使用')
          .fontSize(10)
          .fontColor(this.aiSummaryUsed ? Theme.SUCCESS : Theme.TEXT_SECONDARY)
          .padding({ left: 7, right: 7, top: 2, bottom: 2 })
          .backgroundColor('rgba(15,23,42,0.04)')
          .borderRadius(8)
          .margin({ right: 6, bottom: 4 })
        Text(this.audited ? '审计留痕：是' : '审计留痕：否')
          .fontSize(10)
          .fontColor(this.audited ? Theme.SUCCESS : Theme.TEXT_SECONDARY)
          .padding({ left: 7, right: 7, top: 2, bottom: 2 })
          .backgroundColor('rgba(15,23,42,0.04)')
          .borderRadius(8)
          .margin({ right: 6, bottom: 4 })
        Text(this.runRequiresReview ? '须人工复核' : '无须人工复核标记')
          .fontSize(10)
          .fontColor(this.runRequiresReview ? Theme.WARNING : Theme.TEXT_SECONDARY)
          .padding({ left: 7, right: 7, top: 2, bottom: 2 })
          .backgroundColor('rgba(15,23,42,0.04)')
          .borderRadius(8)
          .margin({ right: 6, bottom: 4 })
      }
      .width('100%')

      if (this.runText.length > 0) {
        Text(this.runText)
          .fontSize(11.5)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
      }

      Text(`步骤执行情况（${this.runSteps.length} 步）`)
        .fontSize(11.5)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
      if (this.runSteps.length === 0) {
        Text('后端未返回步骤明细。')
          .fontSize(11)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      }
      ForEach(this.runSteps, (s: RunStep, index: number) => {
        Column({ space: 3 }) {
          Row({ space: 6 }) {
            Text(`${s.status} · ${stepStatusLabel(s.status)}`)
              .fontSize(10)
              .fontWeight(FontWeight.Bold)
              .fontColor(stepStatusColor(s.status))
              .padding({ left: 6, right: 6, top: 1, bottom: 1 })
              .backgroundColor('rgba(15,23,42,0.04)')
              .borderRadius(7)
            Text(`#${s.step}`)
              .fontSize(11)
              .fontWeight(FontWeight.Bold)
              .fontColor(Theme.QUANTUM_BLUE)
            Text(s.label)
              .fontSize(12.5)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .layoutWeight(1)
            Text(`耗时 ${s.elapsedMs} ms`)
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)
          if (s.capability.length > 0) {
            Text(s.capability)
              .fontSize(9.5)
              .fontColor(Theme.TEXT_SECONDARY)
              .width('100%')
          }
          if (s.resultExcerpt.length > 0) {
            Text(s.resultExcerpt)
              .fontSize(11.5)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
              .maxLines(8)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          if (s.errorCode.length > 0) {
            Text(`错误码：${s.errorCode}`)
              .fontSize(10.5)
              .fontColor(Theme.ERROR)
              .width('100%')
          }
          if (s.citations.length > 0) {
            ForEach(s.citations, (c: RunCitation) => {
              Text(`引用 [${c.type}] ${c.title}（${c.refId}）${c.snippet.length > 0 ? '：' + c.snippet : ''}`)
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
                .width('100%')
                .maxLines(3)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
            }, (c: RunCitation): string => `${c.refId}_${c.type}`)
          }
        }
        .width('100%')
        .padding(8)
        .backgroundColor('#FFFFFF')
        .borderRadius(10)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }, (s: RunStep, index: number): string => `${index}_${s.step}_${s.status}_${s.elapsedMs}`)

      if (this.runReport.length > 0) {
        Text('执行报告（report）')
          .fontSize(11.5)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
        Text(this.runReport)
          .fontSize(12)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
          .padding(9)
          .backgroundColor('#FFFFFF')
          .borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
      }
      if (this.runHighlights.length > 0) {
        Text('要点（highlights）')
          .fontSize(11.5)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
        ForEach(this.runHighlights, (h: string, index: number) => {
          Text(`• ${h}`)
            .fontSize(11.5)
            .fontColor(Theme.TEXT_PRIMARY)
            .width('100%')
        }, (h: string, index: number): string => `hl_${index}_${h}`)
      }
      if (this.runNextActions.length > 0) {
        Text('下一步建议（next_actions）')
          .fontSize(11.5)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
        ForEach(this.runNextActions, (a: string, index: number) => {
          Text(`• ${a}`)
            .fontSize(11.5)
            .fontColor(Theme.TEXT_PRIMARY)
            .width('100%')
        }, (a: string, index: number): string => `na_${index}_${a}`)
      }
      if (this.runWarnings.length > 0) {
        Text(`执行警告：${this.runWarnings.join('；')}`)
          .fontSize(10.5)
          .fontColor(Theme.WARNING)
          .width('100%')
      }
      if (this.spokenText.length > 0) {
        Text(`语音播报文本（全双工实时语音 · 非 TTS）：${this.spokenText}`)
          .fontSize(10.5)
          .fontColor(this.speakError.length > 0 ? Theme.ERROR : Theme.SUCCESS)
          .width('100%')
          .padding(8)
          .backgroundColor('rgba(6,182,212,0.08)')
          .borderRadius(10)
          .border({ width: 1, color: 'rgba(6,182,212,0.25)' })
          .maxLines(5)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.speakError.length > 0) {
        Text(`语音播报失败：${this.speakError}`)
          .fontSize(11)
          .fontColor(Theme.ERROR)
          .width('100%')
          .maxLines(4)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.runRequiresReview) {
        Text(REVIEW_LINE)
          .fontSize(10)
          .fontColor(Theme.WARNING)
          .width('100%')
          .padding({ top: 2 })
      }
    }
    .width('100%')
    .padding(12)
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(18)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .shadow({ radius: 12, color: Theme.SHADOW, offsetY: 4 })
  }

  build() {
    Column({ space: 10 }) {
      this.topBar()

      Scroll() {
        Column({ space: 12 }) {
          this.voiceCard()
          this.inputCard()

          if (this.planSteps.length > 0 || this.planSummary.length > 0 || this.planWarnings.length > 0) {
            this.planCard()
          }

          if (this.hasRun) {
            this.runCard()
          } else if (!this.busy && this.planError.length === 0) {
            Text('尚无执行结果：输入一句话（或语音说出）后点击「规划并执行」；将依次调用 /autopilot/plan 与 /autopilot/run，完成后以全双工实时语音播报 report。')
              .fontSize(11)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
              .padding(12)
              .backgroundColor(Theme.GLASS_CARD)
              .borderRadius(14)
              .border({ width: 1, color: Theme.GLASS_BORDER })
          }

          if (this.busy) {
            Row({ space: 8 }) {
              LoadingProgress()
                .width(18)
                .height(18)
                .color(Theme.QUANTUM_BLUE)
              Text(this.phase.length > 0 ? this.phase : '处理中…')
                .fontSize(11)
                .fontColor(Theme.TEXT_SECONDARY)
                .layoutWeight(1)
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)
          }

          Text('固定提示：Auto-Pilot 规划与执行结果由 AI 辅助生成并基于本案真实数据；语音为豆包全双工实时语音（非 TTS）；所有结果仅作办案辅助，须办案人员人工复核。')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
            .textAlign(TextAlign.Center)
            .padding({ top: 2, bottom: 16 })
        }
        .width('100%')
      }
      .layoutWeight(1)
      .scrollBar(BarState.Auto)
    }
    .width('100%')
    .height('100%')
    .padding({ left: 14, right: 14, top: 10, bottom: 10 })
    .backgroundColor(Theme.BG_DEEP)
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
  }
}
