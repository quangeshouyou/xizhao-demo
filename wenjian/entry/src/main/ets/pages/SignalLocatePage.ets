// 应急信号定位（闻简端）：扫描周边 Wi-Fi / 蓝牙 BLE / 星闪 NearLink + 本机 GNSS，
// 选择目标信号地址（报警人手环/手机或嫌疑人设备），上报犀照 /sigloc/ingest，
// 两台及以上闻简对同一案件上报后由犀照 /sigloc/solve 做多机交叉定位（方位/距离/高度/速度/ARPA 预测/生命探测融合）。
// 同时支持星闪求救信标广播（advertising）与自然语言语义定位（/sigloc/nl，大模型语义理解）。
import { common, Permissions, abilityAccessCtrl } from '@kit.AbilityKit';
import { http } from '@kit.NetworkKit';
import { promptAction } from '@kit.ArkUI';
import { wifiManager, ble, access } from '@kit.ConnectivityKit';
import { geoLocationManager } from '@kit.LocationKit';
import nearlinkScan from '@hms.nearlink.scan';
import nearlinkAdv from '@hms.nearlink.advertising';
import { sensor } from '@kit.SensorServiceKit';
import { orientationFromRadians, OrientationDeg } from '../scan/CapturePure';
import { Theme } from '../theme/Theme';
import { agentRepo } from '../agent/AgentRepository';
import { AGENT_TOKEN_REQUIRED_MESSAGE, AgentConfig } from '../agent/AgentTypes';

interface SigWifi {
  ssid: string;
  bssid: string;
  rssi: number;
  freq: number;
}

interface SigDev {
  address: string;
  name: string;
  rssi: number;
}

interface RadarStationBlip {
  id: string;
  x: number;
  y: number;
  dist: number;
  excluded: boolean;
}

interface RadarPt {
  x: number;
  y: number;
}

interface RadarPredPt {
  x: number;
  y: number;
  t: number;
}

interface RadarRawBlip {
  kind: string;
  id: string;
  name: string;
  rssi: number;
  x: number;
  y: number;
}

interface RadarHit {
  key: string;
  px: number;
  py: number;
  r: number;
}

interface RadarModel {
  hasEst: boolean;
  tx: number;
  ty: number;
  radius: number;
  conf: number;
  method: string;
  ambiguous: boolean;
  targetKind: string;
  targetId: string;
  hasSig: boolean;
  rssiBest: number;
  blinkMs: number;
  strength: number;
  stations: RadarStationBlip[];
  myId: string;
  track: RadarPt[];
  hasVec: boolean;
  speed: number;
  course: number;
  preds: RadarPredPt[];
  hasArpa: boolean;
  cpa: number;
  tcpa: number;
  arpaRisk: string;
  arpaBearing: number;
  hasLife: boolean;
  lx: number;
  ly: number;
  lr: number;
  range: number;
}

function radarDefault(): RadarModel {
  return {
    hasEst: false, tx: 0, ty: 0, radius: 0, conf: 0, method: '', ambiguous: false,
    targetKind: '', targetId: '', hasSig: false, rssiBest: -99, blinkMs: 800, strength: 0,
    stations: [], myId: '', track: [], hasVec: false, speed: 0, course: 0, preds: [],
    hasArpa: false, cpa: 0, tcpa: 0, arpaRisk: '', arpaBearing: 0,
    hasLife: false, lx: 0, ly: 0, lr: 0, range: 20
  };
}

const SOS_UUID: string = '0000FEE0-0000-1000-8000-00805F9B34FB';
const MAX_LIST: number = 24;

function trimSlash(s: string): string {
  let t: string = s.trim();
  while (t.endsWith('/')) {
    t = t.substring(0, t.length - 1);
  }
  return t;
}

@Component
export struct SignalLocatePage {
  onClose: () => void = (): void => {};

  @State private cfgBase: string = '';
  @State private cfgTokenSet: boolean = false;
  @State private busy: boolean = false;
  @State private status: string = '';
  @State private caseId: string = '';
  @State private targetKind: string = 'ble';
  @State private targetId: string = '';
  @State private sxText: string = '';
  @State private syText: string = '';
  @State private deviceId: string = '';
  @State private deviceName: string = '闻简';
  @State private wifiList: SigWifi[] = [];
  @State private bleList: SigDev[] = [];
  @State private nlList: SigDev[] = [];
  @State private gnssText: string = '';
  @State private hasGnss: boolean = false;
  @State private lat: number = 0;
  @State private lng: number = 0;
  @State private gnssAcc: number = 20;
  @State private scanNote: string = '';
  @State private beaconOn: boolean = false;
  @State private beaconAdvId: number = -1;
  @State private beaconStatus: string = '未开启求救信标';
  @State private resultLines: string[] = [];
  @State private nlText: string = '';
  @State private nlResult: string = '';
  @State private permNote: string = '';
  @State private autoFp: boolean = false;
  @State private continuous: boolean = false;
  @State private lastScanMs: number = 2400;
  private lastBestRssi: number = -999;
  /** 目标是否由扫描自动选定（true 时上报/求解不固定目标，由后端跨台站自动选；用户点选后为 false） */
  private targetAuto: boolean = true;
  /** 连续跟踪循环是否已在运行（避免快速开关切换后并发多条循环同时扫描/上报） */
  private continuousLoopRunning: boolean = false;
  /* 实时雷达（Canvas 图示）：我方/队友/目标/信号分类/距离/方向/轨迹预测 */
  private radarSettings: RenderingContextSettings = new RenderingContextSettings(true);
  private radarCtx: CanvasRenderingContext2D = new CanvasRenderingContext2D(this.radarSettings);
  private radarReady: boolean = false;
  private radarSweep: number = 0;
  private radarTimer: number = -1;
  private rd: RadarModel = radarDefault();
  private radarHits: RadarHit[] = [];
  private radarHeading: number = 0;
  private headingSensorOn: boolean = false;
  private orientSeen: boolean = false;
  private accOk: boolean = false;
  private magOk: boolean = false;
  private accX: number = 0;
  private accY: number = 0;
  private accZ: number = 0;
  private magX: number = 0;
  private magY: number = 0;
  private magZ: number = 0;
  private headingLive: boolean = false;
  @State private headingUnavailable: boolean = false;
  @State private radarMode: string = 'north';
  @State private radarSelKey: string = '';
  @State private radarSelTitle: string = '';
  @State private radarSelLines: string[] = [];
  @State private radarSelRawKind: string = '';
  @State private radarSelRawId: string = '';
  @State private radarSummary: string = '尚未扫描：点击「扫描周边信号」后，雷达实时图示我方 / 队友 / 目标位置、信号分类、距离与运动方向';


  aboutToAppear(): void {
    this.deviceId = `WN-${Math.floor(1000 + Math.random() * 9000)}`;
    this.refreshCfg();
    this.radarTimer = setInterval((): void => {
      this.radarSweep = (this.radarSweep + 3.5) % 360;
      if (this.radarReady) {
        try { this.drawRadar(); } catch (e) {}
      }
    }, 110);
  }

  aboutToDisappear(): void {
    this.continuous = false;
    this.stopHeadingSensor();
    if (this.radarTimer >= 0) {
      clearInterval(this.radarTimer);
      this.radarTimer = -1;
    }
  }

  private toggleContinuous(): void {
    this.continuous = !this.continuous;
    if (this.continuous) {
      this.status = '连续扫描+自动定位已开启（离开页面自动停止）…';
      this.runContinuous();
    } else {
      this.status = '连续扫描+自动定位已停止';
    }
  }

  private async runContinuous(): Promise<void> {
    if (this.continuousLoopRunning) {
      return;
    }
    this.continuousLoopRunning = true;
    try {
      while (this.continuous) {
        await this.registerEquipment();
        await this.pollEquipCommands(false);
        await this.doScan();
        // 未扫到任何信号时不弹"请先扫描周边信号"提示，避免连续模式反复刷 Toast
        if (this.wifiList.length + this.bleList.length + this.nlList.length > 0) {
          await this.doUploadAndSolve();
        }
        await this.delay(1200);
      }
    } finally {
      this.continuousLoopRunning = false;
    }
  }

  private refreshCfg(): void {
    try {
      const cfg: AgentConfig = agentRepo.getConfig();
      this.cfgBase = cfg.baseUrl.trim();
      this.cfgTokenSet = cfg.token.trim().length > 0;
    } catch (e) {
      this.cfgBase = '';
      this.cfgTokenSet = false;
    }
  }

  private async ensureRepo(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
    } catch (e) {
      console.error(`[SigLoc] agentRepo init: ${JSON.stringify(e)}`);
    }
  }

  private configError(cfg: AgentConfig): string {
    const base: string = trimSlash(cfg.baseUrl.trim());
    if (base.length === 0) {
      return '未配置犀照基础地址：请到「更多 → 设置 → 同步与令牌」填写并保存';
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

  private async postBackend(path: string, bodyText: string): Promise<string> {
    await this.ensureRepo();
    const cfg: AgentConfig = agentRepo.getConfig();
    this.cfgBase = cfg.baseUrl.trim();
    this.cfgTokenSet = cfg.token.trim().length > 0;
    const err: string = this.configError(cfg);
    if (err.length > 0) {
      throw new Error(err);
    }
    const base: string = trimSlash(cfg.baseUrl.trim());
    const header: Record<string, string> = {
      'Accept': 'application/json',
      'Content-Type': 'application/json',
      'X-Sync-Token': cfg.token.trim()
    };
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}${path}`, {
        method: http.RequestMethod.POST,
        header: header,
        extraData: bodyText,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 30000
      });
      const txt: string = res.result as string;
      if (res.responseCode < 200 || res.responseCode >= 300) {
        throw new Error(`HTTP ${res.responseCode}：${txt.substring(0, 180)}`);
      }
      return txt;
    } finally {
      req.destroy();
    }
  }

  private async getBackend(path: string): Promise<string> {
    await this.ensureRepo();
    const cfg: AgentConfig = agentRepo.getConfig();
    this.cfgBase = cfg.baseUrl.trim();
    this.cfgTokenSet = cfg.token.trim().length > 0;
    const err: string = this.configError(cfg);
    if (err.length > 0) {
      throw new Error(err);
    }
    const base: string = trimSlash(cfg.baseUrl.trim());
    const header: Record<string, string> = {
      'Accept': 'application/json',
      'X-Sync-Token': cfg.token.trim()
    };
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}${path}`, {
        method: http.RequestMethod.GET,
        header: header,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 15000
      });
      const txt: string = res.result as string;
      if (res.responseCode < 200 || res.responseCode >= 300) {
        throw new Error(`HTTP ${res.responseCode}：${txt.substring(0, 180)}`);
      }
      return txt;
    } finally {
      req.destroy();
    }
  }

  private caseIdValue(): string {
    return this.caseId.trim().length > 0 ? this.caseId.trim() : 'MOBILE';
  }

  private async registerEquipment(): Promise<void> {
    try {
      const reg: Record<string, Object> = {
        'id': this.deviceId,
        'category': 'pda',
        'name': `闻简 ${this.deviceId}`,
        'protocol': 'queue',
        'vendor': 'xizhao',
        'model': 'wenjian-harmony',
        'case_id': this.caseIdValue(),
        'status': 'ONLINE'
      };
      await this.postBackend('/equip/register', JSON.stringify(reg));
      await this.reportEquipmentTelemetry('ONLINE');
    } catch (e) {
      console.warn(`[SigLoc] equip register: ${JSON.stringify(e)}`);
    }
  }

  private async reportEquipmentTelemetry(stt: string): Promise<void> {
    try {
      const t: Record<string, Object> = {
        'id': this.deviceId,
        'category': 'pda',
        'case_id': this.caseIdValue(),
        'status': stt
      };
      if (this.hasGnss) {
        t['lat'] = this.lat;
        t['lng'] = this.lng;
      }
      const sx: number = parseFloat(this.sxText.trim());
      const sy: number = parseFloat(this.syText.trim());
      if (!isNaN(sx) && !isNaN(sy)) {
        t['x'] = sx;
        t['y'] = sy;
      }
      await this.postBackend('/equip/telemetry', JSON.stringify(t));
    } catch (e) {
      console.warn(`[SigLoc] equip telemetry: ${JSON.stringify(e)}`);
    }
  }

  private async ackEquipCommand(cmdId: string, stt: string, result: Record<string, Object>): Promise<void> {
    try {
      const ack: Record<string, Object> = {
        'command_id': cmdId,
        'status': stt,
        'result': result
      };
      await this.postBackend('/equip/ack', JSON.stringify(ack));
    } catch (e) {
      console.warn(`[SigLoc] equip ack: ${JSON.stringify(e)}`);
    }
  }

  // 闻简作为「移动警务终端(PDA)」接入警用装备智能中枢：拉取犀照下发的装备指令并真实执行（signal_scan / report_location / panic）
  private async pollEquipCommands(allowScan: boolean): Promise<void> {
    if (this.busy) {
      return;
    }
    try {
      const raw: string = await this.getBackend(`/equip/commands?id=${encodeURIComponent(this.deviceId)}`);
      const obj: Record<string, Object> = JSON.parse(raw) as Record<string, Object>;
      if (obj['ok'] !== true) {
        return;
      }
      const cmds: Array<Object> = this.asArr(obj['commands']);
      for (let i = 0; i < cmds.length; i++) {
        const c: Record<string, Object> | null = this.asObj(cmds[i]);
        if (c === null) { continue; }
        const cid: string = String(c['id'] !== undefined ? c['id'] : '');
        const action: string = String(c['action'] !== undefined ? c['action'] : '');
        if (cid.length === 0) { continue; }
        if (action === 'signal_scan') {
          if (!allowScan) { continue; }
          await this.doScan();
          await this.ackEquipCommand(cid, 'DONE', {
            'wifi': this.wifiList.length, 'ble': this.bleList.length, 'nearlink': this.nlList.length, 'scanned': true
          } as Record<string, Object>);
        } else if (action === 'report_location') {
          await this.fetchGnss();
          await this.reportEquipmentTelemetry('ONLINE');
          const res: Record<string, Object> = { 'lat': this.lat, 'lng': this.lng, 'has_gnss': this.hasGnss } as Record<string, Object>;
          await this.ackEquipCommand(cid, 'DONE', res);
        } else if (action === 'panic') {
          promptAction.showToast({ message: '收到犀照装备中枢紧急指令（panic）' });
          await this.ackEquipCommand(cid, 'DONE', { 'alerted': true } as Record<string, Object>);
        } else if (action === 'locate' || action === 'status' || action === 'ping') {
          await this.reportEquipmentTelemetry('ONLINE');
          await this.ackEquipCommand(cid, 'DONE', {
            'device_id': this.deviceId, 'lat': this.lat, 'lng': this.lng, 'has_gnss': this.hasGnss
          } as Record<string, Object>);
        } else {
          await this.ackEquipCommand(cid, 'FAILED', {
            'message': `闻简端不支持装备动作：${action}`
          } as Record<string, Object>);
        }
      }
    } catch (e) {
      console.warn(`[SigLoc] poll equip commands: ${JSON.stringify(e)}`);
    }
  }

  private delay(ms: number): Promise<void> {
    return new Promise<void>((resolve: () => void): void => {
      setTimeout((): void => { resolve(); }, ms);
    });
  }

  /* 把系统原始错误码转成看得懂的说明（不把底层英文堆栈直接甩给用户） */
  private friendlyScanErr(what: string, e: Object): string {
    let code: number = -1;
    let msg: string = '';
    try {
      const rec: Record<string, Object> = e as Record<string, Object>;
      if (rec['code'] !== undefined && rec['code'] !== null) {
        code = Number(rec['code']);
      }
      if (rec['message'] !== undefined && rec['message'] !== null) {
        msg = String(rec['message']);
      }
    } catch (e2) {
      msg = String(e);
    }
    if (msg.length === 0) { msg = String(e); }
    if (code === 801 || msg.indexOf('Capability not supported') >= 0) {
      return `${what}：本机硬件不支持（已跳过）`;
    }
    if (code === 2900003 || code === 1009700003 || code === 36100003 || msg.indexOf('disabled') >= 0 || msg.indexOf('is off') >= 0) {
      return `${what}：未开启（请在系统设置中打开${what}后重试）`;
    }
    if (code === 201 || msg.indexOf('Permission') >= 0) {
      return `${what}：权限未授权`;
    }
    if (code === 401 || code === 36100040 || code === 36100041 || code === 36100042) {
      return `${what}：当前系统/机型暂不支持该扫描（已跳过）`;
    }
    const short: string = msg.length > 48 ? msg.substring(0, 48) + '…' : msg;
    return `${what}：暂不可用（${short}）`;
  }

  private async requestPerms(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
      const perms: Permissions[] = [
        'ohos.permission.APPROXIMATELY_LOCATION',
        'ohos.permission.LOCATION',
        'ohos.permission.ACCESS_BLUETOOTH',
        'ohos.permission.ACCESS_NEARLINK'
      ];
      const res = await at.requestPermissionsFromUser(ctx, perms);
      let denied: string[] = [];
      for (let i = 0; i < res.authResults.length; i++) {
        if (res.authResults[i] !== 0) {
          denied.push(perms[i]);
        }
      }
      this.permNote = denied.length === 0 ? '权限已授权（定位/蓝牙/星闪）' : `部分权限未授权（${denied.join('、')}），相应能力不可用`;
    } catch (e) {
      this.permNote = `权限请求失败：${String(e)}`;
    }
  }

  private onBleFound = (results: Array<ble.ScanResult>): void => {
    let list: SigDev[] = this.bleList.slice();
    for (let i = 0; i < results.length; i++) {
      const r: ble.ScanResult = results[i];
      if (r.rssi > 20 || r.rssi < -130) {
        continue;
      }
      let found: number = -1;
      for (let j = 0; j < list.length; j++) {
        if (list[j].address === r.deviceId) {
          found = j;
          break;
        }
      }
      const nm: string = r.deviceName ? r.deviceName : '';
      if (found >= 0) {
        if (r.rssi > list[found].rssi) {
          list[found].rssi = r.rssi;
        }
        if (nm.length > 0 && list[found].name.length === 0) {
          list[found].name = nm;
        }
      } else {
        list.push({ address: r.deviceId, name: nm, rssi: r.rssi });
      }
    }
    list.sort((a: SigDev, b: SigDev): number => b.rssi - a.rssi);
    if (list.length > MAX_LIST) {
      list = list.slice(0, MAX_LIST);
    }
    this.bleList = list;
  };

  private onNearFound = (results: Array<nearlinkScan.ScanResults>): void => {
    let list: SigDev[] = this.nlList.slice();
    for (let i = 0; i < results.length; i++) {
      const r: nearlinkScan.ScanResults = results[i];
      if (r.rssi > 20 || r.rssi < -130) {
        continue;
      }
      let found: number = -1;
      for (let j = 0; j < list.length; j++) {
        if (list[j].address === r.address) {
          found = j;
          break;
        }
      }
      const nm: string = (r.deviceName !== undefined && r.deviceName !== null) ? r.deviceName : '';
      if (found >= 0) {
        if (r.rssi > list[found].rssi) {
          list[found].rssi = r.rssi;
        }
        if (nm.length > 0 && list[found].name.length === 0) {
          list[found].name = nm;
        }
      } else {
        list.push({ address: r.address, name: nm, rssi: r.rssi });
      }
    }
    list.sort((a: SigDev, b: SigDev): number => b.rssi - a.rssi);
    if (list.length > MAX_LIST) {
      list = list.slice(0, MAX_LIST);
    }
    this.nlList = list;
  };

  private async fetchGnss(): Promise<void> {
    try {
      const req: geoLocationManager.CurrentLocationRequest = { maxAccuracy: 100, timeoutMs: 7000 };
      const loc: geoLocationManager.Location = await geoLocationManager.getCurrentLocation(req);
      this.lat = loc.latitude;
      this.lng = loc.longitude;
      this.gnssAcc = loc.accuracy > 0 ? loc.accuracy : 20;
      this.hasGnss = true;
      this.gnssText = `GNSS ${loc.latitude.toFixed(6)}, ${loc.longitude.toFixed(6)}（±${Math.round(this.gnssAcc)}m）`;
    } catch (e) {
      this.hasGnss = false;
      this.gnssText = `GNSS 不可用：${String(e)}`;
    }
  }

  /* ================== 实时雷达图示（Canvas） ================== */
  private rssiDist(rssi: number): number {
    if (isNaN(rssi) || rssi >= -25) { return 1.5; }
    if (rssi <= -100) { return 80; }
    const d: number = Math.pow(10, (-59 - rssi) / 22);
    return Math.max(1.5, Math.min(80, d));
  }

  private hashBearing(addr: string): number {
    let h: number = 2166136261;
    for (let i = 0; i < addr.length; i++) {
      h = Math.imul(h ^ addr.charCodeAt(i), 16777619) >>> 0;
    }
    return h % 360;
  }

  private isSosName(name: string): boolean {
    const nm: string = name.toLowerCase();
    return nm.indexOf('sos') >= 0 || nm.indexOf('求救') >= 0 || nm.indexOf('beacon') >= 0;
  }

  private collectRawBlips(): RadarRawBlip[] {
    const out: RadarRawBlip[] = [];
    for (let i = 0; i < this.bleList.length && i < 14; i++) {
      const d: SigDev = this.bleList[i];
      const br: number = this.hashBearing(d.address) * Math.PI / 180;
      const dist: number = this.rssiDist(d.rssi);
      out.push({ kind: 'ble', id: d.address, name: d.name, rssi: d.rssi, x: dist * Math.sin(br), y: dist * Math.cos(br) } as RadarRawBlip);
    }
    for (let i = 0; i < this.nlList.length && i < 14; i++) {
      const d: SigDev = this.nlList[i];
      const br: number = this.hashBearing(d.address) * Math.PI / 180;
      const dist: number = this.rssiDist(d.rssi);
      out.push({ kind: 'nearlink', id: d.address, name: d.name, rssi: d.rssi, x: dist * Math.sin(br), y: dist * Math.cos(br) } as RadarRawBlip);
    }
    for (let i = 0; i < this.wifiList.length && i < 14; i++) {
      const w: SigWifi = this.wifiList[i];
      const br: number = this.hashBearing(w.bssid) * Math.PI / 180;
      const dist: number = this.rssiDist(w.rssi);
      out.push({ kind: 'wifi', id: w.bssid, name: w.ssid, rssi: w.rssi, x: dist * Math.sin(br), y: dist * Math.cos(br) } as RadarRawBlip);
    }
    out.sort((a: RadarRawBlip, b: RadarRawBlip): number => b.rssi - a.rssi);
    return out;
  }

  private applySolveRadar(raw: string): void {
    try {
      const obj: Record<string, Object> = JSON.parse(raw) as Record<string, Object>;
      if (obj['ok'] !== true) { return; }
      const est: Record<string, Object> | null = this.asObj(obj['estimate']);
      if (est === null) { return; }
      const ex: number = Number(est['x']);
      const ey: number = Number(est['y']);
      if (isNaN(ex) || isNaN(ey)) { return; }
      const rd: RadarModel = radarDefault();
      rd.hasEst = true;
      rd.method = String(est['method'] !== undefined ? est['method'] : '');
      rd.radius = Number(est['radius_m']);
      if (isNaN(rd.radius) || rd.radius < 0) { rd.radius = 0; }
      rd.conf = Number(est['confidence']);
      if (isNaN(rd.conf)) { rd.conf = 0; }
      rd.ambiguous = est['ambiguous'] === true;
      const tg: Record<string, Object> | null = this.asObj(obj['target']);
      if (tg !== null) {
        rd.targetKind = String(tg['kind'] !== undefined ? tg['kind'] : '');
        rd.targetId = String(tg['id'] !== undefined ? tg['id'] : '');
      }
      const sig: Record<string, Object> | null = this.asObj(obj['target_signal']);
      if (sig !== null && sig['rssi_available'] === true) {
        rd.hasSig = true;
        const rb: number = Number(sig['rssi_best']);
        const bm: number = Number(sig['blink_ms']);
        const stg: number = Number(sig['strength']);
        rd.rssiBest = isNaN(rb) ? -80 : rb;
        rd.blinkMs = isNaN(bm) ? 800 : bm;
        rd.strength = isNaN(stg) ? 0 : stg;
      }
      const stsArr: Array<Object> = this.asArr(obj['stations']);
      const tmpSt: RadarStationBlip[] = [];
      let refX: number = 0;
      let refY: number = 0;
      let refId: string = '';
      let foundSelf: boolean = false;
      for (let i = 0; i < stsArr.length; i++) {
        const st: Record<string, Object> | null = this.asObj(stsArr[i]);
        if (st === null) { continue; }
        const hd: number = Number(st['horiz_dist_m']);
        const azd: number = Number(st['azimuth_deg']);
        const hdv: number = isNaN(hd) ? 0 : hd;
        const azr: number = (isNaN(azd) ? 0 : azd) * Math.PI / 180;
        const sx: number = ex - hdv * Math.sin(azr);
        const sy: number = ey - hdv * Math.cos(azr);
        const id: string = String(st['device_id'] !== undefined ? st['device_id'] : `T${i + 1}`);
        tmpSt.push({ id: id, x: sx, y: sy, dist: hdv, excluded: st['excluded'] === true } as RadarStationBlip);
        if (!foundSelf && id === this.deviceId) { refX = sx; refY = sy; refId = id; foundSelf = true; }
      }
      if (!foundSelf && tmpSt.length > 0) { refX = tmpSt[0].x; refY = tmpSt[0].y; refId = tmpSt[0].id; foundSelf = true; }
      rd.myId = refId;
      rd.tx = ex - refX;
      rd.ty = ey - refY;
      for (let i = 0; i < tmpSt.length; i++) { tmpSt[i].x = tmpSt[i].x - refX; tmpSt[i].y = tmpSt[i].y - refY; }
      rd.stations = tmpSt;
      const tr: Array<Object> = this.asArr(obj['track']);
      const track: RadarPt[] = [];
      for (let i = 0; i < tr.length; i++) {
        const tp: Record<string, Object> | null = this.asObj(tr[i]);
        if (tp === null) { continue; }
        const px: number = Number(tp['x']) - refX;
        const py: number = Number(tp['y']) - refY;
        if (!isNaN(px) && !isNaN(py)) { track.push({ x: px, y: py } as RadarPt); }
      }
      rd.track = track;
      const vec: Record<string, Object> | null = this.asObj(obj['vector']);
      if (vec !== null && vec['available'] === true) {
        rd.hasVec = true;
        const sp: number = Number(vec['speed_mps']);
        const cr: number = Number(vec['course_deg']);
        rd.speed = isNaN(sp) ? 0 : sp;
        rd.course = isNaN(cr) ? 0 : cr;
        const preds: Array<Object> = this.asArr(vec['predictions']);
        const pp: RadarPredPt[] = [];
        for (let i = 0; i < preds.length; i++) {
          const pr: Record<string, Object> | null = this.asObj(preds[i]);
          if (pr === null) { continue; }
          const px: number = Number(pr['x']) - refX;
          const py: number = Number(pr['y']) - refY;
          const tt: number = Number(pr['t_s']);
          if (!isNaN(px) && !isNaN(py)) { pp.push({ x: px, y: py, t: isNaN(tt) ? 0 : tt } as RadarPredPt); }
        }
        rd.preds = pp;
      }
      const arpas: Array<Object> = this.asArr(obj['arpa']);
      if (arpas.length > 0) {
        const a0: Record<string, Object> | null = this.asObj(arpas[0]);
        if (a0 !== null) {
          rd.hasArpa = true;
          const cpav: number = Number(a0['cpa_m']);
          const tcpav: number = Number(a0['tcpa_s']);
          const brv: number = Number(a0['bearing_deg']);
          rd.cpa = isNaN(cpav) ? 0 : cpav;
          rd.tcpa = isNaN(tcpav) ? 0 : tcpav;
          rd.arpaBearing = isNaN(brv) ? 0 : brv;
          rd.arpaRisk = String(a0['risk'] !== undefined ? a0['risk'] : '');
        }
      }
      const life: Record<string, Object> | null = this.asObj(obj['life_sensors']);
      if (life !== null && life['used'] === true) {
        rd.hasLife = true;
        const lx0: number = Number(life['x']);
        const ly0: number = Number(life['y']);
        const lr0: number = Number(life['radius_m']);
        rd.lx = (isNaN(lx0) ? 0 : lx0) - refX;
        rd.ly = (isNaN(ly0) ? 0 : ly0) - refY;
        rd.lr = isNaN(lr0) ? 0 : lr0;
      }
      let maxR: number = 10;
      maxR = Math.max(maxR, Math.sqrt(rd.tx * rd.tx + rd.ty * rd.ty) + rd.radius);
      for (let i = 0; i < rd.stations.length; i++) {
        const s0: RadarStationBlip = rd.stations[i];
        maxR = Math.max(maxR, Math.sqrt(s0.x * s0.x + s0.y * s0.y));
      }
      for (let i = 0; i < rd.track.length; i++) {
        maxR = Math.max(maxR, Math.sqrt(rd.track[i].x * rd.track[i].x + rd.track[i].y * rd.track[i].y));
      }
      for (let i = 0; i < rd.preds.length; i++) {
        maxR = Math.max(maxR, Math.sqrt(rd.preds[i].x * rd.preds[i].x + rd.preds[i].y * rd.preds[i].y));
      }
      if (rd.hasLife) { maxR = Math.max(maxR, Math.sqrt(rd.lx * rd.lx + rd.ly * rd.ly) + rd.lr); }
      rd.range = Math.max(10, Math.ceil(maxR * 1.15 / 5) * 5);
      this.rd = rd;
      const dist: number = Math.sqrt(rd.tx * rd.tx + rd.ty * rd.ty);
      const bear: number = (Math.atan2(rd.tx, rd.ty) * 180 / Math.PI + 360) % 360;
      let sum: string = `目标 ${rd.targetKind.length > 0 ? rd.targetKind : '信号'} ${rd.targetId.substring(0, 18)} · 距离 ${dist.toFixed(1)}m · 方位 ${bear.toFixed(0)}° · 误差半径 ${rd.radius.toFixed(1)}m · 置信 ${Math.round(rd.conf * 100)}%`;
      if (rd.hasVec) { sum += ` · 速度 ${rd.speed.toFixed(2)}m/s · 航向 ${rd.course.toFixed(0)}°`; }
      if (rd.hasArpa) { sum += ` · ARPA CPA ${rd.cpa.toFixed(1)}m / TCPA ${rd.tcpa.toFixed(0)}s（${rd.arpaRisk}）`; }
      sum += ` · 台站 ${rd.stations.length} 个`;
      this.radarSummary = sum;
    } catch (e) {
      console.warn(`[SigLoc] applySolveRadar: ${JSON.stringify(e)}`);
    }
    if (this.radarReady) { try { this.drawRadar(); } catch (e2) {} }
  }

  /* ---- 北向上 / 首向上 与 点选 ---- */
  private updateMagHeading(): void {
    if (!this.accOk || !this.magOk) { return; }
    const ax: number = this.accX;
    const ay: number = this.accY;
    const az: number = this.accZ;
    const ex: number = this.magX;
    const ey: number = this.magY;
    const ez: number = this.magZ;
    let hx: number = ey * az - ez * ay;
    let hy: number = ez * ax - ex * az;
    let hz: number = ex * ay - ey * ax;
    const hn: number = Math.sqrt(hx * hx + hy * hy + hz * hz);
    if (hn < 1e-6) { return; }
    hx = hx / hn;
    hy = hy / hn;
    hz = hz / hn;
    const mx: number = ay * hz - az * hy;
    const my: number = az * hx - ax * hz;
    const mz: number = ax * hy - ay * hx;
    const mn: number = Math.sqrt(mx * mx + my * my + mz * mz);
    if (mn < 1e-6) { return; }
    let azd: number = Math.atan2(hy, my) * 180 / Math.PI;
    if (azd < 0) { azd += 360; }
    this.radarHeading = azd;
    this.headingLive = true;
    this.headingUnavailable = false;
  }

  private startHeadingSensor(): void {
    if (this.headingSensorOn) { return; }
    this.headingSensorOn = true;
    this.orientSeen = false;
    this.headingLive = false;
    this.headingUnavailable = false;
    /* 首选系统方向传感器（ORIENTATION，alpha 即罗经方位角） */
    try {
      sensor.on(sensor.SensorId.ORIENTATION, (data: sensor.OrientationResponse): void => {
        try {
          const deg: OrientationDeg = orientationFromRadians(data.alpha, data.beta, data.gamma);
          if (!isNaN(deg.azimuth)) {
            this.orientSeen = true;
            if (deg.azimuth > 0.5 && deg.azimuth < 359.5) { this.headingLive = true; this.headingUnavailable = false; }
            /* 优先使用加速度计+磁力计的倾斜补偿罗经（部分 2in1 的 ORIENTATION 仅给屏幕翻转角，alpha 恒为 0）；
             * 磁力计/加速度计不可用时才回退到系统 ORIENTATION 方位角。 */
            if (!(this.accOk && this.magOk) && (deg.azimuth > 0.5 && deg.azimuth < 359.5)) {
              this.radarHeading = deg.azimuth;
              this.headingLive = true;
              this.headingUnavailable = false;
            }
          }
        } catch (e0) {}
      });
    } catch (e) {
      console.warn(`[SigLoc] orientation sensor unavailable: ${JSON.stringify(e)}`);
    }
    /* 回退：加速度计 + 磁力计 做倾斜补偿罗经（部分 2in1/平板无 ORIENTATION 或回调不更新） */
    try {
      sensor.on(sensor.SensorId.ACCELEROMETER, (data: sensor.AccelerometerResponse): void => {
        this.accX = data.x;
        this.accY = data.y;
        this.accZ = data.z;
        if (Math.sqrt(data.x * data.x + data.y * data.y + data.z * data.z) > 0.1) {
          this.accOk = true;
        }
        this.updateMagHeading();
      });
    } catch (eA) {
      console.warn(`[SigLoc] accelerometer unavailable: ${JSON.stringify(eA)}`);
    }
    try {
      sensor.on(sensor.SensorId.MAGNETIC_FIELD, (data: sensor.MagneticFieldResponse): void => {
        this.magX = data.x;
        this.magY = data.y;
        this.magZ = data.z;
        /* 磁力计有效性：真实地磁读数约 25~65µT；部分 2in1 无磁力计，回调全 0，视为不可用 */
        if (Math.sqrt(data.x * data.x + data.y * data.y + data.z * data.z) > 0.5) {
          this.magOk = true;
        }
        this.updateMagHeading();
      });
    } catch (eM) {
      console.warn(`[SigLoc] magnetic field sensor unavailable: ${JSON.stringify(eM)}`);
    }
    /* 1.5 秒后仍无有效罗经读数（本机无磁力计/方向传感器）：切换为可手动调整首向 */
    setTimeout((): void => {
      if (this.headingSensorOn && this.radarMode === 'heading' && !this.headingLive) {
        this.headingUnavailable = true;
      }
    }, 1500);
  }

  private nudgeHeading(delta: number): void {
    let v: number = (this.radarHeading + delta) % 360;
    if (v < 0) { v += 360; }
    this.radarHeading = v;
    if (this.radarReady) { try { this.drawRadar(); } catch (e) {} }
  }

  private stopHeadingSensor(): void {
    if (!this.headingSensorOn) { return; }
    this.headingSensorOn = false;
    this.headingLive = false;
    this.headingUnavailable = false;
    try { sensor.off(sensor.SensorId.ORIENTATION); } catch (e) {}
    try { sensor.off(sensor.SensorId.ACCELEROMETER); } catch (e2) {}
    try { sensor.off(sensor.SensorId.MAGNETIC_FIELD); } catch (e3) {}
  }

  private setRadarMode(m: string): void {
    if (this.radarMode === m) { return; }
    this.radarMode = m;
    if (m === 'heading') { this.startHeadingSensor(); } else { this.stopHeadingSensor(); }
    if (this.radarReady) { try { this.drawRadar(); } catch (e2) {} }
  }

  private onRadarTap(x: number, y: number): void {
    if (this.radarHits.length === 0 && this.radarReady) {
      try { this.drawRadar(); } catch (e) {}
    }
    let best: RadarHit | null = null;
    let bestD: number = 1e9;
    for (let i = 0; i < this.radarHits.length; i++) {
      const h: RadarHit = this.radarHits[i];
      const d: number = Math.sqrt((x - h.px) * (x - h.px) + (y - h.py) * (y - h.py));
      if (d <= h.r + 14 && d < bestD) { bestD = d; best = h; }
    }
    if (best === null) {
      /* 点选容错：半径内无命中时，选择离点击点最近的可点元素（≤90px），避免点不准没反应 */
      let near: RadarHit | null = null;
      let nearD: number = 90;
      for (let i = 0; i < this.radarHits.length; i++) {
        const h2: RadarHit = this.radarHits[i];
        const d2: number = Math.sqrt((x - h2.px) * (x - h2.px) + (y - h2.py) * (y - h2.py));
        if (d2 <= nearD) { nearD = d2; near = h2; }
      }
      if (near === null) {
        this.radarSelKey = '';
        this.radarSelTitle = '';
        this.radarSelLines = [];
        this.radarSelRawKind = '';
        this.radarSelRawId = '';
        if (this.radarReady) { try { this.drawRadar(); } catch (e3) {} }
        return;
      }
      best = near;
    }
    this.selectRadarKey(best.key);
    if (this.radarReady) { try { this.drawRadar(); } catch (e4) {} }
  }

  private selectRadarKey(key: string): void {
    this.radarSelKey = key;
    const parts: string[] = key.split('|');
    const lines: string[] = [];
    let title: string = '';
    let rawKind: string = '';
    let rawId: string = '';
    if (key === 'target') {
      const rd: RadarModel = this.rd;
      if (!rd.hasEst) {
        this.radarSelTitle = '';
        this.radarSelLines = [];
        return;
      }
      title = `目标详情 · ${rd.targetKind.length > 0 ? rd.targetKind : '信号'} ${rd.targetId}`;
      const dist: number = Math.sqrt(rd.tx * rd.tx + rd.ty * rd.ty);
      const bear: number = (Math.atan2(rd.tx, rd.ty) * 180 / Math.PI + 360) % 360;
      lines.push(`相对我方：距离 ${dist.toFixed(2)} m · 方位 ${bear.toFixed(1)}°（北=0° 顺时针）`);
      lines.push(`相对我方坐标：东 ${rd.tx.toFixed(2)} m · 北 ${rd.ty.toFixed(2)} m`);
      lines.push(`误差半径 ${rd.radius.toFixed(1)} m · 置信度 ${Math.round(rd.conf * 100)}% · 解算方法 ${rd.method.length > 0 ? rd.method : '—'}${rd.ambiguous ? ' · 两站镜像未消歧' : ''}`);
      if (rd.hasSig) {
        lines.push(`目标信号：最强 RSSI ${rd.rssiBest.toFixed(1)} dBm · 强度 ${Math.round(rd.strength * 100)}% · 闪烁 ${Math.round(rd.blinkMs)} ms（越近越快）`);
      }
      if (rd.hasVec) {
        lines.push(`运动矢量：速度 ${rd.speed.toFixed(2)} m/s（${(rd.speed * 3.6).toFixed(1)} km/h） · 航向 ${rd.course.toFixed(1)}°`);
      } else {
        lines.push('运动矢量：暂无（同一目标间隔≥2 秒再次定位后可算速度/航向/预测）');
      }
      if (rd.preds.length > 0) {
        let ps: string = '轨迹预测：';
        for (let i = 0; i < rd.preds.length; i++) {
          ps += ` +${Math.round(rd.preds[i].t)}s(东${rd.preds[i].x.toFixed(1)},北${rd.preds[i].y.toFixed(1)})`;
        }
        lines.push(ps);
      }
      lines.push(`历史轨迹：${rd.track.length} 个点`);
      if (rd.hasLife) {
        lines.push(`生命探测融合：东 ${rd.lx.toFixed(1)} m · 北 ${rd.ly.toFixed(1)} m · 半径 ${rd.lr.toFixed(1)} m`);
      }
      if (rd.hasArpa) {
        lines.push(`ARPA（相对我方）：CPA ${rd.cpa.toFixed(1)} m · TCPA ${rd.tcpa.toFixed(1)} s · 风险 ${rd.arpaRisk.length > 0 ? rd.arpaRisk : '—'} · 相对方位 ${rd.arpaBearing.toFixed(0)}°`);
      } else {
        lines.push('ARPA（相对我方）：暂无（需同一目标连续跟踪≥2 次定位生成 CPA/TCPA）');
      }
      let stTxt: string = `参与台站：${rd.stations.length} 个（我方 ${rd.myId.length > 0 ? rd.myId : '本机'}）`;
      let mates: number = 0;
      for (let i = 0; i < rd.stations.length; i++) {
        if (rd.stations[i].id !== rd.myId && !rd.stations[i].excluded) { mates++; }
      }
      stTxt += ` · 队友 ${mates} 个`;
      lines.push(stTxt);
    } else if (parts.length >= 3 && parts[0] === 'raw') {
      rawKind = parts[1];
      rawId = parts.slice(2).join('|');
      let name: string = '';
      let rssi: number = -999;
      let found: boolean = false;
      if (rawKind === 'ble') {
        for (let i = 0; i < this.bleList.length; i++) {
          if (this.bleList[i].address === rawId) { name = this.bleList[i].name; rssi = this.bleList[i].rssi; found = true; break; }
        }
      } else if (rawKind === 'nearlink') {
        for (let i = 0; i < this.nlList.length; i++) {
          if (this.nlList[i].address === rawId) { name = this.nlList[i].name; rssi = this.nlList[i].rssi; found = true; break; }
        }
      } else if (rawKind === 'wifi') {
        for (let i = 0; i < this.wifiList.length; i++) {
          if (this.wifiList[i].bssid === rawId) { name = this.wifiList[i].ssid; rssi = this.wifiList[i].rssi; found = true; break; }
        }
      }
      if (!found) {
        this.radarSelTitle = '';
        this.radarSelLines = [];
        return;
      }
      const kindLabel: string = rawKind === 'wifi' ? 'Wi-Fi 热点' : (rawKind === 'nearlink' ? '星闪 NearLink' : '蓝牙 BLE');
      title = `信号详情 · ${kindLabel} ${name.length > 0 ? name : rawId}`;
      const dist: number = this.rssiDist(rssi);
      const br: number = this.hashBearing(rawId);
      lines.push(`类型：${kindLabel} · 名称：${name.length > 0 ? name : '（未命名）'}`);
      lines.push(`地址：${rawId}`);
      lines.push(`RSSI：${rssi} dBm · 估算距离：${dist.toFixed(1)} m（单机路径损耗估算，非精确测距）`);
      lines.push(`估算方位：${br}°（稳定占位分布；两台闻简交叉/求解后显示真实位置与方位）`);
      lines.push(`求救信标：${this.isSosName(name) ? '是（红色三角脉冲，越近闪烁越快）' : '否'}`);
      const isTgt: boolean = (this.targetKind === rawKind && this.targetId === rawId);
      lines.push(`当前目标：${isTgt ? '是（已选中为目标信号）' : '否'}`);
      lines.push('ARPA（相对我方）：需完成交叉/求解并至少两次定位后生成 CPA/TCPA');
    } else if (parts.length >= 2 && parts[0] === 'st') {
      const sid: string = parts.slice(1).join('|');
      const rd: RadarModel = this.rd;
      let st: RadarStationBlip | null = null;
      for (let i = 0; i < rd.stations.length; i++) {
        if (rd.stations[i].id === sid) { st = rd.stations[i]; break; }
      }
      if (st === null) {
        this.radarSelTitle = '';
        this.radarSelLines = [];
        return;
      }
      const isMe: boolean = st.id === rd.myId || (Math.abs(st.x) < 0.01 && Math.abs(st.y) < 0.01);
      title = `台站详情 · ${st.id}（${isMe ? '我方' : '队友'}）`;
      lines.push(`角色：${isMe ? '我方台站（雷达中心）' : '队友台站（其他闻简/台站）'}${st.excluded ? ' · 已被稳健剔除' : ''}`);
      lines.push(`相对我方坐标：东 ${st.x.toFixed(2)} m · 北 ${st.y.toFixed(2)} m`);
      lines.push(`距目标：${st.dist.toFixed(1)} m`);
      lines.push(`解算状态：${st.excluded ? '被稳健剔除（异常观测，不参与融合）' : '正常参与交叉定位解算'}`);
    } else if (key === 'life') {
      const rd: RadarModel = this.rd;
      title = '生命探测融合点';
      lines.push(`相对我方坐标：东 ${rd.lx.toFixed(2)} m · 北 ${rd.ly.toFixed(2)} m`);
      lines.push(`融合半径：${rd.lr.toFixed(1)} m`);
      lines.push('来源：犀照 /sigloc/solve 融合生命探测设备点位（雷达/热成像等）');
    }
    this.radarSelTitle = title;
    this.radarSelLines = lines;
    this.radarSelRawKind = rawKind;
    this.radarSelRawId = rawId;
  }

  private drawRadar(): void {
    const ctx: CanvasRenderingContext2D = this.radarCtx;
    const w: number = ctx.width;
    const h: number = ctx.height;
    if (!this.radarReady || w <= 0 || h <= 0) { return; }
    const cx: number = w / 2;
    const cy: number = h / 2;
    const R: number = Math.min(w, h) / 2 - 20;
    if (R <= 12) { return; }
    this.radarHits = [];
    ctx.clearRect(0, 0, w, h);
    /* 浅色（白色系）雷达底，与其他页面一致 */
    ctx.fillStyle = '#f7faff';
    ctx.fillRect(0, 0, w, h);
    /* 量程 */
    let range: number = this.rd.hasEst ? Math.max(10, this.rd.range) : 0;
    const rawList: RadarRawBlip[] = this.rd.hasEst ? [] : this.collectRawBlips();
    if (!this.rd.hasEst) {
      let maxD: number = 10;
      for (let i = 0; i < rawList.length; i++) {
        const d0: number = Math.sqrt(rawList[i].x * rawList[i].x + rawList[i].y * rawList[i].y);
        if (d0 > maxD) { maxD = d0; }
      }
      range = Math.max(15, Math.ceil(maxD / 5) * 5);
    }
    const scale: number = R / range;
    const hOff: number = (this.radarMode === 'heading') ? (this.radarHeading * Math.PI / 180) : 0;
    const cosH: number = Math.cos(hOff);
    const sinH: number = Math.sin(hOff);
    const rotX = (x: number, y: number): number => (this.radarMode === 'heading') ? (x * cosH - y * sinH) : x;
    const rotY = (x: number, y: number): number => (this.radarMode === 'heading') ? (x * sinH + y * cosH) : y;
    const plotX = (x: number, y: number): number => cx + rotX(x, y) * scale;
    const plotY = (x: number, y: number): number => cy - rotY(x, y) * scale;
    /* 距离环与刻度 */
    ctx.textAlign = 'left';
    for (let i = 1; i <= 4; i++) {
      const rr: number = R * i / 4;
      ctx.beginPath();
      ctx.strokeStyle = 'rgba(70,100,150,0.18)';
      ctx.lineWidth = 1;
      ctx.arc(cx, cy, rr, 0, Math.PI * 2);
      ctx.stroke();
      ctx.fillStyle = '#5c6884';
      ctx.font = '10px sans-serif';
      ctx.fillText(`${Math.round(range * i / 4)}m`, cx + 4, cy - rr - 3);
    }
    ctx.beginPath();
    ctx.strokeStyle = 'rgba(70,100,150,0.16)';
    ctx.lineWidth = 1;
    ctx.moveTo(cx - R, cy);
    ctx.lineTo(cx + R, cy);
    ctx.moveTo(cx, cy - R);
    ctx.lineTo(cx, cy + R);
    ctx.stroke();
    /* 方位字母：北向上固定；首向上随方位角旋转并标注首向 */
    ctx.textAlign = 'center';
    ctx.fillStyle = '#39456b';
    ctx.font = '11px sans-serif';
    if (this.radarMode === 'heading') {
      const nx: number = cx + rotX(0, 1) * (R + 12);
      const ny: number = cy - rotY(0, 1) * (R + 12) + 4;
      const ex: number = cx + rotX(1, 0) * (R + 12);
      const ey: number = cy - rotY(1, 0) * (R + 12) + 4;
      const sx2: number = cx + rotX(0, -1) * (R + 12);
      const sy2: number = cy - rotY(0, -1) * (R + 12) + 4;
      const wx2: number = cx + rotX(-1, 0) * (R + 12);
      const wy2: number = cy - rotY(-1, 0) * (R + 12) + 4;
      ctx.fillText('N', nx, ny);
      ctx.fillText('E', ex, ey);
      ctx.fillText('S', sx2, sy2);
      ctx.fillText('W', wx2, wy2);
      ctx.fillStyle = '#1f74c9';
      ctx.fillText(`首向 ${Math.round(this.radarHeading)}° ↑`, cx, cy - R - 6);
    } else {
      ctx.fillText('N', cx, cy - R - 6);
      ctx.fillText('S', cx, cy + R + 14);
      ctx.fillText('E', cx + R + 9, cy + 4);
      ctx.fillText('W', cx - R - 9, cy + 4);
    }
    /* 扫描扇区与扫描线 */
    const swRad: number = this.radarSweep * Math.PI / 180;
    const swCanvas: number = swRad - Math.PI / 2;
    ctx.beginPath();
    ctx.moveTo(cx, cy);
    ctx.arc(cx, cy, R, swCanvas - 0.42, swCanvas);
    ctx.closePath();
    ctx.fillStyle = 'rgba(124,92,255,0.10)';
    ctx.fill();
    ctx.beginPath();
    ctx.moveTo(cx, cy);
    ctx.lineTo(cx + Math.sin(swRad) * R, cy - Math.cos(swRad) * R);
    ctx.strokeStyle = 'rgba(31,116,201,0.50)';
    ctx.lineWidth = 1.5;
    ctx.stroke();
    if (this.rd.hasEst) {
      /* 轨迹 */
      const tr: RadarPt[] = this.rd.track;
      if (tr.length > 1) {
        ctx.beginPath();
        ctx.setLineDash([5, 4]);
        ctx.strokeStyle = 'rgba(31,116,201,0.65)';
        ctx.lineWidth = 1.5;
        for (let i = 0; i < tr.length; i++) {
          const px: number = plotX(tr[i].x, tr[i].y);
          const py: number = plotY(tr[i].x, tr[i].y);
          if (i === 0) { ctx.moveTo(px, py); } else { ctx.lineTo(px, py); }
        }
        ctx.stroke();
        ctx.setLineDash([]);
      }
      /* 台站：我方 + 队友 */
      for (let i = 0; i < this.rd.stations.length; i++) {
        const st: RadarStationBlip = this.rd.stations[i];
        const px: number = plotX(st.x, st.y);
        const py: number = plotY(st.x, st.y);
        const isMe: boolean = st.id === this.rd.myId || (Math.abs(st.x) < 0.01 && Math.abs(st.y) < 0.01);
        const col: string = st.excluded ? '#8a97ab' : (isMe ? '#0b6fa8' : '#b07a00');
        this.radarHits.push({ key: `st|${st.id}`, px: px, py: py, r: 10 } as RadarHit);
        if (this.radarSelKey === `st|${st.id}`) {
          ctx.beginPath();
          ctx.strokeStyle = '#1f74c9';
          ctx.lineWidth = 2;
          ctx.arc(px, py, 13, 0, Math.PI * 2);
          ctx.stroke();
        }
        ctx.beginPath();
        ctx.moveTo(px, py - 8);
        ctx.lineTo(px + 7, py + 6);
        ctx.lineTo(px - 7, py + 6);
        ctx.closePath();
        ctx.fillStyle = col;
        ctx.fill();
        ctx.font = '10px sans-serif';
        ctx.textAlign = 'left';
        ctx.fillStyle = '#39456b';
        ctx.fillText(isMe ? '我方' : (st.excluded ? `${st.id.substring(0, 10)}(剔除)` : `队友 ${st.id.substring(0, 10)}`), px + 9, py + 4);
      }
      /* 生命探测 */
      if (this.rd.hasLife) {
        const lx: number = plotX(this.rd.lx, this.rd.ly);
        const ly: number = plotY(this.rd.lx, this.rd.ly);
        this.radarHits.push({ key: 'life', px: lx, py: ly, r: 10 } as RadarHit);
        if (this.radarSelKey === 'life') {
          ctx.beginPath();
          ctx.strokeStyle = '#1f74c9';
          ctx.lineWidth = 2;
          ctx.arc(lx, ly, 13, 0, Math.PI * 2);
          ctx.stroke();
        }
        ctx.beginPath();
        ctx.strokeStyle = 'rgba(122,77,216,0.80)';
        ctx.setLineDash([4, 3]);
        ctx.arc(lx, ly, Math.max(6, this.rd.lr * scale), 0, Math.PI * 2);
        ctx.stroke();
        ctx.setLineDash([]);
        ctx.beginPath();
        ctx.moveTo(lx, ly - 6);
        ctx.lineTo(lx + 6, ly);
        ctx.lineTo(lx, ly + 6);
        ctx.lineTo(lx - 6, ly);
        ctx.closePath();
        ctx.fillStyle = '#7a4dd8';
        ctx.fill();
      }
      /* 预测点 */
      for (let i = 0; i < this.rd.preds.length; i++) {
        const pr: RadarPredPt = this.rd.preds[i];
        const px: number = plotX(pr.x, pr.y);
        const py: number = plotY(pr.x, pr.y);
        ctx.beginPath();
        ctx.strokeStyle = 'rgba(22,150,90,0.70)';
        ctx.lineWidth = 1;
        ctx.setLineDash([4, 3]);
        ctx.moveTo(plotX(this.rd.tx, this.rd.ty), plotY(this.rd.tx, this.rd.ty));
        ctx.lineTo(px, py);
        ctx.stroke();
        ctx.setLineDash([]);
        ctx.beginPath();
        ctx.fillStyle = 'rgba(22,150,90,0.90)';
        ctx.arc(px, py, 3, 0, Math.PI * 2);
        ctx.fill();
        ctx.font = '9px sans-serif';
        ctx.textAlign = 'left';
        ctx.fillStyle = '#1b6b45';
        ctx.fillText(`+${Math.round(pr.t)}s`, px + 5, py - 3);
      }
      /* 目标误差圆 */
      const txp: number = plotX(this.rd.tx, this.rd.ty);
      const typ: number = plotY(this.rd.tx, this.rd.ty);
      if (this.rd.radius > 0) {
        ctx.beginPath();
        ctx.strokeStyle = 'rgba(217,38,74,0.55)';
        ctx.setLineDash([5, 4]);
        ctx.lineWidth = 1.5;
        ctx.arc(txp, typ, Math.max(5, this.rd.radius * scale), 0, Math.PI * 2);
        ctx.stroke();
        ctx.setLineDash([]);
      }
      /* 目标点（闪烁：越近越快） */
      const rssiForBlink: number = this.rd.hasSig ? this.rd.rssiBest : -80;
      const period: number = Math.max(260, Math.min(980, 980 - (rssiForBlink + 100) * 7));
      const ph: number = (Date.now() % period) / period;
      const pulse: number = 0.45 + 0.55 * (1 - ph);
      this.radarHits.push({ key: 'target', px: txp, py: typ, r: 14 } as RadarHit);
      if (this.radarSelKey === 'target') {
        ctx.beginPath();
        ctx.strokeStyle = '#1f74c9';
        ctx.lineWidth = 2;
        ctx.arc(txp, typ, 21, 0, Math.PI * 2);
        ctx.stroke();
      }
      ctx.beginPath();
      ctx.fillStyle = `rgba(217,38,74,${pulse.toFixed(2)})`;
      ctx.arc(txp, typ, 6 + 4 * (1 - ph), 0, Math.PI * 2);
      ctx.fill();
      ctx.beginPath();
      ctx.strokeStyle = '#d9264a';
      ctx.lineWidth = 1.5;
      ctx.arc(txp, typ, 11 + 5 * (1 - ph), 0, Math.PI * 2);
      ctx.stroke();
      ctx.fillStyle = '#b4233f';
      ctx.font = '11px sans-serif';
      ctx.textAlign = 'left';
      const distT: number = Math.sqrt(this.rd.tx * this.rd.tx + this.rd.ty * this.rd.ty);
      ctx.fillText(`目标 ${distT.toFixed(1)}m`, txp + 13, typ - 8);
      /* 速度矢量箭头 */
      if (this.rd.hasVec && this.rd.speed > 0.03) {
        const cr: number = this.rd.course * Math.PI / 180;
        const alen: number = Math.max(18, Math.min(70, this.rd.speed * scale * 3 + 14));
        /* 矢量方向是航向（世界坐标），按世界坐标旋转后再转成屏幕像素 */
        const vx: number = Math.sin(cr);
        const vy: number = Math.cos(cr);
        const ex2: number = txp + rotX(vx, vy) * alen;
        const ey2: number = typ - rotY(vx, vy) * alen;
        ctx.beginPath();
        ctx.strokeStyle = 'rgba(15,157,99,0.95)';
        ctx.lineWidth = 2;
        ctx.moveTo(txp, typ);
        ctx.lineTo(ex2, ey2);
        ctx.stroke();
        const ax: number = ex2 - txp;
        const ay: number = ey2 - typ;
        const al: number = Math.sqrt(ax * ax + ay * ay) || 1;
        ctx.beginPath();
        ctx.fillStyle = 'rgba(15,157,99,0.95)';
        ctx.moveTo(ex2, ey2);
        ctx.lineTo(ex2 - ax / al * 10 - ay / al * 5, ey2 - ay / al * 10 + ax / al * 5);
        ctx.lineTo(ex2 - ax / al * 10 + ay / al * 5, ey2 - ay / al * 10 - ax / al * 5);
        ctx.closePath();
        ctx.fill();
        ctx.font = '9px sans-serif';
        ctx.textAlign = 'left';
        ctx.fillStyle = '#0b7a4d';
        ctx.fillText(`${this.rd.speed.toFixed(1)}m/s ${Math.round(this.rd.course)}°`, ex2 + 4, ey2 - 2);
      }
      if (Math.sqrt((txp - cx) * (txp - cx) + (typ - cy) * (typ - cy)) > R) {
        ctx.fillStyle = '#b4233f';
        ctx.font = '10px sans-serif';
        ctx.textAlign = 'center';
        ctx.fillText('目标超出当前量程（已按比例压缩显示）', cx, cy + R - 6);
      }
    } else {
      /* 未求解：显示我方（中心）与周边信号（按 RSSI 估算距离；方位为稳定占位，双机交叉/求解后显示真实方位） */
      const now: number = Date.now();
      for (let i = 0; i < rawList.length && i < 36; i++) {
        const b: RadarRawBlip = rawList[i];
        let bx: number = b.x;
        let by: number = b.y;
        const dd0: number = Math.sqrt(bx * bx + by * by);
        const maxR2: number = range * 0.94;
        if (dd0 > maxR2 && dd0 > 0) {
          bx = bx * maxR2 / dd0;
          by = by * maxR2 / dd0;
        }
        const px: number = plotX(bx, by);
        const py: number = plotY(bx, by);
        const rkey: string = `raw|${b.kind}|${b.id}`;
        this.radarHits.push({ key: rkey, px: px, py: py, r: 10 } as RadarHit);
        if (this.radarSelKey === rkey) {
          ctx.beginPath();
          ctx.strokeStyle = '#1f74c9';
          ctx.lineWidth = 2;
          ctx.arc(px, py, 12, 0, Math.PI * 2);
          ctx.stroke();
        }
        const sos: boolean = this.isSosName(b.name);
        if (sos) {
          const period: number = Math.max(260, Math.min(980, 980 - (b.rssi + 100) * 7));
          const ph: number = (now % period) / period;
          ctx.beginPath();
          ctx.fillStyle = `rgba(217,38,74,${(0.55 + 0.45 * (1 - ph)).toFixed(2)})`;
          ctx.moveTo(px, py - 8);
          ctx.lineTo(px + 7, py + 5);
          ctx.lineTo(px - 7, py + 5);
          ctx.closePath();
          ctx.fill();
          ctx.beginPath();
          ctx.strokeStyle = 'rgba(217,38,74,0.70)';
          ctx.lineWidth = 1.2;
          ctx.arc(px, py, 9 + 5 * (1 - ph), 0, Math.PI * 2);
          ctx.stroke();
        } else if (b.kind === 'wifi') {
          ctx.fillStyle = '#0e8fb0';
          ctx.fillRect(px - 3.5, py - 3.5, 7, 7);
        } else if (b.kind === 'nearlink') {
          ctx.fillStyle = '#7a4dd8';
          ctx.beginPath();
          ctx.moveTo(px, py - 5);
          ctx.lineTo(px + 5, py);
          ctx.lineTo(px, py + 5);
          ctx.lineTo(px - 5, py);
          ctx.closePath();
          ctx.fill();
        } else {
          ctx.fillStyle = '#16a35a';
          ctx.beginPath();
          ctx.arc(px, py, 4, 0, Math.PI * 2);
          ctx.fill();
        }
        if (i < 8 || sos || this.radarSelKey === rkey) {
          const distB: number = Math.sqrt(b.x * b.x + b.y * b.y);
          const nm: string = b.name.length > 0 ? b.name.substring(0, 7) : b.id.substring(0, 8);
          ctx.fillStyle = sos ? '#b4233f' : '#39456b';
          ctx.font = '9px sans-serif';
          ctx.textAlign = 'left';
          ctx.fillText(`${sos ? '求救 ' : ''}${nm} ≈${distB.toFixed(0)}m`, px + 7, py - 4);
        }
      }
      /* 我方中心 */
      const phs: number = (now % 1200) / 1200;
      ctx.beginPath();
      ctx.strokeStyle = `rgba(11,111,168,${(0.7 - 0.5 * phs).toFixed(2)})`;
      ctx.lineWidth = 2;
      ctx.arc(cx, cy, 9 + 10 * phs, 0, Math.PI * 2);
      ctx.stroke();
      ctx.beginPath();
      ctx.fillStyle = '#0b6fa8';
      ctx.moveTo(cx, cy - 7);
      ctx.lineTo(cx + 6, cy + 5);
      ctx.lineTo(cx - 6, cy + 5);
      ctx.closePath();
      ctx.fill();
      ctx.fillStyle = '#1b4f73';
      ctx.font = '11px sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText('我方(本机)', cx, cy + 20);
    }
  }

  private async doScan(): Promise<void> {
    if (this.busy) {
      return;
    }
    this.busy = true;
    this.status = '正在请求权限并扫描周边信号…';
    this.scanNote = '';
    this.wifiList = [];
    this.bleList = [];
    this.nlList = [];
    // 自适应扫描时长：上次信号弱则延长采样，信号强则缩短；多次采样由后端时域中值滤波抗离群
    const scanMs: number = this.lastBestRssi > -65 ? 1400 : (this.lastBestRssi > -78 ? 2200 : 3200);
    this.lastScanMs = scanMs;
    await this.requestPerms();
    let errs: string[] = [];
    // Wi-Fi
    try {
      try {
        wifiManager.scan();
      } catch (e0) {
        console.error(`[SigLoc] wifi scan trigger: ${JSON.stringify(e0)}`);
      }
      await this.delay(1200);
      const raw = wifiManager.getScanInfoList();
      let tmp: SigWifi[] = [];
      if (raw !== undefined && raw !== null) {
        for (let i = 0; i < raw.length; i++) {
          const w = raw[i];
          tmp.push({
            ssid: w.ssid ? w.ssid : '',
            bssid: w.bssid ? w.bssid : '',
            rssi: w.rssi,
            freq: w.frequency ? w.frequency : 0
          });
        }
      }
      tmp.sort((a: SigWifi, b: SigWifi): number => b.rssi - a.rssi);
      this.wifiList = tmp.slice(0, MAX_LIST);
    } catch (e1) {
      errs.push(`Wi-Fi：${String(e1)}`);
    }
    // BLE（需蓝牙已开启；官方文档：不使用过滤时 filters 传 null，传空数组在部分机型报 401 参数错误）
    let btOn: boolean = false;
    try {
      btOn = access.getState() === access.BluetoothState.STATE_ON;
    } catch (eBt) {
      btOn = false;
    }
    if (!btOn) {
      errs.push('蓝牙未开启或本机无蓝牙（已跳过 BLE 扫描）');
    } else {
      try {
        ble.on('BLEDeviceFind', this.onBleFound);
        const opt: ble.ScanOptions = {
          interval: 200,
          dutyMode: ble.ScanDuty.SCAN_MODE_LOW_LATENCY,
          matchMode: ble.MatchMode.MATCH_MODE_AGGRESSIVE
        };
        let started: boolean = false;
        try {
          const noFilter: Array<ble.ScanFilter> = JSON.parse('null') as Array<ble.ScanFilter>;
          ble.startBLEScan(noFilter, opt);
          started = true;
        } catch (eA) {
          console.warn(`[SigLoc] ble start(null): ${JSON.stringify(eA)}`);
        }
        if (!started) {
          try {
            const allFilter: Array<ble.ScanFilter> = [{ deviceId: '' }];
            ble.startBLEScan(allFilter, opt);
            started = true;
          } catch (eB) {
            console.warn(`[SigLoc] ble start(filter): ${JSON.stringify(eB)}`);
            try { ble.off('BLEDeviceFind', this.onBleFound); } catch (e2b) {}
            errs.push(this.friendlyScanErr('蓝牙', eB as Object));
          }
        }
        if (started) {
          await this.delay(scanMs);
          try { ble.stopBLEScan(); } catch (eSt) {}
          ble.off('BLEDeviceFind', this.onBleFound);
        }
      } catch (e2) {
        try { ble.off('BLEDeviceFind', this.onBleFound); } catch (e2b) {}
        try { ble.stopBLEScan(); } catch (e2c) {}
        errs.push(this.friendlyScanErr('蓝牙', e2 as Object));
      }
    }
    // NearLink 星闪（星闪需开启且本机支持；空过滤器对象会报参数错误，依次尝试 null 与带默认过滤字段）
    {
      let nlStarted: boolean = false;
      let nlLastErr: Object = new Error('星闪暂不可用');
      try { nearlinkScan.on('deviceFound', this.onNearFound); } catch (eN0) { console.warn(`[SigLoc] nearlink on: ${JSON.stringify(eN0)}`); }
      try {
        const nf: Array<nearlinkScan.ScanFilters> = JSON.parse('null') as Array<nearlinkScan.ScanFilters>;
        await nearlinkScan.startScan(nf);
        nlStarted = true;
      } catch (eN1) { nlLastErr = eN1 as Object; }
      if (!nlStarted) {
        try {
          const f2: Array<nearlinkScan.ScanFilters> = [{ deviceName: '' }];
          await nearlinkScan.startScan(f2);
          nlStarted = true;
        } catch (eN2) { nlLastErr = eN2 as Object; }
      }
      if (nlStarted) {
        await this.delay(scanMs);
        try { await nearlinkScan.stopScan(); } catch (eNs) {}
      } else {
        try { await nearlinkScan.stopScan(); } catch (eNs2) {}
        errs.push(this.friendlyScanErr('星闪', nlLastErr));
      }
      try { nearlinkScan.off('deviceFound', this.onNearFound); } catch (eN3) {}
    }
    // GNSS
    await this.fetchGnss();
    // 记录本次最强信号（用于自适应下次扫描时长）
    let bestSeen: number = -999;
    for (let bi = 0; bi < this.bleList.length; bi++) {
      if (this.bleList[bi].rssi > bestSeen) { bestSeen = this.bleList[bi].rssi; }
    }
    for (let ni = 0; ni < this.nlList.length; ni++) {
      if (this.nlList[ni].rssi > bestSeen) { bestSeen = this.nlList[ni].rssi; }
    }
    if (bestSeen > -999) { this.lastBestRssi = bestSeen; }
    this.scanNote = errs.length > 0 ? `扫描完成；以下方式未启用/已跳过（不影响已扫到的信号）：${errs.join('；')}` : `扫描完成（Wi-Fi / 蓝牙 / 星闪 / GNSS，自适应采样 ${scanMs}ms）`;
    if (errs.length === 0 && this.nlList.length === 0) { this.scanNote += '；星闪未发现广播设备（另一台闻简开启求救信标后可发现）'; }
    this.status = `扫描完成：Wi-Fi ${this.wifiList.length} · 蓝牙 ${this.bleList.length} · 星闪 ${this.nlList.length} · ${this.gnssText}`;
    // 自动挑选目标：优先名称含 SOS/求救 的星闪/蓝牙信标，否则最强 BLE/星闪（可手动修改）
    if (this.targetId.trim().length === 0) {
      let bestKind: string = '';
      let bestAddr: string = '';
      let bestRssi: number = -999;
      for (let i = 0; i < this.nlList.length; i++) {
        const nm: string = this.nlList[i].name.toLowerCase();
        const isSos: boolean = nm.indexOf('sos') >= 0 || nm.indexOf('求救') >= 0;
        const sc: number = this.nlList[i].rssi + (isSos ? 40 : 0);
        if (sc > bestRssi) { bestRssi = sc; bestKind = 'nearlink'; bestAddr = this.nlList[i].address; }
      }
      for (let i = 0; i < this.bleList.length; i++) {
        const nm: string = this.bleList[i].name.toLowerCase();
        const isSos: boolean = nm.indexOf('sos') >= 0 || nm.indexOf('求救') >= 0;
        const sc: number = this.bleList[i].rssi + (isSos ? 40 : 0);
        if (sc > bestRssi + (bestKind === 'nearlink' && bestRssi > -200 ? 0 : 3)) {
          bestRssi = sc; bestKind = 'ble'; bestAddr = this.bleList[i].address;
        }
      }
      if (bestAddr.length > 0) {
        this.targetKind = bestKind;
        this.targetId = bestAddr;
        this.targetAuto = true;
      }
    }
    if (!this.rd.hasEst) {
      this.radarSummary = `实时扫描：Wi-Fi ${this.wifiList.length} · 蓝牙 ${this.bleList.length} · 星闪 ${this.nlList.length}（单机按信号强度估算距离，方位为稳定占位；交叉/指纹/锚点求解后显示真实位置、方向、轨迹与预测）`;
    }
    if (this.radarReady) { try { this.drawRadar(); } catch (eRd) {} }
    this.busy = false;
  }

  private buildScanJson(): string {
    const wifiArr: Array<Record<string, Object>> = [];
    for (let i = 0; i < this.wifiList.length; i++) {
      const w: SigWifi = this.wifiList[i];
      wifiArr.push({ 'bssid': w.bssid, 'ssid': w.ssid, 'rssi': w.rssi, 'frequency': w.freq });
    }
    const bleArr: Array<Record<string, Object>> = [];
    for (let i = 0; i < this.bleList.length; i++) {
      const b: SigDev = this.bleList[i];
      bleArr.push({ 'address': b.address, 'name': b.name, 'rssi': b.rssi });
    }
    const nlArr: Array<Record<string, Object>> = [];
    for (let i = 0; i < this.nlList.length; i++) {
      const n: SigDev = this.nlList[i];
      nlArr.push({ 'address': n.address, 'name': n.name, 'rssi': n.rssi });
    }
    const scan: Record<string, Object> = {
      'case_id': this.caseId.trim().length > 0 ? this.caseId.trim() : 'MOBILE',
      'device_id': this.deviceId,
      'device_name': this.deviceName,
      'role': 'rescue',
      'wifi': wifiArr,
      'ble': bleArr,
      'nearlink': nlArr
    };
    if (this.hasGnss) {
      scan['gnss'] = { 'lat': this.lat, 'lng': this.lng, 'accuracy': this.gnssAcc } as Record<string, Object>;
    }
    const sx: number = parseFloat(this.sxText.trim());
    const sy: number = parseFloat(this.syText.trim());
    if (!isNaN(sx) && !isNaN(sy)) {
      scan['station'] = { 'x': sx, 'y': sy } as Record<string, Object>;
    }
    const targetKindValid: boolean = this.targetKind === 'ble' || this.targetKind === 'nearlink' || this.targetKind === 'wifi';
    if (!this.targetAuto && targetKindValid && this.targetId.trim().length > 0) {
      scan['target'] = { 'kind': this.targetKind, 'id': this.targetId.trim() } as Record<string, Object>;
    }
    if (this.autoFp && !isNaN(sx) && !isNaN(sy)) {
      scan['auto_fp'] = true;
    }
    return JSON.stringify(scan);
  }

  private asObj(v: Object | undefined): Record<string, Object> | null {
    if (v === undefined || v === null) {
      return null;
    }
    return v as Record<string, Object>;
  }

  private asArr(v: Object | undefined): Array<Object> {
    if (v === undefined || v === null) {
      return [];
    }
    return v as Array<Object>;
  }

  private num1(v: Object | undefined, digits: number): string {
    const n: number = Number(v);
    if (isNaN(n)) {
      return '—';
    }
    return n.toFixed(digits);
  }

  private fmtSolve(raw: string): string[] {
    let obj: Record<string, Object>;
    try {
      obj = JSON.parse(raw) as Record<string, Object>;
    } catch (e) {
      return [`返回不是合法 JSON：${raw.substring(0, 160)}`];
    }
    if (obj['ok'] === false) {
      return [`${String(obj['message'] !== undefined ? obj['message'] : '求解失败')}（${String(obj['code'] !== undefined ? obj['code'] : '')}）`];
    }
    let lines: string[] = [];
    const est: Record<string, Object> | null = this.asObj(obj['estimate']);
    if (est === null) {
      return ['未返回定位估计'];
    }
    let line: string = `位置：x=${this.num1(est['x'], 2)}m, y=${this.num1(est['y'], 2)}m`;
    if (est['lat'] !== undefined && est['lng'] !== undefined) {
      line += ` · GNSS ${this.num1(est['lat'], 6)},${this.num1(est['lng'], 6)}`;
    }
    lines.push(line);
    lines.push(`半径 ${this.num1(est['radius_m'], 1)}m · 置信度 ${Math.round(Number(est['confidence']) * 100)}% · 方法 ${String(est['method'])}${est['ambiguous'] === true ? ' · 两站镜像未消歧' : ''}`);
    const tg: Record<string, Object> | null = this.asObj(obj['target']);
    if (tg !== null) {
      lines.push(`目标：${String(tg['kind'])} ${String(tg['id'])}${tg['auto_selected'] === true ? '（自动选择）' : ''}`);
    }
    const sig: Record<string, Object> | null = this.asObj(obj['target_signal']);
    if (sig !== null && sig['rssi_available'] === true) {
      lines.push(`目标信号：最强 RSSI ${this.num1(sig['rssi_best'], 1)}dBm · 强度 ${Math.round(Number(sig['strength']) * 100)}% · 闪烁 ${String(sig['blink_ms'])}ms（越近越快）`);
    }
    const fusion: Record<string, Object> | null = this.asObj(obj['fusion']);
    if (fusion !== null && fusion['used'] === true) {
      lines.push(`网格贝叶斯融合：后验半径 ${this.num1(fusion['posterior_radius_m'], 1)}m · 有效粒子 ${this.num1(fusion['effective_n'], 1)} · σ ${this.num1(fusion['sigma_m'], 2)}m · ${fusion['prior_used'] === true ? '含运动先验(连续跟踪)' : '无先验'}${fusion['multimodal'] === true ? ' · 多峰分布' : ''}`);
    }
    const robust: Record<string, Object> | null = this.asObj(obj['robust']);
    if (robust !== null) {
      lines.push(`多采样/稳健：观测组 ${String(robust['groups'])} · 采样 ${String(robust['samples_total'])} 次 · 稳健剔除 ${String(robust['outlier_count'])} 个台站${Number(robust['ranging_used']) > 0 ? ` · 硬件测距 ${String(robust['ranging_used'])} 站` : ''}`);
    }
    const bars: Record<string, Object> | null = this.asObj(obj['barriers']);
    if (bars !== null && Number(bars['count']) > 0) {
      lines.push(bars['applied'] === true ? `墙体/障碍：已补偿 穿墙 ${String(bars['crossings'])} 次 · 衰减 ${this.num1(bars['total_loss_db'], 1)}dB（共 ${String(bars['count'])} 段）` : `墙体/障碍：已设置 ${String(bars['count'])} 段，本次未穿过`);
    }
    const tcs: Array<Object> = this.asArr(obj['target_candidates']);
    if (tcs.length > 1) {
      let tcLine: string = '候选目标评分：';
      for (let i = 0; i < tcs.length && i < 4; i++) {
        const tc: Record<string, Object> | null = this.asObj(tcs[i]);
        if (tc !== null) {
          tcLine += `${String(tc['kind'])}:${String(tc['id']).substring(0, 16)} 分${this.num1(tc['score'], 0)}${tc['selected'] === true ? '★' : ''}；`;
        }
      }
      lines.push(tcLine);
    }
    const sts: Array<Object> = this.asArr(obj['stations']);
    for (let i = 0; i < sts.length; i++) {
      const s: Record<string, Object> | null = this.asObj(sts[i]);
      if (s === null) { continue; }
      const excl: string = s['excluded'] === true ? '【稳健剔除】' : '';
      const src: string = s['source'] !== undefined ? String(s['source']) : 'rssi';
      const detail: string = src === 'ranging' ? `硬件测距 ${this.num1(s['dist_m'], 2)}m±${this.num1(s['dist_sigma_m'], 2)}m` : `RSSI ${this.num1(s['rssi'], 1)}${Number(s['samples']) > 1 ? ` ×${String(s['samples'])}中值` : ''}${Number(s['wall_loss_db']) > 0 ? ` 穿墙+${this.num1(s['wall_loss_db'], 1)}dB` : ''}`;
      lines.push(`台站 ${String(s['device_id'])}：${excl}水平距离 ${this.num1(s['horiz_dist_m'], 1)}m · 方位 ${this.num1(s['azimuth_deg'], 0)}° · ${detail} · 闪烁 ${String(s['blink_ms'])}ms`);
    }
    const track: Array<Object> = this.asArr(obj['track']);
    if (track.length > 0) {
      lines.push(`连续跟踪：轨迹点 ${track.length} 个（历史 ${track.length > 1 ? track.length - 1 : 0} 次 + 当前）`);
    }
    const vec: Record<string, Object> | null = this.asObj(obj['vector']);
    if (vec !== null && vec['available'] === true) {
      let pr: string = '';
      const preds: Array<Object> = this.asArr(vec['predictions']);
      for (let i = 0; i < preds.length; i++) {
        const p: Record<string, Object> | null = this.asObj(preds[i]);
        if (p !== null) {
          pr += ` +${String(p['t_s'])}s(${this.num1(p['x'], 1)},${this.num1(p['y'], 1)})`;
        }
      }
      lines.push(`矢量：速度 ${this.num1(vec['speed_mps'], 2)}m/s（${this.num1(vec['speed_kmh'], 1)}km/h）· 航向 ${this.num1(vec['course_deg'], 1)}° · 预测${pr}`);
    } else {
      lines.push('矢量：暂无（同一目标间隔≥2秒再次定位后可算速度/航向/预测）');
    }
    const arpas: Array<Object> = this.asArr(obj['arpa']);
    for (let i = 0; i < arpas.length; i++) {
      const a: Record<string, Object> | null = this.asObj(arpas[i]);
      if (a === null) { continue; }
      lines.push(`ARPA ${String(a['observer_device'])}：CPA ${this.num1(a['cpa_m'], 1)}m · TCPA ${this.num1(a['tcpa_s'], 1)}s · 风险 ${String(a['risk'])} · 方位 ${this.num1(a['bearing_deg'], 0)}°`);
    }
    const ver: Record<string, Object> | null = this.asObj(obj['vertical']);
    if (ver !== null && ver['available'] === true) {
      lines.push(`垂直：目标 ${this.num1(ver['target_alt_m'], 1)}m · 台站 ${this.num1(ver['station_alt_m'], 1)}m · 高差 ${this.num1(ver['vertical_m'], 1)}m`);
    }
    const life: Record<string, Object> | null = this.asObj(obj['life_sensors']);
    if (life !== null && life['used'] === true) {
      lines.push(`生命探测融合：(${this.num1(life['x'], 1)},${this.num1(life['y'], 1)}) 半径 ${this.num1(life['radius_m'], 1)}m`);
    }
    const ai: Record<string, Object> | null = this.asObj(obj['ai']);
    if (ai !== null) {
      if (ai['used'] === true) {
        lines.push(`大模型诊断：${String(ai['diagnosis'] !== undefined ? ai['diagnosis'] : '')}${ai['applied'] === true ? '（已应用修整）' : '（仅建议）'}`);
      } else if (ai['error'] !== undefined) {
        lines.push(`大模型：${String(ai['error'])}`);
      }
    } else if (obj['ai_error'] !== undefined) {
      lines.push(`AI 提示：${String(obj['ai_error'])}`);
    }
    lines.push(`结果由确定性求解器给出，可追溯 ID：${String(obj['estimate_id'] !== undefined ? obj['estimate_id'] : '')}；须人工复核`);
    return lines;
  }

  private async doUploadAndSolve(): Promise<void> {
    if (this.busy) {
      return;
    }
    if (this.wifiList.length + this.bleList.length + this.nlList.length === 0) {
      promptAction.showToast({ message: '请先扫描周边信号' });
      return;
    }
    this.busy = true;
    this.status = '正在上报犀照并请求交叉定位…';
    this.resultLines = [];
    try {
      await this.registerEquipment();
      const ingRaw: string = await this.postBackend('/sigloc/ingest', this.buildScanJson());
      const ing: Record<string, Object> = JSON.parse(ingRaw) as Record<string, Object>;
      if (ing['ok'] !== true) {
        throw new Error(String(ing['message'] !== undefined ? ing['message'] : '上报失败'));
      }
      const scanId: string = String(ing['scan_id'] !== undefined ? ing['scan_id'] : '');
      const solveReq: Record<string, Object> = {
        'case_id': this.caseId.trim().length > 0 ? this.caseId.trim() : 'MOBILE',
        'scan_id': scanId,
        'use_llm': true,
        'include_siblings': true
      };
      const targetKindValid: boolean = this.targetKind === 'ble' || this.targetKind === 'nearlink' || this.targetKind === 'wifi';
      if (!this.targetAuto && targetKindValid && this.targetId.trim().length > 0) {
        solveReq['target_kind'] = this.targetKind;
        solveReq['target_id'] = this.targetId.trim();
      }
      const raw: string = await this.postBackend('/sigloc/solve', JSON.stringify(solveReq));
      this.resultLines = this.fmtSolve(raw);
      this.applySolveRadar(raw);
      const obj: Record<string, Object> = JSON.parse(raw) as Record<string, Object>;
      if (this.targetAuto && obj['ok'] === true) {
        const tg0: Record<string, Object> | null = this.asObj(obj['target']);
        if (tg0 !== null) {
          const k0: string = String(tg0['kind'] !== undefined ? tg0['kind'] : '');
          const id0: string = String(tg0['id'] !== undefined ? tg0['id'] : '');
          if (k0.length > 0 && id0.length > 0) { this.targetKind = k0; this.targetId = id0; }
        }
      }
      this.status = obj['ok'] === true ? '定位完成（见下方结果；两台闻简上报同一案件可交叉定位）' : '定位未完成（见下方原因）';
    } catch (e) {
      this.resultLines = [`请求失败：${String(e)}`];
      this.status = '上报/定位失败';
    }
    this.busy = false;
  }

  private async doNl(): Promise<void> {
    const text: string = this.nlText.trim();
    if (text.length === 0) {
      promptAction.showToast({ message: '请输入自然语言指令，如：用两台闻简交叉定位这个蓝牙手表' });
      return;
    }
    if (this.busy) {
      return;
    }
    this.busy = true;
    this.status = '大模型正在理解语义指令…';
    this.nlResult = '';
    try {
      const req: Record<string, Object> = {
        'text': text,
        'case_id': this.caseId.trim().length > 0 ? this.caseId.trim() : 'MOBILE',
        'use_llm': true
      };
      const raw: string = await this.postBackend('/sigloc/nl', JSON.stringify(req));
      const obj: Record<string, Object> = JSON.parse(raw) as Record<string, Object>;
      if (obj['ok'] !== true) {
        this.nlResult = `语义定位失败：${String(obj['message'] !== undefined ? obj['message'] : '')}`;
      } else {
        const interp: Record<string, Object> | null = this.asObj(obj['interpreted']);
        const act: string = interp !== null ? String(interp['action']) : '';
        this.nlResult = `语义动作：${act} · ${String(obj['answer'] !== undefined ? obj['answer'] : '')}`;
        const res: Record<string, Object> | null = this.asObj(obj['result']);
        if (res !== null && res['estimate'] !== undefined) {
          this.resultLines = this.fmtSolve(JSON.stringify(res));
          this.applySolveRadar(JSON.stringify(res));
        }
      }
    } catch (e) {
      this.nlResult = `语义定位失败：${String(e)}`;
    }
    this.status = this.nlResult;
    this.busy = false;
  }

  private async startBeacon(): Promise<void> {
    try {
      const params: nearlinkAdv.AdvertisingParams = {
        advertisingSettings: { interval: 400, isConnectable: false },
        advertisingData: { serviceUuids: [SOS_UUID], includeDeviceName: false }
      };
      const id: number = await nearlinkAdv.startAdvertising(params);
      this.beaconAdvId = id;
      this.beaconOn = true;
      this.beaconStatus = `星闪求救信标广播中（id=${id}，其他闻简扫描可发现并测 RSSI）`;
    } catch (e) {
      this.beaconOn = false;
      this.beaconStatus = `求救信标开启失败：${this.friendlyScanErr('星闪信标', e as Object)}`;
    }
  }

  private async stopBeacon(): Promise<void> {
    try {
      if (this.beaconAdvId >= 0) {
        await nearlinkAdv.stopAdvertising(this.beaconAdvId);
      }
      this.beaconOn = false;
      this.beaconAdvId = -1;
      this.beaconStatus = '求救信标已停止';
    } catch (e) {
      this.beaconStatus = `停止信标失败：${String(e)}`;
    }
  }

  @Builder
  private topBar() {
    Row() {
      Text('‹ 返回')
        .fontSize(14)
        .fontColor(Theme.QUANTUM_BLUE)
        .padding({ left: 12, right: 12, top: 8, bottom: 8 })
        .onClick((): void => { this.onClose(); })
      Text('应急信号定位（星闪/蓝牙/Wi-Fi）')
        .fontSize(16)
        .fontWeight(FontWeight.Bold)
        .fontColor(Theme.TEXT_PRIMARY)
        .layoutWeight(1)
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      Text(this.deviceId)
        .fontSize(11)
        .fontColor(Theme.TEXT_TERTIARY)
        .padding({ right: 12 })
    }
    .width('100%')
    .height(52)
    .backgroundColor(Theme.GLASS_CARD)
  }

  @Builder
  private cardTitle(t: string) {
    Text(t)
      .fontSize(13)
      .fontWeight(FontWeight.Bold)
      .fontColor(Theme.TEXT_PRIMARY)
      .width('100%')
      .margin({ bottom: 6 })
  }

  build() {
    Column() {
      this.topBar()
      Scroll() {
        Column({ space: 10 }) {
          // 配置卡片
          Column() {
            this.cardTitle('案件与目标（两台闻简填同一案件号即可自动交叉定位）')
            TextInput({ placeholder: '案件号/ID（可留空=MOBILE）', text: this.caseId })
              .fontSize(13).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
              .onChange((v: string): void => { this.caseId = v; })
            Row({ space: 8 }) {
              Select([{ value: '自动(仅提示)' }, { value: 'ble 蓝牙' }, { value: 'nearlink 星闪' }, { value: 'wifi BSSID' }])
                .selected(this.targetKind === 'ble' ? 1 : (this.targetKind === 'nearlink' ? 2 : (this.targetKind === 'wifi' ? 3 : 0)))
                .value(this.targetKind === 'ble' ? 'ble 蓝牙' : (this.targetKind === 'nearlink' ? 'nearlink 星闪' : (this.targetKind === 'wifi' ? 'wifi BSSID' : '自动(仅提示)')))
                .onSelect((idx: number): void => {
                  // 选“自动(仅提示)”时用 auto 并清空目标地址，由后端按共现/强度自动挑选目标
                  this.targetKind = idx === 1 ? 'ble' : (idx === 2 ? 'nearlink' : (idx === 3 ? 'wifi' : 'auto'));
                  if (idx === 0) {
                    this.targetId = '';
                  }
                })
                .width(132).height(40)
              TextInput({ placeholder: '目标地址（BLE/星闪地址或 Wi-Fi BSSID；扫描后自动填入最强）', text: this.targetId })
                .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).layoutWeight(1)
                .onChange((v: string): void => { this.targetId = v; })
            }
            .width('100%').margin({ top: 6 })
            Row({ space: 8 }) {
              TextInput({ placeholder: '本机台站 x(m) 可选', text: this.sxText })
                .fontSize(12).height(38).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).layoutWeight(1)
                .onChange((v: string): void => { this.sxText = v; })
              TextInput({ placeholder: '本机台站 y(m) 可选', text: this.syText })
                .fontSize(12).height(38).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).layoutWeight(1)
                .onChange((v: string): void => { this.syText = v; })
            }
            .width('100%').margin({ top: 6 })
            Text(this.cfgBase.length > 0 ? `犀照：${this.cfgBase} · ${this.cfgTokenSet ? '令牌已配置' : '未配置同步令牌'}` : '未配置犀照地址（更多→设置→同步与令牌）')
              .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%').margin({ top: 4 })
          }
          .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 扫描与信标卡片
          Column() {
            this.cardTitle('周边信号扫描（Wi-Fi / 蓝牙 BLE / 星闪 NearLink / GNSS）')
            Button(this.busy ? '处理中…' : '扫描周边信号')
              .width('100%').height(42).fontSize(14).fontWeight(FontWeight.Bold)
              .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF')
              .enabled(!this.busy)
              .onClick((): void => { this.doScan(); })
            Text(this.status.length > 0 ? this.status : '点击扫描采集周边无线信号与本机位置（两台闻简同案件同目标可交叉定位）')
              .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%').margin({ top: 6 })
            if (this.permNote.length > 0) {
              Text(this.permNote).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%').margin({ top: 2 })
            }
            if (this.scanNote.length > 0) {
              Text(this.scanNote).fontSize(10).fontColor(Theme.WARNING).width('100%').margin({ top: 2 })
            }
            Text(this.gnssText.length > 0 ? this.gnssText : 'GNSS：未获取（室内可用台站 x/y 或仅用无线信号交叉）')
              .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%').margin({ top: 4 })
            Row({ space: 8 }) {
              Button(this.beaconOn ? '停止星闪求救信标' : '开启星闪求救信标')
                .layoutWeight(1).height(38).fontSize(12)
                .backgroundColor(this.beaconOn ? 'rgba(239,68,68,0.12)' : 'rgba(124,92,255,0.12)')
                .fontColor(this.beaconOn ? Theme.ERROR : Theme.ACCENT_PURPLE)
                .onClick((): void => { if (this.beaconOn) { this.stopBeacon(); } else { this.startBeacon(); } })
              Button(this.busy ? '…' : '上报并交叉定位')
                .layoutWeight(1).height(38).fontSize(12).fontWeight(FontWeight.Bold)
                .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').enabled(!this.busy)
                .onClick((): void => { this.doUploadAndSolve(); })
            }
            .width('100%').margin({ top: 8 })
            Row({ space: 8 }) {
              Button(this.continuous ? '■ 停止连续跟踪' : '连续扫描+自动定位')
                .layoutWeight(1).height(36).fontSize(12)
                .backgroundColor(this.continuous ? 'rgba(239,68,68,0.12)' : Theme.HALO_BLUE).fontColor(this.continuous ? Theme.ERROR : Theme.QUANTUM_BLUE)
                .onClick((): void => { this.toggleContinuous(); })
              Button(this.autoFp ? '自动建指纹：开' : '自动建指纹：关')
                .layoutWeight(1).height(36).fontSize(12)
                .backgroundColor(this.autoFp ? 'rgba(16,185,129,0.14)' : 'rgba(255,255,255,0.85)').fontColor(this.autoFp ? Theme.SUCCESS : Theme.TEXT_SECONDARY)
                .onClick((): void => {
                  this.autoFp = !this.autoFp;
                  if (this.autoFp && (this.sxText.trim().length === 0 || this.syText.trim().length === 0)) {
                    promptAction.showToast({ message: '自动建指纹需要填写本机台站 x/y（米）才能保存位置指纹' });
                  }
                })
            }
            .width('100%').margin({ top: 6 })
            Button(this.busy ? '…' : '登记为装备并拉取犀照装备指令')
              .width('100%').height(34).fontSize(12).margin({ top: 6 })
              .backgroundColor(Theme.HALO_PURPLE).fontColor(Theme.ACCENT_PURPLE).enabled(!this.busy)
              .onClick((): void => { this.registerEquipment().then((): void => { this.pollEquipCommands(true); }); })
            Text(this.beaconStatus).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%').margin({ top: 4 })
          }
          .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 实时定位雷达（图示）
          Column() {
            this.cardTitle('定位雷达（实时图示 · 点选目标查看详情 · 北向上/首向上）')
            Row({ space: 8 }) {
              Button('北向上').height(32).fontSize(12).layoutWeight(1)
                .backgroundColor(this.radarMode === 'north' ? Theme.QUANTUM_BLUE : Theme.HALO_BLUE)
                .fontColor(this.radarMode === 'north' ? '#FFFFFF' : Theme.QUANTUM_BLUE)
                .onClick((): void => { this.setRadarMode('north'); })
              Button(this.radarMode === 'heading' ? (this.headingUnavailable ? `首向上·手动 ${Math.round(this.radarHeading)}°` : `首向上 · ${Math.round(this.radarHeading)}°`) : '首向上').height(32).fontSize(12).layoutWeight(1)
                .backgroundColor(this.radarMode === 'heading' ? Theme.QUANTUM_BLUE : Theme.HALO_BLUE)
                .fontColor(this.radarMode === 'heading' ? '#FFFFFF' : Theme.QUANTUM_BLUE)
                .onClick((): void => { this.setRadarMode('heading'); })
            }
            .width('100%').margin({ bottom: 6 })
            if (this.radarMode === 'heading' && this.headingUnavailable) {
              Row({ space: 8 }) {
                Text('本机无罗经传感器（磁力计全 0），可手动调整首向：').fontSize(10).fontColor(Theme.WARNING).layoutWeight(1)
                Button('−15°').height(28).fontSize(11)
                  .backgroundColor(Theme.HALO_BLUE).fontColor(Theme.QUANTUM_BLUE)
                  .onClick((): void => { this.nudgeHeading(-15); })
                Button('+15°').height(28).fontSize(11)
                  .backgroundColor(Theme.HALO_BLUE).fontColor(Theme.QUANTUM_BLUE)
                  .onClick((): void => { this.nudgeHeading(15); })
              }
              .width('100%').margin({ bottom: 6 })
            }
            Canvas(this.radarCtx)
              .width('100%').height(320)
              .backgroundColor('#f7faff').borderRadius(14)
              .border({ width: 1, color: 'rgba(23,38,74,.08)' })
              .onReady((): void => { this.radarReady = true; this.drawRadar(); })
              .onClick((event: ClickEvent): void => { this.onRadarTap(event.x, event.y); })
            Row({ space: 10 }) {
              Text('▲ 我方').fontSize(10).fontColor('#0b6fa8')
              Text('▲ 队友').fontSize(10).fontColor('#b07a00')
              Text('● 目标').fontSize(10).fontColor('#d9264a')
              Text('■ Wi-Fi').fontSize(10).fontColor('#0e8fb0')
              Text('● 蓝牙').fontSize(10).fontColor('#16a35a')
              Text('◆ 星闪').fontSize(10).fontColor('#7a4dd8')
              Text('▲ 求救').fontSize(10).fontColor('#d9264a')
              Text('--- 轨迹/预测').fontSize(10).fontColor('#1b6b45')
            }
            .width('100%').margin({ top: 6 }).justifyContent(FlexAlign.Center)
            Text(this.rd.hasEst ? '已解算：位置/距离/方位/轨迹/预测来自交叉求解（点选雷达元素查看详情与相对我方 ARPA）'
              : '未求解：距离≈按 RSSI 估算、方位为稳定示意；两台闻简交叉/求解后显示真实位置与方向，点选信号查看详情')
              .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%').margin({ top: 4 })
            Text(this.radarSummary)
              .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%').margin({ top: 6 })
            if (this.radarSelTitle.length > 0) {
              Column() {
                Row() {
                  Text(this.radarSelTitle).fontSize(12).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
                  Text('关闭 ×').fontSize(11).fontColor(Theme.QUANTUM_BLUE).padding({ left: 8, top: 2, bottom: 2, right: 2 })
                    .onClick((): void => {
                      this.radarSelKey = '';
                      this.radarSelTitle = '';
                      this.radarSelLines = [];
                      this.radarSelRawKind = '';
                      this.radarSelRawId = '';
                    })
                }
                .width('100%')
                ForEach(this.radarSelLines, (ln: string, i: number) => {
                  Text(ln).fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%').padding({ top: 2, bottom: 2 })
                }, (ln: string, i: number) => `${i}-${ln.substring(0, 14)}`)
                if (this.radarSelRawKind.length > 0 && this.radarSelRawId.length > 0) {
                  Button('设为目标并上报定位').height(32).fontSize(12).width('100%').margin({ top: 6 })
                    .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF')
                    .onClick((): void => {
                      const k: string = this.radarSelRawKind;
                      const id: string = this.radarSelRawId;
                      if (k === 'auto') {
                        this.targetKind = 'auto';
                      } else {
                        this.targetKind = k;
                      }
                      this.targetId = id;
                      this.targetAuto = false;
                      promptAction.showToast({ message: '已设为目标：' + k + ' ' + id.substring(0, 20) });
                    })
                }
              }
              .width('100%').padding(10).margin({ top: 6 }).borderRadius(10)
              .backgroundColor('rgba(255,255,255,0.85)')
              .border({ width: 1, color: 'rgba(23,38,74,.10)' })
              .alignItems(HorizontalAlign.Start)
            }
          }
          .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 扫描结果列表
          if (this.nlList.length > 0) {
            Column() {
              this.cardTitle(`星闪 NearLink 设备（${this.nlList.length}）`)
              ForEach(this.nlList, (d: SigDev, i: number) => {
                Text(`${i + 1}. ${d.name.length > 0 ? d.name : d.address} · ${d.address} · RSSI ${d.rssi} dBm`)
                  .fontSize(11).fontColor(d.rssi > -70 ? Theme.SUCCESS : Theme.TEXT_SECONDARY).width('100%').padding({ top: 2, bottom: 2 })
                  .onClick((): void => { this.targetKind = 'nearlink'; this.targetId = d.address; this.targetAuto = false; })
              }, (d: SigDev, i: number) => `${d.address}-${i}`)
            }
            .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
          if (this.bleList.length > 0) {
            Column() {
              this.cardTitle(`蓝牙 BLE 设备（${this.bleList.length}，点击设为目标）`)
              ForEach(this.bleList, (d: SigDev, i: number) => {
                Text(`${i + 1}. ${d.name.length > 0 ? d.name : '未命名'} · ${d.address} · RSSI ${d.rssi} dBm`)
                  .fontSize(11).fontColor(d.rssi > -70 ? Theme.SUCCESS : Theme.TEXT_SECONDARY).width('100%').padding({ top: 2, bottom: 2 })
                  .onClick((): void => { this.targetKind = 'ble'; this.targetId = d.address; this.targetAuto = false; })
              }, (d: SigDev, i: number) => `${d.address}-${i}`)
            }
            .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
          if (this.wifiList.length > 0) {
            Column() {
              this.cardTitle(`Wi-Fi 热点（${this.wifiList.length}，点击设为目标 BSSID）`)
              ForEach(this.wifiList, (w: SigWifi, i: number) => {
                Text(`${i + 1}. ${w.ssid.length > 0 ? w.ssid : '隐藏SSID'} · ${w.bssid} · RSSI ${w.rssi} dBm · ${w.freq}MHz`)
                  .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%').padding({ top: 2, bottom: 2 })
                  .onClick((): void => { this.targetKind = 'wifi'; this.targetId = w.bssid; this.targetAuto = false; })
              }, (w: SigWifi, i: number) => `${w.bssid}-${i}`)
            }
            .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }

          // 语义指令
          Column() {
            this.cardTitle('自然语言/语音语义定位（大模型语义理解，不靠固定词）')
            Row({ space: 8 }) {
              TextInput({ placeholder: '如：用两台闻简交叉定位这个蓝牙手表 / 找报警人位置', text: this.nlText })
                .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).layoutWeight(1)
                .onChange((v: string): void => { this.nlText = v; })
              Button(this.busy ? '…' : '语义定位')
                .height(40).fontSize(12).backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').enabled(!this.busy)
                .onClick((): void => { this.doNl(); })
            }
            .width('100%')
            if (this.nlResult.length > 0) {
              Text(this.nlResult).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%').margin({ top: 6 })
            }
          }
          .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 定位结果
          if (this.resultLines.length > 0) {
            Column() {
              this.cardTitle('定位结果（多机交叉/指纹/锚点/生命探测/GNSS 融合 + 矢量 ARPA）')
              ForEach(this.resultLines, (ln: string, i: number) => {
                Text(ln).fontSize(12).fontColor(i === this.resultLines.length - 1 ? Theme.TEXT_TERTIARY : Theme.TEXT_PRIMARY)
                  .width('100%').padding({ top: 2, bottom: 2 })
              }, (ln: string, i: number) => `${i}-${ln.substring(0, 12)}`)
            }
            .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }
        .width('100%').padding(12)
      }
      .layoutWeight(1)
      .width('100%')
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
  }
}
