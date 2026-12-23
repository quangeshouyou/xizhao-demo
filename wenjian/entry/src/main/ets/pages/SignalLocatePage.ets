// 应急信号定位（闻简端）：扫描周边 Wi-Fi / 蓝牙 BLE / 星闪 NearLink + 本机 GNSS，
// 选择目标信号地址（报警人手环/手机或嫌疑人设备），上报犀照 /sigloc/ingest，
// 两台及以上闻简对同一案件上报后由犀照 /sigloc/solve 做多机交叉定位（方位/距离/高度/速度/ARPA 预测/生命探测融合）。
// 同时支持星闪求救信标广播（advertising）与自然语言语义定位（/sigloc/nl，大模型语义理解）。
import { common, Permissions, abilityAccessCtrl } from '@kit.AbilityKit';
import { http } from '@kit.NetworkKit';
import { promptAction } from '@kit.ArkUI';
import { wifiManager, ble } from '@kit.ConnectivityKit';
import { geoLocationManager } from '@kit.LocationKit';
import nearlinkScan from '@hms.nearlink.scan';
import nearlinkAdv from '@hms.nearlink.advertising';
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


  aboutToAppear(): void {
    this.deviceId = `WN-${Math.floor(1000 + Math.random() * 9000)}`;
    this.refreshCfg();
  }

  aboutToDisappear(): void {
    this.continuous = false;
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
    while (this.continuous) {
      await this.registerEquipment();
      await this.pollEquipCommands(false);
      await this.doScan();
      await this.doUploadAndSolve();
      await this.delay(1200);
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
    // BLE
    try {
      ble.on('BLEDeviceFind', this.onBleFound);
      const opt: ble.ScanOptions = {
        interval: 200,
        dutyMode: ble.ScanDuty.SCAN_MODE_LOW_LATENCY,
        matchMode: ble.MatchMode.MATCH_MODE_AGGRESSIVE
      };
      ble.startBLEScan([], opt);
      await this.delay(scanMs);
      ble.stopBLEScan();
      ble.off('BLEDeviceFind', this.onBleFound);
    } catch (e2) {
      try { ble.off('BLEDeviceFind', this.onBleFound); } catch (e2b) {}
      errs.push(`蓝牙：${String(e2)}`);
    }
    // NearLink 星闪
    try {
      nearlinkScan.on('deviceFound', this.onNearFound);
      await nearlinkScan.startScan([{}]);
      await this.delay(scanMs);
      await nearlinkScan.stopScan();
      nearlinkScan.off('deviceFound', this.onNearFound);
    } catch (e3) {
      try { nearlinkScan.off('deviceFound', this.onNearFound); } catch (e3b) {}
      try { await nearlinkScan.stopScan(); } catch (e3c) {}
      errs.push(`星闪：${String(e3)}`);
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
    this.scanNote = errs.length > 0 ? `部分能力不可用：${errs.join('；')}` : `扫描完成（Wi-Fi / 蓝牙 / 星闪 / GNSS，自适应采样 ${scanMs}ms）`;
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
      }
    }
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
    if (this.targetId.trim().length > 0) {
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
      if (this.targetId.trim().length > 0) {
        solveReq['target_kind'] = this.targetKind;
        solveReq['target_id'] = this.targetId.trim();
      }
      const raw: string = await this.postBackend('/sigloc/solve', JSON.stringify(solveReq));
      this.resultLines = this.fmtSolve(raw);
      const obj: Record<string, Object> = JSON.parse(raw) as Record<string, Object>;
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
      this.beaconStatus = `求救信标开启失败：${String(e)}（需要 ACCESS_NEARLINK 权限与星闪开启）`;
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
        .fontColor('#38e1ff')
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
                  this.targetKind = idx === 1 ? 'ble' : (idx === 2 ? 'nearlink' : (idx === 3 ? 'wifi' : 'ble'));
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
              .backgroundColor('#38e1ff').fontColor('#061426')
              .enabled(!this.busy)
              .onClick((): void => { this.doScan(); })
            Text(this.status.length > 0 ? this.status : '点击扫描：采集周边无线信号与本机位置；两台闻简打开同一案件扫描同一目标即可交叉定位。')
              .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%').margin({ top: 6 })
            if (this.permNote.length > 0) {
              Text(this.permNote).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%').margin({ top: 2 })
            }
            if (this.scanNote.length > 0) {
              Text(this.scanNote).fontSize(10).fontColor('#ffd58a').width('100%').margin({ top: 2 })
            }
            Text(this.gnssText.length > 0 ? this.gnssText : 'GNSS：未获取（室内可用台站 x/y 或仅用无线信号交叉）')
              .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%').margin({ top: 4 })
            Row({ space: 8 }) {
              Button(this.beaconOn ? '停止星闪求救信标' : '开启星闪求救信标')
                .layoutWeight(1).height(38).fontSize(12)
                .backgroundColor(this.beaconOn ? '#7a2638' : '#17365c')
                .fontColor('#ffffff')
                .onClick((): void => { if (this.beaconOn) { this.stopBeacon(); } else { this.startBeacon(); } })
              Button(this.busy ? '…' : '上报并交叉定位')
                .layoutWeight(1).height(38).fontSize(12).fontWeight(FontWeight.Bold)
                .backgroundColor('#1c5fd0').fontColor('#ffffff').enabled(!this.busy)
                .onClick((): void => { this.doUploadAndSolve(); })
            }
            .width('100%').margin({ top: 8 })
            Row({ space: 8 }) {
              Button(this.continuous ? '■ 停止连续跟踪' : '连续扫描+自动定位')
                .layoutWeight(1).height(36).fontSize(12)
                .backgroundColor(this.continuous ? '#7a5a1f' : '#123f5c').fontColor('#ffffff')
                .onClick((): void => { this.toggleContinuous(); })
              Button(this.autoFp ? '自动建指纹：开' : '自动建指纹：关')
                .layoutWeight(1).height(36).fontSize(12)
                .backgroundColor(this.autoFp ? '#1f6f4a' : '#243247').fontColor('#ffffff')
                .onClick((): void => {
                  this.autoFp = !this.autoFp;
                  if (this.autoFp && (this.sxText.trim().length === 0 || this.syText.trim().length === 0)) {
                    promptAction.showToast({ message: '自动建指纹需要填写本机台站 x/y（米）才能保存位置指纹' });
                  }
                })
            }
            .width('100%').margin({ top: 6 })
            Text(`连续跟踪会循环扫描并自动上报求解（间隔约 1.2s）；自动建指纹需填写台站 x/y，边走边采自动入库；自适应采样 ${this.lastScanMs}ms`)
              .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%').margin({ top: 4 })
            Button(this.busy ? '…' : '登记为装备并拉取犀照装备指令')
              .width('100%').height(34).fontSize(12).margin({ top: 6 })
              .backgroundColor('#1f4d3a').fontColor('#ffffff').enabled(!this.busy)
              .onClick((): void => { this.registerEquipment().then((): void => { this.pollEquipCommands(true); }); })
            Text('闻简自动登记为「移动警务终端 PDA」接入装备中枢；可拉取 signal_scan/report_location/panic 指令并回执（供蜂群任务与语义调度遥控）')
              .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%').margin({ top: 2 })
            Text(this.beaconStatus).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%').margin({ top: 4 })
          }
          .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 扫描结果列表
          if (this.nlList.length > 0) {
            Column() {
              this.cardTitle(`星闪 NearLink 设备（${this.nlList.length}）`)
              ForEach(this.nlList, (d: SigDev, i: number) => {
                Text(`${i + 1}. ${d.name.length > 0 ? d.name : d.address} · ${d.address} · RSSI ${d.rssi} dBm`)
                  .fontSize(11).fontColor(d.rssi > -70 ? '#7dffb0' : Theme.TEXT_SECONDARY).width('100%').padding({ top: 2, bottom: 2 })
                  .onClick((): void => { this.targetKind = 'nearlink'; this.targetId = d.address; })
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
                  .fontSize(11).fontColor(d.rssi > -70 ? '#7dffb0' : Theme.TEXT_SECONDARY).width('100%').padding({ top: 2, bottom: 2 })
                  .onClick((): void => { this.targetKind = 'ble'; this.targetId = d.address; })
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
                  .onClick((): void => { this.targetKind = 'wifi'; this.targetId = w.bssid; })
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
                .height(40).fontSize(12).backgroundColor('#6b3fd1').fontColor('#ffffff').enabled(!this.busy)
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
          } else if (!this.busy) {
            Text('说明：两台出警闻简（各带本机 GNSS 或台站 x/y）对同一案件、同一目标信号（BLE/星闪地址/Wi-Fi BSSID）分别上报后在犀照/闻简求解，会自动做双机圆交会交叉定位；目标越近星闪/无线信号越强、闪烁越快；可在犀照端查看雷达图、速度矢量与 ARPA CPA/TCPA 预测；生命探测仪等设备点位可由犀照面板叠加融合。')
              .fontSize(11).fontColor(Theme.TEXT_TERTIARY).width('100%').padding(12)
              .backgroundColor(Theme.GLASS_CARD).borderRadius(14)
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
    .backgroundColor('#060b16')
  }
}
