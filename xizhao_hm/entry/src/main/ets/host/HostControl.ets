// 犀照鸿蒙电脑版 · 宿主操控（HarmonyOS 原生 API）
// 能力：启动应用（bundleManager + startAbility）、打开链接（openLink）、打开文件（fileUri + startAbility）、
// 自身窗口操作（window）、输入注入（@ohos.UiTest Driver / inputEventClient 真实系统注入，权限不足如实返回）、
// 剪贴板写入（pasteboard）、音量控制（Audio Kit）、媒体键、通知（notificationManager）、等待；
// Shell 在鸿蒙第三方沙箱不可用，按契约做命令安全分类后如实返回 E_UNSUPPORTED / E_BLOCKED。
import { window } from '@kit.ArkUI';
import { common, Want, bundleManager } from '@kit.AbilityKit';
import { fileIo, fileUri, Environment } from '@kit.CoreFileKit';
import { audio } from '@kit.AudioKit';
import { notificationManager } from '@kit.NotificationKit';
import { inputEventClient, KeyCode } from '@kit.InputKit';
import { Driver, Point, MouseButton } from '@ohos.UiTest';
import { hilog } from '@kit.PerformanceAnalysisKit';
import xizhao from 'libxizhao.so';
import { HostSense } from './HostSense';
import {
  rec, gStr, gNum, gBool, gObj, gArr, gStrList, parseRec, nowStr, nowMs, errMsg, errCode, clipStr, labelByBundle, mk1, mk2, mk3, mk4, mk5, numArrToObjArr
} from './HostTypes';

const TAG: string = 'XizhaoHost';

/** 操作结果：ok/code/message + data（HostBridge 负责装入统一信封的 result） */
export interface ActOutcome {
  ok: boolean;
  code: string;
  message: string;
  risk: string;
  data: Record<string, Object>;
}

function actOk(message: string, data: Record<string, Object>, risk: string = ''): ActOutcome {
  return { ok: true, code: 'OK', message: message, risk: risk, data: data };
}

function actErr(code: string, message: string, risk: string = ''): ActOutcome {
  return { ok: false, code: code, message: message, risk: risk, data: rec() };
}

/** 原生输入注入返回码（oh_input_manager.h Input_Result）→ 中文说明 */
export function inputRcText(rc: number): string {
  if (rc === 0) {
    return '成功';
  }
  if (rc === 201) {
    return '权限校验失败（输入注入授权未授予）';
  }
  if (rc === 202) {
    return '非系统应用';
  }
  if (rc === 401) {
    return '参数错误';
  }
  if (rc === 801) {
    return '设备不支持输入注入（仅 PC/2in1 生效）';
  }
  if (rc === 3800001) {
    return '输入服务异常';
  }
  if (rc === 3900005) {
    return '授权确认中';
  }
  if (rc === 3900006) {
    return '请求过于频繁，请稍后再试';
  }
  if (rc === 3900007) {
    return '已获得授权';
  }
  if (rc === 3900008) {
    return '其他应用已占用注入授权（同一时间仅允许一个应用）';
  }
  if (rc === 3900009) {
    return '当前应用不是焦点应用，请先切换到犀照窗口再重试';
  }
  if (rc === 3900010) {
    return '未检测到鼠标类输入外设';
  }
  if (rc === 26500001) {
    return '无效的窗口 ID';
  }
  return '输入注入失败（错误码 ' + rc.toString() + '）';
}

function sleepMs(ms: number): Promise<void> {
  return new Promise<void>((resolve: () => void) => {
    setTimeout(resolve, ms);
  });
}

/** 应用白名单别名 → 鸿蒙包名（参考真机 2in1 已安装应用；未列出的应用按契约 E_BLOCKED） */
const APP_MAP: Record<string, string> = {
  'notepad': 'com.huawei.hmos.hiwrite',
  '记事本': 'com.huawei.hmos.hiwrite',
  '笔记': 'com.huawei.hmos.hiwrite',
  'notebook': 'com.huawei.hmos.hiwrite',
  'hiwrite': 'com.huawei.hmos.hiwrite',
  'calc': 'com.huawei.hmos.calculator',
  'calculator': 'com.huawei.hmos.calculator',
  '计算器': 'com.huawei.hmos.calculator',
  'explorer': 'com.huawei.hmos.filemanager',
  'files': 'com.huawei.hmos.filemanager',
  'filemanager': 'com.huawei.hmos.filemanager',
  '文件管理': 'com.huawei.hmos.filemanager',
  'settings': 'com.huawei.hmos.settings',
  '设置': 'com.huawei.hmos.settings',
  'browser': 'com.huawei.hmos.browser',
  '浏览器': 'com.huawei.hmos.browser',
  'camera': 'com.huawei.hmos.camera',
  '相机': 'com.huawei.hmos.camera',
  'photos': 'com.huawei.hmos.photos',
  'gallery': 'com.huawei.hmos.photos',
  '图库': 'com.huawei.hmos.photos',
  '相册': 'com.huawei.hmos.photos',
  'clock': 'com.huawei.hmos.clock',
  '时钟': 'com.huawei.hmos.clock',
  'calendar': 'com.huawei.hmos.calendar',
  '日历': 'com.huawei.hmos.calendar',
  'music': 'com.huawei.hmsapp.music',
  '音乐': 'com.huawei.hmsapp.music',
  'video': 'com.huawei.hmos.videoplayer',
  '视频': 'com.huawei.hmos.videoplayer',
  'soundrecorder': 'com.huawei.hmos.soundrecorder',
  '录音机': 'com.huawei.hmos.soundrecorder',
  'appgallery': 'com.huawei.hmsapp.appgallery',
  '应用市场': 'com.huawei.hmsapp.appgallery',
  'snipping': 'com.huawei.hmos.screenshot',
  '截图': 'com.huawei.hmos.screenshot',
  'taskmgr': 'com.huawei.hmos.taskmanager',
  '任务管理': 'com.huawei.hmos.taskmanager',
  'mspaint': 'com.huawei.hmos.hiwrite',
  '画图': 'com.huawei.hmos.hiwrite',
  'wechat': 'com.tencent.wechat.pc',
  '微信': 'com.tencent.wechat.pc',
  'qq': 'com.tencent.harmonyqq',
  'wps': 'cn.wps.office.hap',
  'xizhao': 'com.xizhao.pc',
  '犀照': 'com.xizhao.pc'
};

/** 已知应用入口 Ability 兜底表（GET_BUNDLE_INFO_PRIVILEGED 为受限权限，普通应用查询其他包会 201，因此内置常用应用入口） */
const BUNDLE_ABILITY: Record<string, string> = {
  'com.huawei.hmos.calculator': 'com.huawei.hmos.calculator.CalculatorAbility',
  'com.huawei.hmos.settings': 'com.huawei.hmos.settings.MainAbility',
  'com.huawei.hmos.browser': 'MainAbility',
  'com.huawei.hmos.hiwrite': 'com.huawei.hmos.hiwrite.MainAbility',
  'com.huawei.hmos.filemanager': 'MainAbility',
  'com.huawei.hmos.camera': 'com.huawei.hmos.camera.MainAbility',
  'com.huawei.hmos.photos': 'MainAbility',
  'com.huawei.hmos.clock': 'com.huawei.hmos.clock.phone',
  'com.huawei.hmos.calendar': 'MainAbility',
  'com.huawei.hmsapp.music': 'MainAbility',
  'com.huawei.hmos.videoplayer': 'EntryAbility',
  'com.huawei.hmos.soundrecorder': 'ApplicationAbility',
  'com.huawei.hmsapp.appgallery': 'EntryAbility',
  'com.huawei.hmos.taskmanager': 'MainAbility',
  'com.huawei.hmos.screenshot': 'com.huawei.hmos.screenshot.ServiceExtAbility',
  'com.tencent.wechat.pc': 'BrowserAbility',
  'com.tencent.harmonyqq': 'EntryAbility',
  'cn.wps.office.hap': 'FileTurboScanAbility',
  'com.xizhao.pc': 'EntryAbility'
};

const SHELL_DENY: string[] = ['format', 'diskpart', 'bcdedit', 'shutdown', 'restart-computer', 'stop-computer',
  'taskkill', 'stop-process', 'kill', 'del', 'erase', 'rd', 'rmdir', 'remove-item', 'rm', 'cipher', 'takeown',
  'icacls', 'cacls', 'reg', 'sc', 'net', 'wmic', 'powershell', 'pwsh', 'vssadmin', 'wbadmin', 'sfc', 'chkdsk',
  'schtasks', 'netsh', 'runas', 'start-process', 'invoke-expression', 'iex', 'downloadstring', 'curl', 'wget',
  'bitsadmin', 'certutil', 'move', 'ren', 'rename', 'mountvol', 'subst', 'fsutil', 'defrag', 'label', 'openfiles',
  'assoc', 'ftype', 'start', 'call', 'cmd', 'cscript', 'wscript', 'mshta', 'attrib', 'bootrec', 'reagentc',
  'secpol', 'gpedit', 'lusrmgr', 'compmgmt', 'diskmgmt', 'services', 'regedit', 'taskmgr', 'dd', 'mkfs', 'fdisk',
  'parted', 'chmod', 'chown', 'sudo', 'su', 'mount', 'umount'];
const SHELL_RO: string[] = ['dir', 'ls', 'echo', 'whoami', 'hostname', 'ver', 'uname', 'ipconfig', 'ifconfig',
  'systeminfo', 'tasklist', 'ps', 'netstat', 'arp', 'route', 'getmac', 'vol', 'df', 'date', 'time', 'where',
  'which', 'chcp', 'cat', 'id', 'env'];
const SHELL_EXT: string[] = ['mkdir', 'md', 'copy', 'cp', 'xcopy', 'robocopy', 'findstr', 'grep', 'sort', 'fc',
  'more', 'tree', 'ping', 'tracert', 'nslookup', 'echo', 'dir', 'ls'];

/** 是否在鸿蒙端应用白名单内（用于计划与安全审查） */
export function isKnownApp(name: string): boolean {
  const k: string = (name || '').trim().toLowerCase();
  if (k.length === 0) {
    return false;
  }
  return APP_MAP[k] !== undefined || k.indexOf('.') > 0;
}

/** 应用别名 → 鸿蒙包名（未知返回空串） */
export function appBundleOf(name: string): string {
  const k: string = (name || '').trim().toLowerCase();
  const m: string | undefined = APP_MAP[k];
  if (m !== undefined) {
    return m;
  }
  if (k.indexOf('.') > 0) {
    return k;
  }
  return '';
}

/** Shell 安全分类：-1 拒绝（黑名单/注入字符），0 只读白名单，1 扩展白名单 */
export function classifyShell(cmd: string): Record<string, Object> {
  const out: Record<string, Object> = rec();
  out['cls'] = -1;
  out['token'] = '';
  out['reason'] = '';
  let clean: string = (cmd || '').trim();
  if (clean.length === 0) {
    out['reason'] = '命令为空';
    return out;
  }
  for (let i = 0; i < clean.length; i++) {
    const ch: string = clean.charAt(i);
    if ('&|><^`!%\n\r;'.indexOf(ch) >= 0) {
      out['reason'] = '命令包含被禁止的管道/重定向/串联字符';
      return out;
    }
  }
  let tok: string = '';
  const re: RegExp = /^[^\s]+/;
  const m: RegExpMatchArray | null = clean.match(re);
  if (m && m.length > 0) {
    tok = m[0].toLowerCase();
  }
  const dot: number = tok.lastIndexOf('.');
  if (dot > 0) {
    const ext: string = tok.substring(dot);
    if (ext === '.exe' || ext === '.com' || ext === '.bat' || ext === '.cmd' || ext === '.sh') {
      tok = tok.substring(0, dot);
    }
  }
  if (tok.indexOf('/') >= 0 || tok.indexOf('\\') >= 0 || tok.indexOf(':') >= 0) {
    out['reason'] = 'Shell 仅允许白名单内的裸命令名（禁止路径/脚本）';
    return out;
  }
  out['token'] = tok;
  for (let i = 0; i < SHELL_DENY.length; i++) {
    if (tok === SHELL_DENY[i]) {
      out['reason'] = '命令「' + tok + '」在永久黑名单内（危险/破坏性/绕过安全）';
      return out;
    }
  }
  for (let i = 0; i < SHELL_RO.length; i++) {
    if (tok === SHELL_RO[i]) {
      out['cls'] = 0;
      return out;
    }
  }
  for (let i = 0; i < SHELL_EXT.length; i++) {
    if (tok === SHELL_EXT[i]) {
      out['cls'] = 1;
      return out;
    }
  }
  out['reason'] = '命令「' + tok + '」不在白名单内，已拒绝';
  return out;
}

/** 键名 → 鸿蒙 KeyCode 数值（@ohos.multimodalInput.keyCode） */
export function keyCodeFor(name: string): number {
  const k: string = (name || '').toLowerCase().trim();
  if (k === 'enter' || k === 'return' || k === '回车' || k === '确定') {
    return 2054;
  }
  if (k === 'esc' || k === 'escape' || k === '取消') {
    return 2070;
  }
  if (k === 'tab' || k === '制表') {
    return 2049;
  }
  if (k === 'space' || k === '空格') {
    return 2050;
  }
  if (k === 'backspace' || k === '退格') {
    return 2055;
  }
  if (k === 'plus' || k === '+' || k === 'add') {
    return 2066;
  }
  if (k === 'minus' || k === '-' || k === 'subtract') {
    return 2057;
  }
  if (k === 'equals' || k === '=' || k === 'equal') {
    return 2058;
  }
  if (k === 'delete' || k === 'del' || k === '删除') {
    return 2071;
  }
  if (k === 'up' || k === 'arrowup' || k === '上') {
    return 2012;
  }
  if (k === 'down' || k === 'arrowdown' || k === '下') {
    return 2013;
  }
  if (k === 'left' || k === 'arrowleft' || k === '左') {
    return 2014;
  }
  if (k === 'right' || k === 'arrowright' || k === '右') {
    return 2015;
  }
  if (k === 'home' || k === 'home键') {
    return 2081;
  }
  if (k === 'end' || k === 'end键') {
    return 2082;
  }
  if (k === 'pageup' || k === 'pgup') {
    return 2068;
  }
  if (k === 'pagedown' || k === 'pgdn') {
    return 2069;
  }
  if (k === 'printscreen' || k === 'print' || k === '截图键') {
    return 2645;
  }
  if (k === 'volup' || k === 'volumeup') {
    return 16;
  }
  if (k === 'voldown' || k === 'volumedown') {
    return 17;
  }
  if (k === 'mute' || k === 'volumemute') {
    return 22;
  }
  if (k === 'play_pause' || k === 'playpause') {
    return 10;
  }
  if (k === 'stop') {
    return 11;
  }
  if (k === 'next' || k === 'nexttrack') {
    return 12;
  }
  if (k === 'prev' || k === 'previoustrack') {
    return 13;
  }
  if (k === 'ctrl' || k === 'control') {
    return 2072;
  }
  if (k === 'shift') {
    return 2047;
  }
  if (k === 'alt') {
    return 2045;
  }
  if (k === 'meta' || k === 'win' || k === 'super') {
    return 2076;
  }
  if (k.length === 1) {
    const c: string = k;
    if (c >= 'a' && c <= 'z') {
      return 2017 + (c.charCodeAt(0) - 97);
    }
    if (c >= '0' && c <= '9') {
      return 2000 + (c.charCodeAt(0) - 48);
    }
  }
  if (k.length >= 2 && k.charAt(0) === 'f') {
    const n: number = Number(k.substring(1));
    if (!isNaN(n) && n >= 1 && n <= 12) {
      return 2090 + (n - 1);
    }
  }
  return 0;
}

export class HostControl {
  private ctx: common.UIAbilityContext;
  private sense: HostSense;
  private dataDir: string;
  private uiDriver: Driver | null = null;
  private uiDriverTried: boolean = false;
  private kbd: inputEventClient.KeyboardController | null = null;
  private mouse: inputEventClient.MouseController | null = null;
  private iecTried: boolean = false;
  private inputBackend: string = '';
  private inputProbeError: string = '';
  private lastNativeRc: number = 0;
  private lastX: number = 0;
  private lastY: number = 0;
  private whitelistDirs: string[] = [];

  constructor(ctx: common.UIAbilityContext, sense: HostSense, dataDir: string) {
    this.ctx = ctx;
    this.sense = sense;
    this.dataDir = dataDir;
  }

  setWhitelistDirs(dirs: string[]): void {
    this.whitelistDirs = dirs;
  }

  /* ---------------- 输入注入（UiTest Driver 优先，inputEventClient 兜底） ---------------- */
  private async tryUiDriver(): Promise<boolean> {
    if (this.uiDriver) {
      return true;
    }
    if (this.uiDriverTried) {
      return false;
    }
    this.uiDriverTried = true;
    try {
      const d: Driver = Driver.create();
      if (d) {
        this.uiDriver = d;
        return true;
      }
    } catch (e) {
      this.inputProbeError = 'UiTest Driver.create 失败：' + errMsg(e);
      hilog.warn(0x0000, TAG, 'UiTest unavailable: %{public}s', errMsg(e));
    }
    return false;
  }

  private async tryIec(): Promise<boolean> {
    if (this.kbd) {
      return true;
    }
    if (this.iecTried) {
      return false;
    }
    this.iecTried = true;
    try {
      this.kbd = await inputEventClient.createKeyboardController();
      try {
        this.mouse = await inputEventClient.createMouseController();
      } catch (e2) {
        this.mouse = null;
      }
      if (this.kbd) {
        return true;
      }
    } catch (e) {
      this.inputProbeError = 'inputEventClient 权限/服务不可用：' + errMsg(e);
      hilog.warn(0x0000, TAG, 'inputEventClient unavailable: %{public}s', errMsg(e));
    }
    return false;
  }

  /** 查询原生全局输入注入授权状态（libohinput.so OH_Input_QueryAuthorizedStatus） */
  private nativeAuthState(): Record<string, Object> {
    try {
      return parseRec(xizhao.inputAuthState());
    } catch (e) {
      return rec();
    }
  }

  private nativeMouseRaw(x: number, y: number, action: number, button: number, axisType: number,
    axisValue: number, mode: number = 0): number {
    try {
      this.lastNativeRc = xizhao.inputMouse(Math.round(x), Math.round(y), action, button, axisType, axisValue, mode);
      return this.lastNativeRc;
    } catch (e) {
      this.lastNativeRc = -1;
      return -1;
    }
  }

  private nativeKeyRaw(keyCode: number, action: number): number {
    try {
      this.lastNativeRc = xizhao.inputKey(keyCode, action);
      return this.lastNativeRc;
    } catch (e) {
      this.lastNativeRc = -1;
      return -1;
    }
  }

  private authStatusName(st: number): string {
    if (st === 0) {
      return 'unauthorized';
    }
    if (st === 1) {
      return 'authorizing';
    }
    if (st === 2) {
      return 'authorized';
    }
    return 'unknown';
  }

  /** 探测当前输入注入后端（不产生实际输入）：UiTest → inputEventClient → 原生运行时授权全局注入 */
  async probeInput(): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    const uiOk: boolean = await this.tryUiDriver();
    if (uiOk) {
      out['backend'] = 'uitest';
      out['ok'] = true;
      this.inputBackend = 'uitest';
      return out;
    }
    const iecOk: boolean = await this.tryIec();
    if (iecOk) {
      out['backend'] = 'inputEventClient';
      out['ok'] = true;
      this.inputBackend = 'inputEventClient';
      return out;
    }
    const nat: Record<string, Object> = this.nativeAuthState();
    const st: number = gNum(nat, 'status', -1);
    const qcode: number = gNum(nat, 'code', -1);
    const requesting: boolean = gBool(nat, 'requesting', false) || st === 1;
    out['auth_status'] = st;
    out['auth_status_name'] = this.authStatusName(st);
    out['auth_requesting'] = requesting;
    out['auth_query_code'] = qcode;
    if (gBool(nat, 'ok', false) && st === 2) {
      out['backend'] = 'ohinput';
      out['ok'] = true;
      this.inputBackend = 'ohinput';
      return out;
    }
    out['backend'] = 'none';
    out['ok'] = false;
    const parts: string[] = [];
    if (this.inputProbeError.length > 0) {
      parts.push(this.inputProbeError);
    }
    if (requesting) {
      parts.push('全局输入注入授权确认中：请在系统弹窗中点击允许，授权后自动生效');
    } else if (gBool(nat, 'ok', false) && st === 0) {
      parts.push('全局输入注入尚未授权：可调用 host.act op="input_authorize" 发起系统授权（运行时用户授权，无需 ACL）');
    } else if (!gBool(nat, 'ok', false)) {
      parts.push('查询原生输入注入授权状态失败（code=' + qcode.toString() + '）');
    }
    if (parts.length === 0) {
      parts.push('输入注入不可用');
    }
    out['error'] = parts.join('；');
    this.inputBackend = 'none';
    return out;
  }

  private currentInputBackend(): string {
    if (this.uiDriver) {
      return 'uitest';
    }
    if (this.kbd) {
      return 'inputEventClient';
    }
    const nat: Record<string, Object> = this.nativeAuthState();
    if (gBool(nat, 'ok', false) && gNum(nat, 'status', -1) === 2) {
      return 'ohinput';
    }
    return '';
  }

  /** 查询输入注入能力与授权状态（只读） */
  async inputAuthStatus(): Promise<ActOutcome> {
    const probe: Record<string, Object> = await this.probeInput();
    const nat: Record<string, Object> = this.nativeAuthState();
    const d: Record<string, Object> = rec();
    d['backend'] = gStr(probe, 'backend', 'none');
    d['available'] = gBool(probe, 'ok', false);
    d['auth_status'] = gNum(nat, 'status', -1);
    d['auth_status_name'] = this.authStatusName(gNum(nat, 'status', -1));
    d['auth_requesting'] = gBool(nat, 'requesting', false);
    d['auth_query_code'] = gNum(nat, 'code', -1);
    d['last_cb_status'] = gNum(nat, 'last_cb', -1);
    d['native_api'] = 'OH_Input_RequestInjection / OH_Input_InjectKeyEvent / OH_Input_InjectMouseEventGlobal';
    d['note'] = '全局输入注入为 API 20+ 运行时用户授权（libohinput.so）；授权后无需 ACL。ohos.permission.CONTROL_DEVICE 为 system_basic 受限权限，未进 ACL 时安装即被拒（9568289），因此未在清单声明';
    if (gBool(probe, 'ok', false)) {
      return actOk('输入注入可用（后端：' + gStr(probe, 'backend', 'none') + '）', d, 'low');
    }
    d['error'] = gStr(probe, 'error');
    return actErr('E_PERMISSION_DENIED', '输入注入未授权：' + gStr(probe, 'error'), 'low');
  }

  /** 发起系统级输入注入授权（OH_Input_RequestInjection，用户弹窗确认；无需 ACL） */
  async inputAuthorize(): Promise<ActOutcome> {
    if (!this.sense.appFocused) {
      try {
        const w: window.Window = await this.ownWindow();
        await w.showWindow();
      } catch (e0) {
      }
      await sleepMs(300);
    }
    let res: Record<string, Object> = rec();
    try {
      res = parseRec(xizhao.inputRequestAuth());
    } catch (e) {
      return actErr('E_UNSUPPORTED', '发起输入注入授权失败：' + errMsg(e), 'low');
    }
    const rc: number = gNum(res, 'code', -1);
    const nat: Record<string, Object> = this.nativeAuthState();
    const d: Record<string, Object> = rec();
    d['code'] = rc;
    d['code_text'] = inputRcText(rc);
    d['auth_status'] = gNum(nat, 'status', -1);
    d['auth_status_name'] = this.authStatusName(gNum(nat, 'status', -1));
    d['requesting'] = gBool(nat, 'requesting', false) || gBool(res, 'requesting', false);
    if (rc === 0 || rc === 3900005) {
      return actOk('已发起输入注入授权，请在系统弹窗中点击允许（授权后鼠键/文本/滚动全局可用）', d, 'low');
    }
    if (rc === 3900007) {
      return actOk('输入注入授权已生效', d, 'low');
    }
    if (rc === 3900008) {
      return actErr('E_BUSY', '无法授权：' + inputRcText(rc), 'low');
    }
    if (rc === 3900009) {
      return actErr('E_BUSY', '无法发起授权：' + inputRcText(rc), 'low');
    }
    if (rc === 3900006) {
      return actErr('E_THROTTLED', '无法发起授权：' + inputRcText(rc), 'low');
    }
    return actErr(rc === 801 ? 'E_UNSUPPORTED' : 'E_INTERNAL', '发起输入注入授权失败：' + inputRcText(rc), 'low');
  }

  /** 撤销全局输入注入授权 */
  async inputRevoke(): Promise<ActOutcome> {
    try {
      xizhao.inputCancelAuth();
    } catch (e) {
      return actErr('E_UNSUPPORTED', '撤销输入注入授权失败：' + errMsg(e), 'low');
    }
    const nat: Record<string, Object> = this.nativeAuthState();
    const d: Record<string, Object> = rec();
    d['auth_status'] = gNum(nat, 'status', -1);
    d['auth_status_name'] = this.authStatusName(gNum(nat, 'status', -1));
    return actOk('已撤销输入注入授权', d, 'low');
  }

  /** 真实能力探测：逐项探测当前可用的系统能力与受限原因（不伪造） */
  async capabilities(): Promise<ActOutcome> {
    const data: Record<string, Object> = rec();
    const probe: Record<string, Object> = await this.probeInput();
    const nat: Record<string, Object> = this.nativeAuthState();
    const input: Record<string, Object> = rec();
    input['backend'] = gStr(probe, 'backend', 'none');
    input['available'] = gBool(probe, 'ok', false);
    input['error'] = gStr(probe, 'error');
    input['auth_status'] = gNum(nat, 'status', -1);
    input['auth_status_name'] = this.authStatusName(gNum(nat, 'status', -1));
    input['auth_requesting'] = gBool(nat, 'requesting', false);
    input['native_api'] = 'OH_Input_RequestInjection / OH_Input_InjectKeyEvent / OH_Input_InjectMouseEventGlobal';
    input['runtime_authorization'] = 'ohos.permission.CONTROL_DEVICE 未声明（system_basic 受限权限，未进 ACL 时安装失败 9568289）；改用 API 20+ 运行时授权弹窗，授权后全局注入';
    data['input'] = input;
    const wl: Record<string, Object> = await this.sense.listWindows(true);
    const win: Record<string, Object> = rec();
    win['self_control'] = true;
    win['other_control'] = false;
    win['other_control_reason'] = '鸿蒙第三方应用 window 管理 API 只能操作本应用窗口，无法控制其他应用窗口';
    win['visible_window_info'] = false;
    win['visible_window_info_reason'] = 'ohos.permission.VISIBLE_WINDOW_INFO 为 system_basic 受限权限，需 ACL；未进 ACL 时安装被拒（9568289）';
    win['list_source'] = gStr(wl, 'source');
    win['list_note'] = gStr(wl, 'note');
    win['list_count'] = gNum(wl, 'count');
    const fg: Record<string, Object> | null = gObj(wl, 'foreground');
    win['foreground_confident'] = fg ? gBool(fg, 'confident', false) : false;
    data['windows'] = win;
    const scrOk: boolean = await this.sense.hasPermission('ohos.permission.CUSTOM_SCREEN_CAPTURE');
    data['screen_capture'] = mk2('available', scrOk, 'permission', 'ohos.permission.CUSTOM_SCREEN_CAPTURE');
    const clipRead: boolean = await this.sense.hasPermission('ohos.permission.READ_PASTEBOARD');
    const clip: Record<string, Object> = rec();
    clip['write'] = true;
    clip['read'] = clipRead;
    clip['read_note'] = clipRead ? '已授予读取权限' : 'ohos.permission.READ_PASTEBOARD 为 system_basic 受限权限（需 ACL）；未授予时系统仅允许读取本应用写入的剪贴板内容';
    data['clipboard'] = clip;
    data['shell'] = mk2('available', false, 'reason', '鸿蒙第三方应用沙箱无 public Shell 执行 API；命令按契约分类后返回 E_BLOCKED/E_UNSUPPORTED');
    data['app_launch'] = mk2('available', true, 'note', '白名单应用 + 内置入口 Ability 表；查询其他包 getBundleInfo 受 GET_BUNDLE_INFO_PRIVILEGED 限制（201）');
    data['open_url'] = true;
    data['volume'] = true;
    data['notification'] = true;
    data['ocr'] = mk2('engine', 'system:visionkit_ocr', 'note', '依赖系统 Vision Kit 文本识别；失败时回退云端视觉（如实标注）');
    return actOk('能力探测完成', data, 'low');
  }

  private async moveMouse(x: number, y: number): Promise<boolean> {
    this.lastX = x;
    this.lastY = y;
    if (this.uiDriver) {
      try {
        await this.uiDriver.mouseMoveTo({ x: x, y: y } as Point);
        return true;
      } catch (e) {
      }
    }
    if (this.mouse) {
      try {
        await this.mouse.moveTo(0, x, y);
        return true;
      } catch (e2) {
      }
    }
    if (this.currentInputBackend() === 'ohinput') {
      return this.nativeMouseRaw(x, y, 1, 0, 0, 0) === 0;
    }
    return false;
  }

  private async clickOnce(xIn: number, yIn: number, button: string, count: number): Promise<Record<string, Object>> {
    // 未给坐标时点击当前位置；尚无位置则用屏幕中心
    let x: number = xIn;
    let y: number = yIn;
    if (x < 0 || y < 0) {
      if (this.lastX > 0 || this.lastY > 0) {
        x = this.lastX;
        y = this.lastY;
      } else {
        const scr: Record<string, Object> = this.sense.getScreenInfo();
        x = Math.round(gNum(scr, 'width') / 2);
        y = Math.round(gNum(scr, 'height') / 2);
      }
    }
    // 确保有可用后端
    const bkProbe: Record<string, Object> = await this.probeInput();
    const bk: string = gStr(bkProbe, 'backend', 'none');
    if (bk === 'none') {
      const o: Record<string, Object> = rec();
      o['ok'] = false;
      o['code'] = 'E_UNSUPPORTED';
      o['message'] = '输入注入不可用：' + gStr(bkProbe, 'error');
      return o;
    }
    const o: Record<string, Object> = rec();
    try {
      if (bk === 'uitest' && this.uiDriver) {
        const pt: Point = { x: x, y: y } as Point;
        if (button === 'right') {
          if (count >= 2) {
            await this.uiDriver.mouseDoubleClick(pt, MouseButton.MOUSE_BUTTON_RIGHT);
          } else {
            await this.uiDriver.mouseClick(pt, MouseButton.MOUSE_BUTTON_RIGHT);
          }
        } else if (button === 'middle') {
          await this.uiDriver.mouseClick(pt, MouseButton.MOUSE_BUTTON_MIDDLE);
        } else if (count >= 2) {
          try {
            await this.uiDriver.mouseDoubleClick(pt, MouseButton.MOUSE_BUTTON_LEFT);
          } catch (e1) {
            await this.uiDriver.doubleClick(x, y);
          }
        } else {
          try {
            await this.uiDriver.mouseClick(pt, MouseButton.MOUSE_BUTTON_LEFT);
          } catch (e2) {
            await this.uiDriver.click(x, y);
          }
        }
        this.lastX = x;
        this.lastY = y;
        o['ok'] = true;
        o['route'] = 'uitest';
        o['x'] = x;
        o['y'] = y;
        return o;
      }
      if (this.mouse && this.kbd) {
        await this.mouse.moveTo(0, x, y);
        const btn: number = button === 'right' ? 2 : (button === 'middle' ? 1 : 0);
        const times: number = count >= 2 ? 2 : 1;
        for (let c = 0; c < times; c++) {
          if (btn === 0) {
            await this.mouse.pressButton(0);
            await this.mouse.releaseButton(0);
          } else if (btn === 2) {
            await this.mouse.pressButton(2);
            await this.mouse.releaseButton(2);
          } else {
            await this.mouse.pressButton(1);
            await this.mouse.releaseButton(1);
          }
        }
        this.lastX = x;
        this.lastY = y;
        o['ok'] = true;
        o['route'] = 'inputEventClient';
        o['x'] = x;
        o['y'] = y;
        return o;
      }
      if (bk === 'ohinput') {
        const btn: number = button === 'right' ? 2 : (button === 'middle' ? 1 : 0);
        let rc: number = this.nativeMouseRaw(x, y, 1, 0, 0, 0);
        if (rc !== 0) {
          o['ok'] = false;
          o['code'] = rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED';
          o['message'] = '鼠标移动注入失败：' + inputRcText(rc);
          return o;
        }
        const times: number = count >= 2 ? 2 : 1;
        for (let c = 0; c < times; c++) {
          rc = this.nativeMouseRaw(x, y, 2, btn, 0, 0);
          if (rc !== 0) {
            o['ok'] = false;
            o['code'] = rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED';
            o['message'] = '鼠标按下注入失败：' + inputRcText(rc);
            return o;
          }
          await sleepMs(25);
          rc = this.nativeMouseRaw(x, y, 3, btn, 0, 0);
          if (rc !== 0) {
            o['ok'] = false;
            o['code'] = rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED';
            o['message'] = '鼠标抬起注入失败：' + inputRcText(rc);
            return o;
          }
          if (c + 1 < times) {
            await sleepMs(60);
          }
        }
        this.lastX = x;
        this.lastY = y;
        o['ok'] = true;
        o['route'] = 'ohinput';
        o['x'] = x;
        o['y'] = y;
        return o;
      }
      o['ok'] = false;
      o['code'] = 'E_UNSUPPORTED';
      o['message'] = '当前输入后端不支持鼠标点击（' + bk + '）';
      return o;
    } catch (e3) {
      o['ok'] = false;
      o['code'] = errCode(e3) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED';
      o['message'] = '鼠标点击注入失败：' + errMsg(e3);
      return o;
    }
  }

  async inputMove(x: number, y: number): Promise<ActOutcome> {
    const bk: Record<string, Object> = await this.probeInput();
    const backend: string = gStr(bk, 'backend', 'none');
    if (backend === 'none') {
      return actErr('E_UNSUPPORTED', '输入注入不可用：' + gStr(bk, 'error'), 'low');
    }
    if (backend === 'ohinput') {
      const rc: number = this.nativeMouseRaw(x, y, 1, 0, 0, 0);
      if (rc !== 0) {
        return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '鼠标移动注入失败：' + inputRcText(rc), 'low');
      }
      this.lastX = x;
      this.lastY = y;
      return actOk('已移动鼠标到 (' + x.toString() + ',' + y.toString() + ')',
        mk3('x', x, 'y', y, 'route', 'ohinput'), 'low');
    }
    const ok: boolean = await this.moveMouse(x, y);
    if (ok) {
      return actOk('已移动鼠标到 (' + x.toString() + ',' + y.toString() + ')', mk2('x', x, 'y', y), 'low');
    }
    return actErr('E_UNSUPPORTED', '当前输入后端不支持移动到坐标', 'low');
  }

  async inputClick(x: number, y: number, button: string, count: number): Promise<ActOutcome> {
    const r: Record<string, Object> = await this.clickOnce(x, y, button, count);
    if (gBool(r, 'ok')) {
      const data: Record<string, Object> = rec();
      const rx: number = gNum(r, 'x', x);
      const ry: number = gNum(r, 'y', y);
      data['x'] = rx;
      data['y'] = ry;
      data['button'] = button;
      data['count'] = count;
      data['route'] = gStr(r, 'route');
      return actOk('已点击 (' + rx.toString() + ',' + ry.toString() + ')', data, 'low');
    }
    return actErr(gStr(r, 'code', 'E_UNSUPPORTED'), gStr(r, 'message', '点击失败'), 'low');
  }

  async inputDrag(fromX: number, fromY: number, toX: number, toY: number, durationMs: number): Promise<ActOutcome> {
    const bk: Record<string, Object> = await this.probeInput();
    const backend: string = gStr(bk, 'backend');
    if (backend === 'none') {
      return actErr('E_UNSUPPORTED', '输入注入不可用：' + gStr(bk, 'error'), 'low');
    }
    try {
      const speed: number = durationMs > 0 ? Math.max(200, Math.min(40000, Math.round(Math.sqrt(
        (toX - fromX) * (toX - fromX) + (toY - fromY) * (toY - fromY)) / (durationMs / 1000)))) : 800;
      if (backend === 'uitest' && this.uiDriver) {
        await this.uiDriver.drag(fromX, fromY, toX, toY, speed);
        this.lastX = toX;
        this.lastY = toY;
        return actOk('已拖拽 (' + fromX.toString() + ',' + fromY.toString() + ') → (' + toX.toString() + ',' + toY.toString() + ')',
          mk3('from', mk2('x', fromX, 'y', fromY), 'to', mk2('x', toX, 'y', toY), 'route', 'uitest'), 'low');
      }
      if (this.mouse) {
        await this.mouse.moveTo(0, fromX, fromY);
        await this.mouse.pressButton(0);
        const steps: number = 12;
        for (let i = 1; i <= steps; i++) {
          const nx: number = Math.round(fromX + (toX - fromX) * i / steps);
          const ny: number = Math.round(fromY + (toY - fromY) * i / steps);
          await this.mouse.moveTo(0, nx, ny);
        }
        await this.mouse.releaseButton(0);
        this.lastX = toX;
        this.lastY = toY;
        return actOk('已拖拽', mk3('from', mk2('x', fromX, 'y', fromY), 'to', mk2('x', toX, 'y', toY), 'route', 'inputEventClient'), 'low');
      }
      if (backend === 'ohinput') {
        let rc: number = this.nativeMouseRaw(fromX, fromY, 1, 0, 0, 0);
        if (rc !== 0) {
          return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '拖拽注入失败：' + inputRcText(rc), 'low');
        }
        rc = this.nativeMouseRaw(fromX, fromY, 2, 0, 0, 0);
        if (rc !== 0) {
          return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '拖拽按下失败：' + inputRcText(rc), 'low');
        }
        const steps: number = 12;
        const stepMs: number = Math.max(8, Math.min(80, Math.round((durationMs > 0 ? durationMs : 400) / steps)));
        for (let i = 1; i <= steps; i++) {
          const nx: number = Math.round(fromX + (toX - fromX) * i / steps);
          const ny: number = Math.round(fromY + (toY - fromY) * i / steps);
          await sleepMs(stepMs);
          this.nativeMouseRaw(nx, ny, 1, 0, 0, 0);
        }
        rc = this.nativeMouseRaw(toX, toY, 3, 0, 0, 0);
        if (rc !== 0) {
          return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '拖拽抬起失败：' + inputRcText(rc), 'low');
        }
        this.lastX = toX;
        this.lastY = toY;
        return actOk('已拖拽 (' + fromX.toString() + ',' + fromY.toString() + ') → (' + toX.toString() + ',' + toY.toString() + ')',
          mk3('from', mk2('x', fromX, 'y', fromY), 'to', mk2('x', toX, 'y', toY), 'route', 'ohinput'), 'low');
      }
    } catch (e) {
      return actErr(errCode(e) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '拖拽注入失败：' + errMsg(e), 'low');
    }
    return actErr('E_UNSUPPORTED', '当前输入后端不支持拖拽', 'low');
  }

  async inputScroll(dx: number, dy: number, x: number, y: number): Promise<ActOutcome> {
    const bk: Record<string, Object> = await this.probeInput();
    const backend: string = gStr(bk, 'backend');
    if (backend === 'none') {
      return actErr('E_UNSUPPORTED', '输入注入不可用：' + gStr(bk, 'error'), 'low');
    }
    try {
      const pt: Point = { x: x > 0 ? x : (this.lastX > 0 ? this.lastX : 960), y: y > 0 ? y : (this.lastY > 0 ? this.lastY : 540) } as Point;
      if (backend === 'uitest' && this.uiDriver) {
        const steps: number = Math.max(1, Math.min(20, Math.abs(dy) > 0 ? Math.abs(dy) : 1));
        const down: boolean = dy < 0;
        for (let i = 0; i < steps; i++) {
          await this.uiDriver.mouseScroll(pt, down, 1);
        }
        return actOk('已滚动 dy=' + dy.toString(), mk5('dx', dx, 'dy', dy, 'x', pt.x, 'y', pt.y, 'route', 'uitest'), 'low');
      }
      if (this.mouse) {
        await this.mouse.moveTo(0, pt.x, pt.y);
        await this.mouse.beginAxis(0, dy);
        await this.mouse.endAxis(0);
        return actOk('已滚动 dy=' + dy.toString(), mk5('dx', dx, 'dy', dy, 'x', pt.x, 'y', pt.y, 'route', 'inputEventClient'), 'low');
      }
      if (backend === 'ohinput') {
        // 实测：轴事件（滚轮）需用屏幕相对坐标模式（OH_Input_InjectMouseEvent + DisplayId/DisplayX/Y）才生效；
        // 全局坐标模式对轴事件无效。axisValue 正值为向下滚动（scrollTop 增大），与契约 dy 正数向上相反，故取反。
        const useVert: boolean = Math.abs(dy) >= Math.abs(dx);
        const axisType: number = useVert ? 0 : 1;
        const val: number = useVert ? -dy : -dx;
        let rc: number = this.nativeMouseRaw(pt.x, pt.y, 1, 0, 0, 0, 0);
        if (rc !== 0) {
          return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '滚轮移动失败：' + inputRcText(rc), 'low');
        }
        rc = this.nativeMouseRaw(pt.x, pt.y, 4, 0, axisType, val, 1);
        if (rc !== 0) {
          return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '滚轮注入失败：' + inputRcText(rc), 'low');
        }
        await sleepMs(15);
        rc = this.nativeMouseRaw(pt.x, pt.y, 5, 0, axisType, val, 1);
        if (rc !== 0) {
          return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '滚轮注入失败：' + inputRcText(rc), 'low');
        }
        await sleepMs(15);
        rc = this.nativeMouseRaw(pt.x, pt.y, 6, 0, axisType, 0, 1);
        if (rc !== 0) {
          return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '滚轮结束失败：' + inputRcText(rc), 'low');
        }
        return actOk('已滚动 dy=' + dy.toString(), mk5('dx', dx, 'dy', dy, 'x', pt.x, 'y', pt.y, 'route', 'ohinput'), 'low');
      }
    } catch (e) {
      return actErr(errCode(e) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '滚轮注入失败：' + errMsg(e), 'low');
    }
    return actErr('E_UNSUPPORTED', '当前输入后端不支持滚轮', 'low');
  }

  private async tapKeyCode(code: number): Promise<boolean> {
    if (code <= 0) {
      return false;
    }
    if (this.uiDriver) {
      await this.uiDriver.triggerKey(code);
      return true;
    }
    if (this.kbd) {
      await this.kbd.pressKey(code as KeyCode);
      await this.kbd.releaseKey(code as KeyCode);
      return true;
    }
    if (this.currentInputBackend() === 'ohinput') {
      const r1: number = this.nativeKeyRaw(code, 1);
      if (r1 !== 0) {
        this.lastNativeRc = r1;
        return false;
      }
      await sleepMs(25);
      const r2: number = this.nativeKeyRaw(code, 2);
      if (r2 !== 0) {
        this.lastNativeRc = r2;
        return false;
      }
      this.lastNativeRc = 0;
      return true;
    }
    return false;
  }

  async inputKey(keyName: string): Promise<ActOutcome> {
    const bk: Record<string, Object> = await this.probeInput();
    if (gStr(bk, 'backend') === 'none') {
      return actErr('E_UNSUPPORTED', '输入注入不可用：' + gStr(bk, 'error'), 'low');
    }
    const code: number = keyCodeFor(keyName);
    if (code <= 0) {
      return actErr('E_BAD_ARGS', '不支持的按键名：' + keyName, 'low');
    }
    try {
      const ok: boolean = await this.tapKeyCode(code);
      if (ok) {
        return actOk('已按键 ' + keyName, mk3('key', keyName, 'keycode', code, 'route', this.currentInputBackend()), 'low');
      }
      if (this.lastNativeRc !== 0) {
        return actErr(this.lastNativeRc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED',
          '按键注入失败：' + inputRcText(this.lastNativeRc), 'low');
      }
    } catch (e) {
      return actErr(errCode(e) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '按键注入失败：' + errMsg(e), 'low');
    }
    return actErr('E_UNSUPPORTED', '当前输入后端不支持按键', 'low');
  }

  async inputHotkey(combo: string): Promise<ActOutcome> {
    const bk: Record<string, Object> = await this.probeInput();
    if (gStr(bk, 'backend') === 'none') {
      return actErr('E_UNSUPPORTED', '输入注入不可用：' + gStr(bk, 'error'), 'low');
    }
    const parts: string[] = (combo || '').split('+');
    const codes: number[] = [];
    for (let i = 0; i < parts.length; i++) {
      const p: string = parts[i].trim();
      if (p.length === 0) {
        continue;
      }
      const c: number = keyCodeFor(p);
      if (c <= 0) {
        return actErr('E_BAD_ARGS', '不支持的组合键键名：' + p, 'low');
      }
      codes.push(c);
    }
    if (codes.length === 0) {
      return actErr('E_BAD_ARGS', '组合键为空', 'low');
    }
    try {
      const k0: number = codes[codes.length - 1];
      if (this.uiDriver) {
        if (codes.length === 1) {
          await this.uiDriver.triggerKey(k0);
        } else if (codes.length === 2) {
          await this.uiDriver.triggerCombineKeys(codes[0], codes[1]);
        } else {
          await this.uiDriver.triggerCombineKeys(codes[0], codes[1], codes[2]);
        }
        return actOk('已发送组合键 ' + combo, mk3('keys', combo, 'keycodes', numArrToObjArr(codes), 'route', 'uitest'), 'low');
      }
      if (this.kbd) {
        for (let i = 0; i < codes.length; i++) {
          await this.kbd.pressKey(codes[i] as KeyCode);
        }
        for (let i = codes.length - 1; i >= 0; i--) {
          await this.kbd.releaseKey(codes[i] as KeyCode);
        }
        return actOk('已发送组合键 ' + combo, mk3('keys', combo, 'keycodes', numArrToObjArr(codes), 'route', 'inputEventClient'), 'low');
      }
      if (gStr(bk, 'backend') === 'ohinput') {
        let failRc: number = 0;
        for (let i = 0; i < codes.length; i++) {
          const rc: number = this.nativeKeyRaw(codes[i], 1);
          if (rc !== 0) {
            failRc = rc;
            break;
          }
          await sleepMs(20);
        }
        await sleepMs(20);
        for (let i = codes.length - 1; i >= 0; i--) {
          const rc2: number = this.nativeKeyRaw(codes[i], 2);
          if (failRc === 0 && rc2 !== 0) {
            failRc = rc2;
          }
          await sleepMs(15);
        }
        if (failRc !== 0) {
          return actErr(failRc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED',
            '组合键注入失败：' + inputRcText(failRc), 'low');
        }
        return actOk('已发送组合键 ' + combo, mk3('keys', combo, 'keycodes', numArrToObjArr(codes), 'route', 'ohinput'), 'low');
      }
    } catch (e) {
      return actErr(errCode(e) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '组合键注入失败：' + errMsg(e), 'low');
    }
    return actErr('E_UNSUPPORTED', '当前输入后端不支持组合键', 'low');
  }

  async inputType(text: string, pasteMode: boolean): Promise<ActOutcome> {
    const bk: Record<string, Object> = await this.probeInput();
    const backend: string = gStr(bk, 'backend');
    if (backend === 'none') {
      return actErr('E_UNSUPPORTED', '输入注入不可用：' + gStr(bk, 'error'), 'low');
    }
    if (backend === 'uitest' && this.uiDriver) {
      try {
        let px: number = this.lastX;
        let py: number = this.lastY;
        if (px <= 0 && py <= 0) {
          const s: Record<string, Object> = this.sense.getScreenInfo();
          px = Math.round(gNum(s, 'width') / 2);
          py = Math.round(gNum(s, 'height') / 2);
        }
        await this.uiDriver.inputText({ x: px, y: py } as Point, text);
        return actOk('已输入文本（' + text.length.toString() + ' 字符）', mk2('length', text.length, 'route', 'uitest'), 'low');
      } catch (e) {
        if (!pasteMode) {
          // 继续尝试剪贴板粘贴路径
        }
      }
    }
    if (backend === 'ohinput') {
      try {
        const cset: Record<string, Object> = await this.sense.setClipboard(text);
        if (!gBool(cset, 'ok')) {
          return actErr('E_UNSUPPORTED', '无法写入剪贴板（' + gStr(cset, 'error') + '），无法粘贴文本', 'low');
        }
        const ctrl: number = keyCodeFor('ctrl');
        const v: number = keyCodeFor('v');
        let rc: number = this.nativeKeyRaw(ctrl, 1);
        if (rc === 0) {
          await sleepMs(20);
          rc = this.nativeKeyRaw(v, 1);
        }
        await sleepMs(20);
        this.nativeKeyRaw(v, 2);
        await sleepMs(20);
        this.nativeKeyRaw(ctrl, 2);
        if (rc !== 0) {
          return actErr(rc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED',
            '文本输入失败：' + inputRcText(rc), 'low');
        }
        return actOk('已通过剪贴板粘贴输入（ohinput 全局注入，剪贴板内容已更新为目标文本）',
          mk3('length', text.length, 'route', 'ohinput', 'paste', true), 'low');
      } catch (e4) {
        return actErr('E_UNSUPPORTED', '文本输入失败：' + errMsg(e4), 'low');
      }
    }
    // inputEventClient 无 Unicode 输入，走剪贴板 + Ctrl+V（如实标注）
    if (this.kbd) {
      try {
        const cset: Record<string, Object> = await this.sense.setClipboard(text);
        if (!gBool(cset, 'ok')) {
          return actErr('E_UNSUPPORTED', '无法写入剪贴板（' + gStr(cset, 'error') + '），且 inputEventClient 不支持 Unicode 输入', 'low');
        }
        const ctrl: number = keyCodeFor('ctrl');
        const v: number = keyCodeFor('v');
        await this.kbd.pressKey(ctrl as KeyCode);
        await this.kbd.pressKey(v as KeyCode);
        await this.kbd.releaseKey(v as KeyCode);
        await this.kbd.releaseKey(ctrl as KeyCode);
        return actOk('已通过剪贴板粘贴输入（inputEventClient，剪贴板内容已更新为目标文本）',
          mk3('length', text.length, 'route', 'inputEventClient', 'paste', true), 'low');
      } catch (e2) {
        return actErr(errCode(e2) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '文本输入失败：' + errMsg(e2), 'low');
      }
    }
    return actErr('E_UNSUPPORTED', '当前输入后端不支持文本输入', 'low');
  }

  /* ---------------- 剪贴板 / 音量 / 通知 ---------------- */
  async clipboardSet(text: string): Promise<ActOutcome> {
    const r: Record<string, Object> = await this.sense.setClipboard(text);
    if (gBool(r, 'ok')) {
      return actOk('已写入剪贴板（' + text.length.toString() + ' 字符）', mk1('length', text.length), 'medium');
    }
    return actErr('E_UNSUPPORTED', '写入剪贴板失败：' + gStr(r, 'error'), 'medium');
  }

  async clipboardGet(mask: boolean, redact: boolean): Promise<ActOutcome> {
    const r: Record<string, Object> = await this.sense.getClipboard(mask, redact);
    if (gBool(r, 'available')) {
      const d: Record<string, Object> = rec();
      d['text'] = gStr(r, 'text');
      d['length'] = gNum(r, 'length');
      d['truncated'] = gBool(r, 'truncated');
      d['masked'] = gBool(r, 'masked');
      return actOk('已读取剪贴板', d, 'low');
    }
    return actErr(gStr(r, 'code', 'E_PERMISSION_DENIED'), gStr(r, 'error', '读取剪贴板受限'), 'low');
  }

  private async audioManager(): Promise<audio.AudioManager> {
    return audio.getAudioManager();
  }

  async volumeSetPercent(percent: number): Promise<ActOutcome> {
    try {
      const am: audio.AudioManager = await this.audioManager();
      const vm: audio.AudioVolumeManager = am.getVolumeManager();
      const gm: audio.AudioVolumeGroupManager = vm.getVolumeGroupManagerSync(audio.DEFAULT_VOLUME_GROUP_ID);
      const min: number = gm.getMinVolumeSync(audio.AudioVolumeType.MEDIA);
      const max: number = gm.getMaxVolumeSync(audio.AudioVolumeType.MEDIA);
      const p: number = Math.max(0, Math.min(100, Math.round(percent)));
      const target: number = Math.round(min + (max - min) * p / 100);
      await am.setVolume(audio.AudioVolumeType.MEDIA, target);
      const after: Record<string, Object> = this.sense.getVolumeSnapshot();
      const data: Record<string, Object> = rec();
      data['target_percent'] = p;
      data['percent'] = gNum(after, 'percent');
      data['current'] = gNum(after, 'current');
      data['max'] = gNum(after, 'max');
      data['muted'] = gBool(after, 'muted');
      data['verified'] = gNum(after, 'percent') === p;
      return actOk('音量已设置为 ' + gNum(after, 'percent').toString() + '%', data, 'medium');
    } catch (e) {
      const code: number = errCode(e);
      if (code === 201) {
        return actErr('E_PERMISSION_DENIED', '缺少音频音量权限（ohos.permission.ACCESS_NOTIFICATION_POLICY）：' + errMsg(e), 'medium');
      }
      return actErr('E_UNSUPPORTED', '设置音量失败：' + errMsg(e), 'medium');
    }
  }

  async volumeGet(): Promise<ActOutcome> {
    const v: Record<string, Object> = this.sense.getVolumeSnapshot();
    if (!gBool(v, 'ok', true)) {
      return actErr('E_UNSUPPORTED', '读取音量失败：' + gStr(v, 'error'), 'low');
    }
    const d: Record<string, Object> = rec();
    d['percent'] = gNum(v, 'percent');
    d['muted'] = gBool(v, 'muted');
    d['current'] = gNum(v, 'current');
    d['min'] = gNum(v, 'min');
    d['max'] = gNum(v, 'max');
    d['source'] = 'harmonyos_audio';
    return actOk('当前音量 ' + gNum(v, 'percent').toString() + '%' + (gBool(v, 'muted') ? '（静音）' : ''), d, 'low');
  }

  async volumeAdjust(delta: number): Promise<ActOutcome> {
    const v: Record<string, Object> = this.sense.getVolumeSnapshot();
    if (!gBool(v, 'ok', true)) {
      return actErr('E_UNSUPPORTED', '读取音量失败：' + gStr(v, 'error'), 'medium');
    }
    const cur: number = gNum(v, 'percent');
    return await this.volumeSetPercent(cur + delta);
  }

  async volumeMute(mute: boolean | null): Promise<ActOutcome> {
    try {
      const am: audio.AudioManager = await this.audioManager();
      const v: Record<string, Object> = this.sense.getVolumeSnapshot();
      const curMuted: boolean = gBool(v, 'muted');
      const want: boolean = mute === null ? !curMuted : mute;
      await am.mute(audio.AudioVolumeType.MEDIA, want);
      const after: Record<string, Object> = this.sense.getVolumeSnapshot();
      const d: Record<string, Object> = rec();
      d['muted'] = gBool(after, 'muted');
      d['percent'] = gNum(after, 'percent');
      d['verified'] = gBool(after, 'muted') === want;
      return actOk(want ? '已静音' : '已取消静音', d, 'medium');
    } catch (e) {
      if (errCode(e) === 201) {
        return actErr('E_PERMISSION_DENIED', '缺少音频音量权限：' + errMsg(e), 'medium');
      }
      return actErr('E_UNSUPPORTED', '静音切换失败：' + errMsg(e), 'medium');
    }
  }

  async mediaAction(action: string): Promise<ActOutcome> {
    const map: Record<string, number> = {
      'play_pause': 10, 'play': 10, 'pause': 10, 'stop': 11, 'next': 12, 'prev': 13, 'previous': 13
    };
    const code: number = map[action] !== undefined ? map[action] : 0;
    if (code <= 0) {
      return actErr('E_BAD_ARGS', '不支持的媒体操作：' + action, 'medium');
    }
    const bk: Record<string, Object> = await this.probeInput();
    if (gStr(bk, 'backend') === 'none') {
      return actErr('E_UNSUPPORTED', '媒体键需要输入注入能力，当前不可用：' + gStr(bk, 'error'), 'medium');
    }
    try {
      this.lastNativeRc = 0;
      const okTap: boolean = await this.tapKeyCode(code);
      if (!okTap && this.lastNativeRc !== 0) {
        return actErr(this.lastNativeRc === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED',
          '媒体键发送失败：' + inputRcText(this.lastNativeRc), 'medium');
      }
      return actOk('已发送媒体键 ' + action, mk3('action', action, 'keycode', code, 'route', this.currentInputBackend()), 'medium');
    } catch (e) {
      return actErr(errCode(e) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED', '媒体键发送失败：' + errMsg(e), 'medium');
    }
  }

  async notify(title: string, text: string): Promise<ActOutcome> {
    try {
      const enabled: boolean = await notificationManager.isNotificationEnabled();
      if (!enabled) {
        try {
          await notificationManager.requestEnableNotification(this.ctx);
        } catch (e2) {
        }
      }
      const req: notificationManager.NotificationRequest = {
        id: Math.floor(Math.random() * 1000000),
        content: {
          notificationContentType: notificationManager.ContentType.NOTIFICATION_CONTENT_BASIC_TEXT,
          normal: {
            title: title || '犀照',
            text: text || '',
            additionalText: ''
          }
        }
      };
      await notificationManager.publish(req);
      return actOk('已发送系统通知', mk2('title', title, 'text_len', text.length), 'medium');
    } catch (e) {
      return actErr('E_UNSUPPORTED', '发送通知失败（需开启应用通知权限）：' + errMsg(e), 'medium');
    }
  }

  /* ---------------- 启动应用 / 打开链接 / 打开路径 ---------------- */
  async resolveApp(bundleName: string): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    try {
      const flags: number = bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_HAP_MODULE |
      bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_ABILITY;
      const bi: bundleManager.BundleInfo = await bundleManager.getBundleInfo(bundleName, flags);
      let ability: string = '';
      let moduleName: string = '';
      let label: string = '';
      const mods: bundleManager.HapModuleInfo[] = bi.hapModulesInfo || [];
      for (let i = 0; i < mods.length; i++) {
        const m: bundleManager.HapModuleInfo = mods[i];
        if (label.length === 0) {
          label = m.label || '';
        }
        const abs: bundleManager.AbilityInfo[] = m.abilitiesInfo || [];
        for (let j = 0; j < abs.length; j++) {
          const a: bundleManager.AbilityInfo = abs[j];
          // 优先入口 Ability（mainElementName），其次任意可导出 Ability；不访问 FA 专属的 AbilityInfo.type
          if (m.mainElementName.length > 0 && a.name === m.mainElementName) {
            ability = a.name;
            moduleName = m.name;
            break;
          }
          if (ability.length === 0 && a.exported) {
            ability = a.name;
            moduleName = m.name;
          }
        }
        if (ability.length > 0 && m.mainElementName.length > 0) {
          break;
        }
      }
      out['ok'] = ability.length > 0;
      out['bundleName'] = bundleName;
      out['abilityName'] = ability;
      out['moduleName'] = moduleName;
      out['label'] = label || bip(bi);
    } catch (e) {
      // 普通应用查询其他包 getBundleInfo 需 GET_BUNDLE_INFO_PRIVILEGED（受限权限，201）；
      // 使用内置入口 Ability 兜底表启动白名单应用，并如实标注来源
      const fb: string | undefined = BUNDLE_ABILITY[bundleName];
      if (fb !== undefined && fb.length > 0) {
        out['ok'] = true;
        out['bundleName'] = bundleName;
        out['abilityName'] = fb;
        out['moduleName'] = '';
        const lbl: string = labelByBundle(bundleName);
        out['label'] = lbl.length > 0 ? lbl : bundleName;
        out['resolve_via'] = 'builtin_ability_table';
        out['resolve_note'] = 'getBundleInfo 受限（201），使用内置入口表：' + clipStr(errMsg(e), 120);
        return out;
      }
      out['ok'] = false;
      out['error'] = errMsg(e);
    }
    return out;
  }

  async launchApp(appName: string, bundleArg: string, abilityArg: string, moduleArg: string): Promise<ActOutcome> {
    const key: string = (appName || '').trim();
    let bundle: string = (bundleArg || '').trim();
    if (bundle.length === 0) {
      const mapped: string | undefined = APP_MAP[key.toLowerCase()];
      if (mapped !== undefined) {
        bundle = mapped;
      }
    }
    if (bundle.length === 0) {
      return actErr('E_BLOCKED', '应用「' + (key.length > 0 ? key : '(空)') + '」不在鸿蒙端应用白名单内', 'blocked');
    }
    const info: Record<string, Object> = await this.resolveApp(bundle);
    if (!gBool(info, 'ok')) {
      return actErr('E_NOT_FOUND', '未找到可启动的应用「' + bundle + '」：' + gStr(info, 'error', '无入口 Ability'), 'medium');
    }
    const ability: string = abilityArg.length > 0 ? abilityArg : gStr(info, 'abilityName');
    const moduleName: string = moduleArg.length > 0 ? moduleArg : gStr(info, 'moduleName');
    const want: Want = {
      bundleName: bundle,
      abilityName: ability
    };
    if (moduleName.length > 0) {
      want.moduleName = moduleName;
    }
    try {
      await this.ctx.startAbility(want);
    } catch (e) {
      return actErr('E_INTERNAL', '启动应用失败：' + errMsg(e), 'medium');
    }
    // 简单等待窗口出现（窗口列表可用时）
    let hwnd: number = 0;
    let title: string = gStr(info, 'label', bundle);
    const deadline: number = nowMs() + 1500;
    while (nowMs() < deadline) {
      const wl: Record<string, Object> = await this.sense.listWindows(true);
      const arr: Object[] | null = gArr(wl, 'items');
      if (arr) {
        for (let i = 0; i < arr.length; i++) {
          const it: Record<string, Object> = arr[i] as Record<string, Object>;
          if (gStr(it, 'bundleName') === bundle || gStr(it, 'process').indexOf(bundle) >= 0 ||
            gStr(it, 'title').toLowerCase().indexOf(title.toLowerCase()) >= 0 && title.length > 1) {
            hwnd = gNum(it, 'windowId', gNum(it, 'hwnd'));
            if (gStr(it, 'title').length > 0) {
              title = gStr(it, 'title');
            }
            break;
          }
        }
      }
      if (hwnd > 0) {
        break;
      }
      await new Promise<void>((resolve: () => void) => {
        setTimeout(resolve, 250);
      });
    }
    const d: Record<string, Object> = rec();
    d['pid'] = 0;
    d['hwnd'] = hwnd;
    d['windowId'] = hwnd;
    d['title'] = title;
    d['process'] = bundle;
    d['bundleName'] = bundle;
    d['abilityName'] = ability;
    d['started'] = true;
    return actOk('已启动应用 ' + title + '（' + bundle + '）', d, 'medium');
  }

  async openUrl(url: string): Promise<ActOutcome> {
    const u: string = (url || '').trim();
    if (!(u.startsWith('http://') || u.startsWith('https://'))) {
      return actErr('E_BAD_ARGS', '仅支持 http/https 链接', 'medium');
    }
    try {
      await this.ctx.openLink(u);
      return actOk('已用系统浏览器打开链接', mk2('url', u, 'opened', true), 'medium');
    } catch (e) {
      try {
        const want: Want = { action: 'ohos.want.action.viewData', uri: u };
        await this.ctx.startAbility(want);
        return actOk('已打开链接（startAbility viewData）', mk2('url', u, 'opened', true), 'medium');
      } catch (e2) {
        return actErr('E_INTERNAL', '打开链接失败：' + errMsg(e) + ' / ' + errMsg(e2), 'medium');
      }
    }
  }

  isPathAllowed(path: string): boolean {
    const p: string = path.replace(/\\/g, '/');
    if (p.indexOf('..') >= 0) {
      return false;
    }
    const allowed: string[] = [this.dataDir];
    try {
      const envs: string[] = [Environment.getUserDownloadDir(), Environment.getUserDocumentDir(), Environment.getUserDesktopDir()];
      for (let i = 0; i < envs.length; i++) {
        if (envs[i] && envs[i].length > 0) {
          allowed.push(envs[i]);
        }
      }
    } catch (e) {
    }
    for (let i = 0; i < this.whitelistDirs.length; i++) {
      const w: string = this.whitelistDirs[i];
      if (w.length === 0) {
        continue;
      }
      if (w.startsWith('/')) {
        allowed.push(w);
      } else {
        allowed.push(this.dataDir + '/' + w);
      }
    }
    for (let i = 0; i < allowed.length; i++) {
      const a: string = allowed[i].replace(/\\/g, '/');
      if (p === a || p.startsWith(a + '/')) {
        return true;
      }
    }
    return false;
  }

  async openPath(path: string): Promise<ActOutcome> {
    const p: string = (path || '').trim();
    if (p.length === 0) {
      return actErr('E_BAD_ARGS', '缺少 path', 'medium');
    }
    const allowed: boolean = this.isPathAllowed(p);
    if (!allowed) {
      return actErr('E_PERMISSION_DENIED', '路径不在允许目录内，拒绝打开：' + p, 'high');
    }
    let exists: boolean = false;
    try {
      exists = fileIo.accessSync(p);
    } catch (e) {
      exists = false;
    }
    if (!exists) {
      return actErr('E_NOT_FOUND', '文件或目录不存在：' + p, allowed ? 'medium' : 'high');
    }
    let uri: string = p;
    try {
      uri = fileUri.getUriFromPath(p);
    } catch (e2) {
      uri = 'file://' + p;
    }
    try {
      const want: Want = { action: 'ohos.want.action.viewData', uri: uri };
      await this.ctx.startAbility(want);
      return actOk('已用系统默认程序打开：' + p, mk3('path', p, 'uri', uri, 'opened', true), 'medium');
    } catch (e3) {
      try {
        await this.ctx.openLink(uri);
        return actOk('已打开：' + p, mk3('path', p, 'uri', uri, 'opened', true), 'medium');
      } catch (e4) {
        return actErr('E_INTERNAL', '打开失败：' + errMsg(e3) + ' / ' + errMsg(e4), 'medium');
      }
    }
  }

  /* ---------------- 窗口操作（自身窗口可操作；其他应用窗口受系统权限限制） ---------------- */
  private async ownWindow(): Promise<window.Window> {
    return await window.getLastWindow(this.ctx);
  }

  private statusName(st: number): string {
    if (st === window.WindowStatusType.FULL_SCREEN) {
      return 'fullscreen';
    }
    if (st === window.WindowStatusType.MAXIMIZE) {
      return 'maximized';
    }
    if (st === window.WindowStatusType.MINIMIZE) {
      return 'minimized';
    }
    if (st === window.WindowStatusType.FLOATING) {
      return 'floating';
    }
    if (st === window.WindowStatusType.SPLIT_SCREEN) {
      return 'split';
    }
    return 'undefined';
  }

  async windowState(target: Record<string, Object> | null): Promise<ActOutcome> {
    const own: Record<string, Object> = await this.sense.getOwnWindowInfo();
    let w: window.Window | null = null;
    try {
      w = await this.ownWindow();
    } catch (e) {
    }
    const st: number = w ? (w.getWindowStatus() as number) : 0;
    const data: Record<string, Object> = rec();
    data['target'] = 'self';
    data['windowId'] = gNum(own, 'windowId');
    data['hwnd'] = gNum(own, 'windowId');
    data['x'] = gNum(own, 'x');
    data['y'] = gNum(own, 'y');
    data['width'] = gNum(own, 'width');
    data['height'] = gNum(own, 'height');
    data['status'] = st;
    data['state'] = this.statusName(st);
    data['maximized'] = st === window.WindowStatusType.MAXIMIZE || st === window.WindowStatusType.FULL_SCREEN;
    data['minimized'] = st === window.WindowStatusType.MINIMIZE;
    data['fullscreen'] = st === window.WindowStatusType.FULL_SCREEN;
    data['title'] = '犀照';
    data['bundleName'] = 'com.xizhao.pc';
    data['self'] = true;
    data['platform_note'] = '鸿蒙第三方应用只能控制自身窗口（window 管理 API 不提供其他应用窗口控制）';
    // 目标为其他窗口时如实说明不可控制
    if (target && (gNum(target, 'hwnd') > 0 || gNum(target, 'windowId') > 0 || gStr(target, 'title').length > 0 || gStr(target, 'process').length > 0)) {
      const fw: Record<string, Object> | null = await this.sense.findWindow(target);
      if (fw) {
        const isSelf: boolean = gStr(fw, 'bundleName') === 'com.xizhao.pc' || gNum(fw, 'windowId') === gNum(own, 'windowId');
        const tw: Record<string, Object> = rec();
        tw['windowId'] = gNum(fw, 'windowId');
        tw['hwnd'] = gNum(fw, 'hwnd');
        tw['title'] = gStr(fw, 'title');
        tw['process'] = gStr(fw, 'process');
        tw['bundleName'] = gStr(fw, 'bundleName');
        tw['controllable'] = isSelf;
        data['target_window'] = tw;
        data['self'] = isSelf;
        if (!isSelf) {
          data['controllable'] = false;
          return actOk('已查询窗口状态（其他应用窗口仅可感知，不可操控）', data, 'low');
        }
      }
    }
    return actOk('当前窗口状态：' + gStr(data, 'state'), data, 'low');
  }

  /** 判断目标是否指向自身窗口；其他窗口返回 E_UNSUPPORTED */
  private async targetIsSelf(target: Record<string, Object> | null, targetStr: string): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    if (!target || Object.keys(target).length === 0) {
      out['self'] = true;
      out['reason'] = 'no_target';
      return out;
    }
    const own: Record<string, Object> = await this.sense.getOwnWindowInfo();
    const ownId: number = gNum(own, 'windowId');
    if (targetStr === 'self' || targetStr === 'foreground') {
      out['self'] = true;
      out['reason'] = 'foreground/self';
      return out;
    }
    if (gNum(target, 'hwnd') === ownId || gNum(target, 'windowId') === ownId) {
      out['self'] = true;
      out['reason'] = 'id_match';
      return out;
    }
    const tTitle: string = gStr(target, 'title').toLowerCase();
    const tProc: string = gStr(target, 'process', gStr(target, 'bundleName')).toLowerCase();
    if ((tTitle.length > 0 && '犀照'.indexOf(tTitle) >= 0) ||
      (tProc.length > 0 && 'com.xizhao.pc'.indexOf(tProc) >= 0)) {
      out['self'] = true;
      out['reason'] = 'name_match';
      return out;
    }
    const fw: Record<string, Object> | null = await this.sense.findWindow(target);
    if (fw) {
      const isSelf: boolean = gStr(fw, 'bundleName') === 'com.xizhao.pc' || gNum(fw, 'windowId') === ownId;
      out['self'] = isSelf;
      out['window'] = fw;
      out['reason'] = isSelf ? 'found_self' : 'found_other';
      return out;
    }
    out['self'] = false;
    out['reason'] = 'not_found';
    return out;
  }

  async windowOp(op: string, args: Record<string, Object>): Promise<ActOutcome> {
    const targetObj: Record<string, Object> | null = gObj(args, 'target');
    const targetRaw: Object | undefined = args['target'];
    let targetStr: string = '';
    if (typeof targetRaw === 'string') {
      targetStr = (targetRaw as string).toLowerCase();
    }
    if (op === 'window_minimize_all_except_self' || op === 'window_arrange' || op === 'window_minimize_others') {
      return actErr('E_UNSUPPORTED',
        '鸿蒙第三方应用无权限排列/最小化其他应用窗口（系统窗口管理限制）；仅支持操作本应用自身窗口', 'medium');
    }
    const tinfo: Record<string, Object> = await this.targetIsSelf(targetObj, targetStr);
    const isSelf: boolean = gBool(tinfo, 'self');
    if (!isSelf) {
      if (gStr(tinfo, 'reason') === 'not_found') {
        return actErr('E_NOT_FOUND', '未找到目标窗口', op === 'window_close' ? 'high' : 'medium');
      }
      return actErr('E_UNSUPPORTED',
        '鸿蒙第三方应用无法操控其他应用窗口（仅可感知窗口列表）；该操作只能作用于本应用自身窗口',
        op === 'window_close' ? 'high' : 'medium');
    }
    try {
      const w: window.Window = await this.ownWindow();
      const data: Record<string, Object> = rec();
      if (op === 'window_minimize') {
        await w.minimize();
        data['minimized'] = true;
        return actOk('已最小化本应用窗口', data, 'medium');
      }
      if (op === 'window_maximize') {
        await w.maximize();
        data['maximized'] = true;
        return actOk('已最大化本应用窗口', data, 'medium');
      }
      if (op === 'window_restore') {
        const st: number = w.getWindowStatus() as number;
        if (st === window.WindowStatusType.MAXIMIZE || st === window.WindowStatusType.FULL_SCREEN) {
          await w.recover();
        } else {
          await w.recover();
        }
        data['restored'] = true;
        data['state'] = this.statusName(w.getWindowStatus() as number);
        return actOk('已还原本应用窗口', data, 'medium');
      }
      if (op === 'window_activate') {
        try {
          await w.showWindow();
        } catch (e0) {
        }
        data['activated'] = true;
        return actOk('已激活本应用窗口', data, 'medium');
      }
      if (op === 'window_move') {
        const x: number = gNum(args, 'x', -99999);
        const y: number = gNum(args, 'y', -99999);
        const cur: window.WindowProperties = w.getWindowProperties();
        const nx: number = x > -99999 ? x : cur.windowRect.left;
        const ny: number = y > -99999 ? y : cur.windowRect.top;
        const st: number = w.getWindowStatus() as number;
        if (st === window.WindowStatusType.MAXIMIZE || st === window.WindowStatusType.FULL_SCREEN) {
          await w.recover();
        }
        try {
          await w.moveWindowToAsync(nx, ny);
        } catch (e1) {
          await w.moveWindowTo(nx, ny);
        }
        const p2: window.WindowProperties = w.getWindowProperties();
        data['x'] = p2.windowRect.left;
        data['y'] = p2.windowRect.top;
        data['width'] = p2.windowRect.width;
        data['height'] = p2.windowRect.height;
        return actOk('已移动本应用窗口到 (' + gNum(data, 'x').toString() + ',' + gNum(data, 'y').toString() + ')', data, 'medium');
      }
      if (op === 'window_resize') {
        const ww: number = gNum(args, 'w', gNum(args, 'width', -1));
        const hh: number = gNum(args, 'h', gNum(args, 'height', -1));
        const cur: window.WindowProperties = w.getWindowProperties();
        const nw: number = ww > 0 ? ww : cur.windowRect.width;
        const nh: number = hh > 0 ? hh : cur.windowRect.height;
        try {
          await w.resizeAsync(nw, nh);
        } catch (e2) {
          await w.resize(nw, nh);
        }
        const p3: window.WindowProperties = w.getWindowProperties();
        data['width'] = p3.windowRect.width;
        data['height'] = p3.windowRect.height;
        data['x'] = p3.windowRect.left;
        data['y'] = p3.windowRect.top;
        return actOk('已调整本应用窗口大小', data, 'medium');
      }
      if (op === 'window_close') {
        await w.destroyWindow();
        data['closed'] = true;
        return actOk('已发送关闭本应用窗口请求', data, 'high');
      }
      return actErr('E_UNSUPPORTED', '不支持的窗口操作：' + op, 'medium');
    } catch (e3) {
      return actErr('E_UNSUPPORTED', '窗口操作失败：' + errMsg(e3), op === 'window_close' ? 'high' : 'medium');
    }
  }

  async windowWait(target: Record<string, Object> | null, timeoutMs: number): Promise<ActOutcome> {
    const deadline: number = nowMs() + Math.max(200, Math.min(15000, timeoutMs > 0 ? timeoutMs : 5000));
    while (nowMs() < deadline) {
      const fw: Record<string, Object> | null = await this.sense.findWindow(target);
      if (fw) {
        const d: Record<string, Object> = rec();
        d['found'] = true;
        d['windowId'] = gNum(fw, 'windowId');
        d['hwnd'] = gNum(fw, 'hwnd');
        d['title'] = gStr(fw, 'title');
        d['process'] = gStr(fw, 'process');
        return actOk('目标窗口已出现', d, 'low');
      }
      await new Promise<void>((resolve: () => void) => {
        setTimeout(resolve, 300);
      });
    }
    return actErr('E_TIMEOUT', '等待目标窗口超时', 'low');
  }

  /* ---------------- Shell（鸿蒙沙箱无系统 Shell，如实返回） ---------------- */
  async shell(cmd: string): Promise<ActOutcome> {
    const cls: Record<string, Object> = classifyShell(cmd);
    const c: number = gNum(cls, 'cls', -1);
    if (c < 0) {
      return actErr('E_BLOCKED', 'Shell 命令被安全策略拒绝：' + gStr(cls, 'reason'), 'blocked');
    }
    return actErr('E_UNSUPPORTED',
      '鸿蒙第三方应用沙箱不提供系统 Shell 执行接口（无 public API，无法执行 ' + gStr(cls, 'token') + ' 等命令）；该能力在鸿蒙端不可用',
      c === 0 ? 'low' : 'high');
  }
}

function bip(bi: bundleManager.BundleInfo): string {
  try {
    if (bi && bi.appInfo && bi.appInfo.label) {
      return bi.appInfo.label;
    }
  } catch (e) {
  }
  return '';
}
