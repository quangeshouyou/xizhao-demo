// 犀照鸿蒙电脑版 · 宿主操控持久化层（ArkData RDB）
// 表结构与桌面端契约（host_contract.md 第 11 节）保持字段一致：
// host_tasks / host_task_steps / host_confirm / host_audit / host_watches / host_watch_events / host_shots
import { relationalStore } from '@kit.ArkData';
import { common } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import {
  HostTask, TaskStep, gStr, gNum, gBool, parseRec, nowStr, nowMs
} from './HostTypes';

const TAG: string = 'XizhaoHost';

/** host_tasks 查询行（不含步骤） */
interface TaskRowRaw {
  id: string;
  goal: string;
  title: string;
  status: string;
  risk: string;
  permission: string;
  actor: string;
  role: string;
  case_id: string;
  planner: string;
  steps_total: number;
  steps_done: number;
  approved: number;
  plan_json: string;
  result_json: string;
  error: string;
  created_at: string;
  started_at: string;
  finished_at: string;
  duration_ms: number;
}

export class HostStore {
  private store: relationalStore.RdbStore | null = null;
  private initPromise: Promise<void> | null = null;

  /** 初始化（幂等）：首次打开数据库并建表 */
  ensure(ctx: common.UIAbilityContext): Promise<void> {
    if (this.store) {
      return Promise.resolve();
    }
    if (this.initPromise) {
      return this.initPromise;
    }
    this.initPromise = this.doInit(ctx);
    return this.initPromise;
  }

  private async doInit(ctx: common.UIAbilityContext): Promise<void> {
    try {
      const cfg: relationalStore.StoreConfig = {
        name: 'xizhao_host.db',
        securityLevel: relationalStore.SecurityLevel.S1
      };
      const s: relationalStore.RdbStore = await relationalStore.getRdbStore(ctx, cfg);
      this.store = s;
      await this.createTables();
    } catch (e) {
      hilog.error(0x0000, TAG, 'HostStore init failed: %{public}s', JSON.stringify(e));
      this.initPromise = null;
      throw new Error('宿主数据库初始化失败：' + JSON.stringify(e));
    }
  }

  private async createTables(): Promise<void> {
    const sqls: string[] = [
      'CREATE TABLE IF NOT EXISTS host_tasks(id TEXT PRIMARY KEY, goal TEXT, title TEXT, status TEXT, risk TEXT, permission TEXT, actor TEXT, role TEXT, case_id TEXT, planner TEXT, steps_total INTEGER, steps_done INTEGER, approved INTEGER DEFAULT 0, plan_json TEXT, result_json TEXT, error TEXT, created_at TEXT, started_at TEXT, finished_at TEXT, duration_ms INTEGER)',
      'CREATE TABLE IF NOT EXISTS host_task_steps(id INTEGER PRIMARY KEY AUTOINCREMENT, task_id TEXT, idx INTEGER, title TEXT, tool TEXT, op TEXT, args_json TEXT, status TEXT, risk TEXT, confirm_state TEXT, result_json TEXT, evidence_json TEXT, verify_json TEXT, error TEXT, attempts INTEGER, started_at TEXT, finished_at TEXT, duration_ms INTEGER)',
      'CREATE TABLE IF NOT EXISTS host_confirm(token TEXT PRIMARY KEY, actor TEXT, action TEXT, args_hash TEXT, risk TEXT, created_at TEXT, expires_at TEXT, used INTEGER, used_at TEXT, detail TEXT)',
      'CREATE TABLE IF NOT EXISTS host_audit(seq INTEGER PRIMARY KEY AUTOINCREMENT, at TEXT, actor TEXT, role TEXT, action TEXT, op TEXT, task_id TEXT, params TEXT, result TEXT, code TEXT, ok INTEGER, duration_ms INTEGER, risk TEXT)',
      'CREATE TABLE IF NOT EXISTS host_watches(id TEXT PRIMARY KEY, name TEXT, kind TEXT, config_json TEXT, enabled INTEGER, interval_s INTEGER, cooldown_s INTEGER, actor TEXT, created_at TEXT, last_check_at TEXT, last_fire_at TEXT, last_state TEXT)',
      'CREATE TABLE IF NOT EXISTS host_watch_events(seq INTEGER PRIMARY KEY AUTOINCREMENT, watch_id TEXT, at TEXT, kind TEXT, title TEXT, detail TEXT, data_json TEXT, acked INTEGER DEFAULT 0)',
      'CREATE TABLE IF NOT EXISTS host_shots(id TEXT PRIMARY KEY, path TEXT, rel_path TEXT, thumb_path TEXT, thumb_rel TEXT, width INTEGER, height INTEGER, bytes INTEGER, kind TEXT, actor TEXT, task_id TEXT, created_at TEXT)',
      'CREATE TABLE IF NOT EXISTS host_config(k TEXT PRIMARY KEY, v TEXT)'
    ];
    for (let i = 0; i < sqls.length; i++) {
      await this.exec(sqls[i], []);
    }
  }

  private db(): relationalStore.RdbStore {
    if (!this.store) {
      throw new Error('宿主数据库尚未初始化');
    }
    return this.store;
  }

  async exec(sql: string, args: relationalStore.ValueType[]): Promise<void> {
    await this.db().executeSql(sql, args);
  }

  /** 通用查询：numCols 指定的列按数字读取，其余按字符串读取 */
  async queryRows(sql: string, args: relationalStore.ValueType[], numCols: string[]): Promise<Record<string, Object>[]> {
    const out: Record<string, Object>[] = [];
    const rs: relationalStore.ResultSet = await this.db().querySql(sql, args);
    const names: string[] = rs.columnNames;
    try {
      while (rs.goToNextRow()) {
        const row: Record<string, Object> = {};
        for (let i = 0; i < names.length; i++) {
          const nm: string = names[i];
          let isNum: boolean = false;
          for (let j = 0; j < numCols.length; j++) {
            if (numCols[j] === nm) {
              isNum = true;
              break;
            }
          }
          if (isNum) {
            row[nm] = rs.getLong(i);
          } else {
            row[nm] = rs.getString(i);
          }
        }
        out.push(row);
      }
    } finally {
      try {
        rs.close();
      } catch (e) {
      }
    }
    return out;
  }

  /* ---------------- 任务 ---------------- */
  async saveTask(t: HostTask): Promise<void> {
    const sql: string = 'INSERT OR REPLACE INTO host_tasks(id, goal, title, status, risk, permission, actor, role, case_id, planner, steps_total, steps_done, approved, plan_json, result_json, error, created_at, started_at, finished_at, duration_ms) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)';
    const args: relationalStore.ValueType[] = [
      t.id, t.goal, t.title, t.status, t.risk, t.permission, t.actor, t.role, t.case_id, t.planner,
      t.steps_total, t.steps_done, t.approved ? 1 : 0, JSON.stringify(t.plan), JSON.stringify(t.result),
      t.error, t.created_at, t.started_at, t.finished_at, t.duration_ms
    ];
    await this.exec(sql, args);
  }

  private taskFromRow(r: Record<string, Object>): HostTask {
    const steps: TaskStep[] = [];
    const t: HostTask = {
      id: gStr(r, 'id'),
      goal: gStr(r, 'goal'),
      title: gStr(r, 'title'),
      status: gStr(r, 'status'),
      risk: gStr(r, 'risk', 'low'),
      permission: gStr(r, 'permission'),
      actor: gStr(r, 'actor'),
      role: gStr(r, 'role'),
      case_id: gStr(r, 'case_id'),
      planner: gStr(r, 'planner'),
      steps_total: gNum(r, 'steps_total'),
      steps_done: gNum(r, 'steps_done'),
      approved: gNum(r, 'approved') !== 0,
      plan: parseRec(gStr(r, 'plan_json')),
      result: parseRec(gStr(r, 'result_json')),
      error: gStr(r, 'error'),
      created_at: gStr(r, 'created_at'),
      started_at: gStr(r, 'started_at'),
      finished_at: gStr(r, 'finished_at'),
      duration_ms: gNum(r, 'duration_ms'),
      steps: steps
    };
    return t;
  }

  private stepFromRow(r: Record<string, Object>): TaskStep {
    const s: TaskStep = {
      idx: gNum(r, 'idx'),
      title: gStr(r, 'title'),
      tool: gStr(r, 'tool', 'host.act'),
      op: gStr(r, 'op'),
      args: parseRec(gStr(r, 'args_json')),
      risk: gStr(r, 'risk', 'low'),
      confirm: gStr(r, 'confirm_state', 'auto'),
      blocked: gStr(r, 'status') === 'blocked',
      verify: parseRec(gStr(r, 'verify_json')),
      status: gStr(r, 'status', 'pending'),
      attempts: gNum(r, 'attempts'),
      started_at: gStr(r, 'started_at'),
      finished_at: gStr(r, 'finished_at'),
      duration_ms: gNum(r, 'duration_ms'),
      result: parseRec(gStr(r, 'result_json')),
      evidence: parseRec(gStr(r, 'evidence_json')),
      error: gStr(r, 'error')
    };
    return s;
  }

  async saveSteps(taskId: string, steps: TaskStep[]): Promise<void> {
    await this.exec('DELETE FROM host_task_steps WHERE task_id=?', [taskId]);
    for (let i = 0; i < steps.length; i++) {
      const st: TaskStep = steps[i];
      const sql: string = 'INSERT INTO host_task_steps(task_id, idx, title, tool, op, args_json, status, risk, confirm_state, result_json, evidence_json, verify_json, error, attempts, started_at, finished_at, duration_ms) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)';
      const args: relationalStore.ValueType[] = [
        taskId, st.idx, st.title, st.tool, st.op, JSON.stringify(st.args), st.status, st.risk, st.confirm,
        JSON.stringify(st.result), JSON.stringify(st.evidence), JSON.stringify(st.verify), st.error,
        st.attempts, st.started_at, st.finished_at, st.duration_ms
      ];
      await this.exec(sql, args);
    }
  }

  async getSteps(taskId: string): Promise<TaskStep[]> {
    const rows: Record<string, Object>[] = await this.queryRows(
      'SELECT * FROM host_task_steps WHERE task_id=? ORDER BY idx', [taskId],
      ['id', 'task_id', 'idx', 'attempts', 'duration_ms']);
    const out: TaskStep[] = [];
    for (let i = 0; i < rows.length; i++) {
      out.push(this.stepFromRow(rows[i]));
    }
    return out;
  }

  async getTask(id: string, withSteps: boolean = true): Promise<HostTask | null> {
    const rows: Record<string, Object>[] = await this.queryRows(
      'SELECT * FROM host_tasks WHERE id=?', [id],
      ['approved', 'steps_total', 'steps_done', 'duration_ms']);
    if (rows.length === 0) {
      return null;
    }
    const t: HostTask = this.taskFromRow(rows[0]);
    if (withSteps) {
      t.steps = await this.getSteps(id);
    }
    return t;
  }

  async listTasks(status: string, actor: string, limit: number): Promise<HostTask[]> {
    let sql: string = 'SELECT * FROM host_tasks';
    const where: string[] = [];
    const args: relationalStore.ValueType[] = [];
    if (status.length > 0) {
      where.push('status=?');
      args.push(status);
    }
    if (actor.length > 0) {
      where.push('actor=?');
      args.push(actor);
    }
    if (where.length > 0) {
      sql += ' WHERE ' + where.join(' AND ');
    }
    sql += ' ORDER BY created_at DESC LIMIT ' + Math.max(1, Math.min(200, limit)).toString();
    const rows: Record<string, Object>[] = await this.queryRows(sql, args,
      ['approved', 'steps_total', 'steps_done', 'duration_ms']);
    const out: HostTask[] = [];
    for (let i = 0; i < rows.length; i++) {
      out.push(this.taskFromRow(rows[i]));
    }
    return out;
  }

  async deleteTask(id: string): Promise<void> {
    await this.exec('DELETE FROM host_task_steps WHERE task_id=?', [id]);
    await this.exec('DELETE FROM host_tasks WHERE id=?', [id]);
  }

  /** 启动恢复：遗留 queued/running/paused 任务标记为 failed（对应桌面端 HostRecoverStale） */
  async recoverStaleTasks(): Promise<number> {
    const rows: Record<string, Object>[] = await this.queryRows(
      "SELECT id FROM host_tasks WHERE status IN ('queued','running','paused')", [], []);
    for (let i = 0; i < rows.length; i++) {
      const id: string = gStr(rows[i], 'id');
      await this.exec("UPDATE host_tasks SET status='failed', error=?, finished_at=? WHERE id=?",
        ['服务重启中断', nowStr(), id]);
    }
    return rows.length;
  }

  /* ---------------- 结构化宿主审计 host_audit ---------------- */
  async addAudit(actor: string, role: string, action: string, op: string, taskId: string,
    params: string, result: string, code: string, ok: boolean, durationMs: number, risk: string): Promise<void> {
    const sql: string = 'INSERT INTO host_audit(at, actor, role, action, op, task_id, params, result, code, ok, duration_ms, risk) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)';
    const args: relationalStore.ValueType[] = [
      nowStr(), actor, role, action, op, taskId, params, result, code, ok ? 1 : 0, durationMs, risk
    ];
    try {
      await this.exec(sql, args);
    } catch (e) {
      hilog.warn(0x0000, TAG, 'addAudit failed: %{public}s', JSON.stringify(e));
    }
  }

  async listAudit(limit: number, taskId: string): Promise<Record<string, Object>[]> {
    const lim: number = Math.max(1, Math.min(500, limit));
    if (taskId.length > 0) {
      return await this.queryRows(
        'SELECT seq, at, actor, role, action, op, task_id, params, result, code, ok, duration_ms, risk FROM host_audit WHERE task_id=? ORDER BY seq DESC LIMIT ' + lim.toString(),
        [taskId], ['seq', 'ok', 'duration_ms']);
    }
    return await this.queryRows(
      'SELECT seq, at, actor, role, action, op, task_id, params, result, code, ok, duration_ms, risk FROM host_audit ORDER BY seq DESC LIMIT ' + lim.toString(),
      [], ['seq', 'ok', 'duration_ms']);
  }

  /* ---------------- 确认令牌 host_confirm ---------------- */
  async saveConfirm(token: string, actor: string, action: string, argsHash: string, risk: string,
    ttlS: number, detail: string): Promise<void> {
    const created: number = nowMs();
    const createdStr: string = nowStr(new Date(created));
    const expiresStr: string = nowStr(new Date(created + ttlS * 1000));
    const sql: string = 'INSERT OR REPLACE INTO host_confirm(token, actor, action, args_hash, risk, created_at, expires_at, used, used_at, detail) VALUES(?,?,?,?,?,?,?,?,?,?)';
    await this.exec(sql, [token, actor, action, argsHash, risk, createdStr, expiresStr, 0, '', detail]);
  }

  /** 校验并消费确认令牌：返回 true 表示有效且已标记使用 */
  async consumeConfirm(token: string, actor: string, action: string, argsHash: string): Promise<boolean> {
    const rows: Record<string, Object>[] = await this.queryRows(
      'SELECT token, actor, action, args_hash, expires_at, used FROM host_confirm WHERE token=?',
      [token], ['used']);
    if (rows.length === 0) {
      return false;
    }
    const r: Record<string, Object> = rows[0];
    if (gNum(r, 'used') !== 0) {
      return false;
    }
    if (gStr(r, 'actor') !== actor || gStr(r, 'action') !== action || gStr(r, 'args_hash') !== argsHash) {
      return false;
    }
    const exp: string = gStr(r, 'expires_at');
    const expDate: number = Date.parse(exp.replace(' ', 'T'));
    if (!isNaN(expDate) && nowMs() > expDate) {
      return false;
    }
    await this.exec('UPDATE host_confirm SET used=1, used_at=? WHERE token=?', [nowStr(), token]);
    return true;
  }

  /* ---------------- 主动监控 host_watches / host_watch_events ---------------- */
  async saveWatch(id: string, name: string, kind: string, configJson: string, enabled: boolean,
    intervalS: number, cooldownS: number, actor: string, createdAt: string): Promise<void> {
    const sql: string = 'INSERT OR REPLACE INTO host_watches(id, name, kind, config_json, enabled, interval_s, cooldown_s, actor, created_at, last_check_at, last_fire_at, last_state) VALUES(?,?,?,?,?,?,?,?,?,COALESCE((SELECT last_check_at FROM host_watches WHERE id=?), \'\'),COALESCE((SELECT last_fire_at FROM host_watches WHERE id=?), \'\'),COALESCE((SELECT last_state FROM host_watches WHERE id=?), \'\'))';
    await this.exec(sql, [id, name, kind, configJson, enabled ? 1 : 0, intervalS, cooldownS, actor, createdAt, id, id, id]);
  }

  async updateWatchRuntime(id: string, lastCheck: string, lastFire: string, lastState: string, enabled?: boolean): Promise<void> {
    if (enabled !== undefined) {
      await this.exec('UPDATE host_watches SET last_check_at=?, last_fire_at=?, last_state=?, enabled=? WHERE id=?',
        [lastCheck, lastFire, lastState, enabled ? 1 : 0, id]);
    } else {
      await this.exec('UPDATE host_watches SET last_check_at=?, last_fire_at=?, last_state=? WHERE id=?',
        [lastCheck, lastFire, lastState, id]);
    }
  }

  async getWatch(id: string): Promise<Record<string, Object> | null> {
    const rows: Record<string, Object>[] = await this.queryRows(
      'SELECT * FROM host_watches WHERE id=?', [id], ['enabled', 'interval_s', 'cooldown_s']);
    return rows.length > 0 ? rows[0] : null;
  }

  async listWatches(): Promise<Record<string, Object>[]> {
    return await this.queryRows('SELECT * FROM host_watches ORDER BY created_at DESC', [],
      ['enabled', 'interval_s', 'cooldown_s']);
  }

  async deleteWatch(id: string): Promise<void> {
    await this.exec('DELETE FROM host_watches WHERE id=?', [id]);
    await this.exec('DELETE FROM host_watch_events WHERE watch_id=?', [id]);
  }

  async addWatchEvent(watchId: string, kind: string, title: string, detail: string, dataJson: string): Promise<number> {
    const sql: string = 'INSERT INTO host_watch_events(watch_id, at, kind, title, detail, data_json, acked) VALUES(?,?,?,?,?,?,0)';
    await this.exec(sql, [watchId, nowStr(), kind, title, detail, dataJson]);
    const rows: Record<string, Object>[] = await this.queryRows(
      'SELECT MAX(seq) AS maxseq FROM host_watch_events', [], ['maxseq']);
    return rows.length > 0 ? gNum(rows[0], 'maxseq') : 0;
  }

  async listWatchEvents(since: number, limit: number, watchId: string, ack: boolean): Promise<Record<string, Object>[]> {
    const lim: number = Math.max(1, Math.min(500, limit));
    let sql: string = 'SELECT seq, watch_id, at, kind, title, detail, data_json, acked FROM host_watch_events WHERE seq>?';
    const args: relationalStore.ValueType[] = [since];
    if (watchId.length > 0) {
      sql += ' AND watch_id=?';
      args.push(watchId);
    }
    sql += ' ORDER BY seq ASC LIMIT ' + lim.toString();
    const rows: Record<string, Object>[] = await this.queryRows(sql, args, ['seq', 'acked']);
    if (ack && rows.length > 0) {
      const maxSeq: number = gNum(rows[rows.length - 1], 'seq');
      await this.exec('UPDATE host_watch_events SET acked=1 WHERE seq<=?', [maxSeq]);
    }
    return rows;
  }

  /* ---------------- 截图元数据 host_shots ---------------- */
  async saveShot(id: string, path: string, relPath: string, thumbPath: string, thumbRel: string,
    width: number, height: number, bytes: number, kind: string, actor: string, taskId: string, createdAt: string): Promise<void> {
    const sql: string = 'INSERT OR REPLACE INTO host_shots(id, path, rel_path, thumb_path, thumb_rel, width, height, bytes, kind, actor, task_id, created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)';
    await this.exec(sql, [id, path, relPath, thumbPath, thumbRel, width, height, bytes, kind, actor, taskId, createdAt]);
  }

  async getShot(id: string): Promise<Record<string, Object> | null> {
    const rows: Record<string, Object>[] = await this.queryRows(
      'SELECT * FROM host_shots WHERE id=?', [id], ['width', 'height', 'bytes']);
    return rows.length > 0 ? rows[0] : null;
  }

  async listShots(limit: number): Promise<Record<string, Object>[]> {
    const lim: number = Math.max(1, Math.min(200, limit));
    return await this.queryRows('SELECT * FROM host_shots ORDER BY created_at DESC LIMIT ' + lim.toString(), [],
      ['width', 'height', 'bytes']);
  }

  /* ---------------- 配置镜像（RDB 兜底，主存储 app_settings.host_config） ---------------- */
  async getConfigMirror(): Promise<string> {
    try {
      const rows: Record<string, Object>[] = await this.queryRows('SELECT v FROM host_config WHERE k=?', ['host_config'], []);
      return rows.length > 0 ? gStr(rows[0], 'v') : '';
    } catch (e) {
      return '';
    }
  }

  async setConfigMirror(v: string): Promise<void> {
    try {
      await this.exec('INSERT OR REPLACE INTO host_config(k, v) VALUES(?,?)', ['host_config', v]);
    } catch (e) {
    }
  }
}
