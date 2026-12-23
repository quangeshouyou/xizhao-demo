// 纪要卡片：结构化展示概要 / 议题 / 决议 / 待办，支持溯源高亮与待办责任人/期限/状态编辑。
import { MeetingMinutes, ActionItemDraft, DecisionItem, TopicSection } from '../data/Models';
import { Theme } from '../theme/Theme';
import { Animations } from '../theme/Animations';
import { meetingContext } from '../agents/MeetingContext';
import { meetingRepo } from '../data/MeetingRepository';
import { eventBus, Topics } from '../common/EventBus';
import { agentBus } from '../agents/AgentBus';

const ACTION_STATUSES: string[] = ['待处理', '进行中', '已完成'];

@Component
export struct MinutesCard {
  @Prop minutes: MeetingMinutes | null;
  @State private expanded: number = 0;
  @State private editIndex: number = -1;
  @State private editOriginal: string = '';
  @State private draftDesc: string = '';
  @State private draftOwner: string = '';
  @State private draftDue: string = '';
  @State private draftStatus: string = '待处理';

  private statusOf(a: ActionItemDraft): string {
    const s: string | undefined = a.status;
    return s !== undefined && s.length > 0 ? s : '待处理';
  }

  private setStatus(a: ActionItemDraft, status: string): void {
    a.status = status;
  }

  private beginEdit(a: ActionItemDraft, index: number): void {
    this.editIndex = index;
    this.editOriginal = a.description;
    this.draftDesc = a.description;
    this.draftOwner = a.ownerName.length > 0 && a.ownerName !== '待确认' ? a.ownerName : '';
    this.draftDue = a.dueText;
    this.draftStatus = this.statusOf(a);
  }

  private async saveEdit(a: ActionItemDraft): Promise<void> {
    const owner: string = this.draftOwner.trim().length > 0 ? this.draftOwner.trim() : '待确认';
    const due: string = this.draftDue.trim();
    const status: string = this.draftStatus;
    const original: string = this.editOriginal.length > 0 ? this.editOriginal : a.description;
    const desc: string = this.draftDesc.trim().length > 0 ? this.draftDesc.trim() : original;
    // 同步写入黑板 actionItems 与当前纪要 actionItems（两处对象可能不同）
    let updated: number = 0;
    for (const item of meetingContext.actionItems) {
      if (item === a || item.description === original) {
        item.description = desc;
        item.ownerName = owner;
        item.dueText = due;
        this.setStatus(item, status);
        updated++;
      }
    }
    const m = meetingContext.minutes;
    if (m !== null) {
      for (const item of m.actionItems) {
        if (item === a || item.description === original) {
          item.description = desc;
          item.ownerName = owner;
          item.dueText = due;
          this.setStatus(item, status);
        }
      }
      m.generatedAt = Date.now();
      m.version += 1;
    }
    if (updated === 0) {
      a.description = desc;
      a.ownerName = owner;
      a.dueText = due;
      this.setStatus(a, status);
    }
    this.editIndex = -1;
    eventBus.emit(Topics.MINUTES_UPDATED, { version: m !== null ? m.version : 0, actionEdited: true });
    eventBus.emit(Topics.CONTEXT_CHANGED, { minutesEdited: true });
    // 立即落盘快照并让交付 Agent 重生成 Markdown，供导出与回传使用
    const mid: string = meetingContext.meeting?.id ?? '';
    if (mid.length > 0) {
      try {
        await meetingRepo.saveSnapshot(mid, meetingContext.snapshot());
      } catch (e) {
        console.error(`[MinutesCard] snapshot save: ${JSON.stringify(e)}`);
      }
    }
    try {
      await agentBus.dispatch(agentBus.createMessage('ui', 'delivery', 'minutes.export', {}));
    } catch (e) {
      console.error(`[MinutesCard] delivery export: ${JSON.stringify(e)}`);
    }
  }

  build() {
    Column() {
      if (this.minutes !== null) {
        this.Header()
        this.Section('会议概要', 0, this.minutes.overview)
        ForEach(this.minutes.topics, (t: TopicSection, i: number) => {
          this.TopicBlock(t, i)
        }, (t: TopicSection, i: number) => `${i}_${t.title}`)
        this.DecisionBlock(this.minutes.decisions)
        this.ActionBlock(this.minutes.actionItems)
      } else {
        Column() {
          Text('会议进行中')
            .fontSize(18)
            .fontColor(Theme.TEXT_SECONDARY)
          Text('纪要将随发言实时生成…')
            .fontSize(13)
            .fontColor(Theme.TEXT_SECONDARY)
            .margin({ top: 8 })
        }
        .justifyContent(FlexAlign.Center)
        .height(160)
      }
    }
    .width('100%')
    .padding(16)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(20)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  Header() {
    Row() {
      Text('会议纪要')
        .fontSize(20)
        .fontWeight(FontWeight.Bold)
        .fontColor(Theme.TEXT_PRIMARY)
      Blank()
      Text(`v${this.minutes!.version}`)
        .fontSize(12)
        .fontColor(Theme.ENERGY_CYAN)
    }
    .width('100%')
    .margin({ bottom: 12 })
  }

  @Builder
  Section(title: string, id: number, text: string) {
    Column() {
      Row() {
        Text(title)
          .fontSize(16)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.expanded === id ? Theme.ENERGY_CYAN : Theme.TEXT_PRIMARY)
        Blank()
        Text(this.expanded === id ? '收起' : '展开')
          .fontSize(12)
          .fontColor(Theme.TEXT_SECONDARY)
      }
      .width('100%')
      .onClick((): void => {
        Animations.press((): void => { this.expanded = this.expanded === id ? -1 : id; });
      })
      if (this.expanded === id) {
        Text(text)
          .fontSize(14)
          .fontColor(Theme.TEXT_SECONDARY)
          .lineHeight(22)
          .margin({ top: 8 })
      }
    }
    .width('100%')
    .padding({ top: 10, bottom: 10 })
  }

  @Builder
  TopicBlock(t: TopicSection, i: number) {
    this.Section(`议题 ${i + 1} · ${t.title}`, i + 1, t.keyPoints.map((p: string) => `• ${p}`).join('\n'))
  }

  @Builder
  DecisionBlock(items: DecisionItem[]) {
    Column() {
      Text('决议事项')
        .fontSize(16)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.ACCENT_PURPLE)
        .width('100%')
      ForEach(items, (d: DecisionItem, i: number) => {
        Row() {
          Text('•')
            .fontColor(Theme.ACCENT_PURPLE)
          Text(d.text)
            .fontSize(14)
            .fontColor(Theme.TEXT_PRIMARY)
            .lineHeight(20)
        }
        .width('100%')
        .padding({ top: 4, bottom: 4 })
      }, (d: DecisionItem, i: number) => `${i}_${d.text}`)
    }
    .width('100%')
    .margin({ top: 8 })
  }

  @Builder
  ActionBlock(items: ActionItemDraft[]) {
    Column() {
      Text('待办事项')
        .fontSize(16)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.SUCCESS)
        .width('100%')
      ForEach(items, (a: ActionItemDraft, i: number) => {
        Column({ space: 6 }) {
          Row() {
            Column() {
              Text(a.description)
                .fontSize(14)
                .fontColor(Theme.TEXT_PRIMARY)
              Text(`负责人：${a.ownerName.length > 0 ? a.ownerName : '待确认'}${a.dueText ? ' · ' + a.dueText : ' · 时间待定'} · ${this.statusOf(a)}`)
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
                .margin({ top: 3 })
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)
            Blank()
            if (this.editIndex !== i) {
              Text('编辑')
                .fontSize(11)
                .fontColor(Theme.QUANTUM_BLUE)
                .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                .backgroundColor(Theme.HALO_BLUE)
                .borderRadius(8)
                .onClick((): void => { this.beginEdit(a, i); })
            }
          }
          .width('100%')

          if (this.editIndex === i) {
            Column({ space: 6 }) {
              Row({ space: 6 }) {
                Text('事项').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width(42)
                TextInput({ placeholder: '待办事项描述', text: this.draftDesc })
                  .fontSize(12).height(34).layoutWeight(1)
                  .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
                  .onChange((v: string): void => { this.draftDesc = v; })
              }.width('100%')
              Row({ space: 6 }) {
                Text('负责人').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width(42)
                TextInput({ placeholder: '负责人姓名', text: this.draftOwner })
                  .fontSize(12).height(34).layoutWeight(1)
                  .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
                  .onChange((v: string): void => { this.draftOwner = v; })
              }.width('100%')
              Row({ space: 6 }) {
                Text('期限').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width(42)
                TextInput({ placeholder: '如 2026-12-20 / 本周五', text: this.draftDue })
                  .fontSize(12).height(34).layoutWeight(1)
                  .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
                  .onChange((v: string): void => { this.draftDue = v; })
              }.width('100%')
              Row({ space: 6 }) {
                Text('状态')
                  .fontSize(10)
                  .fontColor(Theme.TEXT_TERTIARY)
                  .width(42)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                ForEach(ACTION_STATUSES, (s: string) => {
                  Text(s)
                    .fontSize(11)
                    .fontColor(this.draftStatus === s ? '#FFFFFF' : Theme.TEXT_SECONDARY)
                    .padding({ left: 9, right: 9, top: 4, bottom: 4 })
                    .backgroundColor(this.draftStatus === s ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
                    .borderRadius(9)
                    .onClick((): void => { this.draftStatus = s; })
                }, (s: string) => s)
                Blank()
              }.width('100%')
              Row({ space: 8 }) {
                Blank()
                Text('取消')
                  .fontSize(11).fontColor(Theme.TEXT_SECONDARY)
                  .padding({ left: 10, right: 10, top: 5, bottom: 5 })
                  .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
                  .onClick((): void => { this.editIndex = -1; })
                Text('保存')
                  .fontSize(11).fontColor('#FFFFFF')
                  .padding({ left: 12, right: 12, top: 5, bottom: 5 })
                  .backgroundColor(Theme.QUANTUM_BLUE).borderRadius(8)
                  .onClick((): void => { this.saveEdit(a); })
              }.width('100%')
            }
            .width('100%')
            .padding(8)
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(10)
          }
        }
        .width('100%')
        .padding({ top: 8, bottom: 8 })
      }, (a: ActionItemDraft, i: number) => `${i}_${a.description}_${a.ownerName}_${a.dueText}_${this.statusOf(a)}`)
    }
    .width('100%')
    .margin({ top: 8 })
  }
}
