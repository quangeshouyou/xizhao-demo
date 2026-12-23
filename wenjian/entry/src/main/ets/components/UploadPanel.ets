// 上传面板：把文档 / 图片 / 视频 / 语音内容注入知识库，实时优化纪要与思维图。
// 生产环境应接入 @kit.CoreFileKit 的 picker.DocumentViewPicker / PhotoViewPicker 选择真实文件。
import { Topics } from '../common/EventBus';
import { agentBus } from '../agents/AgentBus';
import { Theme } from '../theme/Theme';
import { stepReporter } from '../common/StepReporter';
import { promptAction } from '@kit.ArkUI';

@Component
export struct UploadPanel {
  @State private kind: string = 'doc';
  @State private content: string = '';

  private kinds: string[] = ['doc', 'img', 'video', 'audio'];

  build() {
    Column() {
      Text('上传资料，实时优化纪要与思维图')
        .fontSize(14)
        .fontColor(Theme.TEXT_SECONDARY)
        .margin({ bottom: 10 })

      // 类型标签：自动换行，避免窄屏横向溢出
      Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
        ForEach(this.kinds, (k: string) => {
          Text(k.toUpperCase())
            .fontSize(12)
            .fontColor(this.kind === k ? Theme.BG_DEEP : Theme.TEXT_PRIMARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .padding({ left: 12, right: 12, top: 6, bottom: 6 })
            .margin({ right: 8, bottom: 6 })
            .backgroundColor(this.kind === k ? Theme.ENERGY_CYAN : Theme.GLASS_CARD)
            .borderRadius(14)
            .onClick((): void => { this.kind = k; })
        }, (k: string) => k)
      }
      .width('100%')

      TextArea({ placeholder: '粘贴文档要点 / 图片描述 / 视频字幕 / 语音转写…', text: this.content })
        .fontSize(14)
        .fontColor(Theme.TEXT_PRIMARY)
        .backgroundColor(Theme.GLASS_CARD)
        .height(80)
        .margin({ top: 10 })
        .onChange((v: string): void => { this.content = v; })

      Button('注入知识库')
        .width('100%')
        .margin({ top: 10 })
        .backgroundColor(Theme.QUANTUM_BLUE)
        .onClick((): void => { this.submit(); })
    }
    .padding(14)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(18)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  private submit(): void {
    if (this.content.trim().length === 0) {
      promptAction.showToast({ message: '请输入要加入知识库的内容' });
      return;
    }
    // 仅通过 AgentBus 投递一次，避免 eventBus.emit + agentBus.dispatch 双投递导致重复入库
    const msg = agentBus.createMessage('ui', 'multimodal', Topics.UPLOAD_FILE, {
      type: this.kind, content: this.content, source: 'upload'
    });
    agentBus.dispatch(msg).then((): void => {
      promptAction.showToast({ message: '已加入知识库（可查看全文/编辑/删除）' });
    }).catch((e: Object): void => {
      console.error(`[Upload] multimodal dispatch: ${JSON.stringify(e)}`);
      promptAction.showToast({ message: `加入知识库失败：${e instanceof Error ? e.message : JSON.stringify(e)}` });
    });
    const d: Record<string, Object> = {};
    d['kind'] = this.kind;
    d['length'] = this.content.length;
    stepReporter.step('knowledge', 'uploaded', undefined, undefined, 'ok', d);
    this.content = '';
  }
}
