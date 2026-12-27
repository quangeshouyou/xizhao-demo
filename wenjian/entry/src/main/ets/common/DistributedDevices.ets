// 多设备发现：列出可信/可用设备，提示开启超级终端后由系统相机路由到手机镜头。
import { distributedDeviceManager } from '@kit.DistributedServiceKit';

export interface NearbyDevice {
  name: string;
  type: string;
}

export class DistributedDevices {
  static list(): NearbyDevice[] {
    const out: NearbyDevice[] = [];
    try {
      const dm: distributedDeviceManager.DeviceManager =
        distributedDeviceManager.createDeviceManager('com.meetingmaster.agent');
      const arr: distributedDeviceManager.DeviceBasicInfo[] = dm.getAvailableDeviceListSync();
      for (const d of arr) {
        out.push({ name: d.deviceName, type: d.deviceType });
      }
    } catch (e) {
      console.error(`[Devices] list failed: ${JSON.stringify(e)}`);
    }
    return out;
  }

  static count(): number {
    return DistributedDevices.list().length;
  }
}
