// 无障碍沟通页：面向聋哑人 / 听障人士与办案人员的辅助询问沟通。
// 1) 全双工实时语音对话（豆包 Seeduplex 3.0，实时上下行语音，不使用任何 TTS / 系统语音合成）：
//    麦克风 16k PCM 上行、模型 24k PCM 流式播放；实时字幕显示用户与模型文本；
// 2) 文字输入 / 常用短语 / 手语唇语词 → 作为文本送入全双工实时模型（speech_text_buffer.commit），
//    由模型直接实时语音回答，同步上屏超大字；
// 3) 超大字文本区供听障者与办案人员双方共同阅读；所有失败均如实提示，不伪造成功。
// 说明：页面仅作为 Index 全屏浮层使用（不新增路由）。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { PermissionService } from '../common/PermissionService';
import {
  duplexRealtimeVoice,
  DuplexStartResult,
  DuplexVoiceEvent
} from '../speech/DuplexRealtimeVoice';

/** 常用沟通短语：点击后大字上屏并交由全双工实时模型语音回答 */
const QUICK_PHRASES: string[] = [
  '请出示身份证件',
  '我需要手语翻译',
  '我要报案',
  '请慢一点',
  '请写字',
  '谢谢',
  '需要帮助',
  '我已理解'
];

/** 手语 / 唇语常用词：点击后仅上屏大字（不强制语音） */
const SIGN_WORDS: string[] = [
  '帮助', '是', '不是', '谢谢', '需要', '报案', '身份证', '慢一点', '翻译', '已理解'
];

const DEFAULT_BIG_TEXT: string = '请点击下方常用短语，或输入文字后点击「发送并语音回答」；也可开启「实时语音对话」直接说话。';

@Component
export struct AccessibilityPage {
  /** 关闭回调：由 Index 浮层传入（返回首页） */
  onClose: () => void = (): void => {};

  @State private bigText: string = DEFAULT_BIG_TEXT;
  @State private inputText: string = '';
  @State private signInput: string = '';
  @State private voiceStatus: string = '实时语音：未开启';
  @State private voiceRunning: boolean = false;
  @State private voiceBusy: boolean = false;
  @State private voiceError: string = '';
  @State private userFinal: string = '';
  @State private userPartial: string = '';
  @State private aiFinal: string = '';
  @State private aiPartial: string = '';

  private disposed: boolean = false;

  aboutToAppear(): void {
    this.disposed = false;
    duplexRealtimeVoice.onEvent((ev: DuplexVoiceEvent): void => {
      this.handleVoiceEvent(ev);
    });
  }

  aboutToDisappear(): void {
    this.disposed = true;
    duplexRealtimeVoice.onEvent(null);
    duplexRealtimeVoice.stop().catch((e: Object): void => {
      console.error(`[Accessibility] voice stop: ${JSON.stringify(e)}`);
    });
    this.voiceRunning = false;
    this.voiceBusy = false;
  }

  /** 大字上屏（超长文本自动缩小字号，避免溢出） */
  private showBig(text: string): void {
    const t: string = text.trim();
    if (t.length === 0) {
      return;
    }
    this.bigText = t;
  }

  private bigFontSize(): number {
    const len: number = this.bigText.length;
    if (len <= 12) {
      return 44;
    }
    if (len <= 24) {
      return 34;
    }
    if (len <= 48) {
      return 26;
    }
    return 20;
  }

  private statusIsError(): boolean {
    return this.voiceStatus.indexOf('失败') >= 0 || this.voiceStatus.indexOf('错误') >= 0
      || this.voiceStatus.indexOf('未授权') >= 0 || this.voiceStatus.indexOf('不可用') >= 0;
  }

  private userLine(): string {
    if (this.userFinal.length > 0 && this.userPartial.length > 0) {
      return this.userFinal + '\n' + this.userPartial;
    }
    if (this.userPartial.length > 0) {
      return this.userPartial;
    }
    if (this.userFinal.length > 0) {
      return this.userFinal;
    }
    return '用户说话内容将实时显示在这里。';
  }

  private aiLine(): string {
    if (this.aiFinal.length > 0 && this.aiPartial.length > 0) {
      return this.aiFinal + '\n' + this.aiPartial;
    }
    if (this.aiPartial.length > 0) {
      return this.aiPartial;
    }
    if (this.aiFinal.length > 0) {
      return this.aiFinal;
    }
    return '模型语音回答的字幕将实时显示在这里。';
  }

  /* ================= 全双工实时语音（豆包 Seeduplex 3.0，无 TTS） ================= */

  private handleVoiceEvent(ev: DuplexVoiceEvent): void {
    if (this.disposed) {
      return;
    }
    if (ev.type === 'status') {
      if (ev.text.length > 0) {
        this.voiceStatus = ev.text;
      }
      return;
    }
    if (ev.type === 'user') {
      if (ev.final) {
        const t: string = ev.text.trim();
        if (t.length > 0) {
          this.userFinal = this.userFinal.length > 0 ? (this.userFinal + '\n' + t) : t;
          this.showBig(t);
        }
        this.userPartial = '';
      } else if (ev.text.length > 0) {
        this.userPartial = ev.text;
      }
      return;
    }
    if (ev.type === 'assistant') {
      if (ev.final) {
        this.aiPartial += ev.text;
        const t: string = this.aiPartial.trim();
        if (t.length > 0) {
          this.aiFinal = this.aiFinal.length > 0 ? (this.aiFinal + '\n' + t) : t;
          this.showBig(t);
        }
        this.aiPartial = '';
      } else if (ev.text.length > 0) {
        this.aiPartial += ev.text;
      }
      return;
    }
    if (ev.type === 'error') {
      this.voiceError = ev.text;
      this.voiceStatus = '实时语音：发生错误';
      return;
    }
    if (ev.type === 'ended') {
      this.voiceRunning = false;
      this.voiceBusy = false;
      this.voiceStatus = ev.text.length > 0 ? ev.text : '实时语音：已结束';
      this.userPartial = '';
      this.aiPartial = '';
    }
  }

  /** 确保全双工实时会话已启动（先申请麦克风权限，再连接豆包全双工） */
  private async ensureVoiceStarted(): Promise<boolean> {
    if (this.voiceRunning && duplexRealtimeVoice.isActive()) {
      return true;
    }
    if (this.voiceBusy) {
      return false;
    }
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    const micOk: boolean = await PermissionService.microphone(ctx);
    if (this.disposed) {
      return false;
    }
    if (!micOk) {
      this.voiceStatus = '实时语音：麦克风权限未授权';
      this.voiceError = '麦克风权限未授权（请到 设置 → 应用 → 闻简 → 权限 开启）';
      promptAction.showToast({ message: '麦克风未授权，无法开启实时语音' });
      return false;
    }
    this.voiceBusy = true;
    this.voiceError = '';
    this.voiceStatus = '实时语音：正在连接豆包全双工…';
    const r: DuplexStartResult = await duplexRealtimeVoice.start();
    this.voiceBusy = false;
    if (this.disposed) {
      return false;
    }
    if (!r.ok) {
      this.voiceRunning = false;
      this.voiceStatus = '实时语音：启动失败';
      this.voiceError = r.error;
      promptAction.showToast({ message: r.error });
      return false;
    }
    this.voiceRunning = true;
    this.voiceStatus = '实时语音中 · 直接说话即可';
    if (r.warning.length > 0) {
      this.voiceError = r.warning;
    }
    return true;
  }

  private async toggleVoice(): Promise<void> {
    if (this.voiceRunning) {
      this.voiceBusy = true;
      await duplexRealtimeVoice.stop();
      this.voiceBusy = false;
      if (this.disposed) {
        return;
      }
      this.voiceRunning = false;
      this.voiceStatus = '实时语音：已结束';
      this.voiceError = '';
      this.userPartial = '';
      this.aiPartial = '';
      return;
    }
    await this.ensureVoiceStarted();
  }

  /** 把文字送入全双工实时模型，由模型直接实时语音回答（不是 TTS） */
  private async speakText(text: string): Promise<void> {
    const clean: string = text.trim();
    if (clean.length === 0) {
      promptAction.showToast({ message: '请先输入或选择要发送的文字' });
      return;
    }
    if (this.disposed) {
      return;
    }
    const started: boolean = await this.ensureVoiceStarted();
    if (!started || this.disposed) {
      return;
    }
    this.voiceBusy = true;
    const r: DuplexStartResult = await duplexRealtimeVoice.commitText(clean);
    this.voiceBusy = false;
    if (this.disposed) {
      return;
    }
    if (!r.ok) {
      this.voiceError = r.error;
      this.voiceStatus = '实时语音：发送失败';
      promptAction.showToast({ message: r.error });
      return;
    }
    this.voiceError = '';
    this.voiceStatus = '正在语音回答…';
  }

  /** 发送输入框文字并上屏大字 */
  private async speakInput(): Promise<void> {
    const t: string = this.inputText.trim();
    if (t.length === 0) {
      promptAction.showToast({ message: '请先输入要发送的文字' });
      return;
    }
    this.showBig(t);
    await this.speakText(t);
  }

  /** 常用短语：上屏大字 + 实时语音回答 */
  private async speakPhrase(phrase: string): Promise<void> {
    this.showBig(phrase);
    await this.speakText(phrase);
  }

  private clearAll(): void {
    this.inputText = '';
    this.signInput = '';
    this.userFinal = '';
    this.userPartial = '';
    this.aiFinal = '';
    this.aiPartial = '';
    this.voiceError = '';
    this.bigText = DEFAULT_BIG_TEXT;
  }

  /* ================= UI ================= */

  build() {
    Column({ space: 10 }) {
      // 顶部栏
      Row({ space: 10 }) {
        Button('返回')
          .fontSize(13)
          .height(34)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor('rgba(255,255,255,0.8)')
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .borderRadius(12)
          .onClick((): void => {
            this.onClose();
          })
        Column({ space: 1 }) {
          Text('无障碍沟通')
            .fontSize(22)
            .fontWeight(FontWeight.Bold)
            .fontColor(Theme.TEXT_PRIMARY)
          Text('全双工实时语音对话 · 实时字幕 · 常用短语大字上屏（辅助沟通，重要事项请人工确认）')
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)
      }
      .width('100%')
      .padding({ top: 8 })

      Scroll() {
        Column({ space: 12 }) {
          // 超大字幕显示区（双方共同阅读）
          Column({ space: 6 }) {
            Row() {
              Text('大字显示区')
                .fontSize(11)
                .fontColor(Theme.TEXT_SECONDARY)
              Blank()
              Text(this.voiceStatus)
                .fontSize(10)
                .fontColor(this.statusIsError() ? Theme.ERROR : Theme.TEXT_SECONDARY)
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
                .layoutWeight(1)
                .textAlign(TextAlign.End)
            }
            .width('100%')

            Text(this.bigText)
              .fontSize(this.bigFontSize())
              .fontWeight(FontWeight.Bold)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
              .textAlign(TextAlign.Center)
              .lineHeight(this.bigFontSize() + 12)
              .padding({ top: 16, bottom: 16, left: 6, right: 6 })
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_STRONG)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .shadow({ radius: 18, color: Theme.SHADOW, offsetY: 6 })

          // 全双工实时语音对话（豆包 Seeduplex，非 TTS）
          Column({ space: 8 }) {
            Text('实时语音对话（全双工）')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')

            Row({ space: 8 }) {
              Button(this.voiceRunning ? '结束实时语音对话' : (this.voiceBusy ? '连接中…' : '开始实时语音对话'))
                .fontSize(14)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(this.voiceRunning ? Theme.ERROR : Theme.ENERGY_CYAN)
                .borderRadius(14)
                .height(40)
                .onClick((): void => {
                  this.toggleVoice();
                })
              Text(this.voiceStatus)
                .fontSize(11)
                .fontColor(this.statusIsError() ? Theme.ERROR : Theme.TEXT_SECONDARY)
                .layoutWeight(1)
                .maxLines(2)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
            }
            .width('100%')

            if (this.voiceError.length > 0) {
              Text(this.voiceError)
                .fontSize(12)
                .fontColor(Theme.ERROR)
                .width('100%')
            }

            Text('用户字幕')
              .fontSize(11)
              .fontColor(Theme.TEXT_SECONDARY)
              .width('100%')
            Text(this.userLine())
              .fontSize(16)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.userFinal.length > 0 || this.userPartial.length > 0
                ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
              .width('100%')
              .padding(10)
              .backgroundColor('#FFFFFF')
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })

            Text('模型字幕')
              .fontSize(11)
              .fontColor(Theme.TEXT_SECONDARY)
              .width('100%')
            Text(this.aiLine())
              .fontSize(18)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.aiFinal.length > 0 || this.aiPartial.length > 0
                ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
              .width('100%')
              .padding(10)
              .backgroundColor('#FFFFFF')
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })

            Text('全双工实时语音由豆包实时模型直接语音应答（不使用系统 TTS）；需配置豆包 API Key 并授予麦克风权限，说话或输入文字均可。')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 文字输入 → 实时语音回答
          Column({ space: 8 }) {
            Text('文字输入 → 实时语音回答')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
            TextArea({ placeholder: '输入想说的话，例如：请出示您的身份证件', text: this.inputText })
              .fontSize(16)
              .height(74)
              .backgroundColor('#FFFFFF')
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .onChange((value: string): void => {
                this.inputText = value;
              })
            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
              Button(this.voiceBusy ? '处理中…' : '发送并语音回答')
                .fontSize(14)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(Theme.QUANTUM_BLUE)
                .borderRadius(14)
                .height(40)
                .margin({ right: 8, bottom: 8 })
                .onClick((): void => {
                  this.speakInput();
                })
              Button('仅上屏大字')
                .fontSize(14)
                .fontColor(Theme.TEXT_PRIMARY)
                .backgroundColor('#FFFFFF')
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .borderRadius(14)
                .height(40)
                .margin({ right: 8, bottom: 8 })
                .onClick((): void => {
                  const t: string = this.inputText.trim();
                  if (t.length === 0) {
                    promptAction.showToast({ message: '请先输入文字' });
                    return;
                  }
                  this.showBig(t);
                })
              Button('清空')
                .fontSize(14)
                .fontColor(Theme.TEXT_SECONDARY)
                .backgroundColor('#FFFFFF')
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .borderRadius(14)
                .height(40)
                .margin({ right: 8, bottom: 8 })
                .onClick((): void => {
                  this.clearAll();
                })
            }
            .width('100%')
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 常用短语快捷发送
          Column({ space: 6 }) {
            Text('常用短语（点击即发送并实时语音回答，同时上屏大字）')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
              ForEach(QUICK_PHRASES, (phrase: string) => {
                Button(phrase)
                  .fontSize(15)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .backgroundColor('#FFFFFF')
                  .border({ width: 1, color: Theme.GLASS_BORDER })
                  .borderRadius(16)
                  .height(42)
                  .margin({ right: 8, bottom: 8 })
                  .onClick((): void => {
                    this.speakPhrase(phrase);
                  })
              }, (phrase: string) => phrase)
            }
            .width('100%')
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 手语 / 唇语词上屏区
          Column({ space: 8 }) {
            Text('手语 / 唇语词上屏区')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
            TextInput({ placeholder: '输入手语/唇语词或短语，例如：我需要手语翻译', text: this.signInput })
              .fontSize(16)
              .height(44)
              .backgroundColor('#FFFFFF')
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .onChange((value: string): void => {
                this.signInput = value;
              })
            Row({ space: 8 }) {
              Button('上屏大字')
                .fontSize(14)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(Theme.ACCENT_PURPLE)
                .borderRadius(14)
                .height(40)
                .onClick((): void => {
                  const t: string = this.signInput.trim();
                  if (t.length === 0) {
                    promptAction.showToast({ message: '请先输入手语/唇语词或短语' });
                    return;
                  }
                  this.showBig(t);
                })
              Button('上屏并语音回答')
                .fontSize(14)
                .fontColor(Theme.TEXT_PRIMARY)
                .backgroundColor('#FFFFFF')
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .borderRadius(14)
                .height(40)
                .onClick((): void => {
                  const t: string = this.signInput.trim();
                  if (t.length === 0) {
                    promptAction.showToast({ message: '请先输入手语/唇语词或短语' });
                    return;
                  }
                  this.showBig(t);
                  this.speakText(t);
                })
            }
            .width('100%')

            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
              ForEach(SIGN_WORDS, (word: string) => {
                Button(word)
                  .fontSize(15)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .backgroundColor('#FFFFFF')
                  .border({ width: 1, color: 'rgba(124,92,255,0.35)' })
                  .borderRadius(16)
                  .height(40)
                  .margin({ right: 8, bottom: 8 })
                  .onClick((): void => {
                    this.showBig(word);
                  })
              }, (word: string) => word)
            }
            .width('100%')
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }
        .width('100%')
        .padding({ bottom: 18 })
      }
      .layoutWeight(1)
      .scrollBar(BarState.Auto)
    }
    .width('100%')
    .height('100%')
    .padding({ left: 14, right: 14, top: 10, bottom: 10 })
    .backgroundColor(Theme.BG_DEEP)
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
  }
}
