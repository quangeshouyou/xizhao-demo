// 相机自检：逐项检查权限、设备枚举、拍照档位，帮助定位“获取失败”的真实原因。
import { camera } from '@kit.CameraKit';
import { abilityAccessCtrl, bundleManager, common, Permissions } from '@kit.AbilityKit';

export class CameraDiagnostics {
  static async run(context: common.UIAbilityContext): Promise<string> {
    const lines: string[] = [];
    const perms: Permissions[] = ['ohos.permission.CAMERA'];
    try {
      const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
      const res = await at.requestPermissionsFromUser(context, perms);
      lines.push(`授权详情：${JSON.stringify(res)}`);
      const info: bundleManager.BundleInfo = await bundleManager.getBundleInfoForSelf(
        bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION);
      const st: number = at.checkAccessTokenSync(info.appInfo.accessTokenId, 'ohos.permission.CAMERA');
      lines.push(`授权后状态：${st === 0 ? '已授权' : `未授权（${st}）`}`);
    } catch (e) {
      lines.push(`权限检查失败：${JSON.stringify(e)}`);
    }
    try {
      const mgr: camera.CameraManager = camera.getCameraManager(context);
      const devs: camera.CameraDevice[] = mgr.getSupportedCameras();
      lines.push(`可用摄像头：${devs.length} 个`);
      for (const d of devs) {
        lines.push(`- ${d.cameraId}｜位置 ${d.cameraPosition}｜类型 ${d.cameraType}`);
      }
      if (devs.length > 0) {
        const cap: camera.CameraOutputCapability =
          mgr.getSupportedOutputCapability(devs[0], camera.SceneMode.NORMAL_PHOTO);
        lines.push(`拍照档位：${cap.photoProfiles.length} 个`);
        if (cap.photoProfiles.length > 0) {
          const p: camera.Profile = cap.photoProfiles[0];
          lines.push(`首选档位：${p.size.width}x${p.size.height}`);
        }
      }
    } catch (e) {
      lines.push(`相机枚举失败：${JSON.stringify(e)}`);
    }
    return lines.join('\n');
  }
}
