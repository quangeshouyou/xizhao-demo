// 节流工具：partial 回调 150ms 节流后再推 UI，避免主线程过载。

export class Throttler {
  private lastTime: number = 0;
  private timer: number = -1;
  private readonly intervalMs: number;
  private pending: (() => void) | null = null;

  constructor(intervalMs: number) {
    this.intervalMs = intervalMs;
  }

  run(fn: () => void): void {
    const now: number = Date.now();
    const elapsed: number = now - this.lastTime;
    if (elapsed >= this.intervalMs) {
      this.lastTime = now;
      fn();
      return;
    }
    this.pending = fn;
    if (this.timer === -1) {
      this.timer = setTimeout(() => {
        this.timer = -1;
        this.lastTime = Date.now();
        if (this.pending !== null) {
          const task = this.pending;
          this.pending = null;
          task();
        }
      }, this.intervalMs - elapsed);
    }
  }

  cancel(): void {
    if (this.timer !== -1) {
      clearTimeout(this.timer);
      this.timer = -1;
    }
    this.pending = null;
  }
}

/** 稳定唯一 ID 生成（时间 + 计数） */
let idCounter: number = 0;
export class IdUtil {
  static next(prefix: string): string {
    idCounter += 1;
    return `${prefix}_${Date.now().toString(36)}_${idCounter.toString(36)}`;
  }
}
