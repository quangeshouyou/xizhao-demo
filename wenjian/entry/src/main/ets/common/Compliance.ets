// 合规与隐私：首次启动同意、协议文本、撤回同意。
import { preferences } from '@kit.ArkData';
import { common } from '@kit.AbilityKit';

const STORE: string = 'compliance';
const KEY_AGREED: string = 'privacy_agreed_version';

export const PRIVACY_VERSION: string = '1.0';
export const PRIVACY_DATE: string = '2026-12-02';

export const PRIVACY_TEXT: string = `闻简隐私政策（版本 ${PRIVACY_VERSION}，${PRIVACY_DATE}）

一、我们处理哪些信息
1. 麦克风音频：仅在你点击“开始会议”或“导入会议视频”后采集，用于实时转写与会议纪要。
2. 相机画面：仅在你点击“扫描大屏”或“连续看屏”后采集，用于识别大屏/白板文字。
3. 你主动输入的内容：会议标题、指令、上传的文档/图片/视频。
4. 本机配置：你填写的 API 地址与密钥，仅保存在本机应用沙箱。

二、信息如何被使用
1. 音频、画面、文本用于生成实时字幕、纪要、思维图、待办和会议总结。
2. 未配置云端服务时，识别与整理在本机完成。
3. 当你自行配置 DeepSeek、豆包等服务后，相关音频/文本/画面会发送至你配置的服务商，按其隐私政策处理；不配置则不会上传。

三、权限说明
1. 麦克风：会议录音与实时转写。
2. 相机：扫描大屏、连续看屏。
3. 网络：调用你配置的云端模型服务、下载模型。
4. 振动：操作反馈。
以上权限均可拒绝或在系统设置中随时关闭；拒绝后对应功能不可用，但不影响其他功能。

四、存储与保留
会议数据、导出文件、扫描照片保存在本机应用沙箱；卸载应用即删除。你可在设置中撤回同意、清除本地数据。

五、你的权利
你可以查看、复制、导出、删除本机会议数据；可以拒绝或撤回授权；撤回后需重新同意才能使用相关功能。

六、未成年人
未成年人应在监护人陪同下阅读并同意本政策后使用。

七、联系我们
如对本政策有疑问，可通过应用市场开发者联系方式与我们联系。

八、更新
政策更新后会在应用内提示，需重新同意。`;

export const TERMS_TEXT: string = `闻简用户协议（版本 ${PRIVACY_VERSION}，${PRIVACY_DATE}）

1. 本应用提供会议录音转写、纪要、思维图、总结与文档导出能力，生成结果仅供参考，重要决策请人工核对。
2. 你需自行取得会议参与者的录音/拍摄同意，不得违反法律法规或侵犯他人合法权益。
3. 你自行配置的第三方 API 服务由你与服务商约定，费用、额度、数据安全由你自行承担。
4. 不得利用本应用制作、传播违法内容，不得逆向、破解或干扰服务。
5. 应用按“现状”提供，因模型误差、网络中断、设备故障造成的损失，我们在法律允许范围内不承担责任。
6. 本协议适用中华人民共和国法律。`;

export const PERMISSION_TEXT: string = `权限使用说明

麦克风：用于会议实时转写与视频导入收听。
相机：用于扫描大屏、连续看屏识别画面文字。
网络：用于访问你配置的云端模型与你主动发起的联网请求。
振动：用于按钮操作反馈。

以上权限只在对应功能被主动触发时使用；可随时在系统设置中关闭。`;

export class Compliance {
  private static store: preferences.Preferences | null = null;

  static async init(context: common.UIAbilityContext): Promise<void> {
    if (Compliance.store === null) {
      Compliance.store = await preferences.getPreferences(context, STORE);
    }
  }

  static async agreed(context: common.UIAbilityContext): Promise<boolean> {
    await Compliance.init(context);
    if (Compliance.store === null) {
      return false;
    }
    const v: string = await Compliance.store.get(KEY_AGREED, '') as string;
    return v === PRIVACY_VERSION;
  }

  static async agree(context: common.UIAbilityContext): Promise<void> {
    await Compliance.init(context);
    if (Compliance.store === null) {
      return;
    }
    await Compliance.store.put(KEY_AGREED, PRIVACY_VERSION);
    await Compliance.store.flush();
  }

  static async withdraw(context: common.UIAbilityContext): Promise<void> {
    await Compliance.init(context);
    if (Compliance.store === null) {
      return;
    }
    await Compliance.store.delete(KEY_AGREED);
    await Compliance.store.flush();
  }
}
