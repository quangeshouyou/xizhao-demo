// 公共页面头：统一 24 号粗体标题 + 11 号次要说明文案，右侧状态由各调用页面自行保留。
import { Theme } from '../theme/Theme';

@Component
export struct PageHeader {
  @Prop title: string = '';
  @Prop subtitle: string = '';

  build() {
    Column({ space: 2 }) {
      Text(this.title)
        .fontSize(24)
        .fontWeight(FontWeight.Bold)
        .fontColor(Theme.TEXT_PRIMARY)
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      if (this.subtitle.length > 0) {
        Text(this.subtitle)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
      }
    }
    .alignItems(HorizontalAlign.Start)
  }
}
