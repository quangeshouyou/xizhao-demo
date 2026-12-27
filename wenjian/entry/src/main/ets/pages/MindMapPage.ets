// 思维图页：动态图谱实时生长，展示节点数与关键节点。
import { MindNode } from '../data/Models';
import { Theme } from '../theme/Theme';
import { meetingContext } from '../agents/MeetingContext';
import { agentBus } from '../agents/AgentBus';
import { eventBus, Topics } from '../common/EventBus';
import { MindMapView } from '../components/MindMapView';

@Component
export struct MindMapPage {
  @State private nodes: MindNode[] = [];

  private graphSub: (p: ESObject) => void = (): void => {
    this.nodes = meetingContext.graphNodes.slice();
  };

  aboutToAppear(): void {
    eventBus.on(Topics.GRAPH_DELTA, this.graphSub);
    this.nodes = meetingContext.graphNodes.slice();
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.GRAPH_DELTA, this.graphSub);
  }

  private keyCount(): number {
    return this.nodes.filter((n: MindNode) => n.isKey).length;
  }

  build() {
    Column({ space: 10 }) {
      Row() {
        Text('动态思维图')
          .fontSize(22)
          .fontWeight(FontWeight.Bold)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        Button('语义合并')
          .fontSize(13)
          .backgroundColor(Theme.GLASS_CARD)
          .onClick((): void => {
            const m = agentBus.createMessage('ui', 'mindmap', 'graph.merge', {});
            agentBus.dispatch(m).catch((e: Object): void => {
              console.error(`[MindMap] merge dispatch: ${JSON.stringify(e)}`);
            });
          })
      }
      .width('100%')

      Row({ space: 16 }) {
        Text(`节点 ${this.nodes.length}`)
          .fontSize(13)
          .fontColor(Theme.ENERGY_CYAN)
        Text(`关键 ${this.keyCount()}`)
          .fontSize(13)
          .fontColor(Theme.ACCENT_PURPLE)
      }
      .width('100%')

      Column() {
        if (this.nodes.length === 0) {
          Column() {
            Text('等待会议内容生成图谱…')
              .fontSize(14)
              .fontColor(Theme.TEXT_SECONDARY)
          }
          .justifyContent(FlexAlign.Center)
          .height('100%')
        } else {
          MindMapView({ nodes: $nodes })
        }
      }
      .layoutWeight(1)
      .width('100%')
      .backgroundColor(Theme.GLASS_CARD)
      .borderRadius(20)
      .border({ width: 1, color: Theme.GLASS_BORDER })
    }
    .padding(14)
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
  }
}
