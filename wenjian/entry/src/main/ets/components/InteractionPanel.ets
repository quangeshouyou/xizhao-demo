// 交互面板：会议期间用文字 / 语音 / 快捷指令实时修改纪要与思维图。
// 语音输入走豆包 API（由 SpeechAdapter 统一选择后端）；会议录音中建议先暂停再语音输入。
import { common } from '@kit.AbilityKit';
import { agentBus } from '../agents/AgentBus';
import { meetingContext } from '../agents/MeetingContext';
import { agentRepo } from '../agent/AgentRepository';
import { Theme } from '../theme/Theme';
import { SpeechAdapter } from '../speech/SpeechAdapter';
import { micCapturer } from '../speech/MicCapturer';
import { eventBus, Topics } from '../common/EventBus';
import { ensureBuiltinCommands } from '../command/CommandActions';
import { PermSource } from '../command/CommandPermissions';
import { intentFlow, FlowOutcome } from '../command/IntentFlow';
import { intentPageState, IntentRequestContext } from '../command/IntentClient';

class Turn {
  q: string;
  a: string;
  pending: boolean;
  isCmd: boolean;

  constructor(q: string, a: string, pending: boolean, isCmd: boolean = false) {
    this.q = q;
    this.a = a;
    this.pending = pending;
    this.isCmd = isCmd;
  }
}

@Component
export struct InteractionPanel {
  /** 内嵌模式：去掉独立卡片外观，融入实时字幕面板底部 */
  @Prop inline: boolean = false;
  @State private input: string = '';
  @State private voiceActive: boolean = false;
  @State private status: string = '';
  @State private turns: Turn[] = [];

  private quick: string[] = ['谁负责什么？', '有哪些决议？', '搜索：预算', '补充要点：'];
  /** 独立语音会话：绝不覆盖会议全局 SpeechAdapter 的回调 */
  private voiceSession: SpeechAdapter | null = null;
  private voiceOwnsMic: boolean = false;

  private answerSub: (p: Record<string, Object>) => void = (p): void => {
    const resp: string = (p['response'] as string) ?? '';
    if (this.turns.length === 0) {
      return;
    }
    const list: Turn[] = this.turns.slice();
    for (let i: number = list.length - 1; i >= 0; i--) {
      if (list[i].pending) {
        list[i] = new Turn(list[i].q, resp.length > 0 ? resp : '已处理', false);
        break;
      }
    }
    this.turns = list;
    if (resp.length > 0) {
      this.status = resp.substring(0, 40);
    }
  };

  aboutToAppear(): void {
    ensureBuiltinCommands();
    eventBus.on(Topics.INTERACTION_APPLIED, this.answerSub);
    // 预加载桌面犀照地址/令牌配置，避免首次提交拿到默认配置
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      agentRepo.ensureInit(ctx).catch((e: Object): void => {
        console.error(`[Interaction] agent init: ${JSON.stringify(e)}`);
      });
    } catch (e) { /* ignore */ }
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.INTERACTION_APPLIED, this.answerSub);
    this.releaseVoice();
  }

  build() {
    Column() {
      if (this.inline) {
        Row({ space: 6 }) {
          Divider()
            .strokeWidth(1)
            .color(Theme.GLASS_BORDER)
            .layoutWeight(1)
          Text('问犀照 · 指令 / 问答')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
          Divider()
            .strokeWidth(1)
            .color(Theme.GLASS_BORDER)
            .layoutWeight(1)
        }
        .width('100%')
        .margin({ bottom: 8 })
      } else {
        Text('指令 / 问答')
          .fontSize(14)
          .fontColor(Theme.TEXT_SECONDARY)
          .margin({ bottom: 8 })
      }

      if (this.turns.length > 0) {
        Column({ space: 6 }) {
          ForEach(this.turns.slice(-2), (t: Turn, i: number) => {
            Column({ space: 3 }) {
              Row({ space: 5 }) {
                if (t.isCmd) {
                  Text('指令')
                    .fontSize(9)
                    .fontColor(Theme.ENERGY_CYAN)
                    .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                    .backgroundColor('rgba(6,182,212,0.12)')
                    .borderRadius(6)
                }
                Text(`你：${t.q}`)
                  .fontSize(11)
                  .fontColor(Theme.TEXT_SECONDARY)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                  .layoutWeight(1)
              }
              .width('100%')
              Text(t.a)
                .fontSize(11)
                .fontColor(t.pending ? Theme.TEXT_TERTIARY : (t.isCmd ? Theme.TEXT_PRIMARY : Theme.TEXT_PRIMARY))
                .lineHeight(16)
                .maxLines(3)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
                .width('100%')
            }
            .padding(8)
            .width('100%')
            .backgroundColor(t.isCmd ? 'rgba(6,182,212,0.06)' : 'rgba(15,23,42,0.03)')
            .borderRadius(10)
            .border({ width: t.isCmd ? 1 : 0, color: t.isCmd ? 'rgba(6,182,212,0.25)' : Color.Transparent })
          }, (t: Turn, i: number) => `${i}_${t.pending}`)
        }
        .width('100%')
        .margin({ bottom: 8 })
      }

      // 快捷指令：自动换行，避免窄屏横向截断
      Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
        ForEach(this.quick, (q: string) => {
          Text(q)
            .fontSize(12)
            .fontColor(Theme.ENERGY_CYAN)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .padding({ left: 10, right: 10, top: 5, bottom: 5 })
            .margin({ right: 6, bottom: 6 })
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(12)
            .onClick((): void => { this.input = q; })
        }, (q: string) => q)
      }
      .width('100%')

      Row({ space: 8 }) {
        TextInput({ placeholder: '问会议 / 搜索发言 / 补充要点…', text: this.input })
          .fontSize(14)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor(Theme.GLASS_CARD)
          .layoutWeight(1)
          .onChange((v: string): void => { this.input = v; })
          .onSubmit((): void => { void this.submit(this.input, 'text'); })

        Button(this.voiceActive ? '停止' : '语音')
          .fontSize(13)
          .backgroundColor(this.voiceActive ? Theme.ERROR : Theme.GLASS_CARD)
          .onClick((): void => { this.toggleVoice(); })

        Button('发送')
          .fontSize(13)
          .backgroundColor(Theme.QUANTUM_BLUE)
          .onClick((): void => { void this.submit(this.input, 'text'); })
      }
      .width('100%')
      .margin({ top: 10 })

      if (this.status.length > 0) {
        Text(this.status)
          .fontSize(12)
          .fontColor(Theme.SUCCESS)
          .margin({ top: 6 })
      }
    }
    .padding(this.inline ? { top: 4, bottom: 2 } : 14)
    .backgroundColor(this.inline ? Color.Transparent : Theme.GLASS_CARD)
    .borderRadius(this.inline ? 0 : 18)
    .border({ width: this.inline ? 0 : 1, color: Theme.GLASS_BORDER })
  }

  private finishPendingTurn(reply: string, isCmd: boolean): void {
    const list: Turn[] = this.turns.slice();
    for (let i: number = list.length - 1; i >= 0; i--) {
      if (list[i].pending) {
        list[i] = new Turn(list[i].q, reply.length > 0 ? reply : '已处理', false, isCmd);
        break;
      }
    }
    this.turns = list;
  }

  private async submit(text: string, source: string): Promise<void> {
    const trimmed: string = text.trim();
    if (trimmed.length === 0) {
      return;
    }
    ensureBuiltinCommands();
    const src: PermSource = source === 'voice' ? 'voice' : 'text';
    // 确保桌面犀照配置（地址/令牌）已从 preferences 加载
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
    } catch (e) { /* 使用当前内存配置 */ }
    this.input = '';
    this.turns = this.turns.concat([new Turn(trimmed, '处理中…', true)]).slice(-4);
    this.status = '语义解析中…';
    const reqCtx: IntentRequestContext = {
      page: intentPageState.getPage(),
      caseId: meetingContext.caseId
    };
    let outcome: FlowOutcome;
    try {
      outcome = await intentFlow.submit(trimmed, src, reqCtx);
    } catch (e) {
      const msg: string = (e instanceof Error) ? e.message : JSON.stringify(e);
      this.finishPendingTurn(`处理失败：${msg}`, false);
      this.status = `处理失败：${msg}`;
      return;
    }
    if (outcome.toAI) {
      // 桌面判定为问答/闲聊或语义服务不可用且本地未命中：交给原 AI 对话链路（仅触发一次）
      const msg = agentBus.createMessage('ui', 'intent', 'intent.parse', {
        text: trimmed, source: source
      });
      this.status = `已提交：${trimmed.substring(0, 16)}`;
      agentBus.dispatch(msg).catch((e: Object): void => {
        const errText: string = (e instanceof Error) ? e.message : JSON.stringify(e);
        this.finishPendingTurn(`提交失败：${errText}`, false);
        this.status = `提交失败：${errText}`;
      });
      return;
    }
    const reply: string = outcome.reply.length > 0 ? outcome.reply : '已处理';
    this.finishPendingTurn(reply, outcome.isCmd);
    this.status = reply.substring(0, 40);
  }

  private releaseVoice(): void {
    const session: SpeechAdapter | null = this.voiceSession;
    this.voiceSession = null;
    if (session !== null) {
      session.stop().catch((e: Object): void => {
        console.error(`[Interaction] voice stop: ${JSON.stringify(e)}`);
      });
    }
    if (this.voiceOwnsMic) {
      this.voiceOwnsMic = false;
      micCapturer.stop().catch((e: Object): void => {
        console.error(`[Interaction] mic stop: ${JSON.stringify(e)}`);
      });
    }
    this.voiceActive = false;
  }

  private async toggleVoice(): Promise<void> {
    if (this.voiceActive) {
      this.releaseVoice();
      this.status = '语音输入已停止';
      return;
    }
    this.status = '正在准备语音…';
    const session: SpeechAdapter = SpeechAdapter.createIsolatedSession();
    this.voiceSession = session;
    this.voiceActive = true;
    try {
      await session.prepare({
        onPartial: (text: string): void => {
          if (this.voiceActive) {
            this.input = text;
          }
        },
        onFinal: (ev): void => {
          this.releaseVoice();
          void this.submit(ev.text, 'voice');
        },
        onVad: (): void => {},
        onError: (code: number, message: string): void => {
          this.releaseVoice();
          this.status = `语音错误 ${code}: ${message}`;
        },
        onBackend: (backend: string): void => { this.status = `语音后端：${backend}`; }
      });
      // 云端 ASR 需要外部麦克风：会议录音已占用麦克风时不得抢占，提示改用文字
      if (session.needsExternalMic()) {
        if (micCapturer.isRunning()) {
          this.releaseVoice();
          this.status = '录音进行中，请改用文字输入或先结束会议';
          return;
        }
        await micCapturer.start((buf: ArrayBuffer): void => {
          const active: SpeechAdapter | null = this.voiceSession;
          if (active !== null) {
            active.writeAudio(buf);
          }
        });
        this.voiceOwnsMic = true;
      }
      await session.start();
      if (this.voiceActive) {
        this.status = '正在聆听…';
      }
    } catch (e) {
      this.releaseVoice();
      this.status = `语音启动失败：${JSON.stringify(e)}`;
    }
  }
}
