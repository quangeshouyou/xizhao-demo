// 犀照鸿蒙电脑版 · 宿主感知（HarmonyOS 原生 API）
// 能力：屏幕截图（@ohos.screenshot CUSTOM_SCREEN_CAPTURE）、窗口列表/前台窗口（window 管理）、
// 进程与系统资源（hidebug/appManager/statfs/batteryInfo/network）、显示器、时间、
// 剪贴板（pasteboard，系统读取需受限权限，如实标注）、系统 Vision Kit OCR + 后端 VisionAnalyze。
import { window, display, screenshot } from '@kit.ArkUI';
import { image } from '@kit.ImageKit';
import { util } from '@kit.ArkTS';
import { fileIo, statfs, Environment, hash } from '@kit.CoreFileKit';
import { batteryInfo, deviceInfo, pasteboard, systemDateTime, systemLoad } from '@kit.BasicServicesKit';
import { connection, http } from '@kit.NetworkKit';
import { audio } from '@kit.AudioKit';
import { textRecognition } from '@kit.CoreVisionKit';
import { abilityAccessCtrl, common, Permissions, bundleManager, appManager } from '@kit.AbilityKit';
import { hidebug, hilog } from '@kit.PerformanceAnalysisKit';
import { HostStore } from './HostStore';
import {
  rec, gStr, gNum, gBool, gObj, gArr, gStrList, parseRec, nowStr, nowMs,
  clipStr, clipUtf8, genId, errMsg, errCode, toJson, JSON_NULL, mk1, mk2, mk3, mk4, labelByBundle, bundleByLabel
} from './HostTypes';

const TAG: string = 'XizhaoHost';

/** 截图选项 */
export interface ShotOptions {
  kind: string;          // screen / window / task / thumb
  actor: string;
  taskId: string;
  thumbWidth: number;    // 缩略图最大宽度（0=不生成缩略图）
  windowId: number;      // >0 时尝试窗口级快照（getMainWindowSnapshot）
  save: boolean;
  quality: number;
}

/** 截图结果（含仍在内存中的 PixelMap 供 OCR/视觉使用） */
export interface ShotResult {
  ok: boolean;
  code: string;
  message: string;
  pm?: image.PixelMap;
  meta: Record<string, Object>;
  fingerprint: number[];
}

export class HostSense {
  private ctx: common.UIAbilityContext;
  private dataDir: string;
  private hostDir: string;
  private shotsDir: string;
  private tokenProvider: () => string;
  private store: HostStore;
  private permState: Map<string, number> = new Map<string, number>();
  private lastSenseAt: number = 0;
  lastScreenPm: image.PixelMap | null = null;
  appFocused: boolean = true;
  private ocrAvailable: number = 0; // 0 unknown, 1 ok, 2 unavailable
  senseMinIntervalMs: number = 150;
  lastPermError: string = '';
  private monitorDpiCache: number = 0;

  constructor(ctx: common.UIAbilityContext, dataDir: string, tokenProvider: () => string, store: HostStore) {
    this.ctx = ctx;
    this.dataDir = dataDir;
    this.hostDir = dataDir + '/host';
    this.shotsDir = this.hostDir + '/shots';
    this.tokenProvider = tokenProvider;
    this.store = store;
    this.mkdirs(this.shotsDir);
    this.mkdirs(this.hostDir + '/files');
    this.mkdirs(this.hostDir + '/exports');
  }

  getHostDir(): string {
    return this.hostDir;
  }

  getShotsDir(): string {
    return this.shotsDir;
  }

  mkdirs(dir: string): void {
    if (!dir || dir === '/' || dir === '.') {
      return;
    }
    try {
      fileIo.mkdirSync(dir, true);
      return;
    } catch (e) {
    }
    const slash: number = dir.lastIndexOf('/');
    if (slash > 0) {
      this.mkdirs(dir.substring(0, slash));
      try {
        fileIo.mkdirSync(dir);
      } catch (e2) {
      }
    }
  }

  /* ---------------- 权限 ---------------- */
  async hasPermission(perm: Permissions): Promise<boolean> {
    const st: number | undefined = this.permState.get(perm);
    if (st !== undefined && st === 1) {
      return true;
    }
    const st2: number | undefined = this.permState.get(perm);
    if (st2 !== undefined && st2 === 2) {
      return false;
    }
    try {
      const bi: bundleManager.BundleInfo = await bundleManager.getBundleInfoForSelf(
        bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION);
      const tokenId: number = bi.appInfo.accessTokenId;
      const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
      const status: abilityAccessCtrl.GrantStatus = await at.checkAccessToken(tokenId, perm);
      const granted: boolean = status === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED;
      this.permState.set(perm, granted ? 1 : 0);
      return granted;
    } catch (e) {
      this.lastPermError = 'checkAccessToken 异常：' + errMsg(e);
      return false;
    }
  }

  /** 申请权限（user_grant 会弹系统授权框）；返回是否已授权 */
  async ensurePermission(perm: Permissions): Promise<boolean> {
    const has: boolean = await this.hasPermission(perm);
    if (has) {
      return true;
    }
    try {
      const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
      const res = await at.requestPermissionsFromUser(this.ctx, [perm]);
      const ar: number[] = res.authResults || [];
      let ok: boolean = ar.length > 0 && ar[0] === 0;
      const shownArr: boolean[] | undefined = res.dialogShownResults;
      const reasonArr: number[] | undefined = res.errorReasons;
      const shownStr: string = shownArr ? shownArr.join(',') : '';
      const reasonStr: string = reasonArr ? reasonArr.join(',') : '';
      this.permState.set(perm, ok ? 1 : 2);
      if (!ok) {
        this.lastPermError = 'authResults=[' + ar.join(',') + '] dialogShown=[' + shownStr +
          '] errorReasons=[' + reasonStr + ']';
        if (ar.length > 0 && ar[0] === -1 && (!shownArr || shownArr.length === 0 || shownArr[0] === false)) {
          // 首次申请未弹出授权框（系统策略/需设置页授权）：按系统指引二次申请，弹出权限设置页
          try {
            const st: abilityAccessCtrl.GrantStatus[] = await at.requestPermissionOnSetting(this.ctx, [perm]);
            ok = st.length > 0 && st[0] === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED;
            this.permState.set(perm, ok ? 1 : 2);
            if (ok) {
              this.lastPermError = '';
              return true;
            }
            this.lastPermError += '；requestPermissionOnSetting 返回 [' + st.join(',') + ']';
          } catch (e3) {
            this.lastPermError += '；requestPermissionOnSetting 异常：' + errMsg(e3);
          }
        }
      }
      return ok;
    } catch (e2) {
      this.permState.set(perm, 2);
      this.lastPermError = 'requestPermissionsFromUser 异常：' + errMsg(e2);
      hilog.warn(0x0000, TAG, 'request permission %{public}s failed: %{public}s', perm, errMsg(e2));
      return false;
    }
  }

  /* ---------------- 基础信息 ---------------- */
  getDisplayDpi(): number {
    if (this.monitorDpiCache > 0) {
      return this.monitorDpiCache;
    }
    let dpi: number = 96;
    try {
      const d: display.Display = display.getDefaultDisplaySync();
      const scale: number = d.densityPixels > 0 ? d.densityPixels : 1;
      dpi = Math.round(160 * scale);
    } catch (e) {
      dpi = 96;
    }
    this.monitorDpiCache = dpi;
    return dpi;
  }

  getScreenInfo(): Record<string, Object> {
    const out: Record<string, Object> = rec();
    try {
      const d: display.Display = display.getDefaultDisplaySync();
      out['width'] = d.width;
      out['height'] = d.height;
      out['dpi'] = this.getDisplayDpi();
      out['density'] = d.densityPixels;
      out['rotation'] = d.rotation;
      out['orientation'] = d.orientation;
      out['displayId'] = d.id;
      out['name'] = d.name || 'default';
    } catch (e) {
      out['width'] = 0;
      out['height'] = 0;
      out['dpi'] = 96;
      out['density'] = 1;
      out['rotation'] = 0;
      out['orientation'] = 0;
      out['displayId'] = 0;
      out['name'] = 'default';
    }
    return out;
  }

  getMonitors(): Record<string, Object>[] {
    const arr: Record<string, Object>[] = [];
    const s: Record<string, Object> = this.getScreenInfo();
    const m: Record<string, Object> = rec();
    m['index'] = 0;
    m['primary'] = true;
    m['x'] = 0;
    m['y'] = 0;
    m['w'] = gNum(s, 'width');
    m['h'] = gNum(s, 'height');
    m['dpi'] = gNum(s, 'dpi', 96);
    m['device'] = gStr(s, 'name', 'HarmonyOS Display 0');
    arr.push(m);
    return arr;
  }

  /* ---------------- 窗口列表 / 前台窗口 ---------------- */
  async getOwnWindowInfo(): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    try {
      const w: window.Window = await window.getLastWindow(this.ctx);
      const props: window.WindowProperties = w.getWindowProperties();
      out['ok'] = true;
      out['windowId'] = props.id;
      out['title'] = '犀照';
      out['name'] = props.name || '';
      out['status'] = w.getWindowStatus() as number;
      const r: window.Rect = props.windowRect;
      out['x'] = r.left;
      out['y'] = r.top;
      out['width'] = r.width;
      out['height'] = r.height;
      out['fullScreen'] = props.isFullScreen;
      out['focusable'] = props.focusable;
      out['displayId'] = props.displayId !== undefined ? props.displayId : 0;
    } catch (e) {
      out['ok'] = false;
      out['error'] = errMsg(e);
    }
    return out;
  }

  /** 窗口列表：优先 getVisibleWindowInfo（需受限权限 VISIBLE_WINDOW_INFO）；
   * 退化用 getAllMainWindowInfo（CUSTOM_SCREEN_CAPTURE）+ getAllWindowLayoutInfo（免权限）+ 自身窗口。 */
  async listWindows(includeAll: boolean): Promise<Record<string, Object>> {
    const items: Record<string, Object>[] = [];
    let fg: Record<string, Object> = rec();
    let source: string = '';
    let fgConfident: boolean = false;
    let errorNote: string = '';
    try {
      const vis: window.WindowInfo[] = await window.getVisibleWindowInfo();
      for (let i = 0; i < vis.length; i++) {
        const wi: window.WindowInfo = vis[i];
        const it: Record<string, Object> = rec();
        it['hwnd'] = wi.windowId;
        it['windowId'] = wi.windowId;
        it['title'] = wi.bundleName || wi.abilityName || ('窗口 ' + wi.windowId.toString());
        it['process'] = wi.bundleName || '';
        it['bundleName'] = wi.bundleName || '';
        it['abilityName'] = wi.abilityName || '';
        it['pid'] = 0;
        it['x'] = wi.rect ? wi.rect.left : 0;
        it['y'] = wi.rect ? wi.rect.top : 0;
        it['width'] = wi.rect ? wi.rect.width : 0;
        it['height'] = wi.rect ? wi.rect.height : 0;
        it['visible'] = true;
        it['minimized'] = false;
        it['foreground'] = !!wi.isFocused;
        it['displayId'] = wi.displayId !== undefined ? wi.displayId : 0;
        items.push(it);
        if (wi.isFocused) {
          fg = it;
          fgConfident = true;
        }
      }
      source = 'visible_window_info';
    } catch (e) {
      errorNote = 'getVisibleWindowInfo 不可用：' + errMsg(e);
    }

    if (items.length === 0) {
      // 退化：主窗口信息 + 布局信息（按 z 序）
      let layouts: window.WindowLayoutInfo[] = [];
      let mains: window.MainWindowInfo[] = [];
      try {
        const si: Record<string, Object> = this.getScreenInfo();
        const dispId: number = gNum(si, 'displayId');
        layouts = await window.getAllWindowLayoutInfo(dispId);
      } catch (e2) {
        errorNote += '；getAllWindowLayoutInfo 不可用：' + errMsg(e2);
      }
      try {
        mains = await window.getAllMainWindowInfo();
      } catch (e3) {
        errorNote += '；getAllMainWindowInfo 不可用：' + errMsg(e3);
      }
      const sameCount: boolean = mains.length > 0 && mains.length === layouts.length;
      for (let i = 0; i < mains.length; i++) {
        const m: window.MainWindowInfo = mains[i];
        const it: Record<string, Object> = rec();
        it['hwnd'] = m.windowId;
        it['windowId'] = m.windowId;
        it['title'] = m.label || ('窗口 ' + m.windowId.toString());
        const guessBundle: string = bundleByLabel(m.label || '');
        it['process'] = guessBundle.length > 0 ? guessBundle : (m.label || '');
        it['bundleName'] = guessBundle;
        it['label_guess'] = guessBundle.length > 0;
        it['abilityName'] = '';
        it['pid'] = 0;
        if (sameCount) {
          const lr: window.Rect = layouts[i].windowRect;
          it['x'] = lr.left;
          it['y'] = lr.top;
          it['width'] = lr.width;
          it['height'] = lr.height;
        } else {
          it['x'] = 0;
          it['y'] = 0;
          it['width'] = 0;
          it['height'] = 0;
        }
        it['visible'] = m.showing;
        it['minimized'] = !m.showing;
        it['foreground'] = false;
        it['displayId'] = m.displayId;
        items.push(it);
      }
      if (items.length > 0) {
        if (sameCount && layouts.length > 0) {
          const lr2: window.Rect = layouts[0].windowRect;
          // z 序第一个窗口为最上层；再结合应用焦点判断是否为本应用
          fg = items[0];
          fg['foreground'] = true;
          fg['z_order'] = 0;
          fgConfident = false;
        }
        source = sameCount ? 'main_window+layout' : 'main_window';
      }
    }

    // 自身窗口补充（保证本应用窗口始终可列/可定位）
    const own: Record<string, Object> = await this.getOwnWindowInfo();
    if (gBool(own, 'ok')) {
      const ownId: number = gNum(own, 'windowId');
      let found: boolean = false;
      for (let i = 0; i < items.length; i++) {
        if (gNum(items[i], 'windowId') === ownId) {
          found = true;
          items[i]['title'] = '犀照';
          items[i]['process'] = 'com.xizhao.pc';
          items[i]['bundleName'] = 'com.xizhao.pc';
          items[i]['is_self'] = true;
          items[i]['x'] = gNum(own, 'x');
          items[i]['y'] = gNum(own, 'y');
          items[i]['width'] = gNum(own, 'width');
          items[i]['height'] = gNum(own, 'height');
          if (this.appFocused && items.length > 0 && !fgConfident) {
            items[i]['foreground'] = true;
            fg = items[i];
          }
          break;
        }
      }
      if (!found) {
        const it: Record<string, Object> = rec();
        it['hwnd'] = ownId;
        it['windowId'] = ownId;
        it['title'] = '犀照';
        it['process'] = 'com.xizhao.pc';
        it['bundleName'] = 'com.xizhao.pc';
        it['abilityName'] = 'EntryAbility';
        it['pid'] = 0;
        it['x'] = gNum(own, 'x');
        it['y'] = gNum(own, 'y');
        it['width'] = gNum(own, 'width');
        it['height'] = gNum(own, 'height');
        it['visible'] = true;
        it['minimized'] = false;
        it['foreground'] = this.appFocused && !fgConfident;
        it['displayId'] = gNum(own, 'displayId');
        it['is_self'] = true;
        items.push(it);
      }
    }

    // 兜底：无任何窗口 API 可用时，至少返回自身窗口
    if (items.length === 0 && gBool(own, 'ok')) {
      const it: Record<string, Object> = rec();
      it['hwnd'] = gNum(own, 'windowId');
      it['windowId'] = gNum(own, 'windowId');
      it['title'] = '犀照';
      it['process'] = 'com.xizhao.pc';
      it['bundleName'] = 'com.xizhao.pc';
      it['abilityName'] = 'EntryAbility';
      it['pid'] = 0;
      it['x'] = gNum(own, 'x');
      it['y'] = gNum(own, 'y');
      it['width'] = gNum(own, 'width');
      it['height'] = gNum(own, 'height');
      it['visible'] = true;
      it['minimized'] = false;
      it['foreground'] = true;
      it['displayId'] = gNum(own, 'displayId');
      it['is_self'] = true;
      items.push(it);
      fg = it;
      source = 'self_window_only';
    }

    if (!includeAll) {
      const filtered: Record<string, Object>[] = [];
      for (let i = 0; i < items.length; i++) {
        if (gBool(items[i], 'visible', true)) {
          filtered.push(items[i]);
        }
      }
      // 保持原顺序：用过滤结果替换 items（此前 filtered 未写回，includeAll=false 实际未生效）
      items.length = 0;
      for (let i = 0; i < filtered.length; i++) {
        items.push(filtered[i]);
      }
    }

    const fgOut: Record<string, Object> = rec();
    if (fg && Object.keys(fg).length > 0) {
      fgOut['hwnd'] = gNum(fg, 'hwnd');
      fgOut['windowId'] = gNum(fg, 'windowId', gNum(fg, 'hwnd'));
      fgOut['title'] = gStr(fg, 'title');
      fgOut['process'] = gStr(fg, 'process');
      fgOut['bundleName'] = gStr(fg, 'bundleName');
      fgOut['abilityName'] = gStr(fg, 'abilityName');
      fgOut['pid'] = gNum(fg, 'pid');
      fgOut['confident'] = fgConfident;
      fgOut['source'] = fgConfident ? 'system_focus' : (this.appFocused ? 'app_focus' : 'z_order_guess');
    } else {
      fgOut['hwnd'] = 0;
      fgOut['title'] = '';
      fgOut['process'] = '';
      fgOut['pid'] = 0;
      fgOut['confident'] = false;
      fgOut['source'] = 'unavailable';
    }

    const res: Record<string, Object> = rec();
    res['count'] = items.length;
    res['foreground'] = fgOut;
    res['items'] = items;
    res['source'] = source;
    res['note'] = errorNote;
    return res;
  }

  /** 按条件查找窗口（hwnd/windowId/title/process/bundleName） */
  async findWindow(target: Record<string, Object> | null): Promise<Record<string, Object> | null> {
    const r: Record<string, Object> = await this.listWindows(true);
    const arr: Object[] | null = gArr(r, 'items');
    if (!arr) {
      return null;
    }
    const list: Record<string, Object>[] = [];
    for (let i = 0; i < arr.length; i++) {
      list.push(arr[i] as Record<string, Object>);
    }
    const t: Record<string, Object> = target ? target : rec();
    const wantId: number = gNum(t, 'hwnd', gNum(t, 'windowId', 0));
    const wantTitle: string = gStr(t, 'title').toLowerCase();
    const wantProc: string = gStr(t, 'process', gStr(t, 'bundleName')).toLowerCase();
    if (wantId > 0) {
      for (let i = 0; i < list.length; i++) {
        if (gNum(list[i], 'windowId') === wantId || gNum(list[i], 'hwnd') === wantId) {
          return list[i];
        }
      }
      return null;
    }
    if (wantTitle.length > 0) {
      for (let i = 0; i < list.length; i++) {
        if (gStr(list[i], 'title').toLowerCase().indexOf(wantTitle) >= 0) {
          return list[i];
        }
      }
    }
    if (wantProc.length > 0) {
      for (let i = 0; i < list.length; i++) {
        if (gStr(list[i], 'process').toLowerCase().indexOf(wantProc) >= 0 ||
          gStr(list[i], 'bundleName').toLowerCase().indexOf(wantProc) >= 0) {
          return list[i];
        }
      }
      // 受限窗口列表仅有 label：按包名对应应用标签再匹配标题
      const wantLabel: string = labelByBundle(wantProc).toLowerCase();
      if (wantLabel.length > 0) {
        for (let i = 0; i < list.length; i++) {
          if (gStr(list[i], 'title').toLowerCase().indexOf(wantLabel) >= 0) {
            return list[i];
          }
        }
      }
    }
    if (wantTitle.length > 0) {
      const guessB: string = bundleByLabel(wantTitle);
      if (guessB.length > 0) {
        for (let i = 0; i < list.length; i++) {
          if (gStr(list[i], 'bundleName').toLowerCase() === guessB.toLowerCase()) {
            return list[i];
          }
        }
      }
    }
    if (wantId > 0 || wantTitle.length > 0 || wantProc.length > 0) {
      return null;
    }
    return list.length > 0 ? list[0] : null;
  }

  /* ---------------- 进程 / 系统资源 ---------------- */
  async getProcesses(limit: number, cpuSample: boolean): Promise<Record<string, Object>> {
    const top: Record<string, Object>[] = [];
    let cpuPercent: number = 0;
    try {
      cpuPercent = Math.round(hidebug.getSystemCpuUsage() * 10000) / 100;
    } catch (e) {
      cpuPercent = 0;
    }
    let memTotalMb: number = 0;
    let memUsedMb: number = 0;
    let memPercent: number = 0;
    try {
      const mi: hidebug.SystemMemInfo = hidebug.getSystemMemInfo();
      const total: number = Number(mi.totalMem.toString());
      const avail: number = Number(mi.availableMem.toString());
      memTotalMb = Math.round(total / 1048576);
      memUsedMb = Math.max(0, Math.round((total - avail) / 1048576));
      memPercent = total > 0 ? Math.round((total - avail) / total * 1000) / 10 : 0;
    } catch (e) {
      memTotalMb = 0;
      memUsedMb = 0;
      memPercent = 0;
    }
    // 鸿蒙仅允许应用读取自身进程信息（API 11+ 免权限）
    try {
      const procs: appManager.ProcessInformation[] = await appManager.getRunningProcessInformation();
      for (let i = 0; i < procs.length && i < limit; i++) {
        const p: appManager.ProcessInformation = procs[i];
        const it: Record<string, Object> = rec();
        it['pid'] = p.pid;
        it['name'] = p.processName || (p.bundleNames && p.bundleNames.length > 0 ? p.bundleNames[0] : '');
        it['memory_mb'] = 0.0;
        it['cpu_percent'] = 0.0;
        it['note'] = '鸿蒙第三方应用仅可读取自身进程';
        top.push(it);
      }
    } catch (e) {
    }
    const sys: Record<string, Object> = rec();
    sys['cpu_percent'] = cpuPercent;
    sys['mem_total_mb'] = memTotalMb;
    sys['mem_used_mb'] = memUsedMb;
    sys['mem_percent'] = memPercent;
    const res: Record<string, Object> = rec();
    res['count'] = top.length;
    res['top'] = top;
    res['system'] = sys;
    res['note'] = '系统进程列表受鸿蒙沙箱限制；CPU/内存为系统级真实读数（hidebug），进程仅本应用';
    return res;
  }

  getVolumeSnapshot(): Record<string, Object> {
    const out: Record<string, Object> = rec();
    try {
      const am: audio.AudioManager = audio.getAudioManager();
      const vm: audio.AudioVolumeManager = am.getVolumeManager();
      const gm: audio.AudioVolumeGroupManager = vm.getVolumeGroupManagerSync(audio.DEFAULT_VOLUME_GROUP_ID);
      const cur: number = gm.getVolumeSync(audio.AudioVolumeType.MEDIA);
      const min: number = gm.getMinVolumeSync(audio.AudioVolumeType.MEDIA);
      const max: number = gm.getMaxVolumeSync(audio.AudioVolumeType.MEDIA);
      const muted: boolean = gm.isMuteSync(audio.AudioVolumeType.MEDIA);
      out['ok'] = true;
      out['percent'] = max > min ? Math.round((cur - min) * 100 / (max - min)) : 0;
      out['current'] = cur;
      out['min'] = min;
      out['max'] = max;
      out['muted'] = muted;
      out['source'] = 'harmonyos_audio';
    } catch (e) {
      out['ok'] = false;
      out['percent'] = 0;
      out['muted'] = false;
      out['source'] = 'unavailable';
      out['error'] = errMsg(e);
    }
    return out;
  }

  async getSystemInfo(includeVolume: boolean, includeNet: boolean): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    const scr: Record<string, Object> = this.getScreenInfo();
    out['os'] = (deviceInfo.distributionOSName || 'HarmonyOS') + ' ' + (deviceInfo.displayVersion || deviceInfo.osFullName || '');
    out['version'] = deviceInfo.osFullName + ' / ' + deviceInfo.displayVersion + ' (API ' +
    (deviceInfo.sdkApiVersion ? deviceInfo.sdkApiVersion.toString() : '?') + ')';
    out['hostname'] = deviceInfo.marketName || deviceInfo.productModel || 'HarmonyOS-PC';
    out['user'] = gStr(this.getSessionInfo(), 'display_name', 'local');
    out['time'] = nowStr();
    try {
      out['uptime_s'] = Math.round(systemDateTime.getUptime(systemDateTime.TimeType.STARTUP) / 1000);
    } catch (e) {
      out['uptime_s'] = 0;
    }
    const screenObj: Record<string, Object> = rec();
    screenObj['width'] = gNum(scr, 'width');
    screenObj['height'] = gNum(scr, 'height');
    screenObj['dpi'] = gNum(scr, 'dpi', 96);
    out['screen'] = screenObj;
    if (includeVolume) {
      const v: Record<string, Object> = this.getVolumeSnapshot();
      const volObj: Record<string, Object> = rec();
      volObj['percent'] = gNum(v, 'percent');
      volObj['muted'] = gBool(v, 'muted');
      volObj['source'] = gStr(v, 'source', 'unavailable');
      if (!gBool(v, 'ok', true)) {
        volObj['error'] = gStr(v, 'error');
      }
      out['volume'] = volObj;
    }
    const bat: Record<string, Object> = rec();
    try {
      bat['present'] = batteryInfo.isBatteryPresent !== undefined ? batteryInfo.isBatteryPresent : true;
      bat['percent'] = batteryInfo.batterySOC >= 0 ? batteryInfo.batterySOC : -1;
      bat['charging'] = batteryInfo.chargingStatus === batteryInfo.BatteryChargeState.ENABLE ||
        batteryInfo.chargingStatus === batteryInfo.BatteryChargeState.FULL;
      if (batteryInfo.batteryTemperature !== undefined) {
        bat['temperature'] = batteryInfo.batteryTemperature;
      }
    } catch (e) {
      bat['present'] = false;
      bat['percent'] = -1;
      bat['charging'] = false;
    }
    out['battery'] = bat;
    // 磁盘（本机数据分区）
    const disks: Record<string, Object>[] = [];
    try {
      const path: string = this.dataDir && this.dataDir.length > 0 ? this.dataDir : '/data';
      const total: number = statfs.getTotalSizeSync(path);
      const free: number = statfs.getFreeSizeSync(path);
      const d: Record<string, Object> = rec();
      d['drive'] = '本机存储';
      d['type'] = 'fixed';
      d['total_mb'] = Math.round(total / 1048576);
      d['free_mb'] = Math.round(free / 1048576);
      d['percent_used'] = total > 0 ? Math.round((total - free) * 1000 / total) / 10 : 0;
      disks.push(d);
    } catch (e) {
      const d: Record<string, Object> = rec();
      d['drive'] = '本机存储';
      d['type'] = 'fixed';
      d['total_mb'] = 0;
      d['free_mb'] = 0;
      d['percent_used'] = 0;
      d['error'] = errMsg(e);
      disks.push(d);
    }
    out['disks'] = disks;
    const gpu: Record<string, Object>[] = [];
    out['gpu'] = gpu;
    out['cpu_name'] = deviceInfo.hardwareModel || deviceInfo.productModel || '';
    const devObj: Record<string, Object> = rec();
    devObj['model'] = deviceInfo.productModel || deviceInfo.marketName || 'HarmonyOS PC';
    devObj['brand'] = deviceInfo.brand || '';
    devObj['deviceType'] = deviceInfo.deviceType || '';
    devObj['osFullName'] = deviceInfo.osFullName || '';
    devObj['apiVersion'] = deviceInfo.sdkApiVersion || 0;
    devObj['serialPresent'] = (deviceInfo.serial || '').length > 0;
    out['device'] = devObj;
    if (includeNet) {
      const nets: Record<string, Object>[] = [];
      try {
        const handle: connection.NetHandle = connection.getDefaultNetSync();
        const props: connection.ConnectionProperties = connection.getConnectionPropertiesSync(handle);
        const caps: connection.NetCapabilities = connection.getNetCapabilitiesSync(handle);
        let ip: string = '';
        if (props.linkAddresses && props.linkAddresses.length > 0) {
          for (let i = 0; i < props.linkAddresses.length; i++) {
            const la: connection.LinkAddress = props.linkAddresses[i];
            if (la.address && la.address.address) {
              ip = la.address.address;
              break;
            }
          }
        }
        let bearer: string = 'unknown';
        if (caps.bearerTypes && caps.bearerTypes.length > 0) {
          const bt: number = caps.bearerTypes[0] as number;
          if (bt === connection.NetBearType.BEARER_WIFI) {
            bearer = 'wifi';
          } else if (bt === connection.NetBearType.BEARER_ETHERNET) {
            bearer = 'ethernet';
          } else if (bt === connection.NetBearType.BEARER_CELLULAR) {
            bearer = 'cellular';
          } else if (bt === connection.NetBearType.BEARER_BLUETOOTH) {
            bearer = 'bluetooth';
          }
        }
        let online: boolean = false;
        if (caps.networkCap) {
          for (let i = 0; i < caps.networkCap.length; i++) {
            if ((caps.networkCap[i] as number) === connection.NetCap.NET_CAPABILITY_INTERNET) {
              online = true;
            }
          }
        }
        const n: Record<string, Object> = rec();
        n['name'] = props.interfaceName || 'default';
        n['ip'] = ip;
        n['bearer'] = bearer;
        n['online'] = online;
        nets.push(n);
      } catch (e) {
        const n: Record<string, Object> = rec();
        n['name'] = 'default';
        n['ip'] = '';
        n['error'] = errMsg(e);
        nets.push(n);
      }
      out['network'] = nets;
    }
    return out;
  }

  private sessionCache: Record<string, Object> = rec();
  private sessionCacheAt: number = 0;

  /** 通过 C 后端 auth.me 获取当前登录会话（由 HostBridge 注入 provider 或默认空） */
  sessionProvider: (() => Record<string, Object>) | null = null;

  getSessionInfo(): Record<string, Object> {
    const now: number = nowMs();
    if (now - this.sessionCacheAt < 2000 && Object.keys(this.sessionCache).length > 0) {
      return this.sessionCache;
    }
    if (this.sessionProvider) {
      try {
        this.sessionCache = this.sessionProvider();
        this.sessionCacheAt = now;
      } catch (e) {
      }
    }
    return this.sessionCache;
  }

  /* ---------------- 剪贴板 ---------------- */
  maskSensitive(text: string): string {
    // 对长随机串（密钥/令牌/会话 ID）脱敏，保留可读内容
    let s: string = text;
    try {
      s = s.replace(/[A-Za-z0-9+/=_\-]{32,}/g, (m: string): string => {
        return '[***' + m.length.toString() + ']';
      });
      s = s.replace(/[0-9a-fA-F]{24,}/g, (m: string): string => {
        return '[***' + m.length.toString() + ']';
      });
    } catch (e) {
    }
    return s;
  }

  async getClipboard(mask: boolean, redact: boolean): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    const sp: pasteboard.SystemPasteboard = pasteboard.getSystemPasteboard();
    try {
      const data: pasteboard.PasteData = await sp.getData();
      let text: string = '';
      try {
        text = data.getPrimaryText() || '';
      } catch (e2) {
        text = '';
      }
      let truncated: boolean = false;
      if (text.length > 65536) {
        text = text.substring(0, 65536);
        truncated = true;
      }
      let masked: boolean = false;
      if (mask || redact) {
        const m: string = this.maskSensitive(text);
        if (m !== text) {
          masked = true;
          text = m;
        }
      }
      out['text'] = text;
      out['length'] = text.length;
      out['truncated'] = truncated;
      out['masked'] = masked;
      out['available'] = true;
    } catch (e) {
      out['text'] = '';
      out['length'] = 0;
      out['truncated'] = false;
      out['masked'] = false;
      out['available'] = false;
      out['code'] = errCode(e) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED';
      out['error'] = '读取剪贴板受限（鸿蒙 ohos.permission.READ_PASTEBOARD 为 system_basic 受限权限，需要 ACL 签名）：' + errMsg(e);
    }
    return out;
  }

  async setClipboard(text: string): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    try {
      const sp: pasteboard.SystemPasteboard = pasteboard.getSystemPasteboard();
      const data: pasteboard.PasteData = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text);
      await sp.setData(data);
      out['ok'] = true;
      out['length'] = text.length;
    } catch (e) {
      out['ok'] = false;
      out['error'] = errMsg(e);
    }
    return out;
  }

  /* ---------------- 文件搜索（常用目录 + 白名单目录） ---------------- */
  private fileRoots(): Record<string, Object>[] {
    const roots: Record<string, Object>[] = [];
    try {
      const d: string = Environment.getUserDesktopDir();
      if (d && d.length > 0) {
        const r: Record<string, Object> = rec();
        r['key'] = 'desktop';
        r['label'] = '桌面';
        r['path'] = d;
        roots.push(r);
      }
    } catch (e) {
    }
    try {
      const d: string = Environment.getUserDocumentDir();
      if (d && d.length > 0) {
        const r: Record<string, Object> = rec();
        r['key'] = 'documents';
        r['label'] = '文档';
        r['path'] = d;
        roots.push(r);
      }
    } catch (e) {
    }
    try {
      const d: string = Environment.getUserDownloadDir();
      if (d && d.length > 0) {
        const r: Record<string, Object> = rec();
        r['key'] = 'downloads';
        r['label'] = '下载';
        r['path'] = d;
        roots.push(r);
      }
    } catch (e) {
    }
    const r: Record<string, Object> = rec();
    r['key'] = 'data';
    r['label'] = '犀照数据目录';
    r['path'] = this.dataDir;
    roots.push(r);
    return roots;
  }

  private isSensitiveName(name: string): boolean {
    const n: string = name.toLowerCase();
    if (n.startsWith('.')) {
      return true;
    }
    const sens: string[] = ['.ssh', 'id_rsa', '.pem', '.key', '.pfx', '.kdbx', '.env', 'password',
      'credential', 'secret', 'token', 'cookies', 'login data', 'passwd', 'shadow'];
    for (let i = 0; i < sens.length; i++) {
      if (n.indexOf(sens[i]) >= 0) {
        return true;
      }
    }
    return false;
  }

  private walkFiles(dir: string, depth: number, maxDepth: number, q: string, kind: string,
    maxItems: number, out: Record<string, Object>[], scanned: number[]): void {
    if (depth > maxDepth || out.length >= maxItems || scanned[0] >= 4000) {
      return;
    }
    let names: string[] = [];
    try {
      names = fileIo.listFileSync(dir);
    } catch (e) {
      return;
    }
    for (let i = 0; i < names.length && out.length < maxItems && scanned[0] < 4000; i++) {
      const name: string = names[i];
      if (this.isSensitiveName(name)) {
        continue;
      }
      const full: string = dir + '/' + name;
      scanned[0]++;
      let isDir: boolean = false;
      let size: number = 0;
      let mtime: number = 0;
      try {
        const st: fileIo.Stat = fileIo.statSync(full);
        isDir = st.isDirectory();
        size = st.size;
        mtime = st.mtime;
      } catch (e) {
        continue;
      }
      const matchQ: boolean = q.length === 0 || name.toLowerCase().indexOf(q) >= 0;
      const matchKind: boolean = kind === 'any' || (kind === 'dir' && isDir) || (kind === 'file' && !isDir);
      if (matchQ && matchKind) {
        const it: Record<string, Object> = rec();
        it['name'] = name;
        it['path'] = full;
        it['is_dir'] = isDir;
        it['size'] = size;
        it['modified'] = nowStr(new Date(mtime * 1000));
        it['mtime'] = mtime;
        out.push(it);
      }
      if (isDir) {
        this.walkFiles(full, depth + 1, maxDepth, q, kind, maxItems, out, scanned);
      }
    }
  }

  searchFiles(q: string, kind: string, rootsKey: string, maxItems: number, maxDepth: number): Record<string, Object> {
    const allRoots: Record<string, Object>[] = this.fileRoots();
    const wanted: string[] = gStrList(rootsKey);
    const chosen: Record<string, Object>[] = [];
    for (let i = 0; i < allRoots.length; i++) {
      if (wanted.length === 0 || wanted.indexOf(gStr(allRoots[i], 'key')) >= 0) {
        chosen.push(allRoots[i]);
      }
    }
    const items: Record<string, Object>[] = [];
    const scanned: number[] = [0];
    const lim: number = Math.max(1, Math.min(200, maxItems > 0 ? maxItems : 30));
    const depth: number = Math.max(0, Math.min(8, maxDepth > 0 ? maxDepth : 3));
    for (let i = 0; i < chosen.length && items.length < lim; i++) {
      const p: string = gStr(chosen[i], 'path');
      try {
        fileIo.listFileSync(p);
      } catch (e) {
        continue;
      }
      this.walkFiles(p, 0, depth, q.toLowerCase(), kind && kind.length > 0 ? kind : 'any', lim, items, scanned);
    }
    items.sort((a: Record<string, Object>, b: Record<string, Object>): number => {
      return gNum(b, 'mtime') - gNum(a, 'mtime');
    });
    const res: Record<string, Object> = rec();
    res['roots'] = chosen;
    res['items'] = items;
    res['count'] = items.length;
    res['scanned'] = scanned[0];
    res['note'] = '鸿蒙端可搜索目录：' + (chosen.length > 0 ? '用户公开目录(若已授权)+应用数据目录' : '无');
    return res;
  }

  /* ---------------- 截图 ---------------- */
  private async packJpeg(pm: image.PixelMap, quality: number): Promise<ArrayBuffer> {
    const packer: image.ImagePacker = image.createImagePacker();
    try {
      const opts: image.PackingOption = {
        format: 'image/jpeg',
        quality: quality
      };
      const data: ArrayBuffer = await packer.packToData(pm, opts);
      return data;
    } finally {
      try {
        packer.release();
      } catch (e) {
      }
    }
  }

  private async makeThumbBuffer(jpegBuf: ArrayBuffer, maxW: number, maxH: number): Promise<ArrayBuffer> {
    const src: image.ImageSource = image.createImageSource(jpegBuf);
    try {
      const info: image.ImageInfo = await src.getImageInfo();
      const sw: number = info.size.width;
      const sh: number = info.size.height;
      if (sw <= 0 || sh <= 0) {
        return jpegBuf;
      }
      const scale: number = Math.min(1, maxW / sw);
      const tw: number = Math.max(1, Math.round(sw * scale));
      const th: number = Math.max(1, Math.round(sh * scale));
      const dopts: image.DecodingOptions = {
        desiredSize: { width: tw, height: th }
      };
      const small: image.PixelMap = await src.createPixelMap(dopts);
      try {
        return await this.packJpeg(small, 72);
      } finally {
        try {
          small.release();
        } catch (e2) {
        }
      }
    } catch (e) {
      return jpegBuf;
    } finally {
      try {
        src.release();
      } catch (e3) {
      }
    }
  }

  /** 计算降采样灰度指纹（12x12），用于前后截图差异百分比验证 */
  async computeFingerprint(pm: image.PixelMap): Promise<number[]> {
    const fp: number[] = [];
    try {
      const info: image.ImageInfo = pm.getImageInfoSync();
      const w: number = info.size.width;
      const h: number = info.size.height;
      const total: number = pm.getPixelBytesNumber();
      if (w <= 0 || h <= 0 || total <= 0) {
        return fp;
      }
      const buf: ArrayBuffer = new ArrayBuffer(total);
      await pm.readPixelsToBuffer(buf);
      const bytes: Uint8Array = new Uint8Array(buf);
      const rowBytes: number = info.stride && info.stride > 0 ? info.stride : Math.floor(total / h);
      const bpp: number = Math.max(1, Math.floor(rowBytes / w));
      const grid: number = 12;
      for (let gy = 0; gy < grid; gy++) {
        for (let gx = 0; gx < grid; gx++) {
          const px: number = Math.min(w - 1, Math.floor((gx + 0.5) * w / grid));
          const py: number = Math.min(h - 1, Math.floor((gy + 0.5) * h / grid));
          const idx: number = py * rowBytes + px * bpp;
          let val: number = 0;
          if (bpp >= 3 && idx + 2 < bytes.length) {
            val = Math.round((bytes[idx] * 0.299 + bytes[idx + 1] * 0.587 + bytes[idx + 2] * 0.114));
          } else if (idx < bytes.length) {
            val = bytes[idx];
          }
          fp.push(val);
        }
      }
    } catch (e) {
      return [];
    }
    return fp;
  }

  compareFingerprints(a: number[], b: number[]): number {
    if (a.length === 0 || b.length === 0 || a.length !== b.length) {
      return -1;
    }
    let sum: number = 0;
    for (let i = 0; i < a.length; i++) {
      sum += Math.abs(a[i] - b[i]);
    }
    return Math.round(sum / a.length / 255 * 100000) / 1000; // 百分比（保留 3 位小数）
  }

  /** 抓取屏幕/窗口截图并保存、生成缩略图；返回 ShotResult */
  async captureShot(opts: ShotOptions): Promise<ShotResult> {
    const failMeta: Record<string, Object> = rec();
    // 1) 申请截图权限（CUSTOM_SCREEN_CAPTURE，普通 user_grant 权限）
    const granted: boolean = await this.ensurePermission('ohos.permission.CUSTOM_SCREEN_CAPTURE');
    if (!granted) {
      return {
        ok: false, code: 'E_PERMISSION_DENIED',
        message: '未授予屏幕截图权限（ohos.permission.CUSTOM_SCREEN_CAPTURE）' + (this.lastPermError.length > 0 ? '：' + this.lastPermError : ''),
        meta: failMeta, fingerprint: []
      };
    }
    let pm: image.PixelMap | null = null;
    let source: string = 'screenshot.capture';
    if (opts.windowId > 0) {
      try {
        const snaps: (image.PixelMap | undefined)[] = await window.getMainWindowSnapshot(
          [opts.windowId], { useCache: false });
        if (snaps && snaps.length > 0 && snaps[0]) {
          pm = snaps[0] as image.PixelMap;
          source = 'window.getMainWindowSnapshot';
        }
      } catch (e) {
      }
    }
    if (!pm) {
      try {
        pm = await screenshot.capture({ displayId: 0 });
      } catch (e) {
        return {
          ok: false, code: errCode(e) === 201 ? 'E_PERMISSION_DENIED' : 'E_UNSUPPORTED',
          message: '系统截图失败：' + errMsg(e), meta: failMeta, fingerprint: []
        };
      }
    }
    if (!pm) {
      return { ok: false, code: 'E_UNSUPPORTED', message: '系统截图返回空图像', meta: failMeta, fingerprint: [] };
    }
    const info: image.ImageInfo = pm.getImageInfoSync();
    const w: number = info.size.width;
    const h: number = info.size.height;
    const fp: number[] = await this.computeFingerprint(pm);
    let fullBuf: ArrayBuffer;
    try {
      fullBuf = await this.packJpeg(pm, opts.quality > 0 ? opts.quality : 85);
    } catch (e) {
      return { ok: false, code: 'E_INTERNAL', message: '截图编码失败：' + errMsg(e), meta: failMeta, fingerprint: fp };
    }
    const shotId: string = genId('shot_', 12);
    const createdAt: string = nowStr();
    const tm: number = Date.now();
    let path: string = '';
    let relPath: string = '';
    let bytes: number = 0;
    let sha256: string = '';
    if (opts.save !== false) {
      this.mkdirs(this.shotsDir);
      path = this.shotsDir + '/' + shotId + '.jpg';
      relPath = 'host/shots/' + shotId + '.jpg';
      try {
        const f: fileIo.File = fileIo.openSync(path,
          fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.TRUNC);
        fileIo.writeSync(f.fd, fullBuf);
        fileIo.closeSync(f);
        bytes = fullBuf.byteLength;
        try {
          sha256 = await hash.hash(path, 'sha256');
        } catch (e2) {
          sha256 = '';
        }
      } catch (e3) {
        path = '';
        relPath = '';
      }
    }
    // 缩略图
    const thumbMeta: Record<string, Object> = rec();
    let thumbPath: string = '';
    let thumbRel: string = '';
    const thumbW: number = opts.thumbWidth > 0 ? opts.thumbWidth : 960;
    try {
      const thumbBuf: ArrayBuffer = await this.makeThumbBuffer(fullBuf, thumbW, Math.round(thumbW * 2));
      const base64: util.Base64Helper = new util.Base64Helper();
      const b64: string = base64.encodeToStringSync(new Uint8Array(thumbBuf));
      let tw: number = w;
      let th: number = h;
      try {
        const tis: image.ImageSource = image.createImageSource(thumbBuf);
        const ti: image.ImageInfo = await tis.getImageInfo();
        tw = ti.size.width;
        th = ti.size.height;
        try {
          tis.release();
        } catch (e4) {
        }
      } catch (e5) {
      }
      thumbMeta['mime'] = 'image/jpeg';
      thumbMeta['width'] = tw;
      thumbMeta['height'] = th;
      thumbMeta['bytes'] = thumbBuf.byteLength;
      thumbMeta['base64'] = b64;
      if (path.length > 0) {
        thumbPath = this.shotsDir + '/thumb_' + shotId + '.jpg';
        thumbRel = 'host/shots/thumb_' + shotId + '.jpg';
        try {
          const tf: fileIo.File = fileIo.openSync(thumbPath,
            fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.TRUNC);
          fileIo.writeSync(tf.fd, thumbBuf);
          fileIo.closeSync(tf);
        } catch (e6) {
          thumbPath = '';
          thumbRel = '';
        }
      }
    } catch (e7) {
    }
    const meta: Record<string, Object> = rec();
    meta['ok'] = true;
    meta['id'] = shotId;
    meta['path'] = path;
    meta['rel_path'] = relPath;
    meta['thumb_path'] = thumbPath;
    meta['thumb_rel'] = thumbRel;
    meta['width'] = w;
    meta['height'] = h;
    meta['dpi'] = this.getDisplayDpi();
    meta['scale'] = 1.0;
    meta['bytes'] = bytes;
    meta['sha256'] = sha256;
    meta['mime'] = 'image/jpeg';
    meta['source'] = source;
    meta['capture_rect'] = mk4('x', 0, 'y', 0, 'w', w, 'h', h);
    meta['virtual'] = mk4('x', 0, 'y', 0, 'w', w, 'h', h);
    meta['monitors'] = this.getMonitors();
    meta['thumbnail'] = thumbMeta;
    if (path.length > 0) {
      try {
        await this.store.saveShot(shotId, path, relPath, thumbPath, thumbRel, w, h, bytes,
          opts.kind || 'screen', opts.actor, opts.taskId, createdAt);
      } catch (e8) {
      }
    }
    return { ok: true, code: 'OK', message: '', pm: pm, meta: meta, fingerprint: fp };
  }

  /* ---------------- OCR / 视觉理解 ---------------- */
  async ocrPixelMap(pm: image.PixelMap): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    try {
      const cfg: textRecognition.TextRecognitionConfiguration = { isDirectionDetectionSupported: false };
      const res: textRecognition.TextRecognitionResult = await textRecognition.recognizeText({ pixelMap: pm }, cfg);
      const lines: Record<string, Object>[] = [];
      const elements: Record<string, Object>[] = [];
      const blocks: textRecognition.TextBlock[] = res.blocks || [];
      let idx: number = 0;
      for (let bi = 0; bi < blocks.length; bi++) {
        const blk: textRecognition.TextBlock = blocks[bi];
        const bl = blk.lines || [];
        for (let li = 0; li < bl.length; li++) {
          const ln: textRecognition.TextLine = bl[li];
          const t: string = (ln.value || '').trim();
          if (t.length === 0) {
            continue;
          }
          const lo: Record<string, Object> = rec();
          lo['text'] = t;
          lo['confidence'] = JSON_NULL;
          // 计算行包围盒
          let minX: number = 1e9;
          let minY: number = 1e9;
          let maxX: number = -1;
          let maxY: number = -1;
          const pts: textRecognition.PixelPoint[] = ln.cornerPoints || [];
          for (let pi = 0; pi < pts.length; pi++) {
            const pt: textRecognition.PixelPoint = pts[pi];
            if (pt.x < minX) {
              minX = pt.x;
            }
            if (pt.y < minY) {
              minY = pt.y;
            }
            if (pt.x > maxX) {
              maxX = pt.x;
            }
            if (pt.y > maxY) {
              maxY = pt.y;
            }
          }
          if (maxX >= minX && maxY >= minY) {
            lo['box'] = mk4('x', minX, 'y', minY, 'w', maxX - minX, 'h', maxY - minY);
          }
          lines.push(lo);
          const el: Record<string, Object> = rec();
          el['index'] = idx;
          el['text'] = t;
          el['confidence'] = JSON_NULL;
          if (lo['box'] !== undefined) {
            el['box'] = lo['box'];
          }
          elements.push(el);
          idx++;
        }
      }
      out['ok'] = true;
      out['mode'] = 'ocr';
      out['source'] = 'system:visionkit_ocr';
      out['text'] = res.value || '';
      out['lines'] = lines;
      out['elements'] = elements;
      out['confidence'] = JSON_NULL;
      out['confidence_reported'] = false;
      out['note'] = '鸿蒙系统 Vision Kit 文字识别（TextRecognition）；系统不返回逐行置信度';
      this.ocrAvailable = 1;
    } catch (e) {
      this.ocrAvailable = 2;
      out['ok'] = false;
      out['error'] = '系统 Vision Kit OCR 不可用：' + errMsg(e);
      out['available'] = false;
    }
    return out;
  }

  /** 调用本机后端 VisionAnalyze（/vision/analyze，本机 8766，需同步令牌） */
  async visionAnalyze(imageB64: string, mime: string, mode: string): Promise<Record<string, Object>> {
    const out: Record<string, Object> = rec();
    const req: http.HttpRequest = http.createHttp();
    try {
      const token: string = this.tokenProvider();
      const header: Record<string, string> = {
        'Content-Type': 'application/json',
        'X-Sync-Token': token
      };
      const body: Record<string, Object> = rec();
      body['image'] = imageB64;
      body['mime'] = mime;
      body['mode'] = mode;
      const options: http.HttpRequestOptions = {
        method: http.RequestMethod.POST,
        header: header,
        extraData: JSON.stringify(body),
        connectTimeout: 10000,
        readTimeout: 90000,
        expectDataType: http.HttpDataType.STRING
      };
      const resp: http.HttpResponse = await req.request('http://127.0.0.1:8766/vision/analyze', options);
      const raw: string = typeof resp.result === 'string' ? resp.result as string : JSON.stringify(resp.result);
      const parsed: Record<string, Object> = parseRec(raw);
      if ((resp.responseCode as number) === 200 && gBool(parsed, 'ok')) {
        const text: string = gStr(parsed, 'text');
        out['ok'] = true;
        out['mode'] = mode;
        out['source'] = 'vision_api';
        out['text'] = text;
        out['confidence'] = JSON_NULL;
        out['confidence_reported'] = false;
        out['note'] = '后端 VisionAnalyze 返回自由文本，未提供逐元素置信度；低置信内容请人工核对';
        if (mode === 'ocr') {
          const lines: Record<string, Object>[] = [];
          const elements: Record<string, Object>[] = [];
          const arr: string[] = text.split('\n');
          let idx: number = 0;
          for (let i = 0; i < arr.length; i++) {
            const t: string = arr[i].trim();
            if (t.length === 0) {
              continue;
            }
            const lo: Record<string, Object> = rec();
            lo['text'] = t;
            lo['confidence'] = JSON_NULL;
            lines.push(lo);
            const el: Record<string, Object> = rec();
            el['index'] = idx;
            el['text'] = t;
            el['confidence'] = JSON_NULL;
            elements.push(el);
            idx++;
          }
          out['lines'] = lines;
          out['elements'] = elements;
        }
      } else {
        out['ok'] = false;
        out['available'] = false;
        out['error'] = gStr(parsed, 'message', '视觉服务不可用（HTTP ' + (resp.responseCode as number).toString() + '）');
      }
    } catch (e) {
      out['ok'] = false;
      out['available'] = false;
      out['error'] = '视觉服务不可用：' + errMsg(e);
    } finally {
      try {
        req.destroy();
      } catch (e2) {
      }
    }
    return out;
  }

  /** OCR：优先系统 Vision Kit，失败回退后端 VisionAnalyze（如启用） */
  async ocrWithFallback(pm: image.PixelMap, jpegB64: string, engine: string): Promise<Record<string, Object>> {
    if (engine !== 'vision') {
      const sys: Record<string, Object> = await this.ocrPixelMap(pm);
      if (gBool(sys, 'ok')) {
        return sys;
      }
      if (engine === 'local') {
        return sys;
      }
    }
    const vb: Record<string, Object> = await this.visionAnalyze(jpegB64, 'image/jpeg', 'ocr');
    if (gBool(vb, 'ok')) {
      return vb;
    }
    const failed: Record<string, Object> = rec();
    failed['ok'] = false;
    failed['mode'] = 'ocr';
    failed['available'] = false;
    failed['error'] = gStr(vb, 'error', 'OCR 不可用（系统 Vision Kit 与后端视觉均不可用）');
    return failed;
  }

  private async bufferToBase64(buf: ArrayBuffer): Promise<string> {
    const helper: util.Base64Helper = new util.Base64Helper();
    return helper.encodeToStringSync(new Uint8Array(buf));
  }

  /** 在已捕获的截图上执行视觉理解（ocr/scene） */
  async analyzeShot(shot: ShotResult, mode: string, engine: string): Promise<Record<string, Object>> {
    if (!shot.ok || !shot.pm) {
      const o: Record<string, Object> = rec();
      o['ok'] = false;
      o['error'] = shot.message || '截图不可用';
      return o;
    }
    let jpegBuf: ArrayBuffer;
    try {
      jpegBuf = await this.packJpeg(shot.pm, 85);
    } catch (e) {
      return mk2('ok', false, 'error', '图像编码失败：' + errMsg(e));
    }
    if (mode === 'ocr') {
      const b64: string = await this.bufferToBase64(jpegBuf);
      return await this.ocrWithFallback(shot.pm, b64, engine);
    }
    const b64s: string = await this.bufferToBase64(jpegBuf);
    return await this.visionAnalyze(b64s, 'image/jpeg', mode);
  }

  /* ---------------- host.sense / host.snapshot 主入口 ---------------- */
  async sense(args: Record<string, Object>, redact: boolean, visionEnabled: boolean, force: boolean): Promise<Record<string, Object>> {
    const now: number = nowMs();
    if (!force && now - this.lastSenseAt < this.senseMinIntervalMs) {
      const o: Record<string, Object> = rec();
      o['ok'] = false;
      o['code'] = 'E_THROTTLED';
      o['message'] = '感知过于频繁，请稍后再试（可加 force:true 跳过）';
      return o;
    }
    this.lastSenseAt = now;
    const whatRaw: string[] = gStrList(args['what']);
    const what: string[] = whatRaw.length > 0 ? whatRaw : ['screen', 'windows', 'processes', 'system', 'clipboard'];
    const has = (k: string): boolean => {
      return what.indexOf(k) >= 0 || what.indexOf('all') >= 0;
    };
    const result: Record<string, Object> = rec();
    const t0: number = nowMs();
    const screenArgs: Record<string, Object> = gObj(args, 'screen') ? gObj(args, 'screen') as Record<string, Object> : rec();
    const procArgs: Record<string, Object> = gObj(args, 'processes') ? gObj(args, 'processes') as Record<string, Object> : rec();
    const filesArgs: Record<string, Object> = gObj(args, 'files') ? gObj(args, 'files') as Record<string, Object> : rec();
    const clipArgs: Record<string, Object> = gObj(args, 'clipboard') ? gObj(args, 'clipboard') as Record<string, Object> : rec();
    const visArgs: Record<string, Object> = gObj(args, 'vision') ? gObj(args, 'vision') as Record<string, Object> : rec();
    const wantVision: boolean = has('vision');
    let shot: ShotResult | null = null;
    if (has('screen') || wantVision || has('vision')) {
      const thumbW: number = has('screen') ? gNum(screenArgs, 'thumb_width', 960) : 960;
      const saveFlag: boolean = has('screen') ? gBool(screenArgs, 'save', true) : gBool(screenArgs, 'save', false);
      const wantThumb: boolean = has('screen') ? gBool(screenArgs, 'thumbnail', true) : true;
      const scope: string = gStr(screenArgs, 'scope', 'full');
      let winId: number = 0;
      if (scope === 'window') {
        const wobj: Record<string, Object> | null = gObj(screenArgs, 'window');
        if (wobj) {
          winId = gNum(wobj, 'windowId', gNum(wobj, 'hwnd', 0));
          if (winId <= 0) {
            const fw: Record<string, Object> | null = await this.findWindow(wobj);
            if (fw) {
              winId = gNum(fw, 'windowId');
            }
          }
        }
      }
      shot = await this.captureShot({
        kind: 'screen', actor: gStr(args, '_actor', 'admin'), taskId: gStr(args, '_task_id', ''),
        thumbWidth: wantThumb ? thumbW : 0, windowId: winId, save: saveFlag, quality: 85
      });
      if (has('screen')) {
        if (shot.ok) {
          const sc: Record<string, Object> = shot.meta;
          if (!wantThumb) {
            sc['thumbnail'] = rec();
          }
          result['screen'] = sc;
        } else {
          const sf: Record<string, Object> = rec();
          sf['ok'] = false;
          sf['code'] = shot.code;
          sf['message'] = shot.message;
          result['screen'] = sf;
        }
      }
    }
    if (has('windows')) {
      result['windows'] = await this.listWindows(gBool(args, 'include_all', false));
    }
    if (has('processes')) {
      result['processes'] = await this.getProcesses(gNum(procArgs, 'limit', 20), gBool(procArgs, 'cpu_sample', false));
    }
    if (has('system')) {
      result['system'] = await this.getSystemInfo(true, true);
    }
    if (has('clipboard')) {
      const cl: Record<string, Object> = await this.getClipboard(gBool(clipArgs, 'mask', false), redact);
      result['clipboard'] = cl;
    }
    if (has('files')) {
      let rootsKeys: string = '';
      const rootsVal: Object | undefined = filesArgs['roots'];
      if (rootsVal !== undefined) {
        const rl: string[] = gStrList(rootsVal);
        rootsKeys = rl.join(',');
      }
      result['files'] = this.searchFiles(gStr(filesArgs, 'q').toLowerCase(),
        gStr(filesArgs, 'kind', 'any'), rootsKeys,
        gNum(filesArgs, 'max', 30), gNum(filesArgs, 'depth', 3));
    }
    if (wantVision) {
      if (!visionEnabled) {
        const vf: Record<string, Object> = rec();
        vf['ok'] = false;
        vf['error'] = '视觉理解已在配置中关闭（vision_enabled=false）';
        result['vision'] = vf;
      } else {
        const mode: string = gStr(visArgs, 'mode', 'ocr');
        const engine: string = gStr(visArgs, 'engine', 'auto');
        if (!shot) {
          const tmpArgs: Record<string, Object> = rec();
          tmpArgs['what'] = ['screen'];
          tmpArgs['_quiet'] = true;
          shot = await this.captureShot({
            kind: 'screen', actor: gStr(args, '_actor', 'admin'), taskId: gStr(args, '_task_id', ''),
            thumbWidth: 0, windowId: 0, save: true, quality: 85
          });
          if (shot.ok) {
            result['screen'] = shot.meta;
          }
        }
        result['vision'] = await this.analyzeShot(shot, mode, engine);
      }
    }
    result['_elapsed_ms'] = nowMs() - t0;
    result['_took_ms'] = result['_elapsed_ms'];
    return result;
  }
}
