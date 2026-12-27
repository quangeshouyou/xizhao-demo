// 统一运行时权限：麦克风 / 相机。先弹系统授权，拒绝后再引导到设置页。
import { abilityAccessCtrl, common, Permissions } from '@kit.AbilityKit';

export class PermissionService {
  private static async ensure(context: common.UIAbilityContext, perms: Permissions[]): Promise<boolean> {
    const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
    try {
      const res = await at.requestPermissionsFromUser(context, perms);
      console.info(`[Permission] request=${JSON.stringify(res)}`);
      let ok: boolean = true;
      for (const r of res.authResults) {
        if (r !== 0) {
          ok = false;
        }
      }
      if (ok) {
        return true;
      }
      try {
        const st: number[] = await at.requestPermissionOnSetting(context, perms);
        console.info(`[Permission] setting=${JSON.stringify(st)}`);
        let ok2: boolean = true;
        for (const r of st) {
          if (r !== 0) {
            ok2 = false;
          }
        }
        return ok2;
      } catch (e) {
        console.error(`[Permission] setting failed: ${JSON.stringify(e)}`);
        return false;
      }
    } catch (e) {
      console.error(`[Permission] request failed: ${JSON.stringify(e)}`);
      return false;
    }
  }

  static async microphone(context: common.UIAbilityContext): Promise<boolean> {
    const perms: Permissions[] = ['ohos.permission.MICROPHONE'];
    return await PermissionService.ensure(context, perms);
  }

  static async camera(context: common.UIAbilityContext): Promise<boolean> {
    const perms: Permissions[] = ['ohos.permission.CAMERA'];
    return await PermissionService.ensure(context, perms);
  }

  static async micAndCamera(context: common.UIAbilityContext): Promise<boolean> {
    const perms: Permissions[] = ['ohos.permission.MICROPHONE', 'ohos.permission.CAMERA'];
    return await PermissionService.ensure(context, perms);
  }
}
