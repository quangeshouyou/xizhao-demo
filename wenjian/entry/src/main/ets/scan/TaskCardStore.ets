// 任务卡本地持久化（filesDir/taskcards/tasks_<case>.json）+ 可选桌面同步
// GET {agentBase}/capture/tasks?case_id=：200 合并桌面下发任务卡；404/离线/未配置则仅本机任务卡并如实说明。
import { http } from '@kit.NetworkKit';
import { FileUtil } from '../common/FileUtil';
import { networkMonitor } from '../common/NetworkMonitor';
import { AgentConfig } from '../agent/AgentTypes';
import { agentRepo } from '../agent/AgentRepository';
import { syncAuthHeaders } from '../agent/SyncAuth';
import {
  DesktopTasksParse,
  TaskCard,
  TaskStats,
  TaskStoreParse,
  mergeTasks,
  parseDesktopTasksJson,
  parseTaskStore,
  serializeTaskStore,
  taskStats,
  taskSummary,
  transitionTask,
  TaskTransitionResult,
  addLinkedCapture
} from './TaskCardPure';

export interface TaskFetchResult {
  ok: boolean;
  httpStatus: number;
  remoteCount: number;
  merged: number;
  sourceText: string;
  error: string;
  tasks: TaskCard[];
}

function safeCaseKey(caseId: string): string {
  const t: string = (caseId ?? '').trim();
  const src: string = t.length > 0 ? t : '_default';
  let out: string = '';
  for (let i: number = 0; i < src.length; i++) {
    const ch: string = src.charAt(i);
    const code: number = src.charCodeAt(i);
    const okChar: boolean = (code >= 48 && code <= 57) || (code >= 65 && code <= 90) ||
      (code >= 97 && code <= 122) || ch === '_' || ch === '-';
    out += okChar ? ch : '_';
  }
  return out.length > 0 ? out.substring(0, 80) : '_default';
}

export class TaskCardStore {
  private dirPath(): string {
    return `${FileUtil.filesDirPath()}/taskcards`;
  }

  filePath(caseId: string): string {
    return `${this.dirPath()}/tasks_${safeCaseKey(caseId)}.json`;
  }

  isReady(): boolean {
    return FileUtil.isReady();
  }

  /** 读取本地任务卡（无文件/未初始化返回空数组，不抛异常） */
  load(caseId: string, now: number): TaskCard[] {
    if (!FileUtil.isReady()) {
      return [];
    }
    try {
      const path: string = this.filePath(caseId);
      if (!FileUtil.exists(path)) {
        return [];
      }
      const text: string = FileUtil.readText(path);
      if (text.trim().length === 0) {
        return [];
      }
      const parsed: TaskStoreParse = parseTaskStore(text, (caseId ?? '').trim(), now);
      return parsed.ok ? parsed.tasks : [];
    } catch (e) {
      return [];
    }
  }

  save(caseId: string, cards: TaskCard[], now: number): boolean {
    if (!FileUtil.isReady()) {
      return false;
    }
    try {
      FileUtil.ensureDir(this.dirPath());
      const text: string = serializeTaskStore((caseId ?? '').trim(), cards, now);
      return FileUtil.atomicWriteText(this.filePath(caseId), text);
    } catch (e) {
      return false;
    }
  }

  remove(caseId: string, id: string, now: number): TaskCard[] {
    const cur: TaskCard[] = this.load(caseId, now);
    const kept: TaskCard[] = [];
    for (const c of cur) {
      if (c.id !== id) {
        kept.push(c);
      }
    }
    this.save(caseId, kept, now);
    return kept;
  }

  setStatus(caseId: string, id: string, to: string, now: number): TaskTransitionResult {
    const cur: TaskCard[] = this.load(caseId, now);
    for (let i: number = 0; i < cur.length; i++) {
      if (cur[i].id === id) {
        const res: TaskTransitionResult = transitionTask(cur[i], to, now);
        if (res.ok && res.card !== null) {
          cur[i] = res.card;
          const saved: boolean = this.save(caseId, cur, now);
          return { ok: saved, card: res.card, error: saved ? '' : '任务卡保存失败' };
        }
        return res;
      }
    }
    return { ok: false, card: null, error: '未找到任务卡' };
  }

  linkCapture(caseId: string, id: string, captureId: string, markDone: boolean, now: number): TaskCard | null {
    const cur: TaskCard[] = this.load(caseId, now);
    for (let i: number = 0; i < cur.length; i++) {
      if (cur[i].id === id) {
        let card: TaskCard = addLinkedCapture(cur[i], captureId, now);
        if (markDone && card.status !== 'done') {
          const res: TaskTransitionResult = transitionTask(card, 'done', now);
          if (res.ok && res.card !== null) {
            card = res.card;
          }
        }
        cur[i] = card;
        this.save(caseId, cur, now);
        return card;
      }
    }
    return null;
  }

  stats(caseId: string, now: number): TaskStats {
    return taskStats(this.load(caseId, now));
  }

  summary(caseId: string, now: number): string {
    return taskSummary(this.load(caseId, now), now);
  }

  /** Presence detail 摘要（仅计数与标题摘要，遵守 PresenceLogic 脱敏） */
  presenceDetail(caseId: string, now: number): Record<string, Object> {
    const cards: TaskCard[] = this.load(caseId, now);
    const st: TaskStats = taskStats(cards);
    const detail: Record<string, Object> = {
      'task_total': st.total,
      'task_pending': st.pending,
      'task_doing': st.doing,
      'task_done': st.done,
      'task_summary': taskSummary(cards, now)
    };
    return detail;
  }

  /**
   * 可选拉取桌面任务卡：GET {base}/capture/tasks?case_id=。
   * 200 且解析成功 → 与本地合并并持久化；404 → 仅本机任务卡（不造假数据）；其他错误同样回退本机。
   */
  async fetchRemote(caseId: string, now: number): Promise<TaskFetchResult> {
    const cid: string = (caseId ?? '').trim().length > 0 ? (caseId ?? '').trim() : '_default';
    const local: TaskCard[] = this.load(cid, now);
    const fallback = (sourceText: string, error: string, status: number): TaskFetchResult => {
      return {
        ok: false, httpStatus: status, remoteCount: 0, merged: local.length,
        sourceText: sourceText, error: error, tasks: local
      };
    };
    const cfg: AgentConfig = agentRepo.getConfig();
    const base: string = cfg.baseUrl.trim().replace(/\/+$/, '');
    if (base.length === 0) {
      return fallback('本机任务卡（未配置犀照地址）', '未配置犀照地址', 0);
    }
    if (!networkMonitor.isOnline()) {
      return fallback('本机任务卡（当前离线）', '当前离线', 0);
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const url: string = `${base}/capture/tasks?case_id=${encodeURIComponent(cid)}`;
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.GET,
        header: syncAuthHeaders(cfg, false),
        connectTimeout: 4000,
        readTimeout: 6000,
        expectDataType: http.HttpDataType.STRING
      });
      const code: number = res.responseCode;
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (code === 404) {
        return fallback('本机任务卡（桌面未提供任务接口 HTTP 404）', 'HTTP 404', 404);
      }
      if (code !== 200) {
        return fallback(`本机任务卡（拉取失败 HTTP ${code}）`, `HTTP ${code}`, code);
      }
      const parsed: DesktopTasksParse = parseDesktopTasksJson(text, cid, now);
      if (!parsed.ok) {
        return fallback(`本机任务卡（桌面返回解析失败：${parsed.error}）`, parsed.error, 200);
      }
      const merged: TaskCard[] = mergeTasks(local, parsed.tasks, cid);
      this.save(cid, merged, now);
      const sourceText: string = parsed.tasks.length > 0
        ? `桌面任务卡（已合并 ${parsed.tasks.length} 条）`
        : '本机任务卡（桌面返回 0 条任务）';
      return {
        ok: true, httpStatus: 200, remoteCount: parsed.tasks.length, merged: merged.length,
        sourceText: sourceText, error: '', tasks: merged
      };
    } catch (e) {
      let msg: string = '网络请求失败';
      if (e instanceof Error) {
        msg = (e as Error).message.length > 0 ? (e as Error).message : (e as Error).name;
      }
      return fallback(`本机任务卡（拉取失败：${msg}）`, msg, 0);
    } finally {
      try { req.destroy(); } catch (err) { /* ignore */ }
    }
  }
}

export const taskCardStore: TaskCardStore = new TaskCardStore();
