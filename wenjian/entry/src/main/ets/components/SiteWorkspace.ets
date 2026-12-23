// 现场页工作区：顶部「三维重建 | 现场采集」分段切换 + 对应页面组件。
// 原现场页（ReconPage，三维现场重建）与扫描页（Scan3DPage，现场采集中心/3DGS 扫描）功能完整保留。
import { Theme } from '../theme/Theme';
import { ReconPage } from '../recon/ReconPage';
import { Scan3DPage } from '../scan/Scan3DPage';

@Component
export struct SiteWorkspace {
  @Prop segment: string = 'recon';
  onSegmentChange: (seg: string) => void = (_seg: string): void => {};

  private currentSeg(): string {
    return this.segment === 'capture' ? 'capture' : 'recon';
  }

  @Builder
  SegChip(label: string, value: string) {
    Text(label)
      .fontSize(12)
      .fontWeight(this.currentSeg() === value ? FontWeight.Medium : FontWeight.Normal)
      .fontColor(this.currentSeg() === value ? '#FFFFFF' : Theme.TEXT_SECONDARY)
      .textAlign(TextAlign.Center)
      .layoutWeight(1)
      .height(34)
      .padding({ left: 10, right: 10 })
      .backgroundColor(this.currentSeg() === value ? Theme.QUANTUM_BLUE : Color.Transparent)
      .borderRadius(17)
      .animation({ duration: 220, curve: Curve.EaseOut })
      .onClick((): void => {
        if (this.currentSeg() !== value) {
          this.onSegmentChange(value);
        }
      })
  }

  build() {
    Column() {
      Row({ space: 4 }) {
        this.SegChip('三维重建', 'recon')
        this.SegChip('现场采集', 'capture')
      }
      .width('92%')
      .height(40)
      .padding(3)
      .margin({ top: 8, bottom: 4 })
      .backgroundColor('rgba(255,255,255,0.72)')
      .borderRadius(20)
      .border({ width: 1, color: Theme.GLASS_BORDER })
      .shadow({ radius: 14, color: Theme.SHADOW, offsetY: 4 })

      if (this.currentSeg() === 'capture') {
        Column() {
          Scan3DPage({ caseId: '' })
        }
        .width('100%')
        .layoutWeight(1)
      } else {
        Column() {
          ReconPage()
        }
        .width('100%')
        .layoutWeight(1)
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
  }
}
