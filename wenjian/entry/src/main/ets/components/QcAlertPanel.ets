// 质控提示面板：展示 active 质控告警（严重红 / 警告橙 / 提示灰），支持已核实/忽略。
// 仅渲染会话态，不改动原始告警记录；会议页与纪要页共用。
import { Theme } from '../theme/Theme';
import { eventBus, Topics } from '../common/EventBus';
import { qcEngine } from '../qc/QcEngine';
import { QcAlert, qcFormatTime } from '../qc/QcTypes';

@Component
export struct QcAlertPanel {
  @State private alerts: QcAlert[] = [];
  @State private collapsed: boolean = false;

  private alertSub: (p: Record<string, Object>) => void = (): void => {
    this.sync();
  };

  /** 统一指令总线触发的质控面板动作 */
  private qcActionSub: (p: Record<string, Object>) => void = (p): void => {
    const action: string = (p['action'] as string) ?? '';
    if (action === 'toggle') {
      this.collapsed = !this.collapsed;
    } else if (action === 'expand') {
      this.collapsed = false;
    } else if (action === 'collapse') {
      this.collapsed = true;
    } else if (action === 'ignore_all') {
      qcEngine.dismissAllActive();
      this.sync();
    }
  };

  aboutToAppear(): void {
    this.sync();
    eventBus.on(Topics.QC_ALERT, this.alertSub);
    eventBus.on(Topics.QC_ACTION, this.qcActionSub);
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.QC_ALERT, this.alertSub);
    eventBus.off(Topics.QC_ACTION, this.qcActionSub);
  }

  private sync(): void {
    this.alerts = qcEngine.alerts();
  }

  private activeList(): QcAlert[] {
    const list: QcAlert[] = [];
    for (let i: number = this.alerts.length - 1; i >= 0; i--) {
      if (this.alerts[i].status === 'active') {
        list.push(this.alerts[i]);
      }
    }
    return list;
  }

  private hasCritical(): boolean {
    for (const a of this.alerts) {
      if (a.status === 'active' && a.severity === 'critical') {
        return true;
      }
    }
    return false;
  }

  private hasWarn(): boolean {
    for (const a of this.alerts) {
      if (a.status === 'active' && a.severity === 'warn') {
        return true;
      }
    }
    return false;
  }

  private badgeColor(): string {
    if (this.hasCritical()) {
      return Theme.ERROR;
    }
    if (this.hasWarn()) {
      return Theme.WARNING;
    }
    return Theme.TEXT_TERTIARY;
  }

  private severityColor(severity: string): string {
    if (severity === 'critical') {
      return Theme.ERROR;
    }
    if (severity === 'warn') {
      return Theme.WARNING;
    }
    return Theme.TEXT_TERTIARY;
  }

  private severityBg(severity: string): string {
    if (severity === 'critical') {
      return 'rgba(239,68,68,0.10)';
    }
    if (severity === 'warn') {
      return 'rgba(245,158,11,0.12)';
    }
    return 'rgba(148,163,184,0.14)';
  }

  private dismiss(id: string): void {
    qcEngine.dismiss(id);
    this.sync();
  }

  private verify(id: string): void {
    qcEngine.verify(id);
    this.sync();
  }

  build() {
    Column({ space: 6 }) {
      Row({ space: 6 }) {
        Text('质控提示')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Text(`${this.activeList().length}`)
          .fontSize(10)
          .fontWeight(FontWeight.Bold)
          .fontColor('#FFFFFF')
          .padding({ left: 6, right: 6, top: 1, bottom: 1 })
          .backgroundColor(this.badgeColor())
          .borderRadius(9)
        Blank()
        Text(this.collapsed ? '展开' : '收起')
          .fontSize(10)
          .fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 8, right: 8, top: 3, bottom: 3 })
          .onClick((): void => { this.collapsed = !this.collapsed; })
      }
      .width('100%')

      if (!this.collapsed) {
        if (this.activeList().length === 0) {
          Text('未发现质控提示')
            .fontSize(11)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
        } else {
          ForEach(this.activeList(), (a: QcAlert) => {
            this.AlertRow(a)
          }, (a: QcAlert) => `${a.id}_${a.status}`)
        }
      }
    }
    .padding(11)
    .width('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  AlertRow(a: QcAlert) {
    Column({ space: 4 }) {
      Row({ space: 6 }) {
        Circle()
          .width(7)
          .height(7)
          .fill(this.severityColor(a.severity))
        Text(`${a.ruleId} ${a.ruleName}`)
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.severityColor(a.severity))
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
        Text(qcFormatTime(a.timeMs))
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
        if (a.requiresHumanReview) {
          Text('需复核')
            .fontSize(9)
            .fontColor(this.severityColor(a.severity))
            .padding({ left: 5, right: 5, top: 1, bottom: 1 })
            .backgroundColor(this.severityBg(a.severity))
            .borderRadius(6)
        }
      }
      .width('100%')

      Text(a.detail)
        .fontSize(11)
        .fontColor(Theme.TEXT_SECONDARY)
        .lineHeight(16)
        .width('100%')
      if (a.suggestion.length > 0) {
        Text(`建议：${a.suggestion}`)
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .lineHeight(15)
          .width('100%')
      }
      Row({ space: 8 }) {
        Blank()
        Text('已核实')
          .fontSize(10)
          .fontColor(Theme.SUCCESS)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor('rgba(16,185,129,0.10)')
          .borderRadius(8)
          .onClick((): void => { this.verify(a.id); })
        Text('忽略')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor('rgba(148,163,184,0.16)')
          .borderRadius(8)
          .onClick((): void => { this.dismiss(a.id); })
      }
      .width('100%')
    }
    .padding(9)
    .width('100%')
    .backgroundColor('rgba(255,255,255,0.60)')
    .borderRadius(11)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }
}
