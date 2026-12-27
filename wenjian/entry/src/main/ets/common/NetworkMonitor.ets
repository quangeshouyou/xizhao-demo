// 网络可用性监听（NetworkKit）：为语音弱网降级与离线队列提供统一的在线状态。
// 状态变化通过 eventBus Topics.NETWORK_STATE 广播（{ online: boolean }），并支持本地监听器。
import { connection } from '@kit.NetworkKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { eventBus, Topics } from './EventBus';

export class NetworkMonitor {
  private static instance: NetworkMonitor = new NetworkMonitor();

  private online: boolean = true;
  private probed: boolean = false;
  private started: boolean = false;
  private conn: connection.NetConnection | null = null;
  private lostTimer: number = -1;
  private listeners: Array<(online: boolean) => void> = [];

  static getInstance(): NetworkMonitor {
    return NetworkMonitor.instance;
  }

  isOnline(): boolean {
    if (!this.probed) {
      this.probe();
    }
    return this.online;
  }

  private probe(): void {
    this.probed = true;
    try {
      this.online = connection.hasDefaultNetSync();
    } catch (e) {
      // 无权限/系统异常时保持乐观默认，避免误降级
      console.warn(`[NetworkMonitor] hasDefaultNetSync failed: ${JSON.stringify(e)}`);
    }
  }

  addListener(fn: (online: boolean) => void): void {
    if (this.listeners.indexOf(fn) < 0) {
      this.listeners.push(fn);
    }
  }

  removeListener(fn: (online: boolean) => void): void {
    this.listeners = this.listeners.filter((l: (online: boolean) => void): boolean => l !== fn);
  }

  /** 前台启动：探测初始状态并注册网络变化监听 */
  start(): void {
    if (this.started) {
      return;
    }
    this.started = true;
    this.probe();
    try {
      const conn: connection.NetConnection = connection.createNetConnection();
      this.conn = conn;
      conn.register((err: BusinessError): void => {
        if (err) {
          console.warn(`[NetworkMonitor] register err: ${JSON.stringify(err)}`);
        }
      });
      conn.on('netAvailable', (_handle: connection.NetHandle): void => {
        this.setOnline(true);
      });
      conn.on('netCapabilitiesChange', (info: connection.NetCapabilityInfo): void => {
        let hasInternet: boolean = false;
        const caps: connection.NetCap[] | undefined = info.netCap.networkCap;
        if (caps !== undefined && Array.isArray(caps)) {
          for (const cap of caps) {
            if (cap === connection.NetCap.NET_CAPABILITY_INTERNET) {
              hasInternet = true;
              break;
            }
          }
        }
        if (hasInternet) {
          this.setOnline(true);
        }
      });
      conn.on('netLost', (_handle: connection.NetHandle): void => {
        // Wi-Fi/蜂窝切换时可能先 netLost 后 netAvailable：稍等再按系统状态复核，避免误报离线
        this.scheduleRecheck();
      });
      conn.on('netUnavailable', (): void => {
        this.setOnline(false);
      });
    } catch (e) {
      console.warn(`[NetworkMonitor] start failed: ${JSON.stringify(e)}`);
      this.conn = null;
    }
  }

  stop(): void {
    if (!this.started && this.conn === null) {
      return;
    }
    this.started = false;
    if (this.lostTimer >= 0) {
      clearTimeout(this.lostTimer);
      this.lostTimer = -1;
    }
    const conn: connection.NetConnection | null = this.conn;
    this.conn = null;
    if (conn === null) {
      return;
    }
    try {
      conn.unregister((err: BusinessError): void => {
        if (err) {
          console.warn(`[NetworkMonitor] unregister err: ${JSON.stringify(err)}`);
        }
      });
    } catch (e) {
      console.warn(`[NetworkMonitor] stop failed: ${JSON.stringify(e)}`);
    }
  }

  private scheduleRecheck(): void {
    if (this.lostTimer >= 0) {
      clearTimeout(this.lostTimer);
    }
    this.lostTimer = setTimeout((): void => {
      this.lostTimer = -1;
      let nowOnline: boolean = false;
      try {
        nowOnline = connection.hasDefaultNetSync();
      } catch (e) {
        nowOnline = this.online;
      }
      this.probed = true;
      this.setOnline(nowOnline);
    }, 800);
  }

  private setOnline(next: boolean): void {
    if (next === this.online && this.probed) {
      return;
    }
    const changed: boolean = next !== this.online;
    this.online = next;
    this.probed = true;
    if (!changed) {
      return;
    }
    eventBus.emit(Topics.NETWORK_STATE, { online: next });
    for (const l of this.listeners.slice()) {
      try {
        l(next);
      } catch (e) {
        console.error(`[NetworkMonitor] listener error: ${JSON.stringify(e)}`);
      }
    }
  }
}

export const networkMonitor: NetworkMonitor = NetworkMonitor.getInstance();
