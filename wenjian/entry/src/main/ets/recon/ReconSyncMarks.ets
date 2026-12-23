// recon 回传成功标记持久化：filesDir/recon_synced.json（字符串数组）。
// ReconPage 与 SyncQueue 共用，避免重试重复回传已归档任务。
import { FileUtil } from '../common/FileUtil';

const SYNCED_FILE: string = 'recon_synced.json';

function syncedPath(): string {
  return FileUtil.filesPath(SYNCED_FILE);
}

export function loadReconSyncedIds(): string[] {
  const out: string[] = [];
  try {
    if (!FileUtil.isReady()) {
      return out;
    }
    const p: string = syncedPath();
    if (!FileUtil.exists(p)) {
      return out;
    }
    const text: string = FileUtil.readText(p);
    if (text.trim().length === 0) {
      return out;
    }
    const raw: Object = JSON.parse(text) as Object;
    if (Array.isArray(raw)) {
      const arr: Object[] = raw as Object[];
      for (const it of arr) {
        if (typeof it === 'string') {
          const id: string = (it as string).trim();
          if (id.length > 0 && out.indexOf(id) < 0) {
            out.push(id);
          }
        }
      }
    }
  } catch (e) {
    return out;
  }
  return out;
}

export function saveReconSyncedIds(ids: string[]): void {
  try {
    if (!FileUtil.isReady()) {
      return;
    }
    const clean: string[] = [];
    for (const raw of ids) {
      const id: string = raw.trim();
      if (id.length > 0 && clean.indexOf(id) < 0) {
        clean.push(id);
      }
    }
    FileUtil.atomicWriteText(syncedPath(), JSON.stringify(clean));
  } catch (e) {
    // 持久化失败不阻断同步
  }
}

export function markReconSynced(taskId: string): void {
  const id: string = taskId.trim();
  if (id.length === 0) {
    return;
  }
  const ids: string[] = loadReconSyncedIds();
  if (ids.indexOf(id) < 0) {
    ids.push(id);
    saveReconSyncedIds(ids);
  }
}

export function unmarkReconSynced(taskId: string): void {
  const id: string = taskId.trim();
  if (id.length === 0) {
    return;
  }
  const ids: string[] = loadReconSyncedIds();
  const kept: string[] = ids.filter((x: string): boolean => x !== id);
  if (kept.length !== ids.length) {
    saveReconSyncedIds(kept);
  }
}
