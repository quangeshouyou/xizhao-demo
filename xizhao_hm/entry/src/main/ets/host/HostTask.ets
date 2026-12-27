// 犀照鸿蒙电脑版 · 蜂群规划与任务执行（host.plan / host.run / host.task.* / 五专家）
// 规划：本地规则 + 可选大模型（AiJsonSimple，经 NAPI hostAiJson）；无 LLM 或失败时如实标注 rule / rule_fallback。
// 执行：单调度队列顺序执行，步骤前后截图与指纹差异验证，失败重试 1 次，支持暂停/恢复/取消/急停/确认/编辑/重放/重跑/导出。
import xizhao from 'libxizhao.so';
import { fileIo } from '@kit.CoreFileKit';
import { HostStore } from './HostStore';
import { HostSense, ShotResult } from './HostSense';
import { HostControl, ActOutcome, classifyShell, isKnownApp, appBundleOf } from './HostControl';
import {
  HostConfig, HostTask, TaskStep, HostPermission,
  rec, gStr, gNum, gBool, gObj, gArr, gStrList, parseRec, nowStr, nowMs, clipStr, clipUtf8,
  genId, errMsg, toJson, mk1, mk2, mk3, mk4, mk5
} from './HostTypes';

/* ---------------- 共享风险与只读判定 ---------------- */
export interface OpRisk {
  lvl: number;      // 0 low, 1 medium, 2 high, 3 blocked
  risk: string;     // low/medium/high/blocked
  reason: string;
  unsupported: boolean; // 未知/不支持的操作
}

export function calcOpRisk(opIn: string, args: Record<string, Object> | null,
  pathAllowed: (p: string) => boolean): OpRisk {
  const op: string = opIn || '';
  const a: Record<string, Object> = args ? args : rec();
  let lvl: number = 0;
  let rn: string = 'low';
  let reason: string = '';
  let unsupported: boolean = false;
  const lowOps: string[] = ['move', 'click', 'double_click', 'right_click', 'drag', 'scroll', 'type', 'key',
    'hotkey', 'wait', 'screenshot', 'window_list', 'window_state', 'clipboard_get', 'volume_get', 'window_wait',
    'capabilities', 'input_auth_status', 'input_authorize', 'input_revoke'];
  const medOps: string[] = ['window_activate', 'window_minimize', 'window_restore', 'window_maximize',
    'window_move', 'window_resize', 'window_arrange', 'window_minimize_others',
    'window_minimize_all_except_self', 'clipboard_set', 'volume_set', 'volume_up', 'volume_down', 'mute',
    'media', 'open_url', 'notification', 'notify'];
  if (lowOps.indexOf(op) >= 0) {
    lvl = 0;
    rn = 'low';
  } else if (medOps.indexOf(op) >= 0) {
    lvl = 1;
    rn = 'medium';
  } else if (op === 'find_file') {
    lvl = gBool(a, 'open', false) ? 1 : 0;
    rn = lvl === 1 ? 'medium' : 'low';
  } else if (op === 'open_latest') {
    lvl = gBool(a, 'open', true) ? 1 : 0;
    rn = lvl === 1 ? 'medium' : 'low';
  } else if (op === 'open_app') {
    const app: string = gStr(a, 'app');
    const path: string = gStr(a, 'path', gStr(a, 'bundle'));
    if (path.length > 0 && app.length === 0) {
      const okPath: boolean = pathAllowed(path);
      if (isSensitivePath(path)) {
        lvl = 3;
        rn = 'blocked';
        reason = '路径属于敏感/系统目录，禁止启动';
      } else if (!okPath) {
        lvl = 2;
        rn = 'high';
        reason = '启动允许目录之外的路径需确认';
      } else {
        lvl = 1;
        rn = 'medium';
      }
    } else if (!isKnownApp(app)) {
      lvl = 3;
      rn = 'blocked';
      reason = '未在白名单内的应用：' + (app.length > 0 ? app : '(空)');
    } else {
      lvl = 1;
      rn = 'medium';
    }
  } else if (op === 'open_path') {
    const path: string = gStr(a, 'path');
    if (path.length === 0) {
      lvl = 3;
      rn = 'blocked';
      reason = '缺少路径';
    } else if (isSensitivePath(path)) {
      lvl = 3;
      rn = 'blocked';
      reason = '路径属于敏感/系统目录，禁止打开';
    } else if (!pathAllowed(path)) {
      lvl = 2;
      rn = 'high';
      reason = '打开允许目录之外的路径需确认';
    } else {
      lvl = 1;
      rn = 'medium';
    }
  } else if (op === 'window_close') {
    lvl = 2;
    rn = 'high';
  } else if (op === 'shell') {
    const cls: Record<string, Object> = classifyShell(gStr(a, 'cmd'));
    const c: number = gNum(cls, 'cls', -1);
    if (c < 0) {
      lvl = 3;
      rn = 'blocked';
      reason = gStr(cls, 'reason', '命令被拒绝');
    } else if (c === 0) {
      lvl = 0;
      rn = 'low';
    } else {
      lvl = 2;
      rn = 'high';
      reason = '非只读 Shell 命令需管理员在完全模式下确认';
    }
  } else {
    lvl = 3;
    rn = 'blocked';
    reason = '不支持的操作：' + op;
    unsupported = true;
  }
  return { lvl: lvl, risk: rn, reason: reason, unsupported: unsupported };
}

export function isSensitivePath(p: string): boolean {
  const s: string = (p || '').replace(/\\/g, '/').toLowerCase();
  if (s.indexOf('/.ssh') >= 0 || s.indexOf('id_rsa') >= 0 || s.indexOf('.pem') >= 0 ||
    s.indexOf('.key') >= 0 || s.indexOf('.pfx') >= 0 || s.indexOf('.kdbx') >= 0 ||
    s.indexOf('.env') >= 0 || s.indexOf('password') >= 0 || s.indexOf('credential') >= 0 ||
    s.indexOf('secret') >= 0 || s.indexOf('/system/') >= 0 || s.indexOf('/etc/') >= 0 ||
    s.indexOf('/data/service/') >= 0 || s.indexOf('cookies') >= 0 || s.indexOf('login data') >= 0) {
    return true;
  }
  return false;
}

export function opIsReadOnly(op: string, args: Record<string, Object> | null): boolean {
  const a: Record<string, Object> = args ? args : rec();
  if (op === 'screenshot' || op === 'window_list' || op === 'window_state' || op === 'clipboard_get' ||
    op === 'volume_get' || op === 'window_wait' || op === 'wait' || op === 'capabilities' ||
    op === 'input_auth_status') {
    return true;
  }
  if (op === 'find_file') {
    return !gBool(a, 'open', false);
  }
  if (op === 'shell') {
    const cls: Record<string, Object> = classifyShell(gStr(a, 'cmd'));
    return gNum(cls, 'cls', -1) === 0;
  }
  return false;
}

/* ---------------- 结果结构 ---------------- */
export interface HostOutcome {
  ok: boolean;
  code: string;
  message: string;
  risk: string;
  result: Record<string, Object>;
  evidence: Record<string, Object>;
  need_confirm: boolean;
  confirm_token: string;
}

export function outOk(message: string, result: Record<string, Object>, risk: string = 'low',
  evidence?: Record<string, Object>): HostOutcome {
  return {
    ok: true, code: 'OK', message: message, risk: risk, result: result,
    evidence: evidence ? evidence : rec(), need_confirm: false, confirm_token: ''
  };
}

export function outErr(code: string, message: string, risk: string = 'low',
  extra?: Record<string, Object>): HostOutcome {
  return {
    ok: false, code: code, message: message, risk: risk, result: extra ? extra : rec(),
    evidence: rec(), need_confirm: false, confirm_token: ''
  };
}

/** 操作执行上下文（取消/等待检查回调） */
export interface ExecCtx {
  taskId: string;
  actor: string;
  role: string;
  effective: string;
  isCancelled?: () => boolean;
  sleepAbort?: (ms: number) => Promise<string>;
}

/** 任务引擎依赖的宿主能力（由 HostBridge 实现） */
export interface HostOps {
  sense: HostSense;
  control: HostControl;
  store: HostStore;
  getConfig(): HostConfig;
  getEffective(): string;
  execOp(op: string, args: Record<string, Object>, ctx: ExecCtx): Promise<Record<string, Object>>;
  captureBrief(actor: string, taskId: string): Promise<Record<string, Object>>;
  auditEvent(actor: string, role: string, action: string, op: string, taskId: string, detail: string,
    risk: string): void;
  pushEvent(name: string, payload: Record<string, Object>): void;
}

interface TaskRuntime {
  cancelled: boolean;
  paused: boolean;
}

interface PlanStepSeed {
  title: string;
  op: string;
  args: Record<string, Object>;
  verify: Record<string, Object>;
}

function sleep(ms: number): Promise<void> {
  return new Promise<void>((resolve: () => void) => {
    setTimeout(resolve, ms);
  });
}

function pad2(n: number): string {
  return n < 10 ? '0' + n.toString() : n.toString();
}

export class HostTaskEngine {
  private ops: HostOps;
  private runtime: Map<string, TaskRuntime> = new Map<string, TaskRuntime>();
  private schedulerRunning: boolean = false;
  private schedulerPending: boolean = false;

  constructor(ops: HostOps) {
    this.ops = ops;
  }

  private getRt(id: string): TaskRuntime {
    let rt: TaskRuntime | undefined = this.runtime.get(id);
    if (rt === undefined) {
      rt = { cancelled: false, paused: false };
      this.runtime.set(id, rt);
    }
    return rt;
  }

  /* ================================================================== */
  /* 蜂群规划                                                            */
  /* ================================================================== */
  async plan(goalIn: string, useLlm: boolean, actor: string, role: string,
    effective: string): Promise<HostOutcome> {
    const tAll: number = nowMs();
    const goal: string = (goalIn || '').trim();
    if (goal.length === 0) {
      return outErr('E_BAD_ARGS', '缺少 goal（自然语言目标为空）', 'low');
    }
    const maxSteps: number = this.ops.getConfig().max_steps;
    const warnings: string[] = [];
    let experts: Record<string, Object>[] = [];
    let plannerName: string = 'rule';

    // 感知专家：轻量感知当前窗口/显示器/应用
    const tSensor: number = nowMs();
    let perception: Record<string, Object> = rec();
    try {
      const wl: Record<string, Object> = await this.ops.sense.listWindows(false);
      const fg: Record<string, Object> = gObj(wl, 'foreground') ? gObj(wl, 'foreground') as Record<string, Object> : rec();
      const arr: Object[] | null = gArr(wl, 'items');
      const apps: string[] = [];
      if (arr) {
        for (let i = 0; i < arr.length && apps.length < 20; i++) {
          const it: Record<string, Object> = arr[i] as Record<string, Object>;
          const pn: string = gStr(it, 'process', gStr(it, 'bundleName'));
          if (pn.length > 0 && apps.indexOf(pn) < 0) {
            apps.push(pn);
          }
        }
      }
      perception['foreground'] = fg;
      perception['monitors'] = this.ops.sense.getMonitors();
      perception['apps'] = apps;
      perception['window_count'] = gNum(wl, 'count');
      perception['screen'] = this.ops.sense.getScreenInfo();
    } catch (e) {
      perception['error'] = errMsg(e);
      warnings.push('感知专家：读取窗口信息失败：' + errMsg(e));
    }
    const sensorMs: number = nowMs() - tSensor;

    // 规划专家：本地规则
    const tPlan: number = nowMs();
    const dangerReason: string = detectDanger(goal);
    let seeds: PlanStepSeed[] = [];
    if (dangerReason.length > 0) {
      warnings.push('安全审查：目标包含危险/破坏性操作（' + dangerReason + '），已拒绝生成可执行步骤');
      const expertsBlocked: Record<string, Object>[] = [];
      expertsBlocked.push(mk4('role', 'planner', 'status', 'ok', 'elapsed_ms', nowMs() - tPlan, 'summary', '危险目标直接拒绝，不生成步骤'));
      expertsBlocked.push(mk4('role', 'sensor', 'status', 'ok', 'elapsed_ms', sensorMs, 'summary', '已采集感知上下文'));
      expertsBlocked.push(mk4('role', 'executor', 'status', 'ok', 'elapsed_ms', 0, 'summary', '无可执行步骤'));
      expertsBlocked.push(mk4('role', 'verifier', 'status', 'ok', 'elapsed_ms', 0, 'summary', '无可执行步骤'));
      expertsBlocked.push(mk4('role', 'safety', 'status', 'ok', 'elapsed_ms', 1, 'summary', '风险等级 blocked：' + dangerReason));
      const planBlocked: Record<string, Object> = rec();
      planBlocked['goal'] = goal;
      planBlocked['summary'] = '目标涉及危险操作，已拦截：' + dangerReason;
      planBlocked['planner'] = 'rule';
      planBlocked['risk'] = 'blocked';
      planBlocked['needs_confirm'] = false;
      planBlocked['warnings'] = warnings;
      planBlocked['perception'] = perception;
      planBlocked['experts'] = expertsBlocked;
      planBlocked['steps'] = [];
      return outOk('安全审查拦截：' + dangerReason, planBlocked, 'blocked');
    }
    try {
      seeds = this.rulePlan(goal);
    } catch (e2) {
      warnings.push('本地规则规划异常：' + errMsg(e2));
      seeds = [];
    }
    const ruleStepCount: number = seeds.length;

    // 可选 LLM 规划：仅在 use_llm 且已配置大模型时调用；失败回退本地规则
    if (useLlm) {
      let aiOk: boolean = false;
      try {
        aiOk = xizhao.hostAiAvailable() !== 0;
      } catch (e3) {
        aiOk = false;
      }
      if (!aiOk) {
        warnings.push('规划专家：未配置大模型（DeepSeek），使用本地规则规划');
        plannerName = ruleStepCount > 0 ? 'rule' : 'rule_fallback';
      } else {
        try {
          const sys: string = '你是 HarmonyOS 电脑的桌面操控规划器。只输出 JSON 对象，不要输出解释。格式：' +
            '{"summary":"一句话总结","steps":[{"title":"步骤标题","op":"操作","args":{}}]}。' +
            '可用 op：move,click,double_click,right_click,drag,scroll,type,key,hotkey,wait,screenshot,' +
            'window_list,window_state,clipboard_get,clipboard_set,volume_get,volume_set,volume_up,volume_down,' +
            'mute,media,window_activate,window_minimize,window_restore,window_maximize,window_move,window_resize,' +
            'open_app,open_path,open_url,find_file,open_latest,window_wait,window_close,shell。' +
            '坐标/文本/按键等参数放在 args 中；禁止删除/格式化/关机/杀进程等危险操作；最多 ' + maxSteps.toString() + ' 步。';
          const user: string = '平台：HarmonyOS 电脑（鸿蒙 2in1）。目标：' + goal +
            '\n本地规则初稿步骤数：' + ruleStepCount.toString();
          const raw: string = await xizhao.hostAiJson(sys, user);
          if (raw.startsWith('ERR:')) {
            warnings.push('规划专家：大模型调用失败，回退本地规则（' + clipStr(raw, 120) + '）');
            plannerName = ruleStepCount > 0 ? 'rule' : 'rule_fallback';
          } else {
            const llmPlan: Record<string, Object> = parseRec(extractJsonObject(raw));
            const llmSteps: Object[] | null = gArr(llmPlan, 'steps');
            const converted: PlanStepSeed[] = [];
            if (llmSteps) {
              for (let i = 0; i < llmSteps.length && converted.length < maxSteps; i++) {
                const so: Record<string, Object> = llmSteps[i] as Record<string, Object>;
                const op: string = gStr(so, 'op');
                if (op.length === 0) {
                  continue;
                }
                const args: Record<string, Object> = gObj(so, 'args') ? gObj(so, 'args') as Record<string, Object> : rec();
                const risk: OpRisk = calcOpRisk(op, args, (p: string): boolean => this.ops.control.isPathAllowed(p));
                if (risk.lvl >= 3) {
                  warnings.push('规划专家：忽略大模型给出的不安全/未知步骤 op=' + op + '（' + risk.reason + '）');
                  continue;
                }
                const title: string = gStr(so, 'title', op);
                converted.push({
                  title: title, op: op, args: args,
                  verify: makeVerify(op, args)
                });
              }
            }
            if (converted.length > 0) {
              seeds = converted;
              plannerName = 'llm';
            } else {
              warnings.push('规划专家：大模型未返回有效步骤，回退本地规则');
              plannerName = ruleStepCount > 0 ? 'rule' : 'rule_fallback';
            }
          }
        } catch (e4) {
          warnings.push('规划专家：大模型规划异常，回退本地规则（' + errMsg(e4) + '）');
          plannerName = ruleStepCount > 0 ? 'rule' : 'rule_fallback';
        }
      }
    } else if (ruleStepCount === 0) {
      plannerName = 'rule_fallback';
    }
    const plannerMs: number = nowMs() - tPlan;

    if (seeds.length === 0) {
      warnings.push('未能从目标中识别出可执行的桌面操作（可尝试：“打开浏览器访问 https://…”、“打开计算器然后等待 1 秒”、“截图保存到 tests”、“音量调到 30”等）');
    }
    if (seeds.length > maxSteps) {
      warnings.push('步骤数超过上限 ' + maxSteps.toString() + '，已截断');
      seeds = seeds.slice(0, maxSteps);
    }

    // 执行专家：校验/补全参数
    const tExec: number = nowMs();
    const steps: Record<string, Object>[] = [];
    const executorNotes: string[] = [];
    let overallLvl: number = 0;
    let needsConfirm: boolean = false;
    for (let i = 0; i < seeds.length; i++) {
      const sd: PlanStepSeed = seeds[i];
      const argObj: Record<string, Object> = rec();
      // 复制参数并补全 op
      const keys: string[] = Object.keys(sd.args);
      for (let k = 0; k < keys.length; k++) {
        argObj[keys[k]] = sd.args[keys[k]];
      }
      argObj['op'] = sd.op;
      const riskInfo: OpRisk = calcOpRisk(sd.op, argObj, (p: string): boolean => this.ops.control.isPathAllowed(p));
      if (riskInfo.lvl > overallLvl) {
        overallLvl = riskInfo.lvl;
      }
      if (riskInfo.lvl === 2) {
        needsConfirm = true;
      }
      if (riskInfo.lvl >= 1) {
        executorNotes.push('步骤' + (i + 1).toString() + ' ' + sd.op + ' 风险=' + riskInfo.risk);
      }
      const st: Record<string, Object> = rec();
      st['idx'] = i + 1;
      st['title'] = sd.title;
      st['tool'] = 'host.act';
      st['op'] = sd.op;
      st['args'] = argObj;
      st['risk'] = riskInfo.risk;
      st['confirm'] = riskInfo.lvl === 2 ? 'manual' : 'auto';
      st['blocked'] = riskInfo.lvl >= 3;
      st['verify'] = sd.verify;
      st['status'] = 'pending';
      steps.push(st);
      if (sd.op === 'shell') {
        warnings.push('步骤' + (i + 1).toString() + ' 为 Shell 命令：鸿蒙第三方应用沙箱无系统 Shell 执行接口，执行时将如实返回 E_UNSUPPORTED');
      }
      if (sd.op.startsWith('window_') && sd.op !== 'window_list' && sd.op !== 'window_state' && sd.op !== 'window_wait') {
        warnings.push('步骤' + (i + 1).toString() + ' 为窗口操作：鸿蒙第三方应用仅能操作本应用自身窗口，其他应用窗口返回 E_UNSUPPORTED');
      }
      if (sd.op === 'type' || sd.op === 'click' || sd.op === 'double_click' || sd.op === 'key' || sd.op === 'hotkey' || sd.op === 'drag' || sd.op === 'scroll') {
        warnings.push('步骤' + (i + 1).toString() + ' 为全局输入注入：首次使用需在系统弹窗中允许（host.act op="input_authorize"）；未授权时将如实失败，不会伪造成功');
      }
    }
    const execMs: number = nowMs() - tExec;

    // 验证专家
    const tVer: number = nowMs();
    let verCount: number = 0;
    for (let i = 0; i < steps.length; i++) {
      const v: Record<string, Object> = gObj(steps[i], 'verify') ? gObj(steps[i], 'verify') as Record<string, Object> : rec();
      if (gStr(v, 'type').length > 0) {
        verCount++;
      }
    }
    const verMs: number = nowMs() - tVer;

    // 安全审查专家
    const tSafe: number = nowMs();
    let riskName: string = 'low';
    if (overallLvl === 2) {
      riskName = 'high';
    } else if (overallLvl === 1) {
      riskName = 'medium';
    }
    const safeMs: number = nowMs() - tSafe;

    experts = [];
    experts.push(mk4('role', 'planner', 'status', plannerName === 'rule_fallback' ? 'fallback' : 'ok',
      'elapsed_ms', plannerMs, 'summary', plannerName === 'llm' ? '大模型规划' : (plannerName === 'rule' ? '本地规则规划' : '规则未覆盖，回退')));
    const fgForExp: Record<string, Object> = gObj(perception, 'foreground') ? gObj(perception, 'foreground') as Record<string, Object> : rec();
    experts.push(mk4('role', 'sensor', 'status', 'ok', 'elapsed_ms', sensorMs,
      'summary', '窗口 ' + gNum(perception, 'window_count').toString() + ' 个；前台：' + gStr(fgForExp, 'title', '未知')));
    experts.push(mk4('role', 'executor', 'status', 'ok', 'elapsed_ms', execMs,
      'summary', steps.length.toString() + ' 步参数已校验/补全' + (executorNotes.length > 0 ? '；' + executorNotes.join('；') : '')));
    experts.push(mk4('role', 'verifier', 'status', 'ok', 'elapsed_ms', verMs,
      'summary', '已为 ' + verCount.toString() + ' 步附加前后截图与状态验证规格'));
    experts.push(mk4('role', 'safety', 'status', 'ok', 'elapsed_ms', safeMs,
      'summary', '整体风险 ' + riskName + (needsConfirm ? '；存在高风险步骤，执行前需确认' : '；无需二次确认')));

    const summary: string = '共 ' + steps.length.toString() + ' 步：' +
      clipStr(seeds.map((s: PlanStepSeed): string => s.title).join(' → '), 200);

    const plan: Record<string, Object> = rec();
    plan['goal'] = goal;
    plan['summary'] = summary;
    plan['planner'] = plannerName;
    plan['risk'] = riskName;
    plan['needs_confirm'] = needsConfirm;
    plan['warnings'] = warnings;
    plan['perception'] = perception;
    plan['experts'] = experts;
    plan['steps'] = steps;
    plan['elapsed_ms'] = nowMs() - tAll;
    return outOk('已生成计划（' + steps.length.toString() + ' 步）', plan, riskName);
  }

  /* ---------------- 本地规则规划 ---------------- */
  private rulePlan(goal: string): PlanStepSeed[] {
    const seeds: PlanStepSeed[] = [];
    const segs: string[] = splitSegments(goal);
    for (let i = 0; i < segs.length; i++) {
      const seg: string = segs[i].trim();
      if (seg.length === 0) {
        continue;
      }
      this.planSegment(seg, seeds);
    }
    return seeds;
  }

  private planSegment(segIn: string, seeds: PlanStepSeed[]): void {
    let seg: string = segIn.replace(/^[，,。.\s]+/, '').replace(/[。.\s]+$/, '');
    if (seg.length === 0) {
      return;
    }
    const low: string = seg.toLowerCase();

    // 0) 宿主输入注入授权 / 撤销 / 能力探测（鸿蒙端运行时用户授权流程）
    if (/^(授权|允许|开启)/.test(seg) && /(鼠键|鼠标|键盘|输入注入|全局操控|全局输入|控制电脑|操控电脑|操控屏幕|控制屏幕)/.test(seg)) {
      seeds.push(this.seed('授权鼠键输入注入（系统弹窗确认）', 'input_authorize', {}, makeVerify('input_authorize', {})));
      return;
    }
    if (/^(撤销|取消|收回)/.test(seg) && /(输入|注入|鼠键|操控).*(授权)?/.test(seg)) {
      seeds.push(this.seed('撤销鼠键输入注入授权', 'input_revoke', {}, makeVerify('input_revoke', {})));
      return;
    }
    if (/^(能力探测|探测能力|宿主能力|系统能力|有哪些能力|查看能力)/.test(seg) || (/探测/.test(seg) && /能力/.test(seg))) {
      seeds.push(this.seed('探测宿主能力', 'capabilities', {}, makeVerify('capabilities', {})));
      return;
    }

    // 1) 打开应用（可带 URL/搜索词/后续输入）
    const openMatch: RegExpMatchArray | null = seg.match(/^打开\s*(.+)$/);
    if (openMatch) {
      let rest: string = openMatch[1].trim();
      // 打开浏览器访问 url / 搜索词
      const browserM: RegExpMatchArray | null = rest.match(/^(浏览器|browser)(.*)$/i);
      if (browserM) {
        const after: string = (browserM[2] || '').trim();
        seeds.push(this.seed('打开浏览器', 'open_app', mk1('app', 'browser'), makeVerify('open_app', mk1('app', 'browser'))));
        const urlM: RegExpMatchArray | null = after.match(/(https?:\/\/[^\s，,]+)/i);
        if (urlM) {
          const u: string = urlM[1];
          seeds.push(this.seed('访问链接 ' + u, 'open_url', mk1('url', u), makeVerify('open_url', mk1('url', u))));
        } else {
          const q: string = after.replace(/^(访问|打开|搜索|查|去|并|然后|，|,|\s)+/, '').trim();
          if (q.length > 0) {
            const u2: string = 'https://www.bing.com/search?q=' + encodeURIComponent(q);
            seeds.push(this.seed('搜索「' + q + '」', 'open_url', mk1('url', u2), makeVerify('open_url', mk1('url', u2))));
          }
        }
        return;
      }
      // 打开应用 + 输入文本（同段多步）
      let appName: string = rest;
      let tail: string = '';
      const inputIdx: number = findFirst(rest, ['输入', '键入', '打字', '填写']);
      if (inputIdx > 0) {
        appName = rest.substring(0, inputIdx).trim();
        tail = rest.substring(inputIdx).trim();
      }
      const appKey: string = appName.replace(/应用|程序|软件|窗口|\s/g, '').trim();
      if (isKnownApp(appKey) || isKnownApp(appName)) {
        const useApp: string = isKnownApp(appKey) ? appKey : appName;
        const bundle: string = appBundleOf(useApp);
        seeds.push(this.seed('打开' + useApp, 'open_app', mk2('app', useApp, 'bundle', bundle),
          makeVerify('open_app', mk2('app', useApp, 'bundle', bundle))));
        if (tail.length > 0) {
          const txt: string = extractTextAfterVerb(tail);
          if (txt.length > 0) {
            seeds.push(this.seed('输入文本', 'type', mk1('text', txt), makeVerify('type', mk1('text', txt))));
          }
        }
        return;
      }
      // 打开路径 / 文件 / 文件夹
      const pathM: RegExpMatchArray | null = rest.match(/(\/[^\s，,]+|[A-Za-z]:\\[^\s，,]+)/);
      if (pathM) {
        const p: string = pathM[1];
        seeds.push(this.seed('打开路径 ' + p, 'open_path', mk1('path', p), makeVerify('open_path', mk1('path', p))));
        return;
      }
      // 打开链接
      const urlM2: RegExpMatchArray | null = rest.match(/(https?:\/\/[^\s，,]+)/i);
      if (urlM2) {
        const u: string = urlM2[1];
        seeds.push(this.seed('打开链接 ' + u, 'open_url', mk1('url', u), makeVerify('open_url', mk1('url', u))));
        return;
      }
      // 打开最新文件夹/文件
      if (rest.indexOf('最新') >= 0 && (rest.indexOf('文件') >= 0 || rest.indexOf('目录') >= 0 || rest.indexOf('照片') >= 0 || rest.indexOf('图片') >= 0)) {
        const kind: string = (rest.indexOf('文件') >= 0 && rest.indexOf('文件夹') < 0) ? 'file' : 'dir';
        seeds.push(this.seed('打开最新' + (kind === 'dir' ? '文件夹' : '文件'), 'open_latest',
          mk3('kind', kind, 'keywords', new Array<Object>(), 'open', true), makeVerify('open_latest', mk1('kind', kind))));
        return;
      }
    }

    // 2) 输入文本
    if (/^(输入|键入|打字|填写)/.test(seg)) {
      const txt: string = extractTextAfterVerb(seg);
      if (txt.length > 0) {
        seeds.push(this.seed('输入文本：' + clipStr(txt, 20), 'type', mk1('text', txt), makeVerify('type', mk1('text', txt))));
        return;
      }
    }

    // 3) 点击 / 双击 / 右键 / 移动 / 拖拽 / 滚动
    if (/^(双击)/.test(seg)) {
      const pt: number[] = extractPoints(seg);
      const args: Record<string, Object> = rec();
      args['op'] = 'double_click';
      if (pt.length >= 2) {
        args['x'] = pt[0];
        args['y'] = pt[1];
      }
      seeds.push(this.seed('双击' + (pt.length >= 2 ? ' (' + pt[0].toString() + ',' + pt[1].toString() + ')' : '当前位置'), 'double_click', args, makeVerify('double_click', args)));
      return;
    }
    if (/^(右键点击|右击|右键)/.test(seg)) {
      const pt: number[] = extractPoints(seg);
      const args: Record<string, Object> = rec();
      args['op'] = 'right_click';
      if (pt.length >= 2) {
        args['x'] = pt[0];
        args['y'] = pt[1];
      }
      seeds.push(this.seed('右键点击', 'right_click', args, makeVerify('right_click', args)));
      return;
    }
    if (/^(点击|单击|点一下)/.test(seg)) {
      const pt: number[] = extractPoints(seg);
      const args: Record<string, Object> = rec();
      args['op'] = 'click';
      if (pt.length >= 2) {
        args['x'] = pt[0];
        args['y'] = pt[1];
      }
      seeds.push(this.seed('点击' + (pt.length >= 2 ? ' (' + pt[0].toString() + ',' + pt[1].toString() + ')' : '当前位置'), 'click', args, makeVerify('click', args)));
      return;
    }
    if (/^(移动鼠标|鼠标移动到|移动指针|移动)/.test(seg)) {
      const pt: number[] = extractPoints(seg);
      if (pt.length >= 2) {
        seeds.push(this.seed('移动鼠标到 (' + pt[0].toString() + ',' + pt[1].toString() + ')', 'move',
          mk2('x', pt[0], 'y', pt[1]), makeVerify('move', mk2('x', pt[0], 'y', pt[1]))));
        return;
      }
    }
    if (/^(拖拽|拖动|拖)/.test(seg)) {
      const pt: number[] = extractPoints(seg);
      if (pt.length >= 4) {
        const args: Record<string, Object> = rec();
        args['from'] = mk2('x', pt[0], 'y', pt[1]) as Record<string, Object>;
        args['to'] = mk2('x', pt[2], 'y', pt[3]);
        seeds.push(this.seed('拖拽 (' + pt[0].toString() + ',' + pt[1].toString() + ') → (' + pt[2].toString() + ',' + pt[3].toString() + ')',
          'drag', args, makeVerify('drag', args)));
        return;
      }
    }
    if (/滚动/.test(seg)) {
      let dy: number = 3;
      const numM: RegExpMatchArray | null = seg.match(/(\d+)/);
      if (numM) {
        dy = parseInt(numM[1], 10);
      }
      if (/向下|下滚|下滑|往下/.test(seg)) {
        dy = -Math.abs(dy);
      } else if (/向上|上滚|上滑|往上/.test(seg)) {
        dy = Math.abs(dy);
      }
      seeds.push(this.seed('滚动 dy=' + dy.toString(), 'scroll', mk2('dy', dy, 'dx', 0), makeVerify('scroll', mk1('dy', dy))));
      return;
    }

    // 4) 按键 / 组合键
    const keyM: RegExpMatchArray | null = seg.match(/^(按(?:下)?键?|敲)\s*(.+)$/);
    if (keyM) {
      let k: string = keyM[2].replace(/键|按键|一下|\s/g, '').trim();
      k = k.replace(/[「」“”"']/g, '');
      if (/^ctrl\+/i.test(k) || k.indexOf('+') > 0) {
        seeds.push(this.seed('组合键 ' + k, 'hotkey', mk1('keys', k), makeVerify('hotkey', mk1('keys', k))));
      } else if (k.length > 0) {
        seeds.push(this.seed('按键 ' + k, 'key', mk1('key', k), makeVerify('key', mk1('key', k))));
      }
      return;
    }
    const hotM: RegExpMatchArray | null = seg.match(/^(ctrl|alt|shift|win|meta)\s*\+\s*(\S+)/i);
    if (hotM) {
      const combo: string = (hotM[1] + '+' + hotM[2]).toLowerCase();
      seeds.push(this.seed('组合键 ' + combo, 'hotkey', mk1('keys', combo), makeVerify('hotkey', mk1('keys', combo))));
      return;
    }

    // 5) 截图
    if (/截图|截屏|屏幕快照/.test(seg) && seg.length <= 40) {
      const args: Record<string, Object> = rec();
      args['scope'] = 'full';
      const saveM: RegExpMatchArray | null = seg.match(/保存(?:到|至|在)?\s*([^\s，,。]+)?/);
      if (saveM) {
        let dir: string = (saveM[1] || '').replace(/目录|文件夹/g, '').trim();
        if (dir.length === 0) {
          dir = 'tests';
        }
        args['save'] = dir;
      }
      const nameM: RegExpMatchArray | null = seg.match(/(?:命名|文件名|名字)(?:为|叫)?\s*([^\s，,。]+)/);
      if (nameM) {
        args['name'] = nameM[1];
      }
      seeds.push(this.seed('截图保存', 'screenshot', args, makeVerify('screenshot', args)));
      return;
    }

    // 6) 音量
    if (/取消静音|解除静音/.test(seg)) {
      seeds.push(this.seed('取消静音', 'mute', mk1('mute', false), makeVerify('mute', mk1('mute', false))));
      return;
    }
    if (/静音/.test(seg)) {
      seeds.push(this.seed('静音', 'mute', mk1('mute', true), makeVerify('mute', mk1('mute', true))));
      return;
    }
    const volSetM: RegExpMatchArray | null = seg.match(/音量.*?(\d{1,3})\s*%?/);
    if (volSetM && /(调到|设为|设置为|设置成|到|调成)/.test(seg)) {
      const p: number = Math.max(0, Math.min(100, parseInt(volSetM[1], 10)));
      seeds.push(this.seed('音量调到 ' + p.toString() + '%', 'volume_set', mk1('percent', p), makeVerify('volume_set', mk1('percent', p))));
      return;
    }
    if (/音量.*(调高|增大|大一点|大点|加|提高)/.test(seg)) {
      const args: Record<string, Object> = rec();
      args['delta'] = 10;
      seeds.push(this.seed('音量调高 10%', 'volume_up', args, makeVerify('volume_up', args)));
      return;
    }
    if (/音量.*(调低|减小|小一点|小点|降低|减)/.test(seg)) {
      const args: Record<string, Object> = rec();
      args['delta'] = 10;
      seeds.push(this.seed('音量调低 10%', 'volume_down', args, makeVerify('volume_down', args)));
      return;
    }
    if (/音量/.test(seg)) {
      seeds.push(this.seed('查看音量', 'volume_get', rec(), makeVerify('volume_get', rec())));
      return;
    }

    // 7) 剪贴板
    if (/读取剪贴板|剪贴板内容|查看剪贴板/.test(seg)) {
      seeds.push(this.seed('读取剪贴板', 'clipboard_get', rec(), makeVerify('clipboard_get', rec())));
      return;
    }
    const clipM: RegExpMatchArray | null = seg.match(/^(?:把|将)?\s*(.+?)\s*(?:复制|拷贝)(?:到|进)?剪贴板$/);
    if (clipM) {
      const txt: string = cleanQuoted(clipM[1]);
      seeds.push(this.seed('复制到剪贴板', 'clipboard_set', mk1('text', txt), makeVerify('clipboard_set', mk1('length', txt.length))));
      return;
    }
    const clipM2: RegExpMatchArray | null = seg.match(/^复制\s*(.+)$/);
    if (clipM2) {
      const txt: string = cleanQuoted(clipM2[1]);
      seeds.push(this.seed('复制到剪贴板', 'clipboard_set', mk1('text', txt), makeVerify('clipboard_set', mk1('length', txt.length))));
      return;
    }

    // 8) 窗口操作
    if (/最小化(所有|其他|其它)|排列窗口/.test(seg)) {
      const args: Record<string, Object> = rec();
      args['mode'] = /最小化/.test(seg) ? 'minimize_others' : (/(横向|水平|并排)/.test(seg) ? 'tile_h' : (/(纵向|垂直)/.test(seg) ? 'tile_v' : 'cascade'));
      seeds.push(this.seed('排列窗口', 'window_arrange', args, makeVerify('window_arrange', args)));
      return;
    }
    if (/(最大化|最小化|还原|恢复|关闭).{0,6}(窗口|应用)?/.test(seg) && /(窗口|当前|记事本|浏览器|计算器|设置|微信|笔记|应用)/.test(seg) || /^(最大化|最小化|还原窗口|恢复窗口|关闭窗口|关闭当前窗口|关闭应用)/.test(seg)) {
      let op: string = '';
      let title: string = '';
      if (/最大化/.test(seg)) {
        op = 'window_maximize';
        title = '最大化窗口';
      } else if (/最小化/.test(seg)) {
        op = 'window_minimize';
        title = '最小化窗口';
      } else if (/还原|恢复/.test(seg)) {
        op = 'window_restore';
        title = '还原窗口';
      } else if (/关闭/.test(seg)) {
        op = 'window_close';
        title = '关闭窗口';
      }
      if (op.length > 0) {
        const args: Record<string, Object> = rec();
        const appM: RegExpMatchArray | null = seg.match(/(记事本|浏览器|计算器|设置|文件管理|笔记|微信|日历|时钟|音乐|相机)/);
        if (appM) {
          const b: string = appBundleOf(appM[1]);
          if (b.length > 0) {
            args['target'] = mk1('process', b) as Record<string, Object>;
          }
        } else {
          args['target'] = 'foreground';
        }
        seeds.push(this.seed(title, op, args, makeVerify(op, args)));
        return;
      }
    }
    if (/移动窗口|窗口移动到/.test(seg)) {
      const pt: number[] = extractPoints(seg);
      if (pt.length >= 2) {
        seeds.push(this.seed('移动窗口到 (' + pt[0].toString() + ',' + pt[1].toString() + ')', 'window_move',
          mk3('target', 'self', 'x', pt[0], 'y', pt[1]), makeVerify('window_move', mk2('x', pt[0], 'y', pt[1]))));
        return;
      }
    }
    if (/(调整|改变|缩放).{0,4}窗口.{0,4}(大小|尺寸)|窗口大小/.test(seg)) {
      const pt: number[] = extractPoints(seg);
      if (pt.length >= 2) {
        seeds.push(this.seed('调整窗口大小为 ' + pt[0].toString() + '×' + pt[1].toString(), 'window_resize',
          mk3('target', 'self', 'w', pt[0], 'h', pt[1]), makeVerify('window_resize', mk2('w', pt[0], 'h', pt[1]))));
        return;
      }
    }
    if (/(查看|列出|显示).{0,4}窗口|窗口列表|有哪些窗口/.test(seg)) {
      seeds.push(this.seed('列出窗口', 'window_list', rec(), makeVerify('window_list', rec())));
      return;
    }
    if (/当前窗口|窗口状态/.test(seg)) {
      seeds.push(this.seed('查询当前窗口状态', 'window_state', mk1('target', 'self'), makeVerify('window_state', rec())));
      return;
    }
    if (/等待.{0,6}(窗口|应用出现)|等待窗口出现/.test(seg)) {
      const n: number[] = extractPoints(seg);
      const args: Record<string, Object> = rec();
      args['timeout_ms'] = n.length > 0 ? n[0] * 1000 : 5000;
      seeds.push(this.seed('等待窗口出现', 'window_wait', args, makeVerify('window_wait', args)));
      return;
    }

    // 9) 等待 N 秒
    const waitM: RegExpMatchArray | null = seg.match(/^等待\s*(\d+(?:\.\d+)?)\s*(秒|s|ms|毫秒)?/i);
    if (waitM) {
      let ms: number = parseFloat(waitM[1]);
      const unit: string = (waitM[2] || '秒').toLowerCase();
      if (unit === '毫秒' || unit === 'ms') {
        ms = Math.round(ms);
      } else {
        ms = Math.round(ms * 1000);
      }
      ms = Math.max(50, Math.min(10000, ms));
      seeds.push(this.seed('等待 ' + ms.toString() + 'ms', 'wait', mk1('ms', ms), makeVerify('wait', mk1('ms', ms))));
      return;
    }

    // 10) 媒体播放控制
    if (/播放|暂停|下一首|上一首|停止播放/.test(seg) && /音乐|视频|媒体|播放/.test(seg)) {
      let act: string = 'play_pause';
      if (/下一首|下首/.test(seg)) {
        act = 'next';
      } else if (/上一首|上首/.test(seg)) {
        act = 'prev';
      } else if (/停止/.test(seg)) {
        act = 'stop';
      }
      seeds.push(this.seed('媒体控制 ' + act, 'media', mk1('action', act), makeVerify('media', mk1('action', act))));
      return;
    }

    // 11) 命令执行
    const cmdM: RegExpMatchArray | null = seg.match(/^(?:执行|运行)(?:命令|指令|cmd)?\s*[:：]?\s*(.+)$/i);
    if (cmdM) {
      const cmd: string = cleanQuoted(cmdM[1]);
      seeds.push(this.seed('执行命令：' + clipStr(cmd, 30), 'shell', mk1('cmd', cmd), makeVerify('shell', mk1('cmd', cmd))));
      return;
    }

    // 12) 打开 URL 直接出现
    const urlM3: RegExpMatchArray | null = seg.match(/(https?:\/\/[^\s，,]+)/i);
    if (urlM3) {
      const u: string = urlM3[1];
      seeds.push(this.seed('打开链接 ' + u, 'open_url', mk1('url', u), makeVerify('open_url', mk1('url', u))));
      return;
    }

    // 13) 系统信息/资源/窗口状态 → 使用 host.snapshot 感知步骤（非 host.act op）
    if (/系统状态|系统信息|资源使用|资源占用|内存|CPU|cpu|电脑状态|主机状态/.test(seg)) {
      seeds.push({
        title: '采集系统与窗口感知快照', op: '__snapshot__', args: rec(), verify: makeVerify('__snapshot__', rec())
      });
      return;
    }
    // 14) 查找文件
    if (/^(查找|搜索|找)\s*(.*)$/.test(seg) && /文件|目录|文件夹|照片|图片/.test(seg)) {
      const qM: RegExpMatchArray | null = seg.match(/^(?:查找|搜索|找)\s*(.+)$/);
      let q: string = qM ? qM[1] : '';
      q = q.replace(/文件|目录|文件夹|照片|图片|一下|一个|最新的?/g, '').replace(/[「」“”"']/g, '').trim();
      const kind: string = /文件夹|目录/.test(seg) ? 'dir' : (/文件/.test(seg) ? 'file' : 'any');
      const args: Record<string, Object> = rec();
      args['kind'] = kind;
      args['keywords'] = q.length > 0 ? [q] : [];
      args['open'] = /打开|最新/.test(seg);
      const op: string = /最新/.test(seg) ? 'open_latest' : 'find_file';
      seeds.push(this.seed(op === 'open_latest' ? '查找并打开最新' + (kind === 'dir' ? '文件夹' : '文件') : '查找文件',
        op, args, makeVerify(op, args)));
      return;
    }
  }

  private seed(title: string, op: string, argsIn: Record<string, Object>, verify: Record<string, Object>): PlanStepSeed {
    return { title: title, op: op, args: argsIn, verify: verify };
  }

  /* ================================================================== */
  /* 任务创建与调度                                                      */
  /* ================================================================== */
  private makeTask(plan: Record<string, Object>, goal: string, title: string, caseId: string,
    actor: string, role: string, effective: string, approved: boolean): HostTask {
    const now: string = nowStr();
    const id: string = genId('ht_', 16);
    const steps: TaskStep[] = [];
    const planSteps: Object[] | null = gArr(plan, 'steps');
    let stepsTotal: number = 0;
    if (planSteps) {
      for (let i = 0; i < planSteps.length; i++) {
        const ps: Record<string, Object> = planSteps[i] as Record<string, Object>;
        const st: TaskStep = {
          idx: gNum(ps, 'idx', i + 1),
          title: gStr(ps, 'title', gStr(ps, 'op')),
          tool: gStr(ps, 'tool', 'host.act'),
          op: gStr(ps, 'op'),
          args: gObj(ps, 'args') ? gObj(ps, 'args') as Record<string, Object> : rec(),
          risk: gStr(ps, 'risk', 'low'),
          confirm: gStr(ps, 'confirm', 'auto'),
          blocked: gBool(ps, 'blocked', false),
          verify: gObj(ps, 'verify') ? gObj(ps, 'verify') as Record<string, Object> : rec(),
          status: 'pending',
          attempts: 0,
          started_at: '',
          finished_at: '',
          duration_ms: 0,
          result: rec(),
          evidence: rec(),
          error: ''
        };
        steps.push(st);
        stepsTotal++;
      }
    }
    const task: HostTask = {
      id: id,
      goal: goal,
      title: title.length > 0 ? title : clipStr(goal, 36),
      status: 'planned',
      risk: gStr(plan, 'risk', 'low'),
      permission: effective,
      actor: actor,
      role: role,
      case_id: caseId,
      planner: gStr(plan, 'planner', 'rule'),
      steps_total: stepsTotal,
      steps_done: 0,
      approved: approved,
      plan: plan,
      result: rec(),
      error: '',
      created_at: now,
      started_at: '',
      finished_at: '',
      duration_ms: 0,
      steps: steps
    };
    return task;
  }

  private async persist(task: HostTask): Promise<void> {
    task.steps_total = task.steps.length;
    let done: number = 0;
    for (let i = 0; i < task.steps.length; i++) {
      if (task.steps[i].status === 'done' || task.steps[i].status === 'skipped') {
        done++;
      }
    }
    task.steps_done = done;
    await this.ops.store.saveTask(task);
    await this.ops.store.saveSteps(task.id, task.steps);
  }

  /** host.run / host.task.run：创建并执行（或执行已有/编辑后的计划） */
  async run(args: Record<string, Object>, actor: string, role: string, effective: string): Promise<HostOutcome> {
    const taskId: string = gStr(args, 'task_id');
    const goal: string = gStr(args, 'goal');
    const innerPlan: Record<string, Object> | null = gObj(args, 'plan');
    const stepsArr: Object[] | null = gArr(args, 'steps');
    const useLlm: boolean = gBool(args, 'use_llm', false);
    const syncWait: boolean = gBool(args, 'sync', false);
    const confirmFlag: boolean = gBool(args, 'confirm', false);
    const caseId: string = gStr(args, 'case_id');
    const title: string = gStr(args, 'title');
    const isAdmin: boolean = role === 'admin';
    let task: HostTask | null = null;

    if (taskId.length > 0) {
      task = await this.ops.store.getTask(taskId, true);
      if (!task) {
        return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
      }
      if (task.status === 'queued' || task.status === 'running' || task.status === 'paused') {
        return outErr('E_BUSY', '任务正在运行中：' + taskId, task.risk);
      }
      // 重置为可执行状态（保留已完成步骤则跳过）
      for (let i = 0; i < task.steps.length; i++) {
        if (task.steps[i].status === 'running' || task.steps[i].status === 'canceled') {
          task.steps[i].status = 'pending';
          task.steps[i].error = '';
        }
      }
      task.permission = effective;
      task.actor = actor;
      task.role = role;
      if (confirmFlag && isAdmin && effective === 'full') {
        task.approved = true;
      }
      if (goal.length > 0) {
        task.goal = goal;
      }
    } else {
      // 由目标或传入计划构建计划
      let planObj: Record<string, Object> = rec();
      if (stepsArr || innerPlan) {
        const stepsIn: Record<string, Object>[] = [];
        const src: Object[] = stepsArr ? stepsArr : (gArr(innerPlan, 'steps') ? gArr(innerPlan, 'steps') as Object[] : []);
        let overallLvl: number = 0;
        let needsConfirm: boolean = false;
        const warnings: string[] = [];
        for (let i = 0; i < src.length; i++) {
          const raw: Record<string, Object> = src[i] as Record<string, Object>;
          const op: string = gStr(raw, 'op', gStr(raw, 'action'));
          if (op.length === 0) {
            continue;
          }
          let stArgs: Record<string, Object> = gObj(raw, 'args') ? gObj(raw, 'args') as Record<string, Object> : rec();
          if (gStr(stArgs, 'op').length === 0) {
            stArgs['op'] = op;
          }
          const riskInfo: OpRisk = calcOpRisk(op, stArgs, (p: string): boolean => this.ops.control.isPathAllowed(p));
          if (riskInfo.lvl > overallLvl) {
            overallLvl = riskInfo.lvl;
          }
          if (riskInfo.lvl === 2) {
            needsConfirm = true;
          }
          const ps: Record<string, Object> = rec();
          ps['idx'] = i + 1;
          ps['title'] = gStr(raw, 'title', op);
          ps['tool'] = 'host.act';
          ps['op'] = op;
          ps['args'] = stArgs;
          ps['risk'] = riskInfo.risk;
          ps['confirm'] = riskInfo.lvl === 2 ? 'manual' : 'auto';
          ps['blocked'] = riskInfo.lvl >= 3;
          ps['verify'] = gObj(raw, 'verify') ? gObj(raw, 'verify') as Record<string, Object> : makeVerify(op, stArgs);
          ps['status'] = 'pending';
          stepsIn.push(ps);
        }
        if (stepsIn.length === 0) {
          return outErr('E_BAD_ARGS', '计划中没有可执行步骤（缺少 steps 或步骤 op 为空）', 'low');
        }
        const maxSteps: number = this.ops.getConfig().max_steps;
        if (stepsIn.length > maxSteps) {
          return outErr('E_BAD_ARGS', '步骤数超过上限 ' + maxSteps.toString(), 'medium');
        }
        planObj['goal'] = goal.length > 0 ? goal : gStr(innerPlan ? innerPlan : rec(), 'goal');
        planObj['summary'] = gStr(innerPlan ? innerPlan : rec(), 'summary', '用户编辑的计划');
        planObj['planner'] = gStr(innerPlan ? innerPlan : rec(), 'planner', 'manual');
        const rl: string = overallLvl >= 3 ? 'blocked' : (overallLvl === 2 ? 'high' : (overallLvl === 1 ? 'medium' : 'low'));
        planObj['risk'] = rl;
        planObj['needs_confirm'] = needsConfirm;
        planObj['warnings'] = warnings;
        planObj['experts'] = [];
        planObj['steps'] = stepsIn;
      } else {
        if (goal.length === 0) {
          return outErr('E_BAD_ARGS', '缺少 goal / plan / steps / task_id（四选一）', 'low');
        }
        const planned: HostOutcome = await this.plan(goal, useLlm, actor, role, effective);
        if (!planned.ok) {
          return planned;
        }
        planObj = planned.result;
        if (gStr(planObj, 'risk') === 'blocked') {
          return outErr('E_BLOCKED', '安全审查拦截：' + planned.message, 'blocked', planObj);
        }
        const plannedSteps: Object[] | null = gArr(planObj, 'steps');
        if (plannedSteps === null || plannedSteps.length === 0) {
          const rNo: Record<string, Object> = rec();
          rNo['plan'] = planObj;
          rNo['goal'] = goal;
          return outErr('E_UNSUPPORTED', '未生成可执行步骤（请补充更明确的目标，或检查 use_llm 配置）', 'low', rNo);
        }
      }
      // viewer 只读强制校验
      if (role === 'viewer') {
        const planSteps: Object[] | null = gArr(planObj, 'steps');
        if (planSteps) {
          for (let i = 0; i < planSteps.length; i++) {
            const ps: Record<string, Object> = planSteps[i] as Record<string, Object>;
            if (!opIsReadOnly(gStr(ps, 'op'), gObj(ps, 'args'))) {
              return outErr('E_READONLY', '只读账号（viewer）不允许执行包含操控/写入步骤的任务', 'low');
            }
          }
        }
      }
      task = this.makeTask(planObj, goal, title, caseId, actor, role, effective, false);
      // 检查是否有 blocked 步骤
      for (let i = 0; i < task.steps.length; i++) {
        if (task.steps[i].blocked) {
          return outErr('E_BLOCKED', '存在被安全策略拦截的步骤：' + task.steps[i].op + '（' + task.steps[i].title + '）', 'blocked', planObj);
        }
      }
      if (confirmFlag && isAdmin && effective === 'full') {
        task.approved = true;
      }
    }

    // 执行前校验：blocked / viewer / effective readonly
    for (let i = 0; i < task.steps.length; i++) {
      const st: TaskStep = task.steps[i];
      const riskInfo: OpRisk = calcOpRisk(st.op, st.args, (p: string): boolean => this.ops.control.isPathAllowed(p));
      if (riskInfo.lvl >= 3 || st.blocked) {
        st.status = 'blocked';
        await this.persist(task);
        return outErr('E_BLOCKED', '步骤 ' + st.idx.toString() + ' 被安全策略拦截：' + (riskInfo.reason.length > 0 ? riskInfo.reason : st.op), 'blocked');
      }
      if (effective === 'readonly' && !opIsReadOnly(st.op, st.args)) {
        return outErr('E_READONLY', '只读模式（readonly）下不允许执行操控/写入步骤：' + st.op, 'low');
      }
    }
    // 高风险需确认
    let needConfirm: boolean = false;
    for (let i = 0; i < task.steps.length; i++) {
      const riskInfo: OpRisk = calcOpRisk(task.steps[i].op, task.steps[i].args,
        (p: string): boolean => this.ops.control.isPathAllowed(p));
      if (riskInfo.lvl === 2 && !task.approved) {
        needConfirm = true;
      }
    }
    if (needConfirm) {
      task.status = 'awaiting_confirm';
      await this.persist(task);
      const result: Record<string, Object> = this.runResult(task);
      result['preview'] = this.stepSummaries(task.steps);
      const oc: HostOutcome = outOk('计划包含高风险步骤，需确认后执行（调用 host.task.confirm）',
        result, 'high');
      oc.need_confirm = true;
      oc.code = 'E_CONFIRM_REQUIRED';
      oc.ok = false;
      oc.confirm_token = '';
      setErrOnOutcome(oc, 'E_CONFIRM_REQUIRED', oc.message);
      return oc;
    }
    task.status = 'queued';
    await this.persist(task);
    const rt: TaskRuntime = this.getRt(task.id);
    rt.cancelled = false;
    rt.paused = false;
    if (syncWait) {
      this.scheduleSoon();
      await this.waitTerminal(task.id, this.ops.getConfig().task_timeout_ms + 5000);
    } else {
      this.scheduleSoon();
    }
    const loaded: HostTask = (await this.ops.store.getTask(task.id, true)) as HostTask;
    const result: Record<string, Object> = this.runResult(loaded);
    if (loaded.status === 'awaiting_confirm') {
      const oc: HostOutcome = outOk('任务需确认', result, loaded.risk);
      oc.need_confirm = true;
      oc.code = 'E_CONFIRM_REQUIRED';
      oc.ok = false;
      return oc;
    }
    if (syncWait && loaded.status === 'done') {
      return outOk('任务执行完成', result, loaded.risk);
    }
    if (syncWait && loaded.status === 'failed') {
      return outErr('E_STEP_FAILED', loaded.error.length > 0 ? loaded.error : '任务执行失败', loaded.risk, result);
    }
    if (syncWait && (loaded.status === 'canceled' || loaded.status === 'rejected')) {
      return outErr('E_CANCELLED', loaded.error.length > 0 ? loaded.error : '任务已取消', loaded.risk, result);
    }
    if (syncWait && (loaded.status === 'queued' || loaded.status === 'running' || loaded.status === 'paused')) {
      return outErr('E_TIMEOUT', '等待任务完成超时（任务仍在后台运行，可查询 host.task.status）', loaded.risk, result);
    }
    return outOk(syncWait ? '任务执行完成' : '任务已入队', result, loaded.risk);
  }

  /** 兼容桌面端 host.run 结果结构：task_id / plan / detail{task,steps} / status / needs_confirm / awaiting_confirm */
  private runResult(t: HostTask): Record<string, Object> {
    const result: Record<string, Object> = rec();
    const taskObj: Record<string, Object> = this.publicTask(t);
    const stepsArr: Record<string, Object>[] = this.publicSteps(t.steps);
    const detail: Record<string, Object> = rec();
    detail['task'] = taskObj;
    detail['steps'] = stepsArr;
    result['task_id'] = t.id;
    result['plan'] = t.plan;
    result['detail'] = detail;
    result['task'] = taskObj;
    result['steps'] = stepsArr;
    result['status'] = t.status;
    result['needs_confirm'] = t.status === 'awaiting_confirm';
    result['awaiting_confirm'] = t.status === 'awaiting_confirm';
    return result;
  }

  private async waitTerminal(taskId: string, timeoutMs: number): Promise<void> {
    const deadline: number = nowMs() + timeoutMs;
    while (nowMs() < deadline) {
      const t: HostTask | null = await this.ops.store.getTask(taskId, false);
      if (!t) {
        return;
      }
      if (t.status === 'done' || t.status === 'failed' || t.status === 'canceled' || t.status === 'rejected' ||
        t.status === 'awaiting_confirm') {
        return;
      }
      await sleep(150);
    }
  }

  private publicTask(t: HostTask): Record<string, Object> {
    const o: Record<string, Object> = rec();
    o['id'] = t.id;
    o['goal'] = t.goal;
    o['title'] = t.title;
    o['status'] = t.status;
    o['risk'] = t.risk;
    o['permission'] = t.permission;
    o['actor'] = t.actor;
    o['role'] = t.role;
    o['case_id'] = t.case_id;
    o['planner'] = t.planner;
    o['approved'] = t.approved;
    o['steps_total'] = t.steps_total;
    o['steps_done'] = t.steps_done;
    o['created_at'] = t.created_at;
    o['started_at'] = t.started_at;
    o['finished_at'] = t.finished_at;
    o['duration_ms'] = t.duration_ms;
    o['error'] = t.error;
    o['plan'] = t.plan;
    o['result'] = t.result;
    return o;
  }

  private publicSteps(steps: TaskStep[]): Record<string, Object>[] {
    const out: Record<string, Object>[] = [];
    for (let i = 0; i < steps.length; i++) {
      const s: TaskStep = steps[i];
      const o: Record<string, Object> = rec();
      o['idx'] = s.idx;
      o['title'] = s.title;
      o['tool'] = s.tool;
      o['op'] = s.op;
      o['args'] = s.args;
      o['status'] = s.status;
      o['risk'] = s.risk;
      o['confirm'] = s.confirm;
      o['attempts'] = s.attempts;
      o['duration_ms'] = s.duration_ms;
      o['result'] = s.result;
      o['evidence'] = s.evidence;
      o['error'] = s.error;
      o['started_at'] = s.started_at;
      o['finished_at'] = s.finished_at;
      out.push(o);
    }
    return out;
  }

  private stepSummaries(steps: TaskStep[]): Record<string, Object>[] {
    const out: Record<string, Object>[] = [];
    for (let i = 0; i < steps.length; i++) {
      const s: TaskStep = steps[i];
      const o: Record<string, Object> = rec();
      o['idx'] = s.idx;
      o['title'] = s.title;
      o['op'] = s.op;
      o['risk'] = s.risk;
      o['requires_confirm'] = s.risk === 'high';
      out.push(o);
    }
    return out;
  }

  /* ---------------- 单调度队列执行 ---------------- */
  private scheduleSoon(): void {
    if (this.schedulerRunning) {
      this.schedulerPending = true;
      return;
    }
    this.schedulerRunning = true;
    this.schedulerLoop().then(() => {
      this.schedulerRunning = false;
      if (this.schedulerPending) {
        this.schedulerPending = false;
        this.scheduleSoon();
      }
    }).catch(() => {
      this.schedulerRunning = false;
    });
  }

  private async schedulerLoop(): Promise<void> {
    for (;;) {
      const rows: Record<string, Object>[] = await this.ops.store.queryRows(
        "SELECT id FROM host_tasks WHERE status='queued' ORDER BY created_at ASC LIMIT 1", [], []);
      if (rows.length === 0) {
        return;
      }
      const id: string = gStr(rows[0], 'id');
      try {
        await this.executeTask(id);
      } catch (e) {
        const t: HostTask | null = await this.ops.store.getTask(id, true);
        if (t) {
          t.status = 'failed';
          t.error = '执行异常：' + errMsg(e);
          t.finished_at = nowStr();
          await this.persist(t);
        }
      }
    }
  }

  private async executeTask(taskId: string): Promise<void> {
    const task: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!task) {
      return;
    }
    if (task.status !== 'queued') {
      return;
    }
    const rt: TaskRuntime = this.getRt(taskId);
    if (rt.cancelled) {
      task.status = 'canceled';
      await this.persist(task);
      return;
    }
    const cfg: HostConfig = this.ops.getConfig();
    const effective: string = this.ops.getEffective();
    const tStart: number = nowMs();
    task.status = 'running';
    if (task.started_at.length === 0) {
      task.started_at = nowStr();
    }
    await this.persist(task);
    this.ops.pushEvent('task', mk2('task_id', taskId, 'status', 'running'));

    const ctx: ExecCtx = {
      taskId: taskId,
      actor: task.actor,
      role: task.role,
      effective: effective,
      isCancelled: (): boolean => rt.cancelled,
      sleepAbort: (ms: number): Promise<string> => this.sleepAbort(rt, ms)
    };
    const continueOnError: boolean = gBool(task.plan, 'continue_on_error', false);
    let taskFailed: boolean = false;
    let failMsg: string = '';

    for (let si = 0; si < task.steps.length; si++) {
      const step: TaskStep = task.steps[si];
      if (step.status === 'done' || step.status === 'skipped') {
        continue;
      }
      if (rt.cancelled) {
        taskFailed = false;
        break;
      }
      // 暂停等待
      while (rt.paused && !rt.cancelled) {
        await sleep(150);
      }
      if (rt.cancelled) {
        break;
      }
      if (nowMs() - tStart > cfg.task_timeout_ms) {
        taskFailed = true;
        failMsg = '任务超时（' + cfg.task_timeout_ms.toString() + 'ms）';
        step.status = 'failed';
        step.error = 'E_TIMEOUT';
        break;
      }
      const stepStart: number = nowMs();
      step.started_at = nowStr();
      step.status = 'running';
      await this.persist(task);

      // 展开变量引用（$last.* / $stepN.*）
      const expanded: Record<string, Object> = this.expandArgs(step.args, task.steps, si);
      step.args = expanded;

      let attempt: number = 0;
      let stepOk: boolean = false;
      let lastErr: string = '';
      const maxAttempts: number = 2;
      while (attempt < maxAttempts) {
        attempt++;
        if (rt.cancelled) {
          break;
        }
        // 前置证据
        const before: Record<string, Object> = await this.ops.captureBrief(task.actor, taskId);
        let opOut: Record<string, Object>;
        if (step.op === '__snapshot__') {
          const snapOut: HostOutcome = await this.runSnapshotStep(task, ctx);
          opOut = mk5('ok', snapOut.ok, 'code', snapOut.code, 'message', snapOut.message, 'risk', snapOut.risk,
            'data', snapOut.result);
        } else {
          opOut = await this.ops.execOp(step.op, expanded, ctx);
        }
        const after: Record<string, Object> = await this.ops.captureBrief(task.actor, taskId);
        const okOp: boolean = gBool(opOut, 'ok', false);
        const codeStr: string = gStr(opOut, 'code', 'OK');
        // 前置/后置证据差异
        let diffPercent: number = -1;
        const fpB: number[] = this.fpOf(before);
        const fpA: number[] = this.fpOf(after);
        if (fpB.length > 0 && fpA.length > 0) {
          diffPercent = this.ops.sense.compareFingerprints(fpB, fpA);
        }
        const verifyRes: Record<string, Object> = okOp
          ? await this.verifyStep(step, opOut)
          : mk3('type', gStr(step.verify, 'type', 'basic'), 'ok', false, 'detail', codeStr + ': ' + gStr(opOut, 'message'));
        const okVerify: boolean = gBool(verifyRes, 'ok', false);
        const evidence: Record<string, Object> = rec();
        evidence['before'] = this.briefPublic(before);
        evidence['after'] = this.briefPublic(after);
        evidence['diff_percent'] = diffPercent;
        evidence['verify'] = verifyRes;
        step.evidence = evidence;
        step.attempts = attempt;
        if (okOp && okVerify) {
          step.result = gObj(opOut, 'data') ? gObj(opOut, 'data') as Record<string, Object> : rec();
          step.status = 'done';
          step.error = '';
          stepOk = true;
          break;
        }
        lastErr = okOp ? ('验证失败：' + gStr(verifyRes, 'detail', '未达预期')) :
          (codeStr + '：' + gStr(opOut, 'message', '操作失败'));
        step.result = gObj(opOut, 'data') ? gObj(opOut, 'data') as Record<string, Object> : rec();
        step.error = lastErr;
        // 不可重试错误码
        if (codeStr === 'E_UNSUPPORTED' || codeStr === 'E_PERMISSION_DENIED' || codeStr === 'E_BLOCKED' ||
          codeStr === 'E_READONLY' || codeStr === 'E_CONFIRM_REQUIRED' || codeStr === 'E_CONFIRM_INVALID' ||
          codeStr === 'E_CANCELLED') {
          break;
        }
        if (rt.cancelled) {
          break;
        }
        if (attempt < maxAttempts) {
          const sr: string = await this.sleepAbort(rt, 250);
          if (sr.length > 0) {
            break;
          }
        }
      }
      step.finished_at = nowStr();
      step.duration_ms = nowMs() - stepStart;
      if (rt.cancelled) {
        step.status = 'canceled';
        step.error = 'E_CANCELLED';
        stepOk = false;
      } else if (!stepOk) {
        step.status = 'failed';
      }
      this.ops.auditEvent(task.actor, task.role, 'HOST_TASK_STEP', step.op, taskId,
        'step=' + step.idx.toString() + ' status=' + step.status + ' attempts=' + step.attempts.toString() +
        (step.error.length > 0 ? ' err=' + clipStr(step.error, 120) : ''), step.risk);
      await this.persist(task);
      const evStep: Record<string, Object> = rec();
      evStep['task_id'] = taskId;
      evStep['status'] = task.status;
      evStep['step_idx'] = step.idx;
      evStep['step_status'] = step.status;
      evStep['steps_done'] = task.steps_done;
      evStep['steps_total'] = task.steps_total;
      this.ops.pushEvent('task', evStep);
      if (rt.cancelled) {
        break;
      }
      if (!stepOk) {
        if (!continueOnError) {
          taskFailed = true;
          failMsg = '步骤 ' + step.idx.toString() + '（' + step.title + '）失败：' + lastErr;
          break;
        }
      }
    }

    if (rt.cancelled) {
      task.status = 'canceled';
      task.error = '用户取消或急停';
    } else if (taskFailed) {
      task.status = 'failed';
      task.error = failMsg;
      for (let i = 0; i < task.steps.length; i++) {
        if (task.steps[i].status === 'pending') {
          task.steps[i].status = 'skipped';
        }
      }
    } else {
      // 确认所有步骤均完成
      let allDone: boolean = true;
      for (let i = 0; i < task.steps.length; i++) {
        if (task.steps[i].status !== 'done' && task.steps[i].status !== 'skipped') {
          allDone = false;
        }
      }
      if (allDone) {
        task.status = 'done';
      } else {
        task.status = 'failed';
        task.error = '存在未完成步骤';
      }
    }
    task.finished_at = nowStr();
    task.duration_ms = nowMs() - tStart;
    const result: Record<string, Object> = rec();
    result['steps_done'] = task.steps_done;
    result['steps_total'] = task.steps_total;
    result['status'] = task.status;
    if (task.error.length > 0) {
      result['error'] = task.error;
    }
    task.result = result;
    await this.persist(task);
    this.runtime.delete(taskId);
    this.ops.auditEvent(task.actor, task.role, 'HOST_TASK_FINISH', '', taskId,
      'status=' + task.status + ' steps=' + task.steps_done.toString() + '/' + task.steps_total.toString() +
      (task.error.length > 0 ? ' err=' + clipStr(task.error, 120) : ''), task.risk);
    this.ops.pushEvent('task', mk3('task_id', taskId, 'status', task.status, 'error', task.error));
  }

  private async runSnapshotStep(task: HostTask, ctx: ExecCtx): Promise<HostOutcome> {
    try {
      const args: Record<string, Object> = rec();
      args['what'] = ['windows', 'processes', 'system'];
      const data: Record<string, Object> = await this.ops.sense.sense(args, true, false, true);
      const result: Record<string, Object> = rec();
      result['snapshot'] = data;
      return outOk('已采集系统与窗口感知快照', result, 'low');
    } catch (e) {
      return outErr('E_INTERNAL', '采集感知快照失败：' + errMsg(e), 'low');
    }
  }

  private fpOf(brief: Record<string, Object>): number[] {
    const arr: Object[] | undefined = brief['_fp'] as Object[] | undefined;
    if (!arr) {
      return [];
    }
    const out: number[] = [];
    for (let i = 0; i < arr.length; i++) {
      if (typeof arr[i] === 'number') {
        out.push(arr[i] as number);
      }
    }
    return out;
  }

  private briefPublic(brief: Record<string, Object>): Record<string, Object> {
    const out: Record<string, Object> = rec();
    const fg: Record<string, Object> | null = gObj(brief, 'foreground');
    if (fg) {
      out['foreground'] = fg;
    }
    const shot: Record<string, Object> | null = gObj(brief, 'shot');
    if (shot) {
      out['shot'] = shot;
    }
    return out;
  }

  private async verifyStep(step: TaskStep, opOut: Record<string, Object>): Promise<Record<string, Object>> {
    const v: Record<string, Object> = step.verify ? step.verify : rec();
    const type: string = gStr(v, 'type', 'basic');
    const data: Record<string, Object> = gObj(opOut, 'data') ? gObj(opOut, 'data') as Record<string, Object> : rec();
    const out: Record<string, Object> = rec();
    out['type'] = type;
    try {
      if (type === 'basic' || type.length === 0) {
        out['ok'] = true;
        out['detail'] = '操作返回成功';
        return out;
      }
      if (type === 'window_state') {
        const expect: string = gStr(v, 'expect', 'maximized');
        const ws: ActOutcome = await this.ops.control.windowState(null);
        const state: string = gStr(ws.data, 'state');
        let ok: boolean = false;
        if (expect === 'maximized') {
          ok = state === 'maximized' || state === 'fullscreen';
        } else if (expect === 'minimized') {
          ok = state === 'minimized' || gBool(data, 'minimized');
        } else if (expect === 'restored') {
          ok = state !== 'minimized';
        } else {
          ok = state === expect;
        }
        out['ok'] = ok;
        out['detail'] = 'state=' + state + (ok ? '' : ' 期望=' + expect);
        return out;
      }
      if (type === 'window_appeared') {
        const proc: string = gStr(v, 'process', gStr(v, 'bundle'));
        const wantTitle: string = gStr(v, 'title', gStr(data, 'title'));
        const wl: Record<string, Object> = await this.ops.sense.listWindows(false);
        const wlSource: string = gStr(wl, 'source');
        const arr: Object[] | null = gArr(wl, 'items');
        let found: boolean = false;
        if (arr) {
          for (let i = 0; i < arr.length; i++) {
            const it: Record<string, Object> = arr[i] as Record<string, Object>;
            const t: string = gStr(it, 'title').toLowerCase();
            const pr: string = gStr(it, 'process').toLowerCase();
            const bn: string = gStr(it, 'bundleName').toLowerCase();
            const matchProc: boolean = proc.length > 0 && (pr.indexOf(proc.toLowerCase()) >= 0 || bn === proc.toLowerCase());
            const matchTitle: boolean = wantTitle.length > 1 && t.indexOf(wantTitle.toLowerCase()) >= 0;
            if (proc.length > 0 && wantTitle.length > 1) {
              if (matchProc || matchTitle) {
                found = true;
                break;
              }
            } else if (proc.length > 0) {
              if (matchProc) {
                found = true;
                break;
              }
            } else if (wantTitle.length > 0) {
              if (matchTitle) {
                found = true;
                break;
              }
            }
          }
        }
        if (found) {
          out['ok'] = true;
          out['detail'] = '窗口已出现（' + wlSource + '）';
        } else if (wlSource !== 'visible_window_info' && gBool(data, 'started', false)) {
          // 鸿蒙 VISIBLE_WINDOW_INFO 为受限权限，窗口列表退化为不含包名的标签列表；
          // 此时以 startAbility 成功为准并如实标注限制，不伪造窗口核对
          out['ok'] = true;
          out['detail'] = '应用已启动（startAbility 成功）；窗口列表来源=' + wlSource + '（受系统权限限制，无法按包名核对窗口）';
        } else {
          out['ok'] = false;
          out['detail'] = '窗口未在可见窗口列表中找到';
        }
        return out;
      }
      if (type === 'screenshot_saved') {
        const path: string = gStr(data, 'saved_path', gStr(data, 'path'));
        const ok: boolean = path.length > 0;
        out['ok'] = ok;
        out['detail'] = ok ? '截图已保存：' + path : '未保存截图文件';
        return out;
      }
      if (type === 'volume_state') {
        const wantPercent: number = gNum(v, 'percent', -1);
        const wantMute: boolean = gBool(v, 'mute', false);
        const vg: ActOutcome = await this.ops.control.volumeGet();
        const pct: number = gNum(vg.data, 'percent');
        const muted: boolean = gBool(vg.data, 'muted');
        let ok: boolean = true;
        if (wantPercent >= 0 && Math.abs(pct - wantPercent) > 2) {
          ok = false;
        }
        if (gBool(v, 'mute_specified', false) && muted !== wantMute) {
          ok = false;
        }
        if (gBool(data, 'verified', true) === false) {
          ok = false;
        }
        out['ok'] = ok;
        out['detail'] = 'percent=' + pct.toString() + '% muted=' + (muted ? 'true' : 'false');
        return out;
      }
      if (type === 'clipboard_set') {
        const len: number = gNum(v, 'length', -1);
        const ok: boolean = len < 0 || gNum(data, 'length', -1) === len;
        out['ok'] = ok;
        out['detail'] = ok ? '剪贴板写入长度匹配' : '剪贴板长度不匹配';
        return out;
      }
      if (type === 'window_list' || type === 'window_state' || type === 'clipboard_get' || type === 'volume_get') {
        out['ok'] = true;
        out['detail'] = '查询成功';
        return out;
      }
      out['ok'] = true;
      out['detail'] = '操作执行成功';
      return out;
    } catch (e) {
      out['ok'] = false;
      out['detail'] = '验证异常：' + errMsg(e);
      return out;
    }
  }

  private async sleepAbort(rt: TaskRuntime, ms: number): Promise<string> {
    const end: number = nowMs() + ms;
    while (nowMs() < end) {
      if (rt.cancelled) {
        return 'canceled';
      }
      while (rt.paused && !rt.cancelled) {
        await sleep(120);
      }
      if (rt.cancelled) {
        return 'canceled';
      }
      const remain: number = end - nowMs();
      await sleep(remain > 100 ? 100 : (remain > 0 ? remain : 1));
    }
    return rt.cancelled ? 'canceled' : '';
  }

  /** 展开步骤变量：$last.key / $stepN.key */
  private expandArgs(args: Record<string, Object>, steps: TaskStep[], curIdx: number): Record<string, Object> {
    const out: Record<string, Object> = rec();
    const keys: string[] = Object.keys(args);
    for (let i = 0; i < keys.length; i++) {
      const k: string = keys[i];
      out[k] = this.expandValue(args[k], steps, curIdx);
    }
    return out;
  }

  private expandValue(v: Object, steps: TaskStep[], curIdx: number): Object {
    if (typeof v === 'string') {
      return this.expandString(v as string, steps, curIdx);
    }
    if (Array.isArray(v)) {
      const arr: Object[] = v as Object[];
      const out: Object[] = [];
      for (let i = 0; i < arr.length; i++) {
        out.push(this.expandValue(arr[i], steps, curIdx));
      }
      return out;
    }
    if (v !== null && typeof v === 'object') {
      const r: Record<string, Object> = v as Record<string, Object>;
      const out: Record<string, Object> = rec();
      const keys: string[] = Object.keys(r);
      for (let i = 0; i < keys.length; i++) {
        out[keys[i]] = this.expandValue(r[keys[i]], steps, curIdx);
      }
      return out;
    }
    return v;
  }

  private expandString(s: string, steps: TaskStep[], curIdx: number): Object {
    const m: RegExpMatchArray | null = s.match(/^\$(last|step(\d+))\.([A-Za-z0-9_]+)$/);
    if (!m) {
      return s;
    }
    let src: Record<string, Object> | null = null;
    if (m[1] === 'last') {
      for (let i = curIdx - 1; i >= 0; i--) {
        if (Object.keys(steps[i].result).length > 0) {
          src = steps[i].result;
          break;
        }
      }
    } else {
      const n: number = parseInt(m[2], 10);
      for (let i = 0; i < steps.length; i++) {
        if (steps[i].idx === n) {
          src = steps[i].result;
          break;
        }
      }
    }
    if (!src) {
      return s;
    }
    const key: string = m[3];
    const val: Object | undefined = src[key];
    if (val === undefined) {
      return s;
    }
    return val;
  }

  /* ================================================================== */
  /* 任务管理动作                                                        */
  /* ================================================================== */
  async status(taskId: string): Promise<HostOutcome> {
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    const r: Record<string, Object> = rec();
    r['task_id'] = t.id;
    r['status'] = t.status;
    r['risk'] = t.risk;
    r['steps_total'] = t.steps_total;
    r['steps_done'] = t.steps_done;
    r['error'] = t.error;
    const st: Record<string, Object>[] = [];
    for (let i = 0; i < t.steps.length; i++) {
      const s: TaskStep = t.steps[i];
      const so: Record<string, Object> = rec();
      so['idx'] = s.idx;
      so['title'] = s.title;
      so['op'] = s.op;
      so['status'] = s.status;
      so['risk'] = s.risk;
      so['attempts'] = s.attempts;
      so['error'] = s.error;
      st.push(so);
    }
    r['steps'] = st;
    return outOk('任务状态：' + t.status, r, t.risk);
  }

  async get(taskId: string): Promise<HostOutcome> {
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    const r: Record<string, Object> = rec();
    r['task'] = this.publicTask(t);
    r['steps'] = this.publicSteps(t.steps);
    return outOk('任务详情', r, t.risk);
  }

  async list(args: Record<string, Object>): Promise<HostOutcome> {
    const status: string = gStr(args, 'status');
    const actor: string = gStr(args, 'actor');
    const limit: number = gNum(args, 'limit', 30);
    const tasks: HostTask[] = await this.ops.store.listTasks(status, actor, limit);
    const arr: Record<string, Object>[] = [];
    for (let i = 0; i < tasks.length; i++) {
      const t: HostTask = tasks[i];
      const to: Record<string, Object> = rec();
      to['id'] = t.id;
      to['goal'] = t.goal;
      to['title'] = t.title;
      to['status'] = t.status;
      to['risk'] = t.risk;
      to['planner'] = t.planner;
      to['steps_total'] = t.steps_total;
      to['steps_done'] = t.steps_done;
      to['created_at'] = t.created_at;
      to['duration_ms'] = t.duration_ms;
      to['error'] = t.error;
      to['actor'] = t.actor;
      to['role'] = t.role;
      arr.push(to);
    }
    const r: Record<string, Object> = rec();
    r['tasks'] = arr;
    r['count'] = arr.length;
    return outOk('共 ' + arr.length.toString() + ' 条任务记录', r, 'low');
  }

  async confirm(args: Record<string, Object>, actor: string, role: string): Promise<HostOutcome> {
    if (role === 'viewer') {
      return outErr('E_READONLY', '只读账号（viewer）不允许确认任务', 'low');
    }
    const taskId: string = gStr(args, 'task_id');
    const approve: boolean = gBool(args, 'approve', false);
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    if (t.status !== 'awaiting_confirm') {
      return outErr('E_BAD_ARGS', '任务当前状态为 ' + t.status + '，无需确认', t.risk);
    }
    if (this.ops.getEffective() === 'readonly') {
      return outErr('E_READONLY', '只读模式（readonly）下不允许确认高风险任务', 'low');
    }
    if (!approve) {
      t.status = 'rejected';
      t.error = '用户拒绝执行';
      t.finished_at = nowStr();
      for (let i = 0; i < t.steps.length; i++) {
        if (t.steps[i].status === 'pending') {
          t.steps[i].status = 'skipped';
        }
      }
      await this.persist(t);
      this.ops.auditEvent(actor, role, 'HOST_TASK_REJECT', '', taskId, '用户拒绝高风险任务', t.risk);
      const r: Record<string, Object> = rec();
      r['task'] = this.publicTask(t);
      return outOk('已拒绝任务', r, t.risk);
    }
    t.approved = true;
    t.status = 'queued';
    await this.persist(t);
    this.ops.auditEvent(actor, role, 'HOST_TASK_CONFIRM', '', taskId, '用户确认执行', t.risk);
    this.getRt(taskId).cancelled = false;
    this.getRt(taskId).paused = false;
    this.scheduleSoon();
    const r: Record<string, Object> = rec();
    r['task'] = this.publicTask(t);
    return outOk('已确认，任务进入队列', r, t.risk);
  }

  async pause(taskId: string): Promise<HostOutcome> {
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    if (t.status !== 'queued' && t.status !== 'running' && t.status !== 'paused') {
      return outErr('E_BAD_ARGS', '仅 queued/running/paused 任务可暂停（当前 ' + t.status + '）', t.risk);
    }
    const rt: TaskRuntime = this.getRt(taskId);
    rt.paused = true;
    t.status = 'paused';
    await this.persist(t);
    const r: Record<string, Object> = rec();
    r['task_id'] = taskId;
    r['status'] = 'paused';
    return outOk('任务已暂停', r, t.risk);
  }

  async resume(taskId: string): Promise<HostOutcome> {
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    if (t.status !== 'paused' && t.status !== 'queued' && t.status !== 'running') {
      return outErr('E_BAD_ARGS', '仅 paused/queued/running 任务可恢复（当前 ' + t.status + '）', t.risk);
    }
    const rt: TaskRuntime = this.getRt(taskId);
    rt.paused = false;
    if (t.status === 'paused') {
      t.status = 'queued';
      await this.persist(t);
      this.scheduleSoon();
    }
    const r: Record<string, Object> = rec();
    r['task_id'] = taskId;
    r['status'] = 'queued';
    return outOk('任务已恢复', r, t.risk);
  }

  async cancel(taskId: string, actor: string, role: string): Promise<HostOutcome> {
    const t: HostTask | null = await this.ops.store.getTask(taskId, false);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    if (t.status === 'done' || t.status === 'failed' || t.status === 'canceled' || t.status === 'rejected') {
      const r: Record<string, Object> = rec();
      r['task_id'] = taskId;
      r['status'] = t.status;
      return outOk('任务已处于终态：' + t.status, r, t.risk);
    }
    const rt: TaskRuntime = this.getRt(taskId);
    rt.cancelled = true;
    rt.paused = false;
    t.status = 'canceled';
    t.error = '用户取消或急停';
    t.finished_at = nowStr();
    await this.persist(t);
    this.ops.auditEvent(actor, role, 'HOST_TASK_CANCEL', '', taskId, '用户取消任务', t.risk);
    const r: Record<string, Object> = rec();
    r['task_id'] = taskId;
    r['status'] = 'canceled';
    return outOk('任务已取消', r, t.risk);
  }

  async estop(actor: string, role: string, release: boolean, taskId: string = ''): Promise<HostOutcome> {
    if (role === 'viewer') {
      return outErr('E_READONLY', '只读账号（viewer）不允许急停/取消', 'low');
    }
    if (release) {
      const r: Record<string, Object> = rec();
      r['estopped'] = false;
      r['estop'] = false;
      r['released'] = true;
      return outOk('急停标志已释放', r, 'low');
    }
    let rows: Record<string, Object>[] = [];
    if (taskId.length > 0) {
      rows = await this.ops.store.queryRows(
        "SELECT id FROM host_tasks WHERE id=? AND status IN ('queued','running','paused','awaiting_confirm','planned')",
        [taskId], []);
    } else {
      rows = await this.ops.store.queryRows(
        "SELECT id FROM host_tasks WHERE status IN ('queued','running','paused','awaiting_confirm')", [], []);
    }
    const ids: string[] = [];
    const now: string = nowStr();
    for (let i = 0; i < rows.length; i++) {
      const id: string = gStr(rows[i], 'id');
      ids.push(id);
      const rt: TaskRuntime = this.getRt(id);
      rt.cancelled = true;
      rt.paused = false;
      await this.ops.store.exec("UPDATE host_tasks SET status='canceled', error=?, finished_at=? WHERE id=?",
        ['急停/取消', now, id]);
    }
    this.ops.auditEvent(actor, role, 'HOST_ESTOP', '', taskId, '急停/取消任务 ' + ids.length.toString() + ' 个', 'medium');
    const r: Record<string, Object> = rec();
    r['estopped'] = true;
    r['estop'] = true;
    r['canceled'] = ids.length;
    r['cancelled'] = ids.length;
    r['task_ids'] = ids;
    return outOk(ids.length > 0 ? '急停已生效：运行/排队任务已取消' : '当前没有运行中的任务', r, 'medium');
  }

  async retry(args: Record<string, Object>, actor: string, role: string): Promise<HostOutcome> {
    const taskId: string = gStr(args, 'task_id');
    const stepIdx: number = gNum(args, 'step_idx', 0);
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    if (t.status === 'running' || t.status === 'queued' || t.status === 'paused' || t.status === 'awaiting_confirm') {
      return outErr('E_BUSY', '任务运行/待确认中，不能重试：' + taskId, t.risk);
    }
    let changed: number = 0;
    for (let i = 0; i < t.steps.length; i++) {
      const s: TaskStep = t.steps[i];
      const isTarget: boolean = stepIdx > 0 ? s.idx === stepIdx : (s.status === 'failed' || s.status === 'canceled');
      if (isTarget) {
        s.status = 'pending';
        s.error = '';
        s.attempts = 0;
        s.result = rec();
        s.evidence = rec();
        changed++;
      }
    }
    if (stepIdx > 0 && changed === 0) {
      return outErr('E_NOT_FOUND', '未找到步骤 idx=' + stepIdx.toString(), t.risk);
    }
    if (changed === 0) {
      // 整任务重跑：所有步骤重置
      for (let i = 0; i < t.steps.length; i++) {
        t.steps[i].status = 'pending';
        t.steps[i].error = '';
        t.steps[i].attempts = 0;
        t.steps[i].result = rec();
        t.steps[i].evidence = rec();
      }
    }
    // 安全检查（只读角色或当前生效权限为 readonly 时，不允许重试操控/写入步骤）
    if (role === 'viewer' || this.ops.getEffective() === 'readonly') {
      for (let i = 0; i < t.steps.length; i++) {
        if (t.steps[i].status === 'pending' && !opIsReadOnly(t.steps[i].op, t.steps[i].args)) {
          return outErr('E_READONLY', '只读账号（viewer）不允许重试操控步骤', 'low');
        }
      }
    }
    t.status = 'queued';
    t.error = '';
    t.finished_at = '';
    await this.persist(t);
    const rt: TaskRuntime = this.getRt(taskId);
    rt.cancelled = false;
    rt.paused = false;
    this.ops.auditEvent(actor, role, 'HOST_TASK_RETRY', '', taskId, '重试步骤 ' + changed.toString() + ' 个', t.risk);
    this.scheduleSoon();
    const r: Record<string, Object> = rec();
    r['task'] = this.publicTask(t);
    return outOk('已重新入队重试', r, t.risk);
  }

  async update(args: Record<string, Object>, actor: string, role: string): Promise<HostOutcome> {
    if (role === 'viewer') {
      return outErr('E_READONLY', '只读账号（viewer）不允许编辑任务', 'low');
    }
    const taskId: string = gStr(args, 'task_id');
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    const allowed: boolean = t.status === 'planned' || t.status === 'awaiting_confirm' ||
      t.status === 'failed' || t.status === 'canceled' || t.status === 'rejected' || t.status === 'done';
    if (!allowed) {
      return outErr('E_BUSY', '当前状态 ' + t.status + ' 不允许编辑计划', t.risk);
    }
    const goal: string = gStr(args, 'goal');
    if (goal.length > 0) {
      t.goal = goal;
    }
    const stepsIn: Object[] | null = gArr(args, 'steps');
    const planIn: Record<string, Object> | null = gObj(args, 'plan');
    const src: Object[] | null = stepsIn ? stepsIn : (planIn ? gArr(planIn, 'steps') : null);
    if (src) {
      const maxSteps: number = this.ops.getConfig().max_steps;
      if (src.length === 0 || src.length > maxSteps) {
        return outErr('E_BAD_ARGS', '步骤数需在 1~' + maxSteps.toString() + ' 之间', t.risk);
      }
      const newSteps: TaskStep[] = [];
      let overallLvl: number = 0;
      for (let i = 0; i < src.length; i++) {
        const raw: Record<string, Object> = src[i] as Record<string, Object>;
        const op: string = gStr(raw, 'op', gStr(raw, 'action'));
        if (op.length === 0) {
          return outErr('E_BAD_ARGS', '第 ' + (i + 1).toString() + ' 步缺少 op', t.risk);
        }
        const stArgs: Record<string, Object> = gObj(raw, 'args') ? gObj(raw, 'args') as Record<string, Object> : rec();
        if (gStr(stArgs, 'op').length === 0) {
          stArgs['op'] = op;
        }
        const riskInfo: OpRisk = calcOpRisk(op, stArgs, (p: string): boolean => this.ops.control.isPathAllowed(p));
        if (riskInfo.lvl > overallLvl) {
          overallLvl = riskInfo.lvl;
        }
        const st: TaskStep = {
          idx: i + 1,
          title: gStr(raw, 'title', op),
          tool: gStr(raw, 'tool', 'host.act'),
          op: op,
          args: stArgs,
          risk: riskInfo.risk,
          confirm: riskInfo.lvl === 2 ? 'manual' : 'auto',
          blocked: riskInfo.lvl >= 3,
          verify: gObj(raw, 'verify') ? gObj(raw, 'verify') as Record<string, Object> : makeVerify(op, stArgs),
          status: 'pending',
          attempts: 0,
          started_at: '',
          finished_at: '',
          duration_ms: 0,
          result: rec(),
          evidence: rec(),
          error: ''
        };
        newSteps.push(st);
      }
      t.steps = newSteps;
      t.steps_total = newSteps.length;
      t.steps_done = 0;
      t.risk = overallLvl === 2 ? 'high' : (overallLvl === 1 ? 'medium' : 'low');
      t.plan['steps'] = this.publicSteps(newSteps);
      t.plan['risk'] = t.risk;
      t.plan['needs_confirm'] = overallLvl === 2;
      if (goal.length > 0) {
        t.plan['goal'] = goal;
      }
    }
    t.status = 'planned';
    t.approved = false;
    t.error = '';
    t.finished_at = '';
    t.result = rec();
    await this.persist(t);
    this.ops.auditEvent(actor, role, 'HOST_TASK_UPDATE', '', taskId, '编辑任务计划 steps=' + t.steps.length.toString(), t.risk);
    const r: Record<string, Object> = rec();
    r['task'] = this.publicTask(t);
    r['steps'] = this.publicSteps(t.steps);
    return outOk('任务计划已更新', r, t.risk);
  }

  async remove(taskId: string, actor: string, role: string): Promise<HostOutcome> {
    if (role === 'viewer') {
      return outErr('E_READONLY', '只读账号（viewer）不允许删除任务', 'low');
    }
    const t: HostTask | null = await this.ops.store.getTask(taskId, false);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    if (t.status === 'queued' || t.status === 'running' || t.status === 'paused' || t.status === 'awaiting_confirm') {
      return outErr('E_BUSY', '运行中/排队/待确认的任务不能删除，请先取消', t.risk);
    }
    await this.ops.store.deleteTask(taskId);
    this.runtime.delete(taskId);
    this.ops.auditEvent(actor, role, 'HOST_TASK_DELETE', '', taskId, '删除任务', t.risk);
    const r: Record<string, Object> = rec();
    r['task_id'] = taskId;
    r['deleted'] = true;
    return outOk('任务已删除', r, 'low');
  }

  async replay(taskId: string): Promise<HostOutcome> {
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    const r: Record<string, Object> = rec();
    r['mode'] = 'replay';
    r['recorded'] = true;
    r['note'] = '重放记录：仅返回已记录的步骤/结果/证据，不重新执行（重新执行请用 host.task.rerun）';
    r['task'] = this.publicTask(t);
    r['steps'] = this.publicSteps(t.steps);
    return outOk('任务回放记录', r, t.risk);
  }

  async rerun(taskId: string, args: Record<string, Object>, actor: string, role: string): Promise<HostOutcome> {
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    const stepArr: Record<string, Object>[] = [];
    for (let i = 0; i < t.steps.length; i++) {
      const s: TaskStep = t.steps[i];
      const o: Record<string, Object> = rec();
      o['title'] = s.title;
      o['op'] = s.op;
      o['args'] = s.args;
      o['verify'] = s.verify;
      stepArr.push(o);
    }
    const runArgs: Record<string, Object> = rec();
    runArgs['goal'] = t.goal;
    runArgs['title'] = t.title;
    runArgs['case_id'] = t.case_id;
    runArgs['steps'] = stepArr;
    const rerunPlan: Record<string, Object> = rec();
    rerunPlan['goal'] = t.goal;
    rerunPlan['summary'] = '重跑原任务 ' + t.id;
    rerunPlan['planner'] = 'rerun';
    rerunPlan['steps'] = t.plan['steps'] !== undefined ? t.plan['steps'] : new Array<Object>();
    runArgs['plan'] = rerunPlan;
    runArgs['sync'] = gBool(args, 'sync', false);
    runArgs['confirm'] = gBool(args, 'confirm', false);
    runArgs['use_llm'] = false;
    return await this.run(runArgs, actor, role, this.ops.getEffective());
  }

  async exportTask(taskId: string, actor: string, role: string): Promise<HostOutcome> {
    const t: HostTask | null = await this.ops.store.getTask(taskId, true);
    if (!t) {
      return outErr('E_NOT_FOUND', '任务不存在：' + taskId, 'low');
    }
    const payload: Record<string, Object> = rec();
    payload['task'] = this.publicTask(t);
    payload['steps'] = this.publicSteps(t.steps);
    const dir: string = this.ops.sense.getHostDir() + '/exports';
    this.ops.sense.mkdirs(dir);
    const path: string = dir + '/task_' + taskId + '.json';
    try {
      const f = fileIoOpen(path);
      fileIoWrite(f, JSON.stringify(payload));
      fileIoClose(f);
    } catch (e) {
      return outErr('E_INTERNAL', '导出失败：' + errMsg(e), t.risk);
    }
    const r: Record<string, Object> = rec();
    r['task_id'] = taskId;
    r['path'] = path;
    r['rel_path'] = 'host/exports/task_' + taskId + '.json';
    return outOk('已导出任务 JSON', r, t.risk);
  }

  async exportAll(actor: string, role: string): Promise<HostOutcome> {
    const tasks: HostTask[] = await this.ops.store.listTasks('', '', 200);
    const audit: Record<string, Object>[] = await this.ops.store.listAudit(500, '');
    const payload: Record<string, Object> = rec();
    payload['exported_at'] = nowStr();
    payload['platform'] = 'harmonyos';
    payload['tasks'] = tasks.length;
    payload['task_ids'] = tasks.map((t: HostTask): string => t.id);
    const full: Record<string, Object>[] = [];
    for (let i = 0; i < tasks.length; i++) {
      const t: HostTask | null = await this.ops.store.getTask(tasks[i].id, true);
      if (t) {
        const item: Record<string, Object> = rec();
        item['task'] = this.publicTask(t);
        item['steps'] = this.publicSteps(t.steps);
        full.push(item);
      }
    }
    payload['tasks_full'] = full;
    payload['audit'] = audit;
    const dir: string = this.ops.sense.getHostDir() + '/exports';
    this.ops.sense.mkdirs(dir);
    const stamp: string = nowStr().replace(/[-: ]/g, '');
    const path: string = dir + '/export_' + stamp + '.json';
    try {
      const f = fileIoOpen(path);
      fileIoWrite(f, JSON.stringify(payload));
      fileIoClose(f);
    } catch (e) {
      return outErr('E_INTERNAL', '导出失败：' + errMsg(e), 'low');
    }
    const r: Record<string, Object> = rec();
    r['path'] = path;
    r['rel_path'] = 'host/exports/export_' + stamp + '.json';
    r['tasks'] = tasks.length;
    r['audit_rows'] = audit.length;
    return outOk('已导出全部任务与审计', r, 'low');
  }
}

/* ---------------- 文本解析辅助 ---------------- */
function detectDanger(goal: string): string {
  const s: string = goal.toLowerCase();
  const patterns: string[] = ['删除文件', '删除目录', '删除文件夹', '删除全部', '删除所有', '格式化', '关机', '重启电脑',
    '重启系统', '杀掉进程', '杀死进程', '结束进程', 'taskkill', '任务管理器杀', '改注册表', '修改注册表', 'regedit',
    '绕过安全', '关闭自身', '退出犀照', '卸载', '清空磁盘', '清空数据', '清空回收站', 'rm -rf', 'format ', 'shutdown',
    'diskpart', 'bcdedit', 'remove-item', 'del /', 'rmdir /'];
  for (let i = 0; i < patterns.length; i++) {
    if (s.indexOf(patterns[i]) >= 0) {
      return '匹配危险关键词「' + patterns[i].trim() + '」';
    }
  }
  if (/删除.{0,6}(文件|目录|文件夹|数据|磁盘)/.test(s)) {
    return '包含删除文件/目录的操作';
  }
  if (/杀.{0,2}(进程|程序|应用)/.test(s)) {
    return '包含结束进程的操作';
  }
  return '';
}

function findFirst(s: string, words: string[]): number {
  let best: number = -1;
  for (let i = 0; i < words.length; i++) {
    const idx: number = s.indexOf(words[i]);
    if (idx >= 0 && (best < 0 || idx < best)) {
      best = idx;
    }
  }
  return best;
}

function extractTextAfterVerb(s: string): string {
  let t: string = s;
  const verbs: string[] = ['输入', '键入', '打字', '填写'];
  for (let i = 0; i < verbs.length; i++) {
    const idx: number = t.indexOf(verbs[i]);
    if (idx === 0) {
      t = t.substring(verbs[i].length).trim();
      break;
    }
  }
  t = t.replace(/^(文本|文字|内容|一下|：|:|\s)+/, '');
  return cleanQuoted(t);
}

function cleanQuoted(s: string): string {
  let t: string = s.trim();
  const quotes: string[] = ['"', '\'', '“', '”', '‘', '’', '「', '」', '《', '》'];
  for (let i = 0; i < quotes.length; i++) {
    if (t.startsWith(quotes[i])) {
      t = t.substring(1);
    }
    if (t.endsWith(quotes[i]) && quotes[i] !== '"' && quotes[i] !== '\'') {
      t = t.substring(0, t.length - 1);
    }
  }
  if (t.length >= 2 && t.startsWith('"') && t.endsWith('"')) {
    t = t.substring(1, t.length - 1);
  }
  if (t.length >= 2 && t.startsWith('\'') && t.endsWith('\'')) {
    t = t.substring(1, t.length - 1);
  }
  return t.trim();
}

/** 拆分组合目标为多个子句（然后/接着/并且/；/; 换行 -> / → / “并+动词”） */
function splitSegments(goal: string): string[] {
  const out: string[] = [];
  const delims: string[] = ['；', ';', '\n', '然后', '接着', '并且', '->', '→'];
  const verbAfterAnd: string[] = ['打开', '输入', '键入', '按', '点击', '单击', '双击', '截图', '截屏', '保存', '关闭',
    '最大化', '最小化', '还原', '恢复', '移动', '调整', '等待', '静音', '复制', '读取', '执行', '运行', '访问',
    '搜索', '查找', '把', '将', '拖', '滚', '音量'];
  let cur: string = '';
  let i: number = 0;
  while (i < goal.length) {
    let matched: number = 0;
    for (let d = 0; d < delims.length; d++) {
      const dl: string = delims[d];
      if (goal.startsWith(dl, i)) {
        matched = dl.length;
        break;
      }
    }
    if (matched === 0 && goal.charAt(i) === '并') {
      for (let v = 0; v < verbAfterAnd.length; v++) {
        if (goal.startsWith(verbAfterAnd[v], i + 1)) {
          matched = 1;
          break;
        }
      }
      // “并截图”等直接匹配，也处理“并打开”
    }
    if (matched > 0) {
      if (cur.trim().length > 0) {
        out.push(cur.trim());
      }
      cur = '';
      i += matched;
      continue;
    }
    cur += goal.charAt(i);
    i++;
  }
  if (cur.trim().length > 0) {
    out.push(cur.trim());
  }
  return out;
}

/** 提取字符串中的数字/坐标：支持 (x,y)、x,y、x y */
function extractPoints(s: string): number[] {
  const nums: number[] = [];
  const re: RegExp = /-?\d+/g;
  let m: RegExpExecArray | null = re.exec(s);
  while (m !== null) {
    const n: number = parseInt(m[0], 10);
    if (!isNaN(n)) {
      nums.push(n);
    }
    m = re.exec(s);
  }
  return nums;
}

function extractJsonObject(raw: string): string {
  const start: number = raw.indexOf('{');
  if (start < 0) {
    return '{}';
  }
  let depth: number = 0;
  let inStr: boolean = false;
  let esc: boolean = false;
  for (let i = start; i < raw.length; i++) {
    const ch: string = raw.charAt(i);
    if (inStr) {
      if (esc) {
        esc = false;
      } else if (ch === '\\') {
        esc = true;
      } else if (ch === '"') {
        inStr = false;
      }
      continue;
    }
    if (ch === '"') {
      inStr = true;
    } else if (ch === '{') {
      depth++;
    } else if (ch === '}') {
      depth--;
      if (depth === 0) {
        return raw.substring(start, i + 1);
      }
    }
  }
  return '{}';
}

/** 为各 op 生成默认验证规格 */
function makeVerify(op: string, args: Record<string, Object>): Record<string, Object> {
  const v: Record<string, Object> = rec();
  const a: Record<string, Object> = args ? args : rec();
  if (op === 'open_app') {
    v['type'] = 'window_appeared';
    const b: string = gStr(a, 'bundle', appBundleOf(gStr(a, 'app')));
    if (b.length > 0) {
      v['process'] = b;
    }
  } else if (op === 'window_maximize') {
    v['type'] = 'window_state';
    v['expect'] = 'maximized';
  } else if (op === 'window_minimize') {
    v['type'] = 'window_state';
    v['expect'] = 'minimized';
  } else if (op === 'window_restore') {
    v['type'] = 'window_state';
    v['expect'] = 'restored';
  } else if (op === 'screenshot') {
    v['type'] = 'screenshot_saved';
  } else if (op === 'volume_set') {
    v['type'] = 'volume_state';
    v['percent'] = gNum(a, 'percent', -1);
  } else if (op === 'volume_up' || op === 'volume_down') {
    v['type'] = 'volume_state';
  } else if (op === 'mute') {
    v['type'] = 'volume_state';
    if (a['mute'] !== undefined) {
      v['mute_specified'] = true;
      v['mute'] = gBool(a, 'mute', false);
    }
  } else if (op === 'clipboard_set') {
    v['type'] = 'clipboard_set';
    v['length'] = gStr(a, 'text').length;
  } else if (op === 'window_wait' || op === 'open_path' || op === 'open_url') {
    v['type'] = 'basic';
  } else if (op === 'window_list' || op === 'window_state' || op === 'clipboard_get' || op === 'volume_get') {
    v['type'] = op;
  } else if (op === '__snapshot__') {
    v['type'] = 'basic';
  } else {
    v['type'] = 'basic';
  }
  return v;
}

/* 文件写入辅助（使用 @kit.CoreFileKit fileIo） */
function fileIoOpen(path: string): fileIo.File {
  return fileIo.openSync(path, fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.TRUNC);
}

function fileIoWrite(f: fileIo.File, s: string): void {
  fileIo.writeSync(f.fd, s);
}

function fileIoClose(f: fileIo.File): void {
  fileIo.closeSync(f);
}

function setErrOnOutcome(o: HostOutcome, code: string, msg: string): void {
  o.ok = false;
  o.code = code;
  o.message = msg;
}
