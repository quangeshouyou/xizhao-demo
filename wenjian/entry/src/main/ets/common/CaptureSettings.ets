// 现场采集增强设置（preferences yixiang_capture）：
// - 省电/低端机模式：auto/on/off（auto 依据 deviceInfo.performanceClass 自动建议），
//   影响 CaptureService 质量分析降采样、JPEG 重编码质量与扫描页刷新频率；
// - 上传前剥离图片 EXIF/GPS（默认开）：上传图片时重新编码为无元数据 JPEG 副本。
import { preferences } from '@kit.ArkData';
import { deviceInfo } from '@kit.BasicServicesKit';
import { eventBus, Topics } from './EventBus';
import {
  PerfProfile,
  devicePerfSuggestion,
  normalizePerfChoice,
  perfProfile,
  resolveLowMode
} from '../scan/CaptureMultiPure';

const STORE_NAME: string = 'yixiang_capture';
const KEY_PERF_CHOICE: string = 'perf_low_mode_choice';
const KEY_EXIF_STRIP: string = 'exif_strip_enabled';

export class CaptureSettings {
  private store: preferences.Preferences | null = null;
  private initializing: Promise<void> | null = null;
  private ready: boolean = false;
  private perfChoice: string = 'auto';
  private exifStrip: boolean = true;
  private devicePerfClass: string = 'unknown';
  private deviceMemMb: number = 0;
  private deviceSuggestion: string = '';

  async ensureInit(context: Context): Promise<void> {
    if (this.ready) {
      return;
    }
    if (this.initializing !== null) {
      await this.initializing;
      return;
    }
    this.initializing = this.doInit(context);
    try {
      await this.initializing;
    } finally {
      this.initializing = null;
    }
  }

  private async doInit(context: Context): Promise<void> {
    try {
      const store: preferences.Preferences = await preferences.getPreferences(context, STORE_NAME);
      this.store = store;
      const c: string = await store.get(KEY_PERF_CHOICE, 'auto') as string;
      this.perfChoice = normalizePerfChoice(c);
      const e: boolean = await store.get(KEY_EXIF_STRIP, true) as boolean;
      this.exifStrip = e;
    } catch (e) {
      console.error(`[CaptureSettings] init prefs failed: ${JSON.stringify(e)}`);
    }
    this.detectDevice();
    this.ready = true;
  }

  private detectDevice(): void {
    let perfClass: string = 'unknown';
    try {
      const n: number = deviceInfo.performanceClass as number;
      if (n === deviceInfo.PerformanceClassLevel.CLASS_LEVEL_LOW) {
        perfClass = 'low';
      } else if (n === deviceInfo.PerformanceClassLevel.CLASS_LEVEL_MEDIUM) {
        perfClass = 'medium';
      } else if (n === deviceInfo.PerformanceClassLevel.CLASS_LEVEL_HIGH) {
        perfClass = 'high';
      }
    } catch (e) {
      perfClass = 'unknown';
    }
    this.devicePerfClass = perfClass;
    this.deviceMemMb = 0;
    const sug: Record<string, Object> = devicePerfSuggestion(this.devicePerfClass, this.deviceMemMb);
    const reason: Object | undefined = sug['reason'];
    this.deviceSuggestion = typeof reason === 'string' ? reason as string : '';
  }

  isReady(): boolean {
    return this.ready;
  }

  getPerfChoice(): string {
    return this.perfChoice;
  }

  /** 是否处于省电/低端机模式（auto 时按设备性能等级） */
  isLowMode(): boolean {
    if (!this.ready) {
      // 未初始化时按设备性能等级即时判断（不读写磁盘）
      try {
        if (deviceInfo.performanceClass === deviceInfo.PerformanceClassLevel.CLASS_LEVEL_LOW) {
          return true;
        }
      } catch (e) { /* ignore */ }
      return false;
    }
    return resolveLowMode(this.perfChoice, this.devicePerfClass, this.deviceMemMb);
  }

  profile(): PerfProfile {
    return perfProfile(this.isLowMode());
  }

  getDeviceTier(): string {
    return this.devicePerfClass;
  }

  getDeviceSuggestion(): string {
    return this.deviceSuggestion;
  }

  getPerfStateText(): string {
    const g: PerfProfile = this.profile();
    const choiceText: string = this.perfChoice === 'on' ? '手动开启' : (this.perfChoice === 'off' ? '手动关闭' : '自动');
    return `${g.label}（${choiceText}；设备等级 ${this.devicePerfClass}${this.deviceMemMb > 0 ? '，内存约 ' + this.deviceMemMb + 'MB' : ''}）`;
  }

  async setPerfChoice(choice: string): Promise<void> {
    const c: string = normalizePerfChoice(choice);
    this.perfChoice = c;
    if (this.store !== null) {
      try {
        await this.store.put(KEY_PERF_CHOICE, c);
        await this.store.flush();
      } catch (e) {
        console.error(`[CaptureSettings] save perf choice failed: ${JSON.stringify(e)}`);
      }
    }
    eventBus.emit(Topics.CAPTURE_SETTINGS_CHANGED, { 'perf_choice': c, 'low_mode': this.isLowMode() });
  }

  /** 把开关映射为 on/off（手动切换；auto 仅作初始建议） */
  async setLowModeEnabled(on: boolean): Promise<void> {
    await this.setPerfChoice(on ? 'on' : 'off');
  }

  isExifStripEnabled(): boolean {
    return this.exifStrip;
  }

  async setExifStripEnabled(on: boolean): Promise<void> {
    this.exifStrip = on;
    if (this.store !== null) {
      try {
        await this.store.put(KEY_EXIF_STRIP, on);
        await this.store.flush();
      } catch (e) {
        console.error(`[CaptureSettings] save exif strip failed: ${JSON.stringify(e)}`);
      }
    }
    eventBus.emit(Topics.CAPTURE_SETTINGS_CHANGED, { 'exif_strip': on });
  }
}

export const captureSettings: CaptureSettings = new CaptureSettings();
