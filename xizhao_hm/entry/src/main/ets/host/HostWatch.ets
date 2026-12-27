// 犀照鸿蒙电脑版 · 主动监控（host.watch.*）
// 支持 kind：resource（CPU/内存/磁盘阈值）、window（窗口出现/消失）、file（目录新增/修改）、reminder（定时提醒）。
// 监控项与事件持久化到 host_watches / host_watch_events；事件通过宿主事件回调推送到页面并记入审计。
import { fileIo } from '@kit.CoreFileKit';
import { HostStore } from './HostStore';
import { HostSense } from './HostSense';
import { HostControl } from './HostControl';
import {
  rec, gStr, gNum, gBool, gObj, gArr, parseRec, nowStr, nowMs, genId, clipStr, errMsg, toJson
} from './HostTypes';
import { HostOutcome, outOk, outErr } from './HostTask';

export interface WatchOps {
  sense: HostSense;
  control: HostControl;
  store: HostStore;
  pushEvent(name: string, payload: Record<string, Object>): void;
  auditEvent(actor: string, role: string, action: string, op: string, taskId: string, detail: string,
    risk: string): void;
}

interface WatchRt {
  id: string;
  name: string;
  kind: string;
  config: Record<string, Object>;
  enabled: boolean;
  interval_s: number;
  cooldown_s: number;
  actor: string;
  created_at: string;
  last_check_ms: number;
  last_fire_ms: number;
  last_state: string;
}

export class HostWatchEngine {
  private ops: WatchOps;
  private watches: Map<string, WatchRt> = new Map<string, WatchRt>();
  private timer: number = -1;
  private loaded: boolean = false;
  private checking: boolean = false;
  private configEnabled: () => boolean;

  constructor(ops: WatchOps, configEnabled: () => boolean) {
    this.ops = ops;
    this.configEnabled = configEnabled;
  }

  async ensureLoaded(): Promise<void> {
    if (this.loaded) {
      return;
    }
    this.loaded = true;
    try {
      const rows: Record<string, Object>[] = await this.ops.store.listWatches();
      for (let i = 0; i < rows.length; i++) {
        this.fromRow(rows[i]);
      }
      if (this.watches.size > 0) {
        this.ensureTimer();
      }
    } catch (e) {
    }
  }

  private fromRow(r: Record<string, Object>): WatchRt {
    const id: string = gStr(r, 'id');
    const rt: WatchRt = {
      id: id,
      name: gStr(r, 'name'),
      kind: gStr(r, 'kind'),
      config: parseRec(gStr(r, 'config_json')),
      enabled: gNum(r, 'enabled') !== 0,
      interval_s: Math.max(5, gNum(r, 'interval_s', 30)),
      cooldown_s: Math.max(0, gNum(r, 'cooldown_s', 120)),
      actor: gStr(r, 'actor'),
      created_at: gStr(r, 'created_at', nowStr()),
      last_check_ms: 0,
      last_fire_ms: 0,
      last_state: gStr(r, 'last_state')
    };
    this.watches.set(id, rt);
    return rt;
  }

  private toPublic(w: WatchRt): Record<string, Object> {
    const o: Record<string, Object> = rec();
    o['id'] = w.id;
    o['name'] = w.name;
    o['kind'] = w.kind;
    o['config'] = w.config;
    o['enabled'] = w.enabled;
    o['interval_s'] = w.interval_s;
    o['cooldown_s'] = w.cooldown_s;
    o['actor'] = w.actor;
    o['created_at'] = w.created_at;
    o['last_state'] = w.last_state;
    return o;
  }

  private ensureTimer(): void {
    if (this.timer >= 0) {
      return;
    }
    this.timer = setInterval(() => {
      this.tick().catch((e: Object) => {
      });
    }, 2000);
  }

  private stopTimerIfEmpty(): void {
    if (this.watches.size === 0 && this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }

  async set(args: Record<string, Object>, actor: string, role: string): Promise<HostOutcome> {
    if (role === 'viewer') {
      return outErr('E_READONLY', '只读账号（viewer）不允许设置主动监控', 'low');
    }
    if (!this.configEnabled()) {
      return outErr('E_BLOCKED', '主动监控已在配置中关闭（watch_enabled=false）', 'low');
    }
    await this.ensureLoaded();
    const kind: string = gStr(args, 'kind');
    const cfg: Record<string, Object> = gObj(args, 'config') ? gObj(args, 'config') as Record<string, Object> : rec();
    let id: string = gStr(args, 'id');
    let existing: WatchRt | undefined = id.length > 0 ? this.watches.get(id) : undefined;
    const name: string = gStr(args, 'name', existing ? existing.name : (kindLabel(kind) + '监控'));
    if (kind.length === 0 && existing) {
      // 仅修改启用/周期等字段时沿用原 kind/config
    } else {
      if (['resource', 'window', 'file', 'reminder'].indexOf(kind) < 0) {
        return outErr('E_BAD_ARGS', '不支持的监控类型 kind：' + kind + '（可选 resource/window/file/reminder）', 'low');
      }
      // 校验 config
      if (kind === 'resource') {
        const hasAny: boolean = cfg['cpu_gt'] !== undefined || cfg['mem_percent_gt'] !== undefined ||
        cfg['disk_free_mb_lt'] !== undefined;
        if (!hasAny) {
          return outErr('E_BAD_ARGS', 'resource 监控至少需要 cpu_gt / mem_percent_gt / disk_free_mb_lt 之一', 'low');
        }
      } else if (kind === 'window') {
        if (gStr(cfg, 'title').length === 0 && gStr(cfg, 'process').length === 0) {
          return outErr('E_BAD_ARGS', 'window 监控需要 config.title 或 config.process', 'low');
        }
      } else if (kind === 'file') {
        const dir: string = gStr(cfg, 'dir');
        if (dir.length === 0) {
          return outErr('E_BAD_ARGS', 'file 监控需要 config.dir', 'low');
        }
        if (!this.ops.control.isPathAllowed(dir)) {
          return outErr('E_BLOCKED', '监控目录不在允许范围内', 'low');
        }
        const ev: string = gStr(cfg, 'event', 'new');
        if (ev !== 'new' && ev !== 'modified') {
          return outErr('E_BAD_ARGS', 'file 监控 event 仅支持 new / modified', 'low');
        }
      } else if (kind === 'reminder') {
        const at: string = gStr(cfg, 'at');
        const every: number = gNum(cfg, 'every_s', 0);
        if (at.length === 0 && every <= 0) {
          return outErr('E_BAD_ARGS', 'reminder 监控需要 config.at 或 config.every_s', 'low');
        }
      }
    }
    const intervalS: number = Math.max(5, gNum(args, 'interval_s', existing ? existing.interval_s : 30));
    const cooldownS: number = Math.max(0, gNum(args, 'cooldown_s', existing ? existing.cooldown_s : 120));
    const enabled: boolean = args['enabled'] !== undefined ? gBool(args, 'enabled', true) : (existing ? existing.enabled : true);
    if (id.length === 0) {
      id = genId('hw_', 14);
    }
    const finalKind: string = kind.length > 0 ? kind : (existing ? existing.kind : '');
    const finalCfg: Record<string, Object> = kind.length > 0 ? cfg : (existing ? existing.config : rec());
    const rt: WatchRt = {
      id: id,
      name: name,
      kind: finalKind,
      config: finalCfg,
      enabled: enabled,
      interval_s: intervalS,
      cooldown_s: cooldownS,
      actor: actor,
      created_at: existing ? existing.created_at : nowStr(),
      last_check_ms: existing ? existing.last_check_ms : 0,
      last_fire_ms: existing ? existing.last_fire_ms : 0,
      last_state: existing ? existing.last_state : ''
    };
    this.watches.set(id, rt);
    await this.ops.store.saveWatch(id, rt.name, rt.kind, JSON.stringify(rt.config), rt.enabled,
      rt.interval_s, rt.cooldown_s, rt.actor, rt.created_at);
    this.ensureTimer();
    // 创建/更新后立即做一次评估（主动监控语义：满足条件立即触发，随后按 interval_s/cooldown_s 节流）
    if (rt.enabled) {
      this.checkOne(rt).catch((e: Object) => {
      });
    }
    this.ops.auditEvent(actor, role, 'HOST_WATCH_SET', rt.kind, id,
      'name=' + rt.name + ' enabled=' + (rt.enabled ? 'true' : 'false') + ' interval=' + rt.interval_s.toString() + 's', 'low');
    const r: Record<string, Object> = rec();
    r['watch'] = this.toPublic(rt);
    return outOk(existing ? '已更新监控项' : '已创建监控项', r, 'low');
  }

  async get(id: string): Promise<HostOutcome> {
    await this.ensureLoaded();
    const w: WatchRt | undefined = this.watches.get(id);
    if (!w) {
      return outErr('E_NOT_FOUND', '监控项不存在：' + id, 'low');
    }
    const r: Record<string, Object> = rec();
    r['watch'] = this.toPublic(w);
    return outOk('监控项详情', r, 'low');
  }

  async list(): Promise<HostOutcome> {
    await this.ensureLoaded();
    const arr: Record<string, Object>[] = [];
    this.watches.forEach((w: WatchRt) => {
      arr.push(this.toPublic(w));
    });
    const r: Record<string, Object> = rec();
    r['watches'] = arr;
    r['count'] = arr.length;
    r['running'] = this.timer >= 0;
    return outOk('共 ' + arr.length.toString() + ' 个监控项', r, 'low');
  }

  async remove(id: string, actor: string, role: string): Promise<HostOutcome> {
    if (role === 'viewer') {
      return outErr('E_READONLY', '只读账号（viewer）不允许删除监控', 'low');
    }
    await this.ensureLoaded();
    if (!this.watches.has(id)) {
      return outErr('E_NOT_FOUND', '监控项不存在：' + id, 'low');
    }
    this.watches.delete(id);
    await this.ops.store.deleteWatch(id);
    this.stopTimerIfEmpty();
    this.ops.auditEvent(actor, role, 'HOST_WATCH_DELETE', '', id, '删除监控项', 'low');
    const r: Record<string, Object> = rec();
    r['id'] = id;
    r['deleted'] = true;
    return outOk('监控项已删除', r, 'low');
  }

  async events(args: Record<string, Object>): Promise<HostOutcome> {
    await this.ensureLoaded();
    const since: number = gNum(args, 'since', 0);
    const limit: number = gNum(args, 'limit', 50);
    const watchId: string = gStr(args, 'watch_id');
    const ack: boolean = gBool(args, 'ack', false);
    const rows: Record<string, Object>[] = await this.ops.store.listWatchEvents(since, limit, watchId, ack);
    const arr: Record<string, Object>[] = [];
    let lastSeq: number = since;
    for (let i = 0; i < rows.length; i++) {
      const r0: Record<string, Object> = rows[i];
      const e: Record<string, Object> = rec();
      e['seq'] = gNum(r0, 'seq');
      e['watch_id'] = gStr(r0, 'watch_id');
      e['at'] = gStr(r0, 'at');
      e['kind'] = gStr(r0, 'kind');
      e['title'] = gStr(r0, 'title');
      e['detail'] = gStr(r0, 'detail');
      e['data'] = parseRec(gStr(r0, 'data_json'));
      e['acked'] = gNum(r0, 'acked') !== 0;
      if (gNum(r0, 'seq') > lastSeq) {
        lastSeq = gNum(r0, 'seq');
      }
      arr.push(e);
    }
    const r: Record<string, Object> = rec();
    r['events'] = arr;
    r['count'] = arr.length;
    r['last_seq'] = lastSeq;
    return outOk('共 ' + arr.length.toString() + ' 条监控事件', r, 'low');
  }

  private async tick(): Promise<void> {
    if (this.checking) {
      return;
    }
    this.checking = true;
    try {
      await this.ensureLoaded();
      const now: number = nowMs();
      const ids: string[] = [];
      this.watches.forEach((w: WatchRt) => {
        ids.push(w.id);
      });
      for (let i = 0; i < ids.length; i++) {
        const w: WatchRt | undefined = this.watches.get(ids[i]);
        if (!w || !w.enabled) {
          continue;
        }
        if (now - w.last_check_ms < w.interval_s * 1000) {
          continue;
        }
        try {
          await this.checkOne(w);
        } catch (e) {
          w.last_check_ms = now;
        }
      }
    } finally {
      this.checking = false;
    }
  }

  private async checkOne(w: WatchRt): Promise<void> {
    const now: number = nowMs();
    w.last_check_ms = now;
    let hit: boolean = false;
    let state: string = '';
    let title: string = w.name;
    let detail: string = '';
    const data: Record<string, Object> = rec();
    if (w.kind === 'resource') {
      const p: Record<string, Object> = await this.ops.sense.getProcesses(1, false);
      const sys: Record<string, Object> = gObj(p, 'system') ? gObj(p, 'system') as Record<string, Object> : rec();
      const cpu: number = gNum(sys, 'cpu_percent');
      const mem: number = gNum(sys, 'mem_percent');
      const si: Record<string, Object> = await this.ops.sense.getSystemInfo(false, false);
      let freeMb: number = -1;
      const disks: Object[] | null = gArr(si, 'disks');
      if (disks && disks.length > 0) {
        freeMb = gNum(disks[0] as Record<string, Object>, 'free_mb', -1);
      }
      const trig: string[] = [];
      const cpuGt: number = gNum(w.config, 'cpu_gt', -1);
      const memGt: number = gNum(w.config, 'mem_percent_gt', -1);
      const diskLt: number = gNum(w.config, 'disk_free_mb_lt', -1);
      if (cpuGt >= 0 && cpu > cpuGt) {
        trig.push('cpu');
      }
      if (memGt >= 0 && mem > memGt) {
        trig.push('mem');
      }
      if (diskLt > 0 && freeMb >= 0 && freeMb < diskLt) {
        trig.push('disk');
      }
      hit = trig.length > 0;
      state = trig.join(',');
      title = w.name + '：资源阈值' + (hit ? '越界' : '正常');
      detail = 'CPU ' + cpu.toString() + '%（阈值>' + cpuGt.toString() + '%），内存 ' + mem.toString() + '%（阈值>' +
      memGt.toString() + '%），磁盘剩余 ' + freeMb.toString() + 'MB（阈值<' + diskLt.toString() + 'MB）' +
        (trig.length > 0 ? '；触发项：' + trig.join('/') : '');
      data['cpu_percent'] = cpu;
      data['mem_percent'] = mem;
      data['disk_free_mb'] = freeMb;
      data['triggered'] = trig;
    } else if (w.kind === 'window') {
      const wl: Record<string, Object> = await this.ops.sense.listWindows(true);
      const arr: Object[] | null = gArr(wl, 'items');
      const wantTitle: string = gStr(w.config, 'title').toLowerCase();
      const wantProc: string = gStr(w.config, 'process').toLowerCase();
      let present: boolean = false;
      let foundTitle: string = '';
      let foundProc: string = '';
      if (arr) {
        for (let i = 0; i < arr.length; i++) {
          const it: Record<string, Object> = arr[i] as Record<string, Object>;
          const t: string = gStr(it, 'title').toLowerCase();
          const pr: string = gStr(it, 'process', gStr(it, 'bundleName')).toLowerCase();
          const okT: boolean = wantTitle.length === 0 || t.indexOf(wantTitle) >= 0;
          const okP: boolean = wantProc.length === 0 || pr.indexOf(wantProc) >= 0 || gStr(it, 'bundleName').toLowerCase() === wantProc;
          if (okT && okP) {
            present = true;
            foundTitle = gStr(it, 'title');
            foundProc = gStr(it, 'process');
            break;
          }
        }
      }
      const wantPresent: boolean = gBool(w.config, 'present', true);
      hit = wantPresent ? present : !present;
      state = present ? 'present' : 'absent';
      title = w.name + '：窗口' + (present ? '出现' : '消失');
      detail = '目标窗口「' + gStr(w.config, 'title', gStr(w.config, 'process')) + '」当前状态：' +
        (present ? '存在（' + foundTitle + ' / ' + foundProc + '）' : '不存在') + '；期望：' + (wantPresent ? '出现' : '消失');
      data['present'] = present;
      data['title'] = foundTitle;
      data['process'] = foundProc;
    } else if (w.kind === 'file') {
      const dir: string = gStr(w.config, 'dir');
      const pattern: string = gStr(w.config, 'pattern', '*');
      const ev: string = gStr(w.config, 'event', 'new');
      const snap: Record<string, Object> = rec();
      let names: string[] = [];
      try {
        names = fileIo.listFileSync(dir);
      } catch (e) {
        names = [];
      }
      let count: number = 0;
      for (let i = 0; i < names.length && count < 200; i++) {
        const nm: string = names[i];
        if (!matchPattern(nm, pattern)) {
          continue;
        }
        let mtime: number = 0;
        try {
          mtime = fileIo.statSync(dir + '/' + nm).mtime;
        } catch (e2) {
        }
        snap[nm] = mtime;
        count++;
      }
      const old: Record<string, Object> = parseRec(w.last_state);
      const changes: string[] = [];
      const keys: string[] = Object.keys(snap);
      // 首次检查（尚无基线）只建立基线，不能把目录里已有文件全部当成新增/修改误报
      const firstBaseline: boolean = w.last_state.length === 0;
      if (!firstBaseline) {
        for (let i = 0; i < keys.length; i++) {
          const k: string = keys[i];
          if (old[k] === undefined) {
            if (ev === 'new') {
              changes.push(k);
            } else {
              // modified 模式下也把首次出现视为变化（基线更新）
              changes.push(k);
            }
          } else if (ev === 'modified' && gNum(old, k) !== gNum(snap, k)) {
            changes.push(k);
          }
        }
      }
      hit = changes.length > 0;
      state = JSON.stringify(snap);
      title = w.name + '：目录' + (ev === 'new' ? '新增' : '修改') + '文件 ' + changes.length.toString() + ' 个';
      detail = '目录 ' + dir + ' 匹配 ' + pattern + '：' + (changes.length > 0 ? changes.slice(0, 8).join('、') : '无变化');
      data['dir'] = dir;
      data['changes'] = changes.slice(0, 20);
      data['event'] = ev;
    } else if (w.kind === 'reminder') {
      const at: string = gStr(w.config, 'at');
      const every: number = gNum(w.config, 'every_s', 0);
      const text: string = gStr(w.config, 'text', w.name);
      if (at.length > 0) {
        hit = nowStr() >= at && w.last_state !== 'fired';
        state = hit ? 'fired' : (w.last_state === 'fired' ? 'fired' : 'waiting');
        title = w.name + '：定时提醒';
        detail = text + '（提醒时间 ' + at + '）';
        data['at'] = at;
        data['text'] = text;
      } else if (every > 0) {
        // 周期提醒首次评估先记录起点，避免创建后立刻误触发；之后每 every 秒触发一次
        if (w.last_fire_ms <= 0) {
          w.last_fire_ms = now;
        }
        hit = now - w.last_fire_ms >= every * 1000;
        state = 'every';
        title = w.name + '：周期提醒';
        detail = text + '（每 ' + every.toString() + ' 秒）';
        data['every_s'] = every;
        data['text'] = text;
      }
    }
    // 触发判定与冷却
    let fire: boolean = false;
    if (w.kind === 'reminder' && gStr(w.config, 'at').length > 0) {
      fire = hit;
    } else if (w.kind === 'file') {
      fire = hit && (state !== w.last_state || now - w.last_fire_ms >= w.cooldown_s * 1000);
    } else {
      fire = hit && (state !== w.last_state || now - w.last_fire_ms >= w.cooldown_s * 1000);
    }
    if (w.kind === 'file') {
      // 仅在触发或状态变化时更新基线，避免连续事件；无变化也更新以保持基线（若上次是空则建立基线）
      if (fire || w.last_state.length === 0) {
        w.last_state = state;
      }
    } else {
      w.last_state = state;
    }
    let enabled: boolean | undefined = undefined;
    if (w.kind === 'reminder' && gStr(w.config, 'at').length > 0 && fire) {
      w.enabled = false;
      enabled = false;
    }
    if (fire) {
      w.last_fire_ms = now;
      const evObj: Record<string, Object> = rec();
      evObj['watch_id'] = w.id;
      evObj['at'] = nowStr();
      evObj['kind'] = w.kind;
      evObj['title'] = title;
      evObj['detail'] = detail;
      evObj['data'] = data;
      try {
        const seq: number = await this.ops.store.addWatchEvent(w.id, w.kind, title, detail, JSON.stringify(data));
        evObj['seq'] = seq;
      } catch (e3) {
      }
      await this.ops.store.updateWatchRuntime(w.id, nowStr(), nowStr(), w.last_state, enabled);
      this.ops.pushEvent('watch', evObj);
      this.ops.auditEvent(w.actor.length > 0 ? w.actor : 'system', 'system', 'HOST_WATCH_FIRE', w.kind, w.id,
        'title=' + clipStr(title, 80) + ' detail=' + clipStr(detail, 200), 'low');
    } else {
      await this.ops.store.updateWatchRuntime(w.id, nowStr(), '', w.last_state, enabled);
    }
  }
}

function kindLabel(kind: string): string {
  if (kind === 'resource') {
    return '资源';
  }
  if (kind === 'window') {
    return '窗口';
  }
  if (kind === 'file') {
    return '文件';
  }
  if (kind === 'reminder') {
    return '提醒';
  }
  return '主动';
}

function matchPattern(name: string, pattern: string): boolean {
  if (!pattern || pattern === '*' || pattern === '*.*') {
    return true;
  }
  if (pattern.startsWith('*.')) {
    return name.toLowerCase().endsWith(pattern.substring(1).toLowerCase());
  }
  if (pattern.endsWith('*')) {
    return name.toLowerCase().startsWith(pattern.substring(0, pattern.length - 1).toLowerCase());
  }
  return name.toLowerCase().indexOf(pattern.toLowerCase()) >= 0;
}
