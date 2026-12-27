// 犀照鸿蒙 PC 端入口：创建 2in1 窗口并加载主页面。
import { AbilityConstant, abilityAccessCtrl, Permissions, UIAbility, Want } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';

const TAG: string = 'XizhaoPC';
const MEDIA_PERMS: Permissions[] = ['ohos.permission.CAMERA', 'ohos.permission.MICROPHONE'];

export default class EntryAbility extends UIAbility {
  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, TAG, 'onCreate');
    this.requestMediaPermissions();
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(0x0000, TAG, 'loadContent failed: %{public}s', JSON.stringify(err));
      }
    });
  }

  /* 预先申请相机/麦克风权限，供 ArkWeb 页面（会议录音、现场照相）使用 */
  private requestMediaPermissions(): void {
    try {
      const at = abilityAccessCtrl.createAtManager();
      at.requestPermissionsFromUser(this.context, MEDIA_PERMS).then((res) => {
        hilog.info(0x0000, TAG, 'media perms: %{public}s', JSON.stringify(res.authResults));
      }).catch((e: Error) => {
        hilog.warn(0x0000, TAG, 'media perms failed: %{public}s', e.message);
      });
    } catch (e) {
      hilog.warn(0x0000, TAG, 'media perms exception');
    }
  }
}
