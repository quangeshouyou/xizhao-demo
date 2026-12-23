// 犀照智能提示开关持久化（preferences yixiang_ui）：
// - presence_push_enabled 默认 true（关闭后不轮询不显示）
// - presence_push_dnd 默认 false（勿扰/仅角标：只累计角标不显示横幅）
import { preferences } from '@kit.ArkData';
import { eventBus, Topics } from './EventBus';
import { PushUiSettings } from './PresenceLogic';

export const PRESENCE_UI_STORE: string = 'yixiang_ui';
export const KEY_PUSH_ENABLED: string = 'presence_push_enabled';
export const KEY_PUSH_DND: string = 'presence_push_dnd';

export class PresenceSettingsStore {
  private store: preferences.Preferences | null = null;
  private initializing: Promise<void> | null = null;
  private ready: boolean = false;
  private enabled: boolean = true;
  private dnd: boolean = false;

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
      const store: preferences.Preferences = await preferences.getPreferences(context, PRESENCE_UI_STORE);
      this.store = store;
      const e: boolean = await store.get(KEY_PUSH_ENABLED, true) as boolean;
      const d: boolean = await store.get(KEY_PUSH_DND, false) as boolean;
      this.enabled = e !== false;
      this.dnd = d === true;
    } catch (e) {
      this.enabled = true;
      this.dnd = false;
    }
    this.ready = true;
  }

  isReady(): boolean {
    return this.ready;
  }

  get(): PushUiSettings {
    return { enabled: this.enabled, dnd: this.dnd };
  }

  async setEnabled(enabled: boolean): Promise<void> {
    const next: boolean = enabled === true;
    if (next === this.enabled && this.ready) {
      return;
    }
    this.enabled = next;
    await this.persist();
    eventBus.emit(Topics.PRESENCE_SETTINGS, { enabled: this.enabled, dnd: this.dnd });
  }

  async setDnd(dnd: boolean): Promise<void> {
    const next: boolean = dnd === true;
    if (next === this.dnd && this.ready) {
      return;
    }
    this.dnd = next;
    await this.persist();
    eventBus.emit(Topics.PRESENCE_SETTINGS, { enabled: this.enabled, dnd: this.dnd });
  }

  private async persist(): Promise<void> {
    if (this.store === null) {
      return;
    }
    try {
      await this.store.put(KEY_PUSH_ENABLED, this.enabled);
      await this.store.put(KEY_PUSH_DND, this.dnd);
      await this.store.flush();
    } catch (e) {
      // 持久化失败保持内存状态，不阻塞 UI
    }
  }
}

export const presenceSettings: PresenceSettingsStore = new PresenceSettingsStore();
