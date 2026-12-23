// 实时字幕：按说话人聚合的流式排版。连续同一说话人合并为一段，不重复显示标签；
// 整体单容器自动滚动到最新内容，像流式思考一样连续展示。
import { UtteranceBlock, SpeakerIdentity } from '../data/Models';
import { Theme } from '../theme/Theme';
import { meetingContext } from '../agents/MeetingContext';
import { agentBus } from '../agents/AgentBus';
import { speechAdapter } from '../speech/SpeechAdapter';
import { eventBus, Topics } from '../common/EventBus';
import { promptAction } from '@kit.ArkUI';
import { SimpleDataSource } from '../common/SimpleDataSource';

interface TranscriptBlock {
  key: string;
  speaker: number;
  text: string;
}

const PUNCT_END: string = '。！？!?；;，,、';
// 长会议保护：只渲染最近这么多条发言的聚合结果，历史仍在 meetingContext 中可检索/导出。
// 避免会议越长、每次界面刷新都要全量重组+全量渲染导致卡顿。
const MAX_RENDER_UTTERANCES: number = 400;

@Component
export struct LiveTranscript {
  @Link @Watch('onUtterancesChanged') utterances: UtteranceBlock[];
  @Prop @Watch('onQueryChanged') query: string = '';
  @State private speakerTick: number = 0;
  @State private partialText: string = '';
  @State private editingSpeaker: number = -1;
  @State private nameDraft: string = '';
  // 聚合结果数据源：仅在发言/搜索变化时重算并通知，LazyForEach 按 key 增量复用
  private blocksDS: SimpleDataSource<TranscriptBlock> = new SimpleDataSource<TranscriptBlock>();
  @State private emptyBlocks: boolean = true;
  private scroller: Scroller = new Scroller();
  private partialTimer: number = -1;

  private speakerSub: (payload: ESObject) => void = (): void => {
    this.speakerTick += 1;
  };
  private partialSub: (p: Record<string, Object>) => void = (p): void => {
    this.partialText = (p['text'] as string) ?? '';
    if (this.partialTimer >= 0) {
      clearTimeout(this.partialTimer);
      this.partialTimer = -1;
    }
    // 3.5 秒没有新的识别片段则收起"正在识别"，避免说完后残留
    if (this.partialText.length > 0) {
      this.partialTimer = setTimeout((): void => {
        this.partialTimer = -1;
        this.partialText = '';
      }, 3500);
    }
    this.scrollToLatest();
  };

  private onUtterancesChanged(): void {
    this.rebuild();
    this.scrollToLatest();
  }

  private onQueryChanged(): void {
    this.rebuild();
    this.scrollToLatest();
  }

  /** 仅在数据/搜索变化时重算，长会议只取最近窗口，保证渲染量与刷新开销有界 */
  private rebuild(): void {
    const blocks: TranscriptBlock[] = this.blocks();
    this.blocksDS.setData(blocks);
    this.emptyBlocks = blocks.length === 0;
  }

  private scrollToLatest(): void {
    setTimeout((): void => {
      try {
        this.scroller.scrollEdge(Edge.Bottom);
      } catch (e) {
        // 容器尚未挂载时忽略
      }
    }, 60);
  }

  aboutToAppear(): void {
    eventBus.on(Topics.SPEAKER_CHANGE, this.speakerSub);
    eventBus.on(Topics.ASR_PARTIAL, this.partialSub);
    this.rebuild();
    this.scrollToLatest();
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.SPEAKER_CHANGE, this.speakerSub);
    eventBus.off(Topics.ASR_PARTIAL, this.partialSub);
    if (this.partialTimer >= 0) {
      clearTimeout(this.partialTimer);
      this.partialTimer = -1;
    }
  }

  private source(): UtteranceBlock[] {
    const all: UtteranceBlock[] = this.utterances;
    if (all.length === 0) {
      return all;
    }
    let base: UtteranceBlock[] = all;
    const q: string = this.query.trim();
    if (q.length > 0) {
      base = all.filter((u: UtteranceBlock) => u.displayText.indexOf(q) >= 0);
    }
    // 只保留尾部窗口，历史仍在共享上下文，可被检索与导出
    return base.length > MAX_RENDER_UTTERANCES
      ? base.slice(base.length - MAX_RENDER_UTTERANCES)
      : base;
  }

  /** 连续同一说话人聚合为一段，智能拼接标点 */
  private blocks(): TranscriptBlock[] {
    const src: UtteranceBlock[] = this.source();
    const out: TranscriptBlock[] = [];
    let cur: TranscriptBlock | null = null;
    for (const u of src) {
      const text: string = (u.displayText ?? '').trim();
      if (text.length === 0) {
        continue;
      }
      if (cur !== null && cur.speaker === u.speakerIndex) {
        cur.text = LiveTranscript.join(cur.text, text);
        cur.key = `${cur.key}|${u.utteranceId}`;
      } else {
        cur = { key: u.utteranceId, speaker: u.speakerIndex, text: text };
        out.push(cur);
      }
    }
    return out;
  }

  /** 拼接两段转写：缺少标点时用逗号衔接，避免糊成一片 */
  private static join(a: string, b: string): string {
    if (a.length === 0) {
      return b;
    }
    if (b.length === 0) {
      return a;
    }
    const last: string = a.charAt(a.length - 1);
    const head: string = b.charAt(0);
    if (PUNCT_END.indexOf(last) >= 0 || '，。！？；：'.indexOf(head) >= 0) {
      return a + b;
    }
    return `${a}，${b}`;
  }

  private nameOf(index: number): string {
    const tick = this.speakerTick;
    return meetingContext.speakerName(index);
  }

  /** 显示为「说话人N（姓名）」；未绑定则保持默认说话人标签 */
  private displayNameOf(index: number): string {
    const tick = this.speakerTick;
    const n: string = meetingContext.speakerName(index);
    if (n.indexOf('说话人') === 0) {
      return n;
    }
    return `说话人${index + 1}（${n}）`;
  }

  private nameFromIdentity(index: number): string {
    const id: SpeakerIdentity | undefined = meetingContext.speakerIdentities.get(index);
    if (id !== undefined && id.displayName.length > 0) {
      return id.displayName;
    }
    const n: string = meetingContext.speakerName(index);
    return n.indexOf('说话人') === 0 ? '' : n;
  }

  private bindSpeaker(index: number): void {
    const name: string = this.nameDraft.trim();
    if (name.length === 0) {
      promptAction.showToast({ message: '请输入真实姓名' });
      return;
    }
    const identity: SpeakerIdentity = {
      speakerIndex: index,
      displayName: name,
      confirmed: true,
      voicePrintId: `vp_${index}`,
      confidence: 1
    };
    meetingContext.speakerIdentities.set(index, identity);
    meetingContext.assignSpeaker(index, name);
    this.speakerTick += 1;
    this.editingSpeaker = -1;
    promptAction.showToast({ message: `已绑定：说话人${index + 1}（${name}）` });
  }

  private enrollVoicePrint(index: number): void {
    try {
      // 优先走 SpeechAdapter 的最近音频注册入口；无样本时也通知 voiceprint Agent
      speechAdapter.enrollCurrentSpeaker(index);
      const msg = agentBus.createMessage('ui', 'voiceprint', 'voiceprint.enroll', {
        speakerIndex: index
      });
      agentBus.dispatch(msg).catch((e: Object): void => {
        console.error(`[Transcript] voiceprint enroll dispatch: ${JSON.stringify(e)}`);
      });
      const identity: SpeakerIdentity | undefined = meetingContext.speakerIdentities.get(index);
      if (identity !== undefined) {
        identity.confirmed = true;
      }
      this.speakerTick += 1;
      promptAction.showToast({ message: `已为说话人${index + 1}注册声纹（需已采集到有效语音样本）` });
    } catch (e) {
      promptAction.showToast({ message: `声纹注册失败：${JSON.stringify(e)}` });
    }
  }

  build() {
    List({ space: 14, scroller: this.scroller }) {
      LazyForEach(this.blocksDS, (b: TranscriptBlock) => {
        ListItem() {
          Column({ space: 4 }) {
            Row({ space: 6 }) {
              Circle()
                .width(7)
                .height(7)
                .fill(Theme.speakerColor(b.speaker))
              Text(this.displayNameOf(b.speaker))
                .fontSize(13)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.speakerColor(b.speaker))
                .onClick((): void => {
                  this.editingSpeaker = b.speaker;
                  this.nameDraft = this.nameFromIdentity(b.speaker);
                })
            }
            .width('100%')

            if (this.editingSpeaker === b.speaker) {
              Column({ space: 6 }) {
                Row({ space: 6 }) {
                  TextInput({ placeholder: '输入真实姓名绑定身份', text: this.nameDraft })
                    .fontSize(13)
                    .layoutWeight(1)
                    .height(34)
                    .backgroundColor('rgba(15,23,42,0.05)')
                    .borderRadius(9)
                    .onChange((v: string): void => { this.nameDraft = v; })
                  Button('绑定')
                    .fontSize(12)
                    .height(32)
                    .type(ButtonType.Capsule)
                    .backgroundColor(Theme.QUANTUM_BLUE)
                    .fontColor('#FFFFFF')
                    .onClick((): void => { this.bindSpeaker(b.speaker); })
                }
                .width('100%')
                Row({ space: 6 }) {
                  Text('声纹注册：记录该说话人声纹，下次自动识别')
                    .fontSize(10)
                    .fontColor(Theme.TEXT_TERTIARY)
                    .layoutWeight(1)
                  Text('注册声纹')
                    .fontSize(11)
                    .fontColor(Theme.ACCENT_PURPLE)
                    .padding({ left: 9, right: 9, top: 5, bottom: 5 })
                    .backgroundColor(Theme.HALO_PURPLE)
                    .borderRadius(9)
                    .onClick((): void => { this.enrollVoicePrint(b.speaker); })
                  Text('关闭')
                    .fontSize(11)
                    .fontColor(Theme.TEXT_SECONDARY)
                    .padding({ left: 8, right: 8, top: 5, bottom: 5 })
                    .onClick((): void => { this.editingSpeaker = -1; })
                }
                .width('100%')
              }
              .width('100%')
            }

            Text(b.text)
              .fontSize(17)
              .fontColor(Theme.TEXT_PRIMARY)
              .lineHeight(27)
              .width('100%')
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)
        }
      }, (b: TranscriptBlock): string => b.key)

      // 正在识别的实时文本：流式显示在末尾
      if (this.partialText.length > 0 && this.query.trim().length === 0) {
        ListItem() {
          Column({ space: 4 }) {
            Row({ space: 6 }) {
              Circle()
                .width(7)
                .height(7)
                .fill(Theme.QUANTUM_BLUE)
                .opacity(0.85)
              Text('正在识别')
                .fontSize(13)
                .fontColor(Theme.QUANTUM_BLUE)
            }
            .width('100%')
            Text(this.partialText)
              .fontSize(17)
              .fontColor(Theme.TEXT_SECONDARY)
              .lineHeight(27)
              .width('100%')
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)
        }
      }

      if (this.emptyBlocks && this.partialText.length === 0) {
        ListItem() {
          Text(this.query.length > 0 ? '没有匹配的发言' : '还没有发言，点击开始会议')
            .fontSize(13)
            .fontColor(Theme.TEXT_SECONDARY)
            .width('100%')
            .textAlign(TextAlign.Center)
            .padding({ top: 28, bottom: 28 })
        }
      }
    }
    .width('100%')
    .height('100%')
    .padding({ left: 2, right: 2, top: 4, bottom: 12 })
    .scrollBar(BarState.Auto)
    .edgeEffect(EdgeEffect.Spring)
  }
}
