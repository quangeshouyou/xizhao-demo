// 公共案件选择器：当前案件标题 + 刷新案件 + 下拉选择 + 已选提示 + 说明文案。
// 参考 scan/CaptureCenter.ets 的「当前案件/刷新案件/Select/已选提示」区块，供页面层复用。
import { Theme } from '../theme/Theme';

/** 最小案件展示字段：与 AgentCase / CaptureCaseOption / 3D 扫描页 CaseOption 结构兼容 */
export interface CasePickerItem {
  id: string;
  caseNo: string;
  title: string;
  status?: string;
}

@Component
export struct CasePicker {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop cases: CasePickerItem[] = [];
  @Prop casesNote: string = '';
  @Prop casesLoading: boolean = false;
  /** 是否允许“不关联案件”选项（会议页可把会议关联到空案件） */
  @Prop allowEmpty: boolean = false;
  /** 区块标题，默认“当前案件” */
  @Prop title: string = '当前案件';
  onRefresh: () => void = (): void => {};
  onPick: (id: string) => void = (_id: string): void => {};

  private caseText(c: CasePickerItem): string {
    const no: string = c.caseNo.length > 0 ? c.caseNo + ' · ' : '';
    const name: string = c.title.length > 0 ? c.title : c.id;
    return `${no}${name}`;
  }

  private caseOptions(): SelectOption[] {
    const out: SelectOption[] = [];
    if (this.allowEmpty) {
      out.push({ value: '不关联案件' });
    }
    for (let i: number = 0; i < this.cases.length; i++) {
      out.push({ value: this.caseText(this.cases[i]) });
    }
    return out;
  }

  private caseDisplayLabel(): string {
    if (this.caseId.length === 0) {
      return this.allowEmpty ? '不关联案件' : '请选择案件';
    }
    for (let i: number = 0; i < this.cases.length; i++) {
      if (this.cases[i].id === this.caseId) {
        return this.caseText(this.cases[i]);
      }
    }
    return this.caseLabel.length > 0 ? this.caseLabel : this.caseId;
  }

  private caseSelectedIndex(): number {
    for (let i: number = 0; i < this.cases.length; i++) {
      if (this.cases[i].id === this.caseId) {
        return this.allowEmpty ? i + 1 : i;
      }
    }
    return 0;
  }

  private hintText(): string {
    if (this.caseId.length > 0) {
      return `已选：${this.caseDisplayLabel()}`;
    }
    if (this.allowEmpty) {
      return '';
    }
    return '尚未选择案件（采集前请选择；也可在 3D 扫描页选择）';
  }

  private hintColor(): string {
    return this.caseId.length > 0 ? Theme.SUCCESS : Theme.WARNING;
  }

  build() {
    Column({ space: 6 }) {
      Row({ space: 8 }) {
        Text(this.title)
          .fontSize(12)
          .fontColor(Theme.TEXT_SECONDARY)
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(this.casesLoading ? '识别中…' : '刷新案件')
          .fontSize(11)
          .fontColor(Theme.QUANTUM_BLUE)
          .onClick((): void => { this.onRefresh(); })
      }
      .width('100%')

      if (this.cases.length > 0) {
        Select(this.caseOptions())
          .selected(this.caseSelectedIndex())
          .value(this.caseDisplayLabel())
          .width('100%')
          .font({ size: 13, weight: FontWeight.Medium })
          .optionFont({ size: 13 })
          .selectedOptionFont({ size: 13, weight: FontWeight.Medium })
          .onSelect((index: number): void => {
            let pickIndex: number = index;
            if (this.allowEmpty) {
              if (index === 0) {
                this.onPick('');
                return;
              }
              pickIndex = index - 1;
            }
            if (pickIndex >= 0 && pickIndex < this.cases.length) {
              this.onPick(this.cases[pickIndex].id);
            }
          })
      }

      if (this.hintText().length > 0) {
        Text(this.hintText())
          .fontSize(11)
          .fontColor(this.hintColor())
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }

      if (this.casesNote.length > 0) {
        Text(this.casesNote)
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .padding({ left: 12, right: 12, top: 8, bottom: 8 })
    .width('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }
}
