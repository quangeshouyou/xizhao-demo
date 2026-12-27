// 闻简「更多」分组聚合页：把原先分散在“更多”面板里的 9 个功能合并为 3 组（手语与无障碍 / 智能助手 / 现场工具），
// 面板入口从 12 个减少到 7 个；组内通过顶部切换条直接切换原有页面（功能不变，仅归组）。
import { Theme } from '../theme/Theme';
import { AccessibilityPage } from './AccessibilityPage';
import { FieldNotesPage } from './FieldNotesPage';
import { CaseQuickLookPage } from './CaseQuickLookPage';
import { SignTalkPage } from './SignTalkPage';
import { SignDialoguePage } from './SignDialoguePage';
import { ProactiveHomePage } from './ProactiveHomePage';
import { VoiceAutoPage } from './VoiceAutoPage';
import { SignalLocatePage } from './SignalLocatePage';

@Component
export struct MoreHubPage {
  @Prop hub: string = 'sign';
  onClose: () => void = (): void => {};
  @State private tab: number = 0;

  private tabs(): string[] {
    if (this.hub === 'sign') { return ['手语交流', '无障碍对话', '无障碍沟通']; }
    if (this.hub === 'intel') { return ['主动助手', '语音助手']; }
    return ['现场快速笔录', '应急信号定位', '案件速查'];
  }

  private titleText(): string {
    if (this.hub === 'sign') { return '手语与无障碍'; }
    if (this.hub === 'intel') { return '智能助手'; }
    return '现场工具';
  }

  build() {
    Column() {
      Row() {
        Text('‹ ' + this.titleText())
          .fontSize(16).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
          .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
        Text('关闭 ×')
          .fontSize(13).fontColor(Theme.QUANTUM_BLUE).padding({ left: 10, right: 6, top: 8, bottom: 8 })
          .onClick((): void => { this.onClose(); })
      }
      .width('100%').height(46).padding({ left: 14, right: 10 })
      .backgroundColor(Theme.GLASS_CARD)

      Row({ space: 8 }) {
        ForEach(this.tabs(), (t: string, i: number) => {
          Button(t)
            .layoutWeight(1).height(32).fontSize(12)
            .backgroundColor(this.tab === i ? Theme.QUANTUM_BLUE : Theme.HALO_BLUE)
            .fontColor(this.tab === i ? '#FFFFFF' : Theme.QUANTUM_BLUE)
            .onClick((): void => { this.tab = i; })
        }, (t: string, i: number) => `${this.hub}-${i}-${t}`)
      }
      .width('100%').padding({ left: 10, right: 10, top: 6, bottom: 6 })

      Column() {
        if (this.hub === 'sign') {
          if (this.tab === 0) {
            SignTalkPage({ onClose: (): void => { this.onClose(); } })
          } else if (this.tab === 1) {
            SignDialoguePage({ onClose: (): void => { this.onClose(); } })
          } else {
            AccessibilityPage({ onClose: (): void => { this.onClose(); } })
          }
        } else if (this.hub === 'intel') {
          if (this.tab === 0) {
            ProactiveHomePage({ onClose: (): void => { this.onClose(); } })
          } else {
            VoiceAutoPage({ onClose: (): void => { this.onClose(); } })
          }
        } else {
          if (this.tab === 0) {
            FieldNotesPage({ onClose: (): void => { this.onClose(); } })
          } else if (this.tab === 1) {
            SignalLocatePage({ onClose: (): void => { this.onClose(); } })
          } else {
            CaseQuickLookPage({ onClose: (): void => { this.onClose(); } })
          }
        }
      }
      .width('100%').layoutWeight(1)
    }
    .width('100%').height('100%').backgroundColor(Theme.BG_DEEP)
  }
}
