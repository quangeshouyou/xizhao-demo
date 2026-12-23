// 跨设备时间同步纯逻辑（无 @kit 依赖，可被离线 Node 测试直接转译加载）：
// 由 GET /time 的 server_time_ms 与请求往返的中点计算偏移；nowMs() = 本机时钟 + 偏移；
// 失败/离线时 offset=0 且标记未同步（unknown）。

export interface TimeSyncState {
  offsetMs: number;
  synced: boolean;
  syncedAtMs: number;
}

/** 偏移（ms）= server_time_ms - 请求往返中点（clientBefore + clientAfter）/ 2 */
export function computeTimeOffsetMs(serverTimeMs: number, clientBeforeMs: number, clientAfterMs?: number): number {
  if (!Number.isFinite(serverTimeMs) || !Number.isFinite(clientBeforeMs)) {
    return 0;
  }
  let mid: number = clientBeforeMs;
  if (clientAfterMs !== undefined && Number.isFinite(clientAfterMs) && clientAfterMs >= clientBeforeMs) {
    mid = Math.round((clientBeforeMs + clientAfterMs) / 2);
  } else {
    mid = Math.round(clientBeforeMs);
  }
  return Math.round(serverTimeMs - mid);
}

export function formatTimeOffsetText(synced: boolean, offsetMs: number): string {
  if (!synced) {
    return '未同步（时间偏差 0 ms）';
  }
  const sign: string = offsetMs > 0 ? '+' : '';
  return `已同步（时间偏差 ${sign}${offsetMs} ms）`;
}

/** 偏移绝对值超过 2000ms 视为偏差过大（仅提示，不阻止采集） */
export function isTimeOffsetLarge(offsetMs: number): boolean {
  return Math.abs(offsetMs) > 2000;
}

export class TimeSyncCore {
  private offset: number = 0;
  private synced: boolean = false;
  private syncedAt: number = 0;

  applyServerTime(serverTimeMs: number, clientBeforeMs: number, clientAfterMs?: number): number {
    if (!Number.isFinite(serverTimeMs) || serverTimeMs <= 0) {
      this.markUnknown();
      return 0;
    }
    this.offset = computeTimeOffsetMs(serverTimeMs, clientBeforeMs, clientAfterMs);
    this.synced = true;
    this.syncedAt = Date.now();
    return this.offset;
  }

  markUnknown(): void {
    this.offset = 0;
    this.synced = false;
    this.syncedAt = 0;
  }

  offsetMs(): number {
    return this.offset;
  }

  isSynced(): boolean {
    return this.synced;
  }

  syncedAtMs(): number {
    return this.syncedAt;
  }

  nowMs(baseNowMs: number): number {
    return Math.round(baseNowMs) + this.offset;
  }

  text(): string {
    return formatTimeOffsetText(this.synced, this.offset);
  }

  isLargeOffset(): boolean {
    return this.synced && isTimeOffsetLarge(this.offset);
  }

  snapshot(): TimeSyncState {
    return { offsetMs: this.offset, synced: this.synced, syncedAtMs: this.syncedAt };
  }
}
