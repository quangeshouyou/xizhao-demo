// 犀照鸿蒙电脑版 · 宿主操控总桥（host.* v1 契约实现）
// 职责：统一响应信封、RBAC/权限模式/确认令牌、host.sense/snapshot/act/plan/run/task.*/config/watch/audit/export/shot 路由、
// 结构化审计（host_audit）+ 全局哈希链（HOST_*）、页面结果回调与主动事件推送。
import xizhao from 'libxizhao.so';
import { common } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { fileIo } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { HostStore } from './HostStore';
import { HostSense, ShotOptions, ShotResult } from './HostSense';
import { HostControl, ActOutcome } from './HostControl';
import {
  HostTaskEngine, HostOps, HostOutcome, ExecCtx, OpRisk, calcOpRisk, opIsReadOnly,
  outOk, outErr
} from './HostTask';
import { HostWatchEngine, WatchOps } from './HostWatch';
import {
  HostConfig, defaultHostConfig, HostPermission, HostTask, TaskStep,
  rec, gStr, gNum, gBool, gObj, gArr, gStrList, parseRec, nowStr, nowMs, clipStr, clipUtf8,
  genId, simpleHash, errMsg, toJson, JSON_NULL
} from './HostTypes';

const TAG: string = 'XizhaoHost';

export type HostSendFn = (reqId: string, payload: string) => void;
export type HostEventFn = (name: string, payload: string) => void;

interface PermCtx {
  actor: string;
  role: string;
  mode: string;
  effective: string;
}

export class HostBridge implements HostOps, WatchOps {
  ctx: common.UIAbilityContext;
  dataDir: string;
  store: HostStore = new HostStore();
  sense: HostSense;
  control: HostControl;
  engine: HostTaskEngine;
  watch: HostWatchEngine;
  sender: HostSendFn | null = null;
  eventSender: HostEventFn | null = null;
  private config: HostConfig = defaultHostConfig();
  private effective: string = 'readonly';
  private initPromise: Promise<void> | null = null;
  private inited: boolean = false;
  private lastSenseAt: number = 0;
  private snapCacheAt: number = 0;
  private snapCache: Record<string, Object> = rec();

  constructor(ctx: common.UIAbilityContext, dataDir: string) {
    this.ctx = ctx;
    this.dataDir = dataDir;
    const token = (): string => {
      try {
        return xizhao.getSyncToken();
      } catch (e) {
        return '';
      }
    };
    this.store = new HostStore();
    this.sense = new HostSense(ctx, dataDir, token, this.store);
    this.sense.sessionProvider = (): Record<string, Object> => this.getSessionInfo();
    this.control = new HostControl(ctx, this.sense, dataDir);
    this.engine = new HostTaskEngine(this);
    this.watch = new HostWatchEngine(this, (): boolean => this.config.watch_enabled);
  }

  setSender(fn: HostSendFn): void {
    this.sender = fn;
  }

  setEventSender(fn: HostEventFn): void {
    this.eventSender = fn;
  }

  /** 初始化（幂等）：数据库、配置、启动恢复、焦点监听、调试自检钩子 */
  ensureInit(): Promise<void> {
    if (this.inited) {
      return Promise.resolve();
    }
    if (this.initPromise) {
      return this.initPromise;
    }
    this.initPromise = this.doInit();
    return this.initPromise;
  }

  private async doInit(): Promise<void> {
    try {
      await this.store.ensure(this.ctx);
      await this.loadConfig();
      try {
        const recovered: number = await this.store.recoverStaleTasks();
        if (recovered > 0) {
          this.auditEvent('system', 'system', 'HOST_RECOVER', '', '', '启动恢复：标记中断任务 ' + recovered.toString() + ' 个', 'low');
        }
      } catch (e) {
      }
      try {
        window.onApplicationFocusStateChange((focused: boolean) => {
          this.sense.appFocused = focused;
        });
      } catch (e2) {
      }
      try {
        await this.watch.ensureLoaded();
      } catch (e3) {
      }
      this.inited = true;
      this.startSelfTestPoller();
    } catch (e) {
      this.initPromise = null;
      hilog.error(0x0000, TAG, 'HostBridge init failed: %{public}s', JSON.stringify(e));
      throw e as Error;
    }
  }

  /* ---------------- 页面回调 ---------------- */
  private resolvePage(reqId: string, payload: string): void {
    if (this.sender) {
      try {
        this.sender(reqId, payload);
      } catch (e) {
      }
    }
  }

  /** 页面通过 xzNative.hostCall(reqId, action, argsJson) 进入 */
  handleCall(reqId: string, action: string, argsJson: string): void {
    this.handleAction(action, argsJson).then((payload: string) => {
      this.resolvePage(reqId, payload);
    }).catch((e: Object) => {
      const env: Record<string, Object> = rec();
      env['ok'] = false;
      env['action'] = action;
      env['code'] = 'E_INTERNAL';
      env['message'] = '宿主桥内部异常：' + errMsg(e);
      env['risk'] = 'low';
      env['result'] = rec();
      env['evidence'] = rec();
      env['ts'] = nowStr();
      this.resolvePage(reqId, JSON.stringify(env));
    });
  }

  async handleAction(actionName: string, argsJson: string): Promise<string> {
    const args: Record<string, Object> = parseRec(argsJson);
    const env: Record<string, Object> = await this.dispatch(actionName, args, argsJson.length);
    return JSON.stringify(env);
  }

  /** C 层宿主桥入口（Omni 中枢/助手工具/HTTP /host/action）：与页面调用同一 dispatch，
   *  但携带 C 侧已鉴权的调用身份 actor/role（与桌面端 XzHostActionEx(name,args,user,role) 同义）；
   *  actor/role 为空时回退进程内会话判定，页面桥仍走 handleAction 不受影响。 */
  async handleBridgeCall(actionName: string, argsJson: string, actor: string, role: string): Promise<string> {
    const args: Record<string, Object> = parseRec(argsJson);
    const env: Record<string, Object> = await this.dispatch(actionName, args, argsJson.length, actor, role);
    return JSON.stringify(env);
  }

  /* ---------------- 推送事件 ---------------- */
  pushEvent(name: string, payload: Record<string, Object>): void {
    if (this.eventSender) {
      try {
        this.eventSender(name, JSON.stringify(payload));
      } catch (e) {
      }
    }
  }

  /* ---------------- 会话 / 权限 / 配置 ---------------- */
  private rawSession(): Record<string, Object> {
    try {
      const s: string = xizhao.hostSession();
      if (s.startsWith('ERR')) {
        return rec();
      }
      return parseRec(s);
    } catch (e) {
      return rec();
    }
  }

  getSessionInfo(): Record<string, Object> {
    return this.rawSession();
  }

  private isLogged(): boolean {
    const s: Record<string, Object> = this.rawSession();
    return gBool(s, 'ok', false) && gStr(s, 'account').length > 0;
  }

  private normRole(inRole: string): string {
    const r: string = (inRole || '').toLowerCase();
    if (r === 'admin') {
      return 'admin';
    }
    if (r === 'operator' || r === 'oper') {
      return 'operator';
    }
    return 'viewer';
  }

  private normMode(inMode: string): string {
    const m: string = (inMode || '').toLowerCase();
    if (m === 'readonly' || m === '只读') {
      return 'readonly';
    }
    if (m === 'full' || m === '完全') {
      return 'full';
    }
    return 'standard';
  }

  private buildPerm(role: string, cfg: HostConfig): PermCtx {
    const mode: string = this.normMode(cfg.mode);
    let effective: string = mode;
    if (role === 'viewer') {
      effective = 'readonly';
    } else if (role === 'operator') {
      effective = mode === 'readonly' ? 'readonly' : 'standard';
    }
    return { actor: '', role: role, mode: mode, effective: effective };
  }

  async loadConfig(): Promise<HostConfig> {
    let raw: string = '';
    try {
      raw = xizhao.hostSettingGet('host_config');
    } catch (e) {
      raw = '';
    }
    if (!raw) {
      try {
        raw = await this.store.getConfigMirror();
      } catch (e2) {
      }
    }
    const d: HostConfig = defaultHostConfig();
    const p: Record<string, Object> = parseRec(raw);
    if (Object.keys(p).length === 0) {
      this.config = d;
      return d;
    }
    const cfg: HostConfig = {
      mode: this.normMode(gStr(p, 'mode', 'standard')),
      allow_shell: gBool(p, 'allow_shell', true),
      confirm_ttl_s: clampNum(gNum(p, 'confirm_ttl_s', 120), 10, 3600, 120),
      max_steps: clampNum(gNum(p, 'max_steps', 8), 1, 20, 8),
      step_timeout_ms: clampNum(gNum(p, 'step_timeout_ms', 15000), 500, 180000, 15000),
      task_timeout_ms: clampNum(gNum(p, 'task_timeout_ms', 120000), 1000, 900000, 120000),
      sense_min_interval_ms: clampNum(gNum(p, 'sense_min_interval_ms', 150), 0, 5000, 150),
      clipboard_redact: gBool(p, 'clipboard_redact', true),
      vision_enabled: gBool(p, 'vision_enabled', true),
      watch_enabled: gBool(p, 'watch_enabled', true),
      whitelist_dirs: gStrList(p['whitelist_dirs'])
    };
    this.config = cfg;
    this.control.setWhitelistDirs(cfg.whitelist_dirs);
    this.sense.senseMinIntervalMs = cfg.sense_min_interval_ms;
    return cfg;
  }

  private async saveConfig(cfg: HostConfig): Promise<void> {
    const s: string = JSON.stringify(cfg);
    try {
      xizhao.hostSettingSet('host_config', s);
    } catch (e) {
    }
    try {
      await this.store.setConfigMirror(s);
    } catch (e2) {
    }
    this.config = cfg;
    this.control.setWhitelistDirs(cfg.whitelist_dirs);
    this.sense.senseMinIntervalMs = cfg.sense_min_interval_ms;
  }

  /* ---------------- HostOps / WatchOps ---------------- */
  getConfig(): HostConfig {
    return this.config;
  }

  getEffective(): string {
    return this.effective;
  }

  auditEvent(actor: string, role: string, action: string, op: string, taskId: string, detail: string,
    risk: string): void {
    try {
      this.store.addAudit(actor, role, action, op, taskId, '', clipStr(detail, 600), 'OK', true, 0, risk);
    } catch (e) {
    }
    try {
      xizhao.hostAudit(actor, action, 'host', taskId.length > 0 ? taskId : (op.length > 0 ? op : action),
        clipUtf8(detail, 1000));
    } catch (e2) {
    }
  }

  /** 采集一步前后的简要证据（前后台窗口 + 截图元数据 + 指纹） */
  async captureBrief(actor: string, taskId: string): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    let fg: Record<string, Object> = rec();
    try {
      const wl: Record<string, Object> = await this.sense.listWindows(false);
      if (gObj(wl, 'foreground')) {
        fg = gObj(wl, 'foreground') as Record<string, Object>;
      }
    } catch (e) {
    }
    out['foreground'] = fg;
    try {
      const shot: ShotResult = await this.sense.captureShot({
        kind: 'task', actor: actor, taskId: taskId, thumbWidth: 1280, windowId: 0, save: true, quality: 80
      });
      if (shot.ok) {
        const m: Record<string, Object> = shot.meta;
        const sm: Record<string, Object> = rec();
        sm['id'] = gStr(m, 'id');
        sm['path'] = gStr(m, 'path');
        sm['rel_path'] = gStr(m, 'rel_path');
        sm['thumb_path'] = gStr(m, 'thumb_path');
        sm['thumb_rel'] = gStr(m, 'thumb_rel');
        sm['width'] = gNum(m, 'width');
        sm['height'] = gNum(m, 'height');
        sm['bytes'] = gNum(m, 'bytes');
        sm['sha256'] = gStr(m, 'sha256');
        out['shot'] = sm;
        const fpArr: Object[] = [];
        for (let i = 0; i < shot.fingerprint.length; i++) {
          fpArr.push(shot.fingerprint[i]);
        }
        out['_fp'] = fpArr;
      } else {
        const sf: Record<string, Object> = rec();
        sf['ok'] = false;
        sf['code'] = shot.code;
        sf['message'] = shot.message;
        out['shot'] = sf;
        out['_fp'] = [] as Object[];
      }
    } catch (e2) {
      out['_fp'] = [] as Object[];
    }
    return out;
  }

  /** 执行单个 host.act op（被 host.act 与任务步骤共用） */
  async execOp(op: string, args: Record<string, Object>, ctx: ExecCtx): Promise<Record<string, Object>> {
    let outcome: ActOutcome;
    try {
      outcome = await this.runOp(op, args, ctx);
    } catch (e) {
      outcome = {
        ok: false, code: 'E_INTERNAL', message: '执行异常：' + errMsg(e), risk: '',
        data: rec()
      };
    }
    const out: Record<string, Object> = rec();
    out['ok'] = outcome.ok;
    out['code'] = outcome.code;
    out['message'] = outcome.message;
    out['risk'] = outcome.risk;
    out['data'] = outcome.data;
    return out;
  }

  private async runOp(op: string, args: Record<string, Object>, ctx: ExecCtx): Promise<ActOutcome> {
    if (op === 'move') {
      const x: number = gNum(args, 'x', -1);
      const y: number = gNum(args, 'y', -1);
      if (x < 0 || y < 0) {
        return errAct('E_BAD_ARGS', '缺少鼠标目标坐标 x/y', 'low');
      }
      return this.control.inputMove(x, y);
    }
    if (op === 'click' || op === 'double_click' || op === 'right_click') {
      const x: number = gNum(args, 'x', -1);
      const y: number = gNum(args, 'y', -1);
      const button: string = op === 'right_click' ? 'right' : 'left';
      let count: number = gNum(args, 'count', op === 'double_click' ? 2 : 1);
      if (count < 1) {
        count = 1;
      }
      return this.control.inputClick(x, y, button, count);
    }
    if (op === 'drag') {
      const f: Record<string, Object> | null = gObj(args, 'from');
      const t: Record<string, Object> | null = gObj(args, 'to');
      const fx: number = f ? gNum(f, 'x', gNum(args, 'from_x', -1)) : gNum(args, 'from_x', -1);
      const fy: number = f ? gNum(f, 'y', gNum(args, 'from_y', -1)) : gNum(args, 'from_y', -1);
      const tx: number = t ? gNum(t, 'x', gNum(args, 'to_x', -1)) : gNum(args, 'to_x', -1);
      const ty: number = t ? gNum(t, 'y', gNum(args, 'to_y', -1)) : gNum(args, 'to_y', -1);
      if (fx < 0 || fy < 0 || tx < 0 || ty < 0) {
        return errAct('E_BAD_ARGS', 'drag 需要 from{x,y} 与 to{x,y}', 'low');
      }
      return this.control.inputDrag(fx, fy, tx, ty, gNum(args, 'duration_ms', 400));
    }
    if (op === 'scroll') {
      const dy: number = gNum(args, 'dy', 0);
      const dx: number = gNum(args, 'dx', 0);
      if (dy === 0 && dx === 0) {
        return errAct('E_BAD_ARGS', 'scroll 需要非零 dy（或 dx）', 'low');
      }
      const x: number = gNum(args, 'x', 0);
      const y: number = gNum(args, 'y', 0);
      return this.control.inputScroll(dx, dy, x, y);
    }
    if (op === 'type') {
      const text: string = gStr(args, 'text');
      if (text.length === 0) {
        return errAct('E_BAD_ARGS', 'type 需要 text', 'low');
      }
      return this.control.inputType(text, gBool(args, 'paste', false));
    }
    if (op === 'key') {
      let k: string = gStr(args, 'key');
      if (k.length === 0) {
        const ks: Object[] | null = gArr(args, 'keys');
        if (ks && ks.length > 0) {
          k = String(ks[0]);
        }
      }
      return this.control.inputKey(k);
    }
    if (op === 'hotkey') {
      let combo: string = gStr(args, 'keys');
      if (combo.length === 0) {
        combo = gStr(args, 'key');
      }
      return this.control.inputHotkey(combo);
    }
    if (op === 'wait') {
      let ms: number = gNum(args, 'ms', 1000);
      ms = Math.max(0, Math.min(10000, ms));
      const t0: number = nowMs();
      if (ctx.sleepAbort) {
        const sr: string = await ctx.sleepAbort(ms);
        if (sr === 'canceled') {
          return errAct('E_CANCELLED', '等待被取消', 'low');
        }
      } else {
        const end: number = nowMs() + ms;
        while (nowMs() < end) {
          await sleep(Math.min(100, Math.max(1, end - nowMs())));
        }
      }
      const d: Record<string, Object> = rec();
      d['ms'] = ms;
      d['waited_ms'] = nowMs() - t0;
      return okAct('已等待 ' + ms.toString() + 'ms', d, 'low');
    }
    if (op === 'screenshot') {
      return await this.opScreenshot(args, ctx.actor, ctx.taskId);
    }
    if (op === 'window_list') {
      const r: Record<string, Object> = await this.sense.listWindows(gBool(args, 'include_all', false));
      return okAct('已列出窗口 ' + gNum(r, 'count').toString() + ' 个', r, 'low');
    }
    if (op === 'window_state') {
      return this.control.windowState(gObj(args, 'target'));
    }
    if (op === 'clipboard_get') {
      return this.control.clipboardGet(gBool(args, 'mask', false), this.config.clipboard_redact);
    }
    if (op === 'clipboard_set') {
      return this.control.clipboardSet(gStr(args, 'text'));
    }
    if (op === 'volume_get') {
      return this.control.volumeGet();
    }
    if (op === 'volume_set') {
      return this.control.volumeSetPercent(gNum(args, 'percent', -1));
    }
    if (op === 'volume_up') {
      return this.control.volumeAdjust(Math.abs(gNum(args, 'delta', 10)));
    }
    if (op === 'volume_down') {
      return this.control.volumeAdjust(-Math.abs(gNum(args, 'delta', 10)));
    }
    if (op === 'mute') {
      let m: boolean | null = null;
      if (args['mute'] !== undefined) {
        m = gBool(args, 'mute', false);
      }
      return this.control.volumeMute(m);
    }
    if (op === 'media') {
      return this.control.mediaAction(gStr(args, 'action'));
    }
    if (op === 'window_activate' || op === 'window_minimize' || op === 'window_restore' ||
      op === 'window_maximize' || op === 'window_move' || op === 'window_resize' ||
      op === 'window_arrange' || op === 'window_minimize_others' ||
      op === 'window_minimize_all_except_self' || op === 'window_close') {
      return this.control.windowOp(op, args);
    }
    if (op === 'window_wait') {
      return this.control.windowWait(gObj(args, 'target'), gNum(args, 'timeout_ms', 5000));
    }
    if (op === 'open_app') {
      const path: string = gStr(args, 'path');
      const app: string = gStr(args, 'app');
      const bundleArg: string = gStr(args, 'bundle', gStr(args, 'bundleName'));
      if (app.length === 0 && bundleArg.length === 0 && path.length > 0) {
        return this.control.openPath(path);
      }
      return this.control.launchApp(app, bundleArg, gStr(args, 'ability', gStr(args, 'abilityName')),
        gStr(args, 'module', gStr(args, 'moduleName')));
    }
    if (op === 'open_path') {
      return this.control.openPath(gStr(args, 'path'));
    }
    if (op === 'open_url') {
      return this.control.openUrl(gStr(args, 'url'));
    }
    if (op === 'open_latest' || op === 'find_file') {
      return await this.opFindFile(op, args);
    }
    if (op === 'shell') {
      return await this.control.shell(gStr(args, 'cmd', gStr(args, 'command')));
    }
    if (op === 'notification' || op === 'notify') {
      return await this.control.notify(gStr(args, 'title', '犀照'), gStr(args, 'text', gStr(args, 'message')));
    }
    if (op === 'capabilities' || op === 'host_capabilities' || op === 'capability_probe') {
      return await this.control.capabilities();
    }
    if (op === 'input_auth_status' || op === 'input_probe' || op === 'input_permission_status') {
      return await this.control.inputAuthStatus();
    }
    if (op === 'input_authorize' || op === 'input_request_permission' || op === 'input_permission_request') {
      return await this.control.inputAuthorize();
    }
    if (op === 'input_revoke' || op === 'input_revoke_permission' || op === 'input_cancel_authorization') {
      return await this.control.inputRevoke();
    }
    return errAct('E_UNSUPPORTED', '不支持的操作：' + op, '');
  }

  private async opFindFile(op: string, args: Record<string, Object>): Promise<ActOutcome> {
    const keywords: string[] = gStrList(args['keywords']);
    let q: string = gStr(args, 'q');
    if (q.length === 0 && keywords.length > 0) {
      q = keywords[0];
    }
    let kind: string = gStr(args, 'kind', 'any');
    if (kind !== 'dir' && kind !== 'file') {
      kind = 'any';
    }
    const rootsKeys: string = gStrList(args['roots']).join(',');
    const maxItems: number = clampNum(gNum(args, 'max', 30), 1, 100, 30);
    const found: Record<string, Object> = this.sense.searchFiles(q.toLowerCase(), kind, rootsKeys, maxItems, 4);
    const items: Object[] | null = gArr(found, 'items');
    const d: Record<string, Object> = rec();
    d['count'] = gNum(found, 'count');
    d['scanned'] = gNum(found, 'scanned');
    d['roots'] = found['roots'];
    d['items'] = items ? items : [];
    if (op === 'find_file') {
      return okAct('找到 ' + gNum(found, 'count').toString() + ' 项', d, gBool(args, 'open', false) ? 'medium' : 'low');
    }
    // open_latest：取修改时间最新的一项并打开
    if (!items || items.length === 0) {
      return errAct('E_NOT_FOUND', '未在允许目录中找到匹配的文件/文件夹', gBool(args, 'open', true) ? 'medium' : 'low');
    }
    const first: Record<string, Object> = items[0] as Record<string, Object>;
    const path: string = gStr(first, 'path');
    let opened: boolean = false;
    let openMsg: string = '';
    if (gBool(args, 'open', true)) {
      const oo: ActOutcome = await this.control.openPath(path);
      opened = oo.ok;
      openMsg = oo.message;
      if (!oo.ok) {
        d['open_error'] = oo.code + ': ' + oo.message;
      }
    }
    const res: Record<string, Object> = rec();
    res['found'] = true;
    res['path'] = path;
    res['name'] = gStr(first, 'name');
    res['is_dir'] = gBool(first, 'is_dir');
    res['modified'] = gStr(first, 'modified');
    res['opened'] = opened;
    res['items_count'] = gNum(found, 'count');
    if (opened) {
      return okAct('已打开最新' + (gBool(first, 'is_dir') ? '文件夹' : '文件') + '：' + gStr(first, 'name'), res,
        gBool(args, 'open', true) ? 'medium' : 'low');
    }
    if (gBool(args, 'open', true) && openMsg.length > 0) {
      return errAct('E_INTERNAL', openMsg, 'medium');
    }
    return okAct('最新' + (gBool(first, 'is_dir') ? '文件夹' : '文件') + '：' + gStr(first, 'name'), res, 'low');
  }

  /* ---------------- 截图 / 图像 ---------------- */
  private async opScreenshot(args: Record<string, Object>, actor: string, taskId: string): Promise<ActOutcome> {
    const scope: string = gStr(args, 'scope', 'full');
    const wantThumb: boolean = gBool(args, 'thumbnail', true);
    let winId: number = 0;
    if (scope === 'window') {
      const wobj: Record<string, Object> = rec();
      const fw: Record<string, Object> | null = await this.sense.findWindow(gObj(args, 'window'));
      if (fw) {
        winId = gNum(fw, 'windowId');
      }
    }
    const shot: ShotResult = await this.sense.captureShot({
      kind: 'screen', actor: actor, taskId: taskId, thumbWidth: wantThumb ? 960 : 0,
      windowId: winId, save: true, quality: 85
    });
    if (!shot.ok) {
      return errAct(shot.code, shot.message, 'low');
    }
    const res: Record<string, Object> = rec();
    const m: Record<string, Object> = shot.meta;
    const keys: string[] = Object.keys(m);
    for (let i = 0; i < keys.length; i++) {
      res[keys[i]] = m[keys[i]];
    }
    if (!wantThumb) {
      res['thumbnail'] = rec();
    }
    const save: string = gStr(args, 'save');
    if (save.length > 0) {
      const rel: string = sanitizeRel(save);
      if (rel.length === 0) {
        return okAct('截图完成（保存目录非法已忽略）', res, 'low');
      }
      const dir: string = this.sense.getHostDir() + '/files/' + rel;
      this.sense.mkdirs(dir);
      let name: string = gStr(args, 'name', gStr(m, 'id') + '.jpg');
      name = name.replace(/[\\/:*?"<>|]/g, '_');
      if (name.indexOf('.') < 0) {
        name += '.jpg';
      }
      const dst: string = dir + '/' + name;
      const src: string = gStr(m, 'path');
      let copied: boolean = false;
      if (src.length > 0) {
        try {
          const buf: ArrayBuffer = readFileBuffer(src);
          const f: fileIo.File = fileIo.openSync(dst, fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.TRUNC);
          fileIo.writeSync(f.fd, buf);
          fileIo.closeSync(f);
          copied = true;
        } catch (e) {
          copied = false;
        }
      }
      if (copied) {
        res['saved_path'] = dst;
        res['saved_rel'] = 'host/files/' + rel + '/' + name;
        res['save'] = rel;
      } else {
        res['save_error'] = '保存到目录失败';
      }
    }
    return okAct('截图成功（' + gNum(m, 'width').toString() + '×' + gNum(m, 'height').toString() + '）', res, 'low');
  }

  async opShot(args: Record<string, Object>): Promise<HostOutcome> {
    const id: string = gStr(args, 'id');
    const wantThumb: boolean = gBool(args, 'thumb', false);
    let path: string = '';
    let relPath: string = '';
    let idOut: string = id;
    let width: number = 0;
    let height: number = 0;
    if (id.length > 0) {
      const row: Record<string, Object> | null = await this.store.getShot(id);
      if (!row) {
        return outErr('E_NOT_FOUND', '截图记录不存在：' + id, 'low');
      }
      path = wantThumb && gStr(row, 'thumb_path').length > 0 ? gStr(row, 'thumb_path') : gStr(row, 'path');
      relPath = wantThumb && gStr(row, 'thumb_rel').length > 0 ? gStr(row, 'thumb_rel') : gStr(row, 'rel_path');
      width = gNum(row, 'width');
      height = gNum(row, 'height');
    } else {
      const p: string = gStr(args, 'path');
      if (p.length === 0) {
        return outErr('E_BAD_ARGS', 'host.shot 需要 id 或 path', 'low');
      }
      const norm: string = p.replace(/\\/g, '/');
      const shotsDir: string = this.sense.getShotsDir().replace(/\\/g, '/');
      if (norm.indexOf('..') >= 0 || (norm !== shotsDir && !norm.startsWith(shotsDir + '/'))) {
        return outErr('E_PERMISSION_DENIED', 'host.shot 仅允许读取 host 截图目录内的文件', 'low');
      }
      path = p;
    }
    let buf: ArrayBuffer;
    try {
      buf = readFileBuffer(path);
    } catch (e) {
      return outErr('E_NOT_FOUND', '读取截图文件失败：' + errMsg(e), 'low');
    }
    const helper: util.Base64Helper = new util.Base64Helper();
    const b64: string = helper.encodeToStringSync(new Uint8Array(buf));
    const r: Record<string, Object> = rec();
    r['id'] = idOut;
    r['path'] = path;
    r['rel_path'] = relPath;
    r['mime'] = path.toLowerCase().endsWith('.png') ? 'image/png' : 'image/jpeg';
    r['bytes'] = buf.byteLength;
    r['width'] = width;
    r['height'] = height;
    r['base64'] = b64;
    return outOk('截图数据已读取', r, 'low');
  }

  /* ---------------- 感知入口 ---------------- */
  private async doSense(argsIn: Record<string, Object>, snapshot: boolean): Promise<Record<string, Object>> {
    const cfg: HostConfig = this.config;
    const args: Record<string, Object> = rec();
    const keys: string[] = Object.keys(argsIn);
    for (let i = 0; i < keys.length; i++) {
      args[keys[i]] = argsIn[keys[i]];
    }
    if (snapshot) {
      if (args['what'] === undefined) {
        args['what'] = ['screen', 'windows', 'processes', 'system'];
      }
      if (gObj(args, 'screen') === null) {
        const sa: Record<string, Object> = rec();
        sa['thumbnail'] = true;
        sa['save'] = gBool(argsIn, 'save', true);
        args['screen'] = sa;
      } else {
        const sa2: Record<string, Object> = gObj(args, 'screen') as Record<string, Object>;
        if (sa2['thumbnail'] === undefined) {
          sa2['thumbnail'] = true;
        }
      }
      if (gObj(args, 'processes') === null) {
        const pa: Record<string, Object> = rec();
        pa['limit'] = 12;
        pa['cpu_sample'] = true;
        args['processes'] = pa;
      }
    }
    const force: boolean = gBool(argsIn, 'force', false) || gBool(argsIn, 'fresh', false);
    if (snapshot && !force) {
      const cacheMs: number = clampNum(gNum(argsIn, 'cache_ms', 600), 0, 10000, 600);
      if (cacheMs > 0 && this.snapCacheAt > 0 && nowMs() - this.snapCacheAt < cacheMs &&
        Object.keys(this.snapCache).length > 0) {
        const cached: Record<string, Object> = rec();
        const ck: string[] = Object.keys(this.snapCache);
        for (let i = 0; i < ck.length; i++) {
          cached[ck[i]] = this.snapCache[ck[i]];
        }
        cached['cached'] = true;
        return cached;
      }
    }
    args['_actor'] = gBool(argsIn, '_is_task', false) ? gStr(argsIn, '_actor', 'admin') : gStr(argsIn, '_actor', 'admin');
    args['_task_id'] = gStr(argsIn, '_task_id', '');
    const res: Record<string, Object> = await this.sense.sense(args, cfg.clipboard_redact, cfg.vision_enabled, force);
    if (snapshot) {
      if (!gBool(res, 'ok', true) && gStr(res, 'code') === 'E_THROTTLED') {
        return res;
      }
      this.snapCacheAt = nowMs();
      this.snapCache = res;
      res['cached'] = false;
    }
    return res;
  }

  /* ---------------- host.act 主处理 ---------------- */
  private async handleAct(args: Record<string, Object>, perm: PermCtx, cfg: HostConfig,
    env: Record<string, Object>): Promise<void> {
    const op: string = gStr(args, 'op', gStr(args, 'action', gStr(args, 'type')));
    if (op.length === 0) {
      applyOutcome(env, outErr('E_BAD_ARGS', '缺少 op（操作名）', 'low'));
      return;
    }
    const pathAllowed = (p: string): boolean => this.control.isPathAllowed(p);
    const riskInfo: OpRisk = calcOpRisk(op, args, pathAllowed);
    env['risk'] = riskInfo.risk;
    // 1) 只读模式/只读角色
    if (perm.effective === 'readonly' && !opIsReadOnly(op, args)) {
      applyOutcome(env, outErr(op === 'shell' ? 'E_READONLY' : 'E_READONLY',
        '只读模式/只读角色下仅允许感知与查询操作，已拒绝：' + op, riskInfo.risk));
      return;
    }
    // 2) 危险/不支持
    if (riskInfo.lvl >= 3) {
      if (riskInfo.unsupported) {
        applyOutcome(env, outErr('E_UNSUPPORTED', '不支持的操作：' + op, 'blocked'));
      } else {
        applyOutcome(env, outErr('E_BLOCKED', '安全策略拒绝：' + (riskInfo.reason.length > 0 ? riskInfo.reason : op), 'blocked'));
      }
      return;
    }
    // 3) Shell 附加限制
    if (op === 'shell') {
      if (!cfg.allow_shell) {
        applyOutcome(env, outErr('E_BLOCKED', 'Shell 已在配置中禁用（allow_shell=false）', 'blocked'));
        return;
      }
      const cls: Record<string, Object> = classifyShellLocal(gStr(args, 'cmd', gStr(args, 'command')));
      if (gNum(cls, 'cls', -1) === 1 && !(perm.role === 'admin' && perm.effective === 'full')) {
        applyOutcome(env, outErr('E_BLOCKED', '扩展白名单 Shell 命令仅管理员在完全模式（full）下可用', 'high'));
        return;
      }
    }
    // 4) 高风险二次确认
    if (riskInfo.lvl === 2) {
      const confirmIn: Object | undefined = args['confirm'];
      const cleanArgs: Record<string, Object> = rec();
      const ck: string[] = Object.keys(args);
      for (let i = 0; i < ck.length; i++) {
        if (ck[i] !== 'confirm') {
          cleanArgs[ck[i]] = args[ck[i]];
        }
      }
      const argsHash: string = simpleHash(canonicalJson(cleanArgs));
      let confirmed: boolean = false;
      if (typeof confirmIn === 'string' && (confirmIn as string).startsWith('hc_')) {
        const token: string = confirmIn as string;
        try {
          confirmed = await this.store.consumeConfirm(token, perm.actor, 'host.act', argsHash);
        } catch (e) {
          confirmed = false;
        }
        if (!confirmed) {
          applyOutcome(env, outErr('E_CONFIRM_INVALID', '确认令牌无效、已过期、已使用或与参数不匹配', 'high'));
          return;
        }
      } else if (confirmIn === true || confirmIn === 'true') {
        if (perm.role === 'admin' && perm.effective === 'full') {
          confirmed = true;
        } else {
          applyOutcome(env, outErr('E_CONFIRM_INVALID', 'confirm:true 仅管理员在完全模式下可用；其他情况请先获取并携带 confirm_token', 'high'));
          return;
        }
      } else {
        const token: string = genId('hc_', 16);
        try {
          await this.store.saveConfirm(token, perm.actor, 'host.act', argsHash, 'high', cfg.confirm_ttl_s,
            op + ' 高风险操作待确认');
        } catch (e2) {
        }
        env['ok'] = false;
        env['code'] = 'E_CONFIRM_REQUIRED';
        env['message'] = '高风险操作需二次确认：请在同一请求中携带 confirm="' + token + '" 重新调用（' +
        cfg.confirm_ttl_s.toString() + ' 秒内有效，一次性）';
        env['need_confirm'] = true;
        env['confirm_token'] = token;
        env['risk'] = 'high';
        const preview: Record<string, Object> = rec();
        preview['op'] = op;
        preview['args'] = sanitizeActArgs(op, args);
        preview['risk'] = 'high';
        preview['reason'] = riskInfo.reason;
        preview['ttl_s'] = cfg.confirm_ttl_s;
        const resObj: Record<string, Object> = rec();
        resObj['preview'] = preview;
        resObj['confirm_token'] = token;
        env['result'] = resObj;
        setErrObj(env, 'E_CONFIRM_REQUIRED', gStr(env, 'message'));
        return;
      }
    }
    // 5) 证据采集（before/after）
    const evArg: Object | undefined = args['evidence'];
    const wantEvidence: boolean = evArg === true || evArg === 'before_after' || evArg === 'true';
    let before: Record<string, Object> | null = null;
    let after: Record<string, Object> | null = null;
    const ctx: ExecCtx = {
      taskId: gStr(args, 'task_id'),
      actor: perm.actor,
      role: perm.role,
      effective: perm.effective
    };
    if (wantEvidence) {
      before = await this.captureBrief(perm.actor, ctx.taskId);
    }
    const t0: number = nowMs();
    const opOut: Record<string, Object> = await this.execOp(op, args, ctx);
    const durMs: number = nowMs() - t0;
    if (wantEvidence) {
      after = await this.captureBrief(perm.actor, ctx.taskId);
    }
    env['result'] = gObj(opOut, 'data') ? gObj(opOut, 'data') as Record<string, Object> : rec();
    if (gBool(opOut, 'ok', false)) {
      env['ok'] = true;
      env['code'] = 'OK';
      env['message'] = gStr(opOut, 'message', '操作成功');
      const rk: string = gStr(opOut, 'risk');
      env['risk'] = rk.length > 0 ? rk : riskInfo.risk;
      setErrObj(env, 'OK', gStr(env, 'message'));
    } else {
      applyOutcome(env, outErr(gStr(opOut, 'code', 'E_INTERNAL'), gStr(opOut, 'message', '操作失败'),
        riskInfo.risk));
    }
    if (wantEvidence && before && after) {
      const evidence: Record<string, Object> = rec();
      evidence['before'] = briefToPublic(before);
      evidence['after'] = briefToPublic(after);
      const fpB: Object[] = fpFromBrief(before);
      const fpA: Object[] = fpFromBrief(after);
      let diff: number = -1;
      if (fpB.length > 0 && fpA.length > 0) {
        const a: number[] = [];
        const b: number[] = [];
        for (let i = 0; i < fpB.length; i++) {
          a.push(typeof fpB[i] === 'number' ? fpB[i] as number : 0);
        }
        for (let i = 0; i < fpA.length; i++) {
          b.push(typeof fpA[i] === 'number' ? fpA[i] as number : 0);
        }
        diff = this.sense.compareFingerprints(a, b);
      }
      evidence['diff_percent'] = diff;
      const verify: Record<string, Object> = rec();
      verify['type'] = 'act';
      verify['ok'] = gBool(opOut, 'ok', false);
      verify['detail'] = gBool(opOut, 'ok', false) ? ('耗时 ' + durMs.toString() + 'ms') : gStr(opOut, 'message');
      evidence['verify'] = verify;
      env['evidence'] = evidence;
    }
  }

  /* ---------------- 配置 / 审计 / 导出 ---------------- */
  private async handleConfig(args: Record<string, Object>, perm: PermCtx, cfg: HostConfig,
    env: Record<string, Object>): Promise<void> {
    const act: string = gStr(args, 'action', 'get').toLowerCase();
    if (act === 'get') {
      const r: Record<string, Object> = rec();
      r['config'] = configToObj(cfg);
      r['platform'] = 'harmonyos';
      applyOutcome(env, outOk('当前宿主配置', r, 'low'));
      return;
    }
    if (perm.role !== 'admin') {
      applyOutcome(env, outErr('E_PERMISSION_DENIED', '仅管理员（admin）可修改宿主配置', 'low'));
      return;
    }
    if (act === 'reset') {
      const d: HostConfig = defaultHostConfig();
      await this.saveConfig(d);
      this.auditEvent(perm.actor, perm.role, 'HOST_CONFIG_SET', 'reset', '', '重置宿主配置为默认值', 'low');
      const r: Record<string, Object> = rec();
      r['config'] = configToObj(d);
      applyOutcome(env, outOk('已重置为默认配置', r, 'low'));
      env['risk'] = 'medium';
      return;
    }
    if (act === 'set' || act === 'save') {
      const patch: Record<string, Object> = gObj(args, 'config') ? gObj(args, 'config') as Record<string, Object> : args;
      if (patch['mode'] !== undefined) {
        const mv: string = gStr(patch, 'mode').toLowerCase();
        if (mv !== 'readonly' && mv !== 'standard' && mv !== 'full' && mv !== '只读' && mv !== '完全') {
          applyOutcome(env, outErr('E_BAD_ARGS', 'mode 仅支持 readonly/standard/full', 'low'));
          return;
        }
      }
      const next: HostConfig = {
        mode: patch['mode'] !== undefined ? this.normMode(gStr(patch, 'mode')) : cfg.mode,
        allow_shell: patch['allow_shell'] !== undefined ? gBool(patch, 'allow_shell') : cfg.allow_shell,
        confirm_ttl_s: patch['confirm_ttl_s'] !== undefined ? clampNum(gNum(patch, 'confirm_ttl_s'), 10, 3600, 120) : cfg.confirm_ttl_s,
        max_steps: patch['max_steps'] !== undefined ? clampNum(gNum(patch, 'max_steps'), 1, 20, 8) : cfg.max_steps,
        step_timeout_ms: patch['step_timeout_ms'] !== undefined ? clampNum(gNum(patch, 'step_timeout_ms'), 500, 180000, 15000) : cfg.step_timeout_ms,
        task_timeout_ms: patch['task_timeout_ms'] !== undefined ? clampNum(gNum(patch, 'task_timeout_ms'), 1000, 900000, 120000) : cfg.task_timeout_ms,
        sense_min_interval_ms: patch['sense_min_interval_ms'] !== undefined ? clampNum(gNum(patch, 'sense_min_interval_ms'), 0, 5000, 150) : cfg.sense_min_interval_ms,
        clipboard_redact: patch['clipboard_redact'] !== undefined ? gBool(patch, 'clipboard_redact') : cfg.clipboard_redact,
        vision_enabled: patch['vision_enabled'] !== undefined ? gBool(patch, 'vision_enabled') : cfg.vision_enabled,
        watch_enabled: patch['watch_enabled'] !== undefined ? gBool(patch, 'watch_enabled') : cfg.watch_enabled,
        whitelist_dirs: patch['whitelist_dirs'] !== undefined ? gStrList(patch['whitelist_dirs']) : cfg.whitelist_dirs
      };
      await this.saveConfig(next);
      this.auditEvent(perm.actor, perm.role, 'HOST_CONFIG_SET', 'set', '',
        'mode=' + next.mode + ' allow_shell=' + (next.allow_shell ? '1' : '0') + ' max_steps=' + next.max_steps.toString(), 'low');
      const r: Record<string, Object> = rec();
      r['config'] = configToObj(next);
      const eff: Record<string, Object> = rec();
      eff['role'] = perm.role;
      eff['configured_mode'] = next.mode;
      eff['effective'] = this.buildPerm(perm.role, next).effective;
      r['effective'] = eff;
      applyOutcome(env, outOk('配置已更新', r, 'low'));
      env['risk'] = 'medium';
      return;
    }
    applyOutcome(env, outErr('E_BAD_ARGS', 'host.config action 仅支持 get/set/reset', 'low'));
  }

  private async handleAudit(args: Record<string, Object>): Promise<HostOutcome> {
    const limit: number = clampNum(gNum(args, 'limit', 100), 1, 500, 100);
    const taskId: string = gStr(args, 'task_id');
    const rows: Record<string, Object>[] = await this.store.listAudit(limit, taskId);
    const r: Record<string, Object> = rec();
    r['events'] = rows;
    r['audit'] = rows;
    r['count'] = rows.length;
    r['note'] = '结构化宿主审计 host_audit（同时已写入统一 SHA-256 审计链 HOST_* 事件）';
    return outOk('宿主审计记录', r, 'low');
  }

  /* ---------------- 统一分发 ---------------- */
  async dispatch(actionName: string, args: Record<string, Object>, rawLen: number,
    ctxActor: string = '', ctxRole: string = ''): Promise<Record<string, Object>> {
    const tStart: number = nowMs();
    const action: string = (actionName || '').trim();
    const cfg0: HostConfig = this.config;
    const env: Record<string, Object> = rec();
    env['ok'] = false;
    env['action'] = action;
    env['code'] = 'OK';
    env['message'] = '';
    env['risk'] = 'low';
    env['result'] = rec();
    env['evidence'] = rec();
    env['error'] = JSON_NULL;
    env['need_confirm'] = false;
    env['confirm_token'] = '';
    env['ts'] = nowStr();
    const perm: PermCtx = { actor: 'anonymous', role: 'viewer', mode: cfg0.mode, effective: 'readonly' };
    try {
      await this.ensureInit();
    } catch (e) {
      applyOutcome(env, outErr('E_INTERNAL', '宿主初始化失败：' + errMsg(e), 'low'));
      return env;
    }
    let cfg: HostConfig = this.config;
    // 会话与权限
    const sess: Record<string, Object> = this.rawSession();
    let logged: boolean = gBool(sess, 'ok', false) && gStr(sess, 'account').length > 0;
    let actor: string = logged ? gStr(sess, 'account', 'admin') : 'anonymous';
    let role: string = logged ? this.normRole(gStr(sess, 'role', 'viewer')) : 'viewer';
    /* C 层直通调用（Omni/助手/HTTP）由 C 侧按令牌会话判定身份后传入；页面桥不传，仍按 Web 会话判定 */
    if (ctxActor.length > 0 && ctxRole.length > 0) {
      logged = true;
      actor = ctxActor;
      role = this.normRole(ctxRole);
    }
    const p: PermCtx = this.buildPerm(role, cfg);
    p.actor = actor;
    this.effective = p.effective;
    const permObj: Record<string, Object> = rec();
    permObj['role'] = p.role;
    permObj['mode'] = p.mode;
    permObj['effective'] = p.effective;
    env['permission'] = permObj;
    env['risk'] = 'low';

    if (!logged) {
      applyOutcome(env, outErr('E_PERMISSION_DENIED', '未登录，请先登录后再使用宿主操控（host.*）', 'low'));
      await this.finalAudit(action, args, env, actor, role, tStart);
      return env;
    }
    if (action === '') {
      applyOutcome(env, outErr('E_UNKNOWN_ACTION', '缺少动作名', 'low'));
      await this.finalAudit(action, args, env, actor, role, tStart);
      return env;
    }
    if (!action.startsWith('host.')) {
      applyOutcome(env, outErr('E_UNKNOWN_ACTION', '未知动作：' + action, 'low'));
      await this.finalAudit(action, args, env, actor, role, tStart);
      return env;
    }

    try {
      if (action === 'host.sense') {
        const r: Record<string, Object> = await this.doSense(args, false);
        if (gBool(r, 'ok', true) === false) {
          const sub: Record<string, Object> = rec();
          const okVal: boolean = gBool(r, 'ok', false);
          env['ok'] = okVal;
          env['code'] = gStr(r, 'code', 'E_THROTTLED');
          env['message'] = gStr(r, 'message', '感知失败');
          env['result'] = r;
          setErrObj(env, gStr(env, 'code'), gStr(env, 'message'));
          env['_skipDefaultAudit'] = false;
        } else {
          const out: Record<string, Object> = rec();
          const ks: string[] = Object.keys(r);
          for (let i = 0; i < ks.length; i++) {
            out[ks[i]] = r[ks[i]];
          }
          env['ok'] = true;
          env['code'] = 'OK';
          env['message'] = '感知完成';
          env['result'] = out;
          setErrObj(env, 'OK', '感知完成');
        }
      } else if (action === 'host.snapshot') {
        const r: Record<string, Object> = await this.doSense(args, true);
        if (gBool(r, 'ok', true) === false && gStr(r, 'code') === 'E_THROTTLED') {
          env['ok'] = false;
          env['code'] = 'E_THROTTLED';
          env['message'] = gStr(r, 'message', '感知过于频繁');
          env['result'] = r;
          setErrObj(env, 'E_THROTTLED', gStr(env, 'message'));
        } else {
          env['ok'] = true;
          env['code'] = 'OK';
          env['message'] = '快照完成';
          env['result'] = r;
          setErrObj(env, 'OK', '快照完成');
        }
      } else if (action === 'host.act') {
        await this.handleAct(args, p, cfg, env);
      } else if (action === 'host.plan') {
        const o: HostOutcome = await this.engine.plan(gStr(args, 'goal'), gBool(args, 'use_llm', false),
          actor, role, p.effective);
        // 与桌面端一致：result.plan 嵌套 + plan 字段平铺；blocked → E_BLOCKED；无步骤 → E_UNSUPPORTED
        const planObj: Record<string, Object> = o.result ? o.result : rec();
        const flat: Record<string, Object> = rec();
        const pk: string[] = Object.keys(planObj);
        for (let i = 0; i < pk.length; i++) {
          flat[pk[i]] = planObj[pk[i]];
        }
        flat['plan'] = planObj;
        o.result = flat;
        const riskP: string = gStr(planObj, 'risk', 'low');
        const stepArrP: Object[] | null = gArr(planObj, 'steps');
        const stepCntP: number = stepArrP ? stepArrP.length : 0;
        if (riskP === 'blocked') {
          o.ok = false;
          o.code = 'E_BLOCKED';
          o.message = '目标涉及高风险/破坏性操作，已被安全审查拒绝';
        } else if (stepCntP === 0) {
          o.ok = false;
          o.code = 'E_UNSUPPORTED';
          o.message = '本地规则未命中且无法由大模型生成计划（请给出更具体的目标）';
        } else {
          o.ok = true;
          o.code = 'OK';
          o.message = gBool(planObj, 'needs_confirm', false) ? '规划完成（含高风险步骤，需确认后执行）' : '规划完成';
        }
        applyOutcome(env, o);
      } else if (action === 'host.run' || action === 'host.task.run') {
        const o: HostOutcome = await this.engine.run(args, actor, role, p.effective);
        applyOutcome(env, o);
      } else if (action === 'host.task.status') {
        applyOutcome(env, await this.engine.status(gStr(args, 'task_id')));
      } else if (action === 'host.task.get') {
        applyOutcome(env, await this.engine.get(gStr(args, 'task_id')));
      } else if (action === 'host.task.list' || action === 'host.task.history') {
        applyOutcome(env, await this.engine.list(args));
      } else if (action === 'host.task.confirm') {
        applyOutcome(env, await this.engine.confirm(args, actor, role));
      } else if (action === 'host.task.pause') {
        if (p.effective === 'readonly') {
          applyOutcome(env, outErr('E_READONLY', '只读账号不允许暂停任务', 'low'));
        } else {
          applyOutcome(env, await this.engine.pause(gStr(args, 'task_id')));
        }
      } else if (action === 'host.task.resume') {
        if (p.effective === 'readonly') {
          applyOutcome(env, outErr('E_READONLY', '只读账号不允许恢复任务', 'low'));
        } else {
          applyOutcome(env, await this.engine.resume(gStr(args, 'task_id')));
        }
      } else if (action === 'host.task.cancel') {
        if (p.effective === 'readonly') {
          applyOutcome(env, outErr('E_READONLY', '只读账号不允许取消任务', 'low'));
        } else {
          applyOutcome(env, await this.engine.cancel(gStr(args, 'task_id'), actor, role));
        }
      } else if (action === 'host.task.retry') {
        applyOutcome(env, await this.engine.retry(args, actor, role));
      } else if (action === 'host.task.update') {
        applyOutcome(env, await this.engine.update(args, actor, role));
      } else if (action === 'host.task.delete') {
        applyOutcome(env, await this.engine.remove(gStr(args, 'task_id'), actor, role));
      } else if (action === 'host.task.replay') {
        applyOutcome(env, await this.engine.replay(gStr(args, 'task_id')));
      } else if (action === 'host.task.rerun') {
        applyOutcome(env, await this.engine.rerun(gStr(args, 'task_id'), args, actor, role));
      } else if (action === 'host.task.export') {
        applyOutcome(env, await this.engine.exportTask(gStr(args, 'task_id'), actor, role));
      } else if (action === 'host.export') {
        applyOutcome(env, await this.engine.exportAll(actor, role));
      } else if (action === 'host.estop' || action === 'host.task.estop') {
        applyOutcome(env, await this.engine.estop(actor, role, gBool(args, 'release', false), gStr(args, 'task_id')));
      } else if (action === 'host.config' || action === 'host.config.get' || action === 'host.config.set' ||
        action === 'host.config.reset') {
        const a2: Record<string, Object> = rec();
        const ks: string[] = Object.keys(args);
        for (let i = 0; i < ks.length; i++) {
          a2[ks[i]] = args[ks[i]];
        }
        if (action === 'host.config.get') {
          a2['action'] = 'get';
        } else if (action === 'host.config.set') {
          a2['action'] = 'set';
        } else if (action === 'host.config.reset') {
          a2['action'] = 'reset';
        }
        await this.handleConfig(a2, p, cfg, env);
      } else if (action === 'host.watch.set') {
        applyOutcome(env, await this.watch.set(args, actor, role));
      } else if (action === 'host.watch.get') {
        applyOutcome(env, await this.watch.get(gStr(args, 'id')));
      } else if (action === 'host.watch.list') {
        applyOutcome(env, await this.watch.list());
      } else if (action === 'host.watch.delete') {
        applyOutcome(env, await this.watch.remove(gStr(args, 'id'), actor, role));
      } else if (action === 'host.watch.events') {
        applyOutcome(env, await this.watch.events(args));
      } else if (action === 'host.audit') {
        applyOutcome(env, await this.handleAudit(args));
      } else if (action === 'host.shot') {
        applyOutcome(env, await this.opShot(args));
      } else if (action === 'host.diag.save') {
        // 诊断辅助（非契约核心动作）：把页面自检/诊断 JSON 写入宿主导出目录，便于本机排查
        if (role !== 'admin') {
          applyOutcome(env, outErr('E_PERMISSION_DENIED', '仅管理员可写入诊断导出', 'low'));
        } else {
          const nm: string = sanitizeRel(gStr(args, 'name', 'diag'));
          const data: string = gStr(args, 'data');
          const dir: string = this.sense.getHostDir() + '/exports';
          this.sense.mkdirs(dir);
          const path: string = dir + '/' + (nm.length > 0 ? nm : 'diag') + '.json';
          try {
            const f: fileIo.File = fileIo.openSync(path,
              fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.TRUNC);
            fileIo.writeSync(f.fd, data);
            fileIo.closeSync(f);
            const r: Record<string, Object> = rec();
            r['path'] = path;
            r['rel_path'] = 'host/exports/' + (nm.length > 0 ? nm : 'diag') + '.json';
            r['bytes'] = data.length;
            applyOutcome(env, outOk('诊断数据已保存', r, 'low'));
          } catch (e) {
            applyOutcome(env, outErr('E_INTERNAL', '诊断数据写入失败：' + errMsg(e), 'low'));
          }
        }
      } else {
        applyOutcome(env, outErr('E_UNKNOWN_ACTION', '未知动作：' + action, 'low'));
      }
    } catch (e2) {
      applyOutcome(env, outErr('E_INTERNAL', '动作执行异常：' + errMsg(e2), gStr(env, 'risk', 'low')));
    }
    await this.finalAudit(action, args, env, actor, role, tStart);
    return env;
  }

  /* ---------------- 审计 ---------------- */
  private async finalAudit(action: string, args: Record<string, Object>, env: Record<string, Object>,
    actor: string, role: string, tStart: number): Promise<void> {
    try {
      const dur: number = nowMs() - tStart;
      const ok: boolean = gBool(env, 'ok', false);
      const code: string = gStr(env, 'code', 'OK');
      const msg: string = clipStr(gStr(env, 'message'), 300);
      const risk: string = gStr(env, 'risk', 'low');
      const op: string = action === 'host.act' ? gStr(args, 'op', gStr(args, 'action')) : gStr(args, 'op');
      let taskId: string = gStr(args, 'task_id');
      const res: Record<string, Object> | null = gObj(env, 'result');
      if (taskId.length === 0 && res) {
        const t: Record<string, Object> | null = gObj(res, 'task');
        if (t) {
          taskId = gStr(t, 'id');
        }
        if (taskId.length === 0) {
          taskId = gStr(res, 'task_id');
        }
      }
      const params: string = clipUtf8(this.redactedParams(action, op, args), 600);
      try {
        await this.store.addAudit(actor, role, action, op, taskId, params, msg, code, ok, dur, risk);
      } catch (e) {
      }
      let chainAction: string = 'HOST_' + action.substring(5).toUpperCase().replace(/\./g, '_');
      if (action === 'host.config' || action === 'host.config.set' || action === 'host.config.reset' ||
        action === 'host.config.get') {
        chainAction = 'HOST_CONFIG_' + gStr(args, 'action', action === 'host.config.set' ? 'set' :
          (action === 'host.config.reset' ? 'reset' : (action === 'host.config.get' ? 'get' : 'get'))).toUpperCase();
      }
      const detail: string = 'op=' + op + ' code=' + code + ' ok=' + (ok ? '1' : '0') + ' risk=' + risk +
        ' dur=' + dur.toString() + 'ms params=' + params + ' msg=' + clipUtf8(msg, 200);
      try {
        xizhao.hostAudit(actor, chainAction, 'host', taskId.length > 0 ? taskId : (op.length > 0 ? op : action),
          clipUtf8(detail, 2000));
      } catch (e2) {
      }
    } catch (e3) {
      hilog.warn(0x0000, TAG, 'finalAudit failed: %{public}s', errMsg(e3));
    }
  }

  private redactedParams(action: string, op: string, args: Record<string, Object>): string {
    try {
      if (action === 'host.act' || op.length > 0) {
        if (op === 'type' || op === 'clipboard_set') {
          return JSON.stringify(sanitizeActArgs(op, args));
        }
      }
      const copy: Record<string, Object> = rec();
      const keys: string[] = Object.keys(args);
      for (let i = 0; i < keys.length; i++) {
        const k: string = keys[i];
        if (k === 'confirm' || k === 'image' || k === 'image_base64') {
          continue;
        }
        const v: Object | undefined = args[k];
        if (k === 'text' || k === 'goal') {
          const s: string = typeof v === 'string' ? v as string : JSON.stringify(v);
          copy[k] = clipStr(s, 120);
        } else {
          copy[k] = v !== undefined ? v : '';
        }
      }
      return JSON.stringify(copy);
    } catch (e) {
      return '{}';
    }
  }

  /* ---------------- 调试自检钩子（仅当应用沙箱内存在 host/selftest_cmd.json 时运行） ---------------- */
  private selfTestRunning: boolean = false;
  private selfTestTimer: number = -1;

  private startSelfTestPoller(): void {
    if (this.selfTestTimer >= 0) {
      return;
    }
    this.selfTestTimer = setInterval(() => {
      if (this.selfTestRunning) {
        return;
      }
      this.runSelfTestIfPresent().catch((e: Object) => {
      });
    }, 1500);
  }

  private async runSelfTestIfPresent(): Promise<void> {
    const cmdPath: string = this.sense.getHostDir() + '/selftest_cmd.json';
    let exists: boolean = false;
    try {
      exists = fileIo.accessSync(cmdPath);
    } catch (e) {
      exists = false;
    }
    if (!exists) {
      return;
    }
    this.selfTestRunning = true;
    try {
      await this.executeSelfTestFile(cmdPath);
    } finally {
      this.selfTestRunning = false;
    }
  }

  private async executeSelfTestFile(cmdPath: string): Promise<void> {
    let raw: string = '';
    try {
      raw = readTextFile(cmdPath);
    } catch (e2) {
      return;
    }
    let parsed: Object = JSON.parse(raw) as Object;
    const list: Record<string, Object>[] = [];
    if (Array.isArray(parsed)) {
      const arr: Object[] = parsed as Object[];
      for (let i = 0; i < arr.length; i++) {
        list.push(arr[i] as Record<string, Object>);
      }
    } else if (parsed !== null && typeof parsed === 'object') {
      const obj: Record<string, Object> = parsed as Record<string, Object>;
      const arr: Object[] | null = gArr(obj, 'tests');
      if (arr) {
        for (let i = 0; i < arr.length; i++) {
          list.push(arr[i] as Record<string, Object>);
        }
      } else if (gStr(obj, 'action').length > 0) {
        list.push(obj);
      }
    }
    const results: Record<string, Object>[] = [];
    for (let i = 0; i < list.length; i++) {
      const t: Record<string, Object> = list[i];
      const nm: string = gStr(t, 'name', gStr(t, 'action', 'step' + i.toString()));
      const action: string = gStr(t, 'action');
      const args: Record<string, Object> = gObj(t, 'args') ? gObj(t, 'args') as Record<string, Object> : rec();
      const waitMs: number = gNum(t, 'wait_ms', 0);
      let payload: string = '';
      try {
        payload = await this.handleAction(action, JSON.stringify(args));
      } catch (e3) {
        payload = JSON.stringify({ ok: false, code: 'E_INTERNAL', message: errMsg(e3) });
      }
      const r: Record<string, Object> = rec();
      r['name'] = nm;
      r['action'] = action;
      r['response'] = parseRec(payload);
      results.push(r);
      if (waitMs > 0) {
        await sleepHost(waitMs);
      }
      // 每步后写一次，便于设备端中途查看
      try {
        const outPath: string = this.sense.getHostDir() + '/selftest_result.json';
        const f: fileIo.File = fileIo.openSync(outPath, fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.TRUNC);
        fileIo.writeSync(f.fd, JSON.stringify({ running: i + 1 < list.length, count: results.length, results: results }));
        fileIo.closeSync(f);
      } catch (e4) {
      }
    }
    try {
      const outPath2: string = this.sense.getHostDir() + '/selftest_result.json';
      const f2: fileIo.File = fileIo.openSync(outPath2, fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.TRUNC);
      fileIo.writeSync(f2.fd, JSON.stringify({ done: true, at: nowStr(), count: results.length, results: results }));
      fileIo.closeSync(f2);
    } catch (e5) {
    }
    // 重命名已执行的指令文件，避免重复执行
    try {
      fileIo.renameSync(cmdPath, this.sense.getHostDir() + '/selftest_cmd.done.json');
    } catch (e6) {
      try {
        fileIo.unlinkSync(cmdPath);
      } catch (e7) {
      }
    }
  }
}

/* ---------------- 模块级辅助 ---------------- */
function clampNum(v: number, lo: number, hi: number, def: number): number {
  if (isNaN(v)) {
    return def;
  }
  if (v < lo) {
    return lo;
  }
  if (v > hi) {
    return hi;
  }
  return Math.round(v);
}

function sleepHost(ms: number): Promise<void> {
  return new Promise<void>((resolve: () => void) => {
    setTimeout(resolve, ms);
  });
}

function sleep(ms: number): Promise<void> {
  return sleepHost(ms);
}

function configToObj(cfg: HostConfig): Record<string, Object> {
  const o: Record<string, Object> = rec();
  o['mode'] = cfg.mode;
  o['allow_shell'] = cfg.allow_shell;
  o['confirm_ttl_s'] = cfg.confirm_ttl_s;
  o['max_steps'] = cfg.max_steps;
  o['step_timeout_ms'] = cfg.step_timeout_ms;
  o['task_timeout_ms'] = cfg.task_timeout_ms;
  o['sense_min_interval_ms'] = cfg.sense_min_interval_ms;
  o['clipboard_redact'] = cfg.clipboard_redact;
  o['vision_enabled'] = cfg.vision_enabled;
  o['watch_enabled'] = cfg.watch_enabled;
  o['whitelist_dirs'] = cfg.whitelist_dirs;
  return o;
}

function setErrObj(env: Record<string, Object>, code: string, msg: string): void {
  if (code === 'OK') {
    env['error'] = JSON_NULL;
    return;
  }
  const e: Record<string, Object> = rec();
  e['code'] = code;
  e['message'] = msg;
  env['error'] = e;
}

function applyOutcome(env: Record<string, Object>, o: HostOutcome): void {
  env['ok'] = o.ok;
  env['code'] = o.code;
  env['message'] = o.message;
  env['risk'] = o.risk.length > 0 ? o.risk : gStr(env, 'risk', 'low');
  env['result'] = o.result;
  env['evidence'] = o.evidence;
  env['need_confirm'] = o.need_confirm;
  env['confirm_token'] = o.confirm_token;
  setErrObj(env, o.ok ? 'OK' : o.code, o.message);
}

function okAct(msg: string, data: Record<string, Object>, risk: string): ActOutcome {
  return { ok: true, code: 'OK', message: msg, risk: risk, data: data };
}

function errAct(code: string, msg: string, risk: string): ActOutcome {
  return { ok: false, code: code, message: msg, risk: risk, data: rec() };
}

function briefToPublic(brief: Record<string, Object>): Record<string, Object> {
  const out: Record<string, Object> = rec();
  if (gObj(brief, 'foreground')) {
    out['foreground'] = brief['foreground'];
  }
  if (gObj(brief, 'shot')) {
    out['shot'] = brief['shot'];
  }
  return out;
}

function fpFromBrief(brief: Record<string, Object>): Object[] {
  const v: Object | undefined = brief['_fp'];
  if (v !== undefined && Array.isArray(v)) {
    return v as Object[];
  }
  return [];
}

function classifyShellLocal(cmd: string): Record<string, Object> {
  const low: string = (cmd || '').trim().toLowerCase();
  const deny: string[] = ['format', 'diskpart', 'bcdedit', 'shutdown', 'restart-computer', 'stop-computer',
    'taskkill', 'stop-process', 'kill', 'del', 'erase', 'rd', 'rmdir', 'remove-item', 'rm', 'cipher', 'takeown',
    'icacls', 'cacls', 'reg', 'sc', 'net', 'wmic', 'powershell', 'pwsh', 'vssadmin', 'wbadmin', 'sfc', 'chkdsk',
    'schtasks', 'netsh', 'runas', 'start-process', 'invoke-expression', 'iex', 'downloadstring', 'curl', 'wget',
    'bitsadmin', 'certutil', 'move', 'ren', 'rename', 'mountvol', 'subst', 'fsutil', 'defrag', 'label', 'openfiles',
    'assoc', 'ftype', 'start', 'call', 'cmd', 'cscript', 'wscript', 'mshta', 'attrib', 'bootrec', 'reagentc',
    'secpol', 'gpedit', 'lusrmgr', 'compmgmt', 'diskmgmt', 'services', 'regedit', 'taskmgr', 'dd', 'mkfs',
    'fdisk', 'parted', 'chmod', 'chown', 'sudo', 'su', 'mount', 'umount'];
  const ro: string[] = ['dir', 'ls', 'echo', 'whoami', 'hostname', 'ver', 'uname', 'ipconfig', 'ifconfig',
    'systeminfo', 'tasklist', 'ps', 'netstat', 'arp', 'route', 'getmac', 'vol', 'df', 'date', 'time', 'where',
    'which', 'chcp', 'cat', 'id', 'env'];
  const ext: string[] = ['mkdir', 'md', 'copy', 'cp', 'xcopy', 'robocopy', 'findstr', 'grep', 'sort', 'fc', 'more',
    'tree', 'ping', 'tracert', 'nslookup', 'echo', 'dir', 'ls'];
  const out: Record<string, Object> = rec();
  out['cls'] = -1;
  out['token'] = '';
  out['reason'] = '';
  if (low.length === 0) {
    out['reason'] = '命令为空';
    return out;
  }
  for (let i = 0; i < low.length; i++) {
    const ch: string = low.charAt(i);
    if ('&|><^`!%\n\r;'.indexOf(ch) >= 0) {
      out['reason'] = '命令包含被禁止的管道/重定向/串联字符';
      return out;
    }
  }
  let tok: string = '';
  const sp: number = low.search(/\s/);
  tok = sp >= 0 ? low.substring(0, sp) : low;
  const dot: number = tok.lastIndexOf('.');
  if (dot > 0) {
    const e: string = tok.substring(dot);
    if (e === '.exe' || e === '.com' || e === '.bat' || e === '.cmd' || e === '.sh') {
      tok = tok.substring(0, dot);
    }
  }
  if (tok.indexOf('/') >= 0 || tok.indexOf('\\') >= 0 || tok.indexOf(':') >= 0) {
    out['reason'] = 'Shell 仅允许白名单内的裸命令名（禁止路径/脚本）';
    return out;
  }
  out['token'] = tok;
  for (let i = 0; i < deny.length; i++) {
    if (tok === deny[i]) {
      out['reason'] = '命令「' + tok + '」在永久黑名单内（危险/破坏性/绕过安全）';
      return out;
    }
  }
  for (let i = 0; i < ro.length; i++) {
    if (tok === ro[i]) {
      out['cls'] = 0;
      return out;
    }
  }
  for (let i = 0; i < ext.length; i++) {
    if (tok === ext[i]) {
      out['cls'] = 1;
      return out;
    }
  }
  out['reason'] = '命令「' + tok + '」不在白名单内，已拒绝';
  return out;
}

function sanitizeActArgs(op: string, args: Record<string, Object>): Record<string, Object> {
  const copy: Record<string, Object> = rec();
  const keys: string[] = Object.keys(args);
  for (let i = 0; i < keys.length; i++) {
    const k: string = keys[i];
    if (k === 'confirm') {
      copy[k] = '[redacted]';
      continue;
    }
    const v: Object | undefined = args[k];
    if ((op === 'type' || op === 'clipboard_set') && k === 'text') {
      const s: string = typeof v === 'string' ? v as string : '';
      copy[k] = '[redacted:len=' + s.length.toString() + ']';
    } else if (k === 'text' && typeof v === 'string' && (v as string).length > 120) {
      copy[k] = clipStr(v as string, 120);
    } else {
      copy[k] = v !== undefined ? v : '';
    }
  }
  if (op === 'shell') {
    const c: string = gStr(copy, 'cmd', gStr(copy, 'command'));
    if (c.length > 0) {
      copy['cmd'] = clipStr(c, 160);
    }
  }
  return copy;
}

function sanitizeRel(s: string): string {
  let t: string = (s || '').replace(/\\/g, '/').trim();
  while (t.startsWith('/')) {
    t = t.substring(1);
  }
  while (t.endsWith('/')) {
    t = t.substring(0, t.length - 1);
  }
  const segs: string[] = t.split('/');
  const out: string[] = [];
  for (let i = 0; i < segs.length; i++) {
    const seg: string = segs[i];
    if (seg.length === 0 || seg === '.' || seg === '..') {
      continue;
    }
    if (seg.indexOf(':') >= 0) {
      continue;
    }
    out.push(seg);
  }
  return out.join('/');
}

function canonicalJson(obj: Record<string, Object>): string {
  try {
    const keys: string[] = Object.keys(obj).sort();
    const parts: string[] = [];
    for (let i = 0; i < keys.length; i++) {
      const k: string = keys[i];
      const v: Object = obj[k];
      if (v !== null && typeof v === 'object') {
        if (Array.isArray(v)) {
          parts.push(JSON.stringify(k) + ':' + JSON.stringify(v));
        } else {
          parts.push(JSON.stringify(k) + ':' + canonicalJson(v as Record<string, Object>));
        }
      } else {
        parts.push(JSON.stringify(k) + ':' + JSON.stringify(v));
      }
    }
    return '{' + parts.join(',') + '}';
  } catch (e) {
    return toJson(obj);
  }
}

function readFileBuffer(path: string): ArrayBuffer {
  const st: fileIo.Stat = fileIo.statSync(path);
  const size: number = st.size;
  const buf: ArrayBuffer = new ArrayBuffer(size);
  const f: fileIo.File = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
  try {
    fileIo.readSync(f.fd, buf);
  } finally {
    fileIo.closeSync(f);
  }
  return buf;
}

function readTextFile(path: string): string {
  try {
    return fileIo.readTextSync(path);
  } catch (e) {
    return '';
  }
}
