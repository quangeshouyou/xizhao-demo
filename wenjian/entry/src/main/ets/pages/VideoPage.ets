// 讲解视频页：分镜预览 / 生成进度 / 质检结果 / 成片播放。
import { Theme } from '../theme/Theme';
import { meetingContext } from '../agents/MeetingContext';
import { agentBus } from '../agents/AgentBus';
import { eventBus, Topics } from '../common/EventBus';
import { PreviewScene, remotionRenderer } from '../video/RemotionRenderer';

@Component
export struct VideoPage {
  @State private topic: string = '本次会议讲解';
  @State private scenes: PreviewScene[] = [];
  @State private status: string = '';
  @State private progress: number = 0;
  @State private videoUri: string = '';
  @State private qaPassed: boolean = true;

  private controller: VideoController = new VideoController();

  private storySub: (p: Record<string, Object>) => void = (): void => {
    if (meetingContext.storyboard !== null) {
      this.scenes = remotionRenderer.preview(meetingContext.storyboard);
      this.status = `分镜已生成：${this.scenes.length} 场`;
      this.progress = 40;
    }
  };
  private narrSub: (p: Record<string, Object>) => void = (p): void => {
    const id = (p['sceneId'] as string) ?? '';
    const audio: string = (p['audioUri'] as string) ?? '';
    const durMs: number = (p['durationMs'] as number) ?? 0;
    if (audio.length > 0) {
      this.status = `配音完成：${id}`;
      this.progress = Math.min(90, this.progress + 10);
    } else {
      // 未合成音频时如实说明（TTS 未配置/调用失败），不显示“配音完成”误导用户
      this.status = `配音未合成：${id}（TTS 不可用，按字数估算约 ${Math.max(1, Math.round(durMs / 1000))} 秒）`;
    }
  };
  private renderSub: (p: Record<string, Object>) => void = (p): void => {
    const pass = (p['qaPassed'] as boolean) ?? false;
    const uri = (p['videoUri'] as string) ?? '';
    this.qaPassed = pass;
    if (uri.length > 0) {
      this.videoUri = uri;
      this.status = pass ? '成片已就绪，可直接播放' : '成片已就绪（质检有告警）';
    } else {
      this.status = pass ? '视频渲染完成，质检通过' : '视频已生成，质检有告警';
    }
    this.progress = 100;
  };

  aboutToAppear(): void {
    eventBus.on(Topics.STORYBOARD_READY, this.storySub);
    eventBus.on(Topics.NARRATION_READY, this.narrSub);
    eventBus.on(Topics.RENDER_READY, this.renderSub);
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.STORYBOARD_READY, this.storySub);
    eventBus.off(Topics.NARRATION_READY, this.narrSub);
    eventBus.off(Topics.RENDER_READY, this.renderSub);
    this.controller.stop();
  }

  build() {
    Column({ space: 12 }) {
      Row() {
        Column({ space: 2 }) {
          Text('程序化讲解视频')
            .fontSize(24)
            .fontWeight(FontWeight.Bold)
            .fontColor(Theme.TEXT_PRIMARY)
          Text('会议内容 → 分镜 → 豆包配音 → 第三方渲染 → 成片')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
        }
        .alignItems(HorizontalAlign.Start)
        Blank()
        if (this.videoUri.length > 0) {
          Text(this.qaPassed ? '质检通过' : '有告警')
            .fontSize(10)
            .fontColor(this.qaPassed ? Theme.SUCCESS : Theme.WARNING)
            .padding({ left: 9, right: 9, top: 5, bottom: 5 })
            .backgroundColor(this.qaPassed ? 'rgba(16,185,129,0.12)' : 'rgba(245,158,11,0.14)')
            .borderRadius(10)
        }
      }
      .width('100%')
      .margin({ top: 4 })

      if (this.videoUri.length > 0) {
        Column() {
          Video({ src: this.videoUri, controller: this.controller })
            .width('100%')
            .height(220)
            .objectFit(ImageFit.Contain)
            .autoPlay(false)
            .controls(true)
            .borderRadius(16)
        }
        .padding(8)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .backgroundBlurStyle(BlurStyle.Thin)
        .borderRadius(20)
        .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
        .shadow({ radius: 20, color: Theme.SHADOW, offsetY: 8 })
      }

      TextInput({ placeholder: '讲解主题', text: this.topic })
        .fontSize(14)
        .fontColor(Theme.TEXT_PRIMARY)
        .backgroundColor(Theme.GLASS_CARD)
        .width('100%')
        .onChange((v: string): void => { this.topic = v; })

      Button(this.videoUri.length > 0 ? '重新生成' : '生成讲解视频')
        .width('100%')
        .type(ButtonType.Capsule)
        .backgroundColor(Theme.ACCENT_PURPLE)
        .fontColor('#FFFFFF')
        .shadow({ radius: 16, color: 'rgba(124,92,255,0.28)', offsetY: 6 })
        .onClick((): void => {
          this.progress = 10;
          this.status = '正在理解会议性质与意图…';
          const m = agentBus.createMessage('ui', 'video', Topics.VIDEO_GENERATE, {
            topic: this.topic
          });
          agentBus.dispatch(m).catch((e: Object): void => {
            this.progress = 0;
            this.status = `视频生成提交失败：${e instanceof Error ? e.message : JSON.stringify(e)}`;
          });
        })

      Row() {
        Text(this.status)
          .fontSize(12)
          .fontColor(Theme.TEXT_SECONDARY)
          .layoutWeight(1)
        Text(`${this.progress}%`)
          .fontSize(12)
          .fontColor(Theme.TEXT_TERTIARY)
      }
      .width('100%')

      Progress({ value: this.progress, total: 100, type: ProgressType.Linear })
        .width('100%')
        .color(Theme.ACCENT_PURPLE)
        .backgroundColor('rgba(15,23,42,0.06)')

      List({ space: 8 }) {
        ForEach(this.scenes, (s: PreviewScene, i: number) => {
          ListItem() {
            Row() {
              Column() {
                Text(`场景 ${i + 1} · ${s.visualKind}`)
                  .fontSize(11)
                  .fontColor(Theme.ACCENT_PURPLE)
                Text(s.title)
                  .fontSize(14)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                  .margin({ top: 3 })
                Text(s.narration)
                  .fontSize(11)
                  .fontColor(Theme.TEXT_SECONDARY)
                  .margin({ top: 3 })
                  .maxLines(2)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)
              Text(`${s.durationSec.toFixed(0)}s`)
                .fontSize(12)
                .fontColor(Theme.ENERGY_CYAN)
            }
            .padding(12)
            .width('100%')
            .backgroundColor(Theme.GLASS_STRONG)
            .borderRadius(14)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }, (s: PreviewScene) => s.sceneId)
      }
      .layoutWeight(1)
      .width('100%')
    }
    .padding(14)
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
  }
}
