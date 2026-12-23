// 不可变审计日志（OWASP ASI09 人机信任剥削 / ASI08 级联失败 / ASI10 失控智能体）
// 2026 要求：不只记录"发生了什么"，还要能回答"为什么这样做"（多跳行为回放）。
// 每条日志带哈希链，防止篡改；只增不改，容量淘汰采用整段裁剪而非改写单条。
// 持久化：内存缓冲 + 防抖追加到沙箱文件 filesDir/audit/audit.jsonl（JSONL），重启后自动加载。

import { FileUtil } from '../common/FileUtil';

export interface AuditEntry {
  seq: number;
  timestamp: number;
  action: string;
  actorId: string;
  detail: string;
  prevHash: string;
  hash: string;
}

const AUDIT_DIR: string = 'audit';
const AUDIT_FILE: string = 'audit.jsonl';
const FLUSH_DELAY_MS: number = 400;
const FLUSH_BATCH: number = 32;

export class AuditLog {
  private static instance: AuditLog = new AuditLog();
  private entries: AuditEntry[] = [];
  private seq: number = 0;
  private lastHash: string = '0';
  private loaded: boolean = false;
  private pendingLines: string[] = [];
  private flushTimer: number = -1;

  static getInstance(): AuditLog {
    return AuditLog.instance;
  }

  private filePath(): string {
    return FileUtil.filesPath(`${AUDIT_DIR}/${AUDIT_FILE}`);
  }

  /** 首次访问时从沙箱文件恢复历史审计记录 */
  private ensureLoaded(): void {
    if (this.loaded) {
      return;
    }
    if (!FileUtil.isReady()) {
      return;
    }
    this.loaded = true;
    if (this.entries.length > 0) {
      // 内存中已有更早记录，避免重复加载
      return;
    }
    try {
      const path: string = this.filePath();
      if (!FileUtil.exists(path)) {
        return;
      }
      const raw: string = FileUtil.readText(path);
      if (raw.length === 0) {
        return;
      }
      const lines: string[] = raw.split('\n');
      for (const line of lines) {
        const t: string = line.trim();
        if (t.length === 0) {
          continue;
        }
        try {
          const e: AuditEntry = JSON.parse(t) as AuditEntry;
          if (e === null || e === undefined || typeof e.seq !== 'number' || typeof e.hash !== 'string') {
            continue;
          }
          this.entries.push(e);
          if (e.seq > this.seq) {
            this.seq = e.seq;
          }
          this.lastHash = e.hash;
        } catch (err) {
          // 单行损坏跳过，不阻塞其余历史加载
        }
      }
      if (this.entries.length > 8000) {
        this.entries.splice(0, 2000);
      }
    } catch (e) {
      console.error(`[AuditLog] load error: ${JSON.stringify(e)}`);
    }
  }

  private scheduleFlush(): void {
    if (!FileUtil.isReady()) {
      return;
    }
    if (this.pendingLines.length >= FLUSH_BATCH) {
      this.flushToDisk();
      return;
    }
    if (this.flushTimer >= 0) {
      return;
    }
    this.flushTimer = setTimeout((): void => {
      this.flushTimer = -1;
      this.flushToDisk();
    }, FLUSH_DELAY_MS);
  }

  private flushToDisk(): void {
    if (this.flushTimer >= 0) {
      clearTimeout(this.flushTimer);
      this.flushTimer = -1;
    }
    if (this.pendingLines.length === 0 || !FileUtil.isReady()) {
      return;
    }
    const batch: string[] = this.pendingLines;
    this.pendingLines = [];
    try {
      FileUtil.ensureDir(FileUtil.filesPath(AUDIT_DIR));
      FileUtil.appendText(this.filePath(), batch.join('\n') + '\n');
    } catch (e) {
      console.error(`[AuditLog] flush error: ${JSON.stringify(e)}`);
    }
  }

  /** 追加一条不可变日志（哈希链） */
  append(action: string, actorId: string, detail: string): void {
    this.ensureLoaded();
    this.seq += 1;
    const ts = Date.now();
    const hash = this.computeHash(this.seq, ts, action, actorId, detail, this.lastHash);
    const entry: AuditEntry = {
      seq: this.seq,
      timestamp: ts,
      action: action,
      actorId: actorId,
      detail: detail,
      prevHash: this.lastHash,
      hash: hash
    };
    this.entries.push(entry);
    this.lastHash = hash;
    if (this.entries.length > 8000) {
      this.entries.splice(0, 2000);
    }
    this.pendingLines.push(JSON.stringify(entry));
    this.scheduleFlush();
  }

  /** 记录决策理由（可追溯"为什么"），用于 ASI09 计划偏离检测与人工复核 */
  appendDecision(actorId: string, decision: string, reason: string, sourceIds: string[]): void {
    const detail = `${decision} | 理由:${reason} | 依据:${sourceIds.join(',')}`;
    this.append('DECISION', actorId, detail);
  }

  /** 校验哈希链完整性，检测日志是否被篡改（含重启后从磁盘加载的历史） */
  verifyChain(): boolean {
    this.ensureLoaded();
    if (this.entries.length === 0) {
      return true;
    }
    let prev = this.entries[0].prevHash;
    for (const e of this.entries) {
      const expected = this.computeHash(e.seq, e.timestamp, e.action, e.actorId, e.detail, prev);
      if (expected !== e.hash) {
        return false;
      }
      prev = e.hash;
    }
    return true;
  }

  getEntries(): AuditEntry[] {
    this.ensureLoaded();
    return this.entries.slice();
  }

  exportJson(): string {
    this.ensureLoaded();
    return JSON.stringify(this.entries);
  }

  /** 强制落盘（应用退后台/销毁前可调用） */
  flush(): void {
    this.flushToDisk();
  }

  /** 清空内存与待写队列（数据销毁用；磁盘目录由调用方清理） */
  clear(): void {
    if (this.flushTimer >= 0) {
      clearTimeout(this.flushTimer);
      this.flushTimer = -1;
    }
    this.entries = [];
    this.seq = 0;
    this.lastHash = '0';
    this.pendingLines = [];
    this.loaded = true;
  }

  private computeHash(seq: number, ts: number, action: string, actorId: string,
    detail: string, prevHash: string): string {
    const base = `${seq}|${ts}|${action}|${actorId}|${detail}|${prevHash}`;
    let h1 = 0x811c9dc5;
    let h2 = 0x01000193;
    for (let i = 0; i < base.length; i++) {
      const c = base.charCodeAt(i);
      h1 = ((h1 ^ c) * 0x01000193) | 0;
      h2 = ((h2 + c + (h2 << 6) + (h2 >>> 2)) | 0);
    }
    const part1 = (h1 >>> 0).toString(16);
    const part2 = (h2 >>> 0).toString(16);
    return `${part1}${part2}`;
  }
}

export const auditLog: AuditLog = AuditLog.getInstance();
