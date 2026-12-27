// 知识库页：上传资料/大屏 OCR 解析后的知识片段，支持类型过滤、搜索、查看全文、编辑、复制与删除。
// 知识片段持久化到本机知识库（KnowledgeRepository），重启后仍在，并同步写入当前会议快照。
import { KnowledgeFragment } from '../data/Models';
import { Theme } from '../theme/Theme';
import { meetingContext } from '../agents/MeetingContext';
import { eventBus, Topics } from '../common/EventBus';
import { presenceReporter } from '../common/PresenceReporter';
import { UploadPanel } from '../components/UploadPanel';
import { MultiSourcePanel } from '../components/MultiSourcePanel';
import { PageHeader } from '../components/PageHeader';
import { stepReporter, refs1 } from '../common/StepReporter';
import { meetingRepo } from '../data/MeetingRepository';
import { knowledgeRepo } from '../data/KnowledgeRepository';
import { Clipboard } from '../common/Clipboard';
import { promptAction } from '@kit.ArkUI';

const FILTERS: string[] = ['all', 'doc', 'img', 'video', 'audio'];

@Component
export struct KnowledgePage {
  @State private frags: KnowledgeFragment[] = [];
  @State private filter: string = 'all';
  @State private query: string = '';
  @State private appeared: boolean = false;
  /** 当前展开全文的片段 id（空串表示都收起） */
  @State private expandedId: string = '';
  /** 当前进入编辑态的片段 id（空串表示未编辑） */
  @State private editId: string = '';
  @State private editDraft: string = '';
  /** 删除二次确认的片段 id */
  @State private confirmDeleteId: string = '';
  @State private busy: boolean = false;

  private readySub: (p: Record<string, Object>) => void = (): void => {
    this.syncList();
  };
  private visionSub: (p: Record<string, Object>) => void = (): void => {
    this.syncList();
  };
  private contextSub: (p: Record<string, Object>) => void = (): void => {
    // 历史会议恢复/知识库更新后重新同步
    this.syncList();
  };
  /** 案件切换时重新同步黑板知识片段，避免页面缓存过期 */
  private caseChangedSub: (p: Record<string, Object>) => void = (): void => {
    this.syncList();
  };

  private syncList(): void {
    this.frags = meetingContext.knowledge.slice().reverse();
  }

  aboutToAppear(): void {
    if (presenceReporter.getPage() === 'knowledge') {
      presenceReporter.setActivity('viewing_knowledge');
    }
    eventBus.on(Topics.MULTIMODAL_READY, this.readySub);
    eventBus.on(Topics.VISION_READY, this.visionSub);
    eventBus.on(Topics.CONTEXT_CHANGED, this.contextSub);
    eventBus.on(Topics.CASE_CHANGED, this.caseChangedSub);
    // 启动/进入页面时把本机持久化知识库与当前上下文合并去重，保证重启后资料不丢
    meetingContext.knowledge = knowledgeRepo.merge(meetingContext.knowledge, knowledgeRepo.loadSync());
    knowledgeRepo.saveSync(meetingContext.knowledge);
    this.syncList();
    setTimeout((): void => { this.appeared = true; }, 40);
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.MULTIMODAL_READY, this.readySub);
    eventBus.off(Topics.VISION_READY, this.visionSub);
    eventBus.off(Topics.CONTEXT_CHANGED, this.contextSub);
    eventBus.off(Topics.CASE_CHANGED, this.caseChangedSub);
  }

  private labelOf(type: string): string {
    if (type === 'all') { return '全部'; }
    if (type === 'doc') { return '文档'; }
    if (type === 'img') { return '图片'; }
    if (type === 'video') { return '视频'; }
    if (type === 'audio') { return '音频'; }
    return type;
  }

  private visible(): KnowledgeFragment[] {
    let list: KnowledgeFragment[] = this.frags;
    if (this.filter !== 'all') {
      list = list.filter((f: KnowledgeFragment) => f.type === this.filter);
    }
    const q: string = this.query.trim();
    if (q.length > 0) {
      list = list.filter((f: KnowledgeFragment) =>
        f.content.indexOf(q) >= 0 || f.source.indexOf(q) >= 0);
    }
    return list;
  }

  /** 修改保存后同步落盘当前会议快照，保证历史回看/导出使用的是最新资料 */
  private async persistSnapshot(): Promise<void> {
    const m = meetingContext.meeting;
    if (m === null || m.id.length === 0) {
      return;
    }
    try {
      await meetingRepo.saveSnapshot(m.id, meetingContext.snapshot());
    } catch (e) {
      console.error(`[Knowledge] snapshot save failed: ${JSON.stringify(e)}`);
    }
  }

  private beginEdit(f: KnowledgeFragment): void {
    this.editId = f.id;
    this.editDraft = f.content;
    this.expandedId = f.id;
    this.confirmDeleteId = '';
  }

  private cancelEdit(): void {
    this.editId = '';
    this.editDraft = '';
  }

  private async saveEdit(f: KnowledgeFragment): Promise<void> {
    if (this.busy) {
      return;
    }
    const text: string = this.editDraft.trim();
    if (text.length === 0) {
      promptAction.showToast({ message: '内容不能为空' });
      return;
    }
    this.busy = true;
    try {
      const ok: boolean = meetingContext.updateKnowledge(f.id, text);
      if (!ok) {
        promptAction.showToast({ message: '保存失败：该片段已不存在' });
        return;
      }
      await this.persistSnapshot();
      this.syncList();
      eventBus.emit(Topics.CONTEXT_CHANGED, { knowledgeEdited: true });
      this.editId = '';
      this.editDraft = '';
      promptAction.showToast({ message: '已保存修改' });
      const d: Record<string, Object> = {};
      d['length'] = text.length;
      stepReporter.step('knowledge', 'edited', meetingContext.caseId, meetingContext.caseTitle,
        'ok', d, refs1('evidenceRef', f.id));
    } finally {
      this.busy = false;
    }
  }

  private async removeFragment(f: KnowledgeFragment): Promise<void> {
    if (this.busy) {
      return;
    }
    this.busy = true;
    try {
      const ok: boolean = meetingContext.removeKnowledge(f.id);
      if (!ok) {
        this.confirmDeleteId = '';
        return;
      }
      await this.persistSnapshot();
      this.syncList();
      eventBus.emit(Topics.CONTEXT_CHANGED, { knowledgeEdited: true });
      this.confirmDeleteId = '';
      if (this.expandedId === f.id) { this.expandedId = ''; }
      if (this.editId === f.id) { this.editId = ''; this.editDraft = ''; }
      promptAction.showToast({ message: '已删除该知识片段' });
      stepReporter.step('knowledge', 'deleted', meetingContext.caseId, meetingContext.caseTitle,
        'ok', undefined, refs1('evidenceRef', f.id));
    } finally {
      this.busy = false;
    }
  }

  private async copyFragment(f: KnowledgeFragment): Promise<void> {
    try {
      await Clipboard.copy(f.content);
      promptAction.showToast({ message: '已复制内容' });
    } catch (e) {
      promptAction.showToast({ message: '复制失败' });
    }
  }

  build() {
    Column({ space: 12 }) {
      Row() {
        PageHeader({ title: '知识库', subtitle: '资料、图片、视频与大屏识别，统一进入会议上下文' })
        Blank()
        Text(`${this.frags.length} 条`)
          .fontSize(11)
          .fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 9, right: 9, top: 5, bottom: 5 })
          .backgroundColor(Theme.HALO_BLUE)
          .borderRadius(10)
      }
      .width('100%')
      .margin({ top: 4 })

      UploadPanel()
      MultiSourcePanel()

      Search({ value: this.query, placeholder: '搜索知识片段 / 来源…' })
        .width('100%')
        .height(38)
        .backgroundColor(Theme.GLASS_CARD)
        .borderRadius(12)
        .onChange((v: string): void => {
          this.query = v;
          const q: string = v.trim();
          if (q.length > 0) {
            const d: Record<string, Object> = {};
            d['length'] = q.length;
            d['matches'] = this.visible().length;
            stepReporter.step('knowledge', 'searched', meetingContext.caseId, meetingContext.caseTitle,
              'ok', d);
          }
        })

      Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
        ForEach(FILTERS, (f: string) => {
          Text(this.labelOf(f))
            .fontSize(11)
            .fontColor(this.filter === f ? '#FFFFFF' : Theme.TEXT_SECONDARY)
            .padding({ left: 11, right: 11, top: 6, bottom: 6 })
            .margin({ right: 8, bottom: 8 })
            .backgroundColor(this.filter === f ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
            .borderRadius(12)
            .border({ width: 1, color: this.filter === f ? Theme.QUANTUM_BLUE : Theme.GLASS_BORDER })
            .animation({ duration: 220, curve: Curve.EaseOut })
            .onClick((): void => {
              this.filter = f;
              this.confirmDeleteId = '';
              const d: Record<string, Object> = {};
              d['filter'] = f;
              stepReporter.step('knowledge', 'filtered', meetingContext.caseId, meetingContext.caseTitle,
                'ok', d);
            })
        }, (f: string) => f)
      }
      .width('100%')

      List({ space: 10 }) {
        ForEach(this.visible(), (f: KnowledgeFragment) => {
          ListItem() {
            Column({ space: 6 }) {
              Row() {
                Text(this.labelOf(f.type))
                  .fontSize(10)
                  .fontColor(Theme.ACCENT_PURPLE)
                  .padding({ left: 7, right: 7, top: 3, bottom: 3 })
                  .backgroundColor(Theme.HALO_PURPLE)
                  .borderRadius(7)
                Blank()
                Text(new Date(f.createdAt).toLocaleTimeString())
                  .fontSize(10)
                  .fontColor(Theme.TEXT_TERTIARY)
              }
              .width('100%')

              if (this.editId === f.id) {
                TextArea({ placeholder: '编辑知识片段内容…', text: this.editDraft })
                  .fontSize(13)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .backgroundColor(Theme.GLASS_STRONG)
                  .borderRadius(10)
                  .height(110)
                  .width('100%')
                  .onChange((v: string): void => { this.editDraft = v; })
                Row({ space: 8 }) {
                  Blank()
                  Text('取消')
                    .fontSize(11)
                    .fontColor(Theme.TEXT_SECONDARY)
                    .padding({ left: 10, right: 10, top: 5, bottom: 5 })
                    .backgroundColor(Theme.GLASS_STRONG)
                    .borderRadius(8)
                    .onClick((): void => { this.cancelEdit(); })
                  Text('保存')
                    .fontSize(11)
                    .fontColor('#FFFFFF')
                    .padding({ left: 12, right: 12, top: 5, bottom: 5 })
                    .backgroundColor(Theme.QUANTUM_BLUE)
                    .borderRadius(8)
                    .onClick((): void => { void this.saveEdit(f); })
                }
                .width('100%')
              } else {
                Text(f.content)
                  .fontSize(13)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .lineHeight(20)
                  .maxLines(this.expandedId === f.id ? 200 : 5)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                  .copyOption(CopyOptions.LocalDevice)
                  .onClick((): void => {
                    this.expandedId = this.expandedId === f.id ? '' : f.id;
                    this.confirmDeleteId = '';
                    const d: Record<string, Object> = {};
                    d['type'] = f.type;
                    d['expanded'] = this.expandedId === f.id;
                    stepReporter.step('knowledge', 'opened', meetingContext.caseId, meetingContext.caseTitle,
                      'ok', d, refs1('evidenceRef', f.id));
                  })
              }

              Text(`来源：${f.source}`)
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })

              if (this.editId !== f.id) {
                Row({ space: 10 }) {
                  Text(this.expandedId === f.id ? '收起' : '查看全文')
                    .fontSize(10)
                    .fontColor(Theme.QUANTUM_BLUE)
                    .onClick((): void => {
                      this.expandedId = this.expandedId === f.id ? '' : f.id;
                      this.confirmDeleteId = '';
                    })
                  Text('编辑')
                    .fontSize(10)
                    .fontColor(Theme.QUANTUM_BLUE)
                    .onClick((): void => { this.beginEdit(f); })
                  Text('复制')
                    .fontSize(10)
                    .fontColor(Theme.TEXT_SECONDARY)
                    .onClick((): void => { void this.copyFragment(f); })
                  Blank()
                  if (this.confirmDeleteId === f.id) {
                    Text('确认删除')
                      .fontSize(10)
                      .fontColor(Theme.ERROR)
                      .onClick((): void => { void this.removeFragment(f); })
                    Text('取消')
                      .fontSize(10)
                      .fontColor(Theme.TEXT_SECONDARY)
                      .onClick((): void => { this.confirmDeleteId = ''; })
                  } else {
                    Text('删除')
                      .fontSize(10)
                      .fontColor(Theme.ERROR)
                      .onClick((): void => {
                        this.confirmDeleteId = f.id;
                        this.expandedId = f.id;
                      })
                  }
                }
                .width('100%')
              }
            }
            .padding(13)
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .backgroundBlurStyle(BlurStyle.Thin)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
            .shadow({ radius: 14, color: Theme.SHADOW, offsetY: 6 })
            .transition(TransitionEffect.OPACITY.combine(TransitionEffect.translate({ y: 10 })))
          }
        }, (f: KnowledgeFragment) => f.id)

        if (this.visible().length === 0) {
          ListItem() {
            Column({ space: 6 }) {
              Text(this.frags.length === 0 ? '暂无知识片段' : '没有匹配的知识片段')
                .fontSize(13)
                .fontColor(Theme.TEXT_SECONDARY)
              Text('上传资料，或用会议页“扫描大屏”把现场内容带进来')
                .fontSize(11)
                .fontColor(Theme.TEXT_TERTIARY)
            }
            .width('100%')
            .padding({ top: 40, bottom: 40 })
          }
        }
      }
      .layoutWeight(1)
      .width('100%')
    }
    .padding(14)
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
    .opacity(this.appeared ? 1 : 0)
    .translate({ y: this.appeared ? 0 : 12 })
    .animation({ duration: 380, curve: Curve.EaseOut })
  }
}
