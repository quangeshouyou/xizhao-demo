// 交互权限：语音 / 文字两个来源 × 三类能力（打开/切换功能、修改设置、执行会议操作）。
// 默认全部开启；持久化到 preferences `xh_perm`，设置页与 CommandBus 共用同一实例。
import { preferences } from '@kit.ArkData';
import { eventBus, Topics } from '../common/EventBus';
import { CmdScope } from './CommandTypes';

export type PermSource = 'voice' | 'text';
export type PermAction = 'control' | 'settings' | 'meeting';

export const PERM_STORE_NAME: string = 'xh_perm';
export const PERM_KEY_VOICE_CONTROL: string = 'voice_control';
export const PERM_KEY_VOICE_SETTINGS: string = 'voice_settings';
export const PERM_KEY_VOICE_MEETING: string = 'voice_meeting';
export const PERM_KEY_TEXT_CONTROL: string = 'text_control';
export const PERM_KEY_TEXT_SETTINGS: string = 'text_settings';
export const PERM_KEY_TEXT_MEETING: string = 'text_meeting';

export function sourceLabel(source: PermSource): string {
  return source === 'voice' ? '语音' : '文字';
}

export function permissionActionLabel(action: PermAction): string {
  if (action === 'control') {
    return '打开/切换功能';
  }
  if (action === 'settings') {
    return '修改设置';
  }
  return '执行会议操作';
}

export function permActionForScope(scope: CmdScope): PermAction {
  if (scope === 'settings') {
    return 'settings';
  }
  if (scope === 'operate') {
    return 'meeting';
  }
  return 'control';
}

export class PermissionMatrix {
  voiceControl: boolean = true;
  voiceSettings: boolean = true;
  voiceMeeting: boolean = true;
  textControl: boolean = true;
  textSettings: boolean = true;
  textMeeting: boolean = true;

  copy(): PermissionMatrix {
    const m: PermissionMatrix = new PermissionMatrix();
    m.voiceControl = this.voiceControl;
    m.voiceSettings = this.voiceSettings;
    m.voiceMeeting = this.voiceMeeting;
    m.textControl = this.textControl;
    m.textSettings = this.textSettings;
    m.textMeeting = this.textMeeting;
    return m;
  }

  isAllowed(source: PermSource, action: PermAction): boolean {
    if (source === 'voice') {
      if (action === 'control') {
        return this.voiceControl;
      }
      if (action === 'settings') {
        return this.voiceSettings;
      }
      return this.voiceMeeting;
    }
    if (action === 'control') {
      return this.textControl;
    }
    if (action === 'settings') {
      return this.textSettings;
    }
    return this.textMeeting;
  }

  set(source: PermSource, action: PermAction, value: boolean): void {
    if (source === 'voice') {
      if (action === 'control') {
        this.voiceControl = value;
      } else if (action === 'settings') {
        this.voiceSettings = value;
      } else {
        this.voiceMeeting = value;
      }
      return;
    }
    if (action === 'control') {
      this.textControl = value;
    } else if (action === 'settings') {
      this.textSettings = value;
    } else {
      this.textMeeting = value;
    }
  }
}

export class CommandPermissionsImpl {
  private matrix: PermissionMatrix = new PermissionMatrix();
  private store: preferences.Preferences | null = null;
  private loadPromise: Promise<void> | null = null;

  ensure(ctx: Context): Promise<void> {
    if (this.store !== null) {
      return Promise.resolve();
    }
    if (this.loadPromise !== null) {
      return this.loadPromise;
    }
    this.loadPromise = this.doEnsure(ctx);
    return this.loadPromise;
  }

  private async doEnsure(ctx: Context): Promise<void> {
    try {
      const st: preferences.Preferences = await preferences.getPreferences(ctx, PERM_STORE_NAME);
      const m: PermissionMatrix = new PermissionMatrix();
      m.voiceControl = await st.get(PERM_KEY_VOICE_CONTROL, true) as boolean;
      m.voiceSettings = await st.get(PERM_KEY_VOICE_SETTINGS, true) as boolean;
      m.voiceMeeting = await st.get(PERM_KEY_VOICE_MEETING, true) as boolean;
      m.textControl = await st.get(PERM_KEY_TEXT_CONTROL, true) as boolean;
      m.textSettings = await st.get(PERM_KEY_TEXT_SETTINGS, true) as boolean;
      m.textMeeting = await st.get(PERM_KEY_TEXT_MEETING, true) as boolean;
      this.matrix = m;
      this.store = st;
      eventBus.emit(Topics.PERM_CHANGED, { source: 'all', action: 'all', value: true });
    } catch (e) {
      this.loadPromise = null;
      console.error(`[Perm] ensure failed: ${JSON.stringify(e)}`);
    }
  }

  isAllowed(source: PermSource, action: PermAction): boolean {
    return this.matrix.isAllowed(source, action);
  }

  snapshot(): PermissionMatrix {
    return this.matrix.copy();
  }

  /** 同步更新内存并触发持久化；供界面开关与指令执行共用 */
  set(source: PermSource, action: PermAction, value: boolean): void {
    if (this.matrix.isAllowed(source, action) === value) {
      return;
    }
    this.matrix.set(source, action, value);
    eventBus.emit(Topics.PERM_CHANGED, { source: source, action: action, value: value });
    void this.persist();
  }

  async persistNow(): Promise<void> {
    await this.persist();
  }

  private async persist(): Promise<void> {
    const st: preferences.Preferences | null = this.store;
    if (st === null) {
      return;
    }
    try {
      const m: PermissionMatrix = this.matrix;
      await st.put(PERM_KEY_VOICE_CONTROL, m.voiceControl);
      await st.put(PERM_KEY_VOICE_SETTINGS, m.voiceSettings);
      await st.put(PERM_KEY_VOICE_MEETING, m.voiceMeeting);
      await st.put(PERM_KEY_TEXT_CONTROL, m.textControl);
      await st.put(PERM_KEY_TEXT_SETTINGS, m.textSettings);
      await st.put(PERM_KEY_TEXT_MEETING, m.textMeeting);
      await st.flush();
    } catch (e) {
      console.error(`[Perm] persist failed: ${JSON.stringify(e)}`);
    }
  }
}

export const commandPermissions: CommandPermissionsImpl = new CommandPermissionsImpl();
