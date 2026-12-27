// 犀照智能轻提示（非侵入）：
// - 右上角小胶囊「提示 N」带红点；点击展开底部轻面板列出提示卡；
// - 前台每 10 秒拉取 GET /presence/push?device_id=&since=，失败静默下次重试；
// - 活跃活动（录制/三维扫描/协同扫描/采集）时 priority<4 仅累计角标不弹出；priority>=4 仅一条可关闭细横幅；
// - 不弹全屏、不震动、不响铃；支持“知道了”(read)/“忽略”(dismissed) 回执；
// - 对可映射的 suggested_commands 调用现有 intentMap/CommandBus 执行，不支持则提示在犀照桌面端执行。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { eventBus, Topics } from '../common/EventBus';
import { Clipboard } from '../common/Clipboard';
import {
  PushInbox,
  PushItem,
  PushParseResult,
  SuggestedCommand,
  buildAckBody,
  nextPushSince,
  parsePushResponse,
  pushPriorityColor,
  shouldPollPush
} from '../common/PresenceLogic';
import {
  PresenceHttpResult,
  PresenceTarget,
  presenceReporter,
  presenceRequest,
  presenceTarget,
  PRESENCE_TIMEOUT_MS
} from '../common/PresenceReporter';
import { presenceSettings } from '../common/PresenceSettings';
import { agentRepo } from '../agent/AgentRepository';
import { mapIntentCommand, MappedCommand } from '../command/IntentMap';
import { IntentCommand } from '../command/IntentClient';

const PUSH_POLL_MS: number = 10000;

interface AckTask {
  ids: string[];
  action: string;
}

@Component
export struct PushHintBar {
  @State private pushOn: boolean = true;
  @State private dnd: boolean = false;
  @State private expanded: boolean = false;
  @State private items: PushItem[] = [];
  @State private unread: number = 0;
  @State private banner: PushItem | null = null;
  @State private confirmKey: string = '';

  private inbox: PushInbox = new PushInbox();
  private pollTimer: number = -1;
  private polling: boolean = false;
  private disposed: boolean = false;
  private lastSince: string = '';
  private deviceId: string = '';
  private foreground: boolean = true;
  private ackQueue: AckTask[] = [];
  private ackSending: boolean = false;

  private settingsSub: (p: Record<string, Object>) => void = (p): void => {
    this.pushOn = p['enabled'] !== false;
    this.dnd = p['dnd'] === true;
    this.applySettings();
  };

  private activitySub: (p: Record<string, Object>) => void = (p): void => {
    const activity: string = (p['activity'] as string) ?? '';
    if (this.inbox.onActivityChanged(activity, this.dnd)) {
      this.syncUi();
    }
  };

  private foregroundSub: (p: Record<string, Object>) => void = (p): void => {
    this.foreground = p['foreground'] === true;
    this.applyForeground();
  };

  aboutToAppear(): void {
    this.disposed = false;
    eventBus.on(Topics.PRESENCE_SETTINGS, this.settingsSub);
    eventBus.on(Topics.PRESENCE_ACTIVITY, this.activitySub);
    eventBus.on(Topics.PRESENCE_FOREGROUND, this.foregroundSub);
    const boot = async (): Promise<void> => {
      try {
        const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
        await presenceSettings.ensureInit(ctx);
        await agentRepo.ensureInit(ctx);
        await presenceReporter.ensureInit(ctx);
      } catch (e) {
        // 初始化失败保持默认（启用），网络未配置时轮询会静默跳过
      }
      if (this.disposed) {
        return;
      }
      const s = presenceSettings.get();
      this.pushOn = s.enabled;
      this.dnd = s.dnd;
      this.deviceId = presenceReporter.getDeviceId();
      this.foreground = presenceReporter.isForeground();
      this.applySettings();
    };
    void boot();
  }

  aboutToDisappear(): void {
    this.disposed = true;
    eventBus.off(Topics.PRESENCE_SETTINGS, this.settingsSub);
    eventBus.off(Topics.PRESENCE_ACTIVITY, this.activitySub);
    eventBus.off(Topics.PRESENCE_FOREGROUND, this.foregroundSub);
    this.stopPolling();
  }

  private applySettings(): void {
    if (!this.pushOn) {
      this.stopPolling();
      this.expanded = false;
      this.lastSince = '';
      this.inbox.reset();
      this.syncUi();
      return;
    }
    if (this.dnd) {
      if (this.inbox.getBanner() !== null) {
        this.inbox.dismissBanner();
        this.syncUi();
      }
    }
    this.applyForeground();
  }

  private applyForeground(): void {
    if (!shouldPollPush({ enabled: this.pushOn, dnd: this.dnd }, this.foreground)) {
      this.stopPolling();
      return;
    }
    if (this.pollTimer === -1) {
      this.pollTimer = setInterval((): void => {
        this.poll();
      }, PUSH_POLL_MS);
    }
    this.poll();
  }

  private stopPolling(): void {
    if (this.pollTimer !== -1) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
  }

  private syncUi(): void {
    this.items = this.inbox.list();
    this.unread = this.inbox.unreadCount();
    this.banner = this.inbox.getBanner();
  }

  private async poll(): Promise<void> {
    if (this.polling || this.disposed || !this.pushOn || !this.foreground) {
      return;
    }
    const target: PresenceTarget = presenceTarget(false);
    if (!target.configured) {
      return;
    }
    if (this.deviceId.length === 0) {
      this.deviceId = presenceReporter.getDeviceId();
      if (this.deviceId.length === 0) {
        return;
      }
    }
    const url: string = `${target.base}/presence/push?device_id=${encodeURIComponent(this.deviceId)}` +
      `&since=${encodeURIComponent(this.lastSince)}`;
    this.polling = true;
    let res: PresenceHttpResult;
    try {
      res = await presenceRequest('GET', url, target.headers, '', PRESENCE_TIMEOUT_MS);
    } finally {
      this.polling = false;
    }
    if (this.disposed || !this.pushOn) {
      return;
    }
    if (!res.ok || res.status !== 200) {
      return; // 断网/鉴权失败静默，下次轮询重试
    }
    const parsed: PushParseResult = parsePushResponse(res.status, res.body);
    if (!parsed.ok || parsed.pushes.length === 0) {
      return;
    }
    this.lastSince = nextPushSince(this.lastSince, parsed.pushes);
    const activity: string = presenceReporter.getActivity();
    this.inbox.ingest(parsed.pushes, activity, this.dnd);
    this.syncUi();
  }

  private ack(id: string, action: string): void {
    this.inbox.ack(id, action);
    if (this.confirmKey.length > 0 && this.confirmKey.indexOf(id) === 0) {
      this.confirmKey = '';
    }
    this.syncUi();
    this.ackQueue.push({ ids: [id], action: action === 'dismissed' ? 'dismissed' : 'read' });
    this.flushAck();
  }

  private async flushAck(): Promise<void> {
    if (this.ackSending || this.ackQueue.length === 0 || this.disposed) {
      return;
    }
    const target: PresenceTarget = presenceTarget(true);
    if (!target.configured || this.deviceId.length === 0) {
      this.ackQueue = [];
      return;
    }
    const task: AckTask = this.ackQueue.shift() as AckTask;
    this.ackSending = true;
    try {
      const body: string = JSON.stringify(buildAckBody(this.deviceId, task.ids, task.action));
      await presenceRequest('POST', `${target.base}/presence/push/ack`, target.headers, body, PRESENCE_TIMEOUT_MS);
    } catch (e) {
      // 回执失败静默
    } finally {
      this.ackSending = false;
    }
    if (this.ackQueue.length > 0) {
      this.flushAck();
    }
  }

  private closeBanner(): void {
    this.inbox.dismissBanner();
    this.syncUi();
  }

  private bannerTitle(): string {
    const b: PushItem | null = this.banner;
    return b === null ? '' : (b.title.length > 0 ? b.title : '犀照提示');
  }

  private bannerBody(): string {
    const b: PushItem | null = this.banner;
    return b === null ? '' : b.body;
  }

  private bannerColor(): string {
    const b: PushItem | null = this.banner;
    return b === null ? Theme.QUANTUM_BLUE : pushPriorityColor(b.priority);
  }

  private planFor(item: PushItem, cmd: SuggestedCommand): MappedCommand {
    const intentCmd: IntentCommand = {
      commandId: cmd.commandId,
      params: cmd.params,
      risk: 'read',
      requiresConfirm: false,
      confidence: 1,
      reason: 'push-suggestion'
    };
    return mapIntentCommand(intentCmd, 'text', item.title);
  }

  private cmdKey(item: PushItem, cmd: SuggestedCommand, idx: number): string {
    return `${item.id}_${idx}_${cmd.commandId}`;
  }

  private cmdLabel(item: PushItem, cmd: SuggestedCommand, idx: number): string {
    const plan: MappedCommand = this.planFor(item, cmd);
    if (plan.kind !== 'exec') {
      return '该功能在犀照桌面端执行';
    }
    const key: string = this.cmdKey(item, cmd, idx);
    if (plan.needConfirm && this.confirmKey === key) {
      return `再次点击确认：${plan.title}`;
    }
    return plan.title.length > 0 ? `执行：${plan.title}` : `执行：${cmd.commandId}`;
  }

  private canRun(item: PushItem, cmd: SuggestedCommand): boolean {
    return this.planFor(item, cmd).kind === 'exec';
  }

  private runCommand(item: PushItem, cmd: SuggestedCommand, idx: number): void {
    const plan: MappedCommand = this.planFor(item, cmd);
    if (plan.kind !== 'exec') {
      promptAction.showToast({ message: '该功能在犀照桌面端执行' });
      return;
    }
    const key: string = this.cmdKey(item, cmd, idx);
    if (plan.needConfirm && this.confirmKey !== key) {
      this.confirmKey = key;
      return;
    }
    this.confirmKey = '';
    const deny: string = plan.precheck !== null ? plan.precheck('text') : '';
    if (deny.length > 0) {
      promptAction.showToast({ message: deny });
      return;
    }
    let reply: string = '已执行。';
    try {
      reply = plan.run !== null ? plan.run('text') : '暂无可用执行器。';
      if (reply.length === 0) {
        reply = '已执行。';
      }
    } catch (e) {
      reply = '指令执行失败';
    }
    promptAction.showToast({ message: reply });
  }

  private refText(item: PushItem): string {
    const r = item.ref;
    if (r.label.length > 0) {
      return r.label;
    }
    if (r.id.length > 0) {
      return `${r.type.length > 0 ? r.type + ' ' : ''}${r.id}`;
    }
    return '';
  }

  private copyRef(item: PushItem): void {
    const r = item.ref;
    const text: string = r.id.length > 0 ? r.id : (r.label.length > 0 ? r.label : '');
    if (text.length === 0) {
      return;
    }
    Clipboard.copy(text).then((): void => {
      promptAction.showToast({ message: '已复制引用' });
    }).catch((e: Object): void => {
      promptAction.showToast({ message: `复制失败：${JSON.stringify(e)}` });
    });
  }

  private openOnDesktop(item: PushItem): void {
    const text: string = this.refText(item);
    if (text.length > 0) {
      Clipboard.copy(item.ref.id.length > 0 ? item.ref.id : text).catch((): void => {});
    }
    promptAction.showToast({ message: '该提示请在犀照桌面端查看' });
  }

  @Builder
  PushCard(item: PushItem) {
    Column({ space: 6 }) {
      Row({ space: 8 }) {
        Column()
          .width(4)
          .height(38)
          .borderRadius(2)
          .backgroundColor(pushPriorityColor(item.priority))
        Column({ space: 2 }) {
          Text(item.title.length > 0 ? item.title : '犀照提示')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor(Theme.TEXT_PRIMARY)
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          if (item.body.length > 0) {
            Text(item.body)
              .fontSize(11)
              .fontColor(Theme.TEXT_SECONDARY)
              .lineHeight(16)
              .maxLines(4)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)
        Text(`P${item.priority}`)
          .fontSize(9)
          .fontColor(pushPriorityColor(item.priority))
          .padding({ left: 5, right: 5, top: 2, bottom: 2 })
          .backgroundColor('rgba(15,23,42,0.04)')
          .borderRadius(6)
      }
      .width('100%')
      .alignItems(VerticalAlign.Top)

      if (this.refText(item).length > 0) {
        Row({ space: 6 }) {
          Text(`引用：${this.refText(item)}`)
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .layoutWeight(1)
            .onClick((): void => { this.copyRef(item); })
          Text('在桌面查看')
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
            .padding({ left: 6, right: 6, top: 3, bottom: 3 })
            .backgroundColor(Theme.GLASS_STRONG)
            .borderRadius(8)
            .onClick((): void => { this.openOnDesktop(item); })
        }
        .width('100%')
      }

      if (item.suggestedCommands.length > 0) {
        Column({ space: 4 }) {
          ForEach(item.suggestedCommands, (cmd: SuggestedCommand, idx: number) => {
            Text(this.cmdLabel(item, cmd, idx))
              .fontSize(11)
              .fontColor(this.canRun(item, cmd) ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
              .width('100%')
              .padding({ left: 10, right: 10, top: 7, bottom: 7 })
              .backgroundColor(this.canRun(item, cmd) ? 'rgba(47,107,255,0.08)' : 'rgba(15,23,42,0.03)')
              .borderRadius(10)
              .onClick((): void => { this.runCommand(item, cmd, idx); })
          }, (cmd: SuggestedCommand, idx: number) => this.cmdKey(item, cmd, idx))
        }
        .width('100%')
      }

      Row({ space: 8 }) {
        Blank()
        Text('忽略')
          .fontSize(11)
          .fontColor(Theme.TEXT_TERTIARY)
          .padding({ left: 10, right: 10, top: 5, bottom: 5 })
          .backgroundColor(Theme.GLASS_STRONG)
          .borderRadius(9)
          .onClick((): void => { this.ack(item.id, 'dismissed'); })
        Text('知道了')
          .fontSize(11)
          .fontColor('#FFFFFF')
          .padding({ left: 12, right: 12, top: 5, bottom: 5 })
          .backgroundColor(Theme.QUANTUM_BLUE)
          .borderRadius(9)
          .onClick((): void => { this.ack(item.id, 'read'); })
      }
      .width('100%')
    }
    .width('100%')
    .padding(10)
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  build() {
    Stack({ alignContent: Alignment.TopEnd }) {
      if (this.pushOn) {
        // 右上角胶囊：提示 N 带红点（有未读时）
        Row({ space: 5 }) {
          Text(`提示 ${this.unread}`)
            .fontSize(11)
            .fontWeight(this.unread > 0 ? FontWeight.Medium : FontWeight.Normal)
            .fontColor(this.unread > 0 ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
          if (this.unread > 0) {
            Circle({ width: 7, height: 7 })
              .fill(Theme.ERROR)
          }
        }
        .height(28)
        .padding({ left: 10, right: 10 })
        .margin({ top: 10, right: 12 })
        .backgroundColor('rgba(255,255,255,0.86)')
        .backgroundBlurStyle(BlurStyle.Thin)
        .border({ width: 1, color: 'rgba(255,255,255,0.95)' })
        .borderRadius(14)
        .shadow({ radius: 14, color: Theme.SHADOW, offsetY: 4 })
        .onClick((): void => {
          this.expanded = !this.expanded;
        })

        // priority>=4 仅一条细横幅（可关闭，不阻塞操作）
        if (this.banner !== null) {
          Row() {
            Row({ space: 8 }) {
              Column()
                .width(3)
                .height(30)
                .borderRadius(2)
                .backgroundColor(this.bannerColor())
              Column({ space: 1 }) {
                Text(this.bannerTitle())
                  .fontSize(12)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                if (this.bannerBody().length > 0) {
                  Text(this.bannerBody())
                    .fontSize(10)
                    .fontColor(Theme.TEXT_SECONDARY)
                    .maxLines(1)
                    .textOverflow({ overflow: TextOverflow.Ellipsis })
                }
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)
              Text('关闭')
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
                .padding({ left: 6, right: 6, top: 4, bottom: 4 })
                .onClick((): void => { this.closeBanner(); })
            }
            .width('100%')
            .padding({ left: 10, right: 8, top: 6, bottom: 6 })
            .backgroundColor('rgba(255,255,255,0.92)')
            .backgroundBlurStyle(BlurStyle.Thin)
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(14)
            .shadow({ radius: 12, color: Theme.SHADOW, offsetY: 4 })
            .onClick((): void => {
              this.expanded = true;
            })
          }
          .width('100%')
          .padding({ left: 12, right: 12 })
          .margin({ top: 46 })
        }
      }

      if (this.expanded && this.pushOn) {
        Stack({ alignContent: Alignment.Bottom }) {
          Column()
            .width('100%')
            .height('100%')
            .backgroundColor('rgba(15,23,42,0.16)')
            .onClick((): void => { this.expanded = false; })

          Column({ space: 8 }) {
            Row({ space: 8 }) {
              Text('犀照智能提示')
                .fontSize(15)
                .fontWeight(FontWeight.Bold)
                .fontColor(Theme.TEXT_PRIMARY)
              Text(`${this.unread} 条未读`)
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
              Blank()
              Text('收起')
                .fontSize(11)
                .fontColor(Theme.QUANTUM_BLUE)
                .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                .onClick((): void => { this.expanded = false; })
            }
            .width('100%')

            if (this.items.length === 0) {
              Text('暂无未读提示')
                .fontSize(12)
                .fontColor(Theme.TEXT_TERTIARY)
                .width('100%')
                .textAlign(TextAlign.Center)
                .padding({ top: 24, bottom: 24 })
            } else {
              Scroll() {
                Column({ space: 8 }) {
                  ForEach(this.items, (item: PushItem) => {
                    this.PushCard(item)
                  }, (item: PushItem) => item.id)
                }
                .width('100%')
              }
              .width('100%')
              .layoutWeight(1)
              .scrollBar(BarState.Off)
            }
          }
          .width('100%')
          .height('58%')
          .padding({ left: 14, right: 14, top: 12, bottom: 18 })
          .backgroundColor(Theme.BG_DEEP)
          .borderRadius({ topLeft: 20, topRight: 20 })
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .shadow({ radius: 26, color: 'rgba(15,23,42,0.18)', offsetY: -4 })
          .onClick((): void => { /* 面板自身消费点击 */ })
        }
        .width('100%')
        .height('100%')
      }
    }
    .width('100%')
    .height('100%')
    .hitTestBehavior(this.expanded ? HitTestMode.Default : HitTestMode.Transparent)
  }
}
