// 轻触感反馈：关键操作给一次短振动，提升"按下去有回应"的质感。
import { vibrator } from '@kit.SensorServiceKit';
import { BusinessError } from '@kit.BasicServicesKit';

export class Haptic {
  static tap(): void {
    try {
      const effect: vibrator.VibrateTime = { type: 'time', duration: 26 };
      const attr: vibrator.VibrateAttribute = { usage: 'touch' };
      vibrator.startVibration(effect, attr).catch((e: BusinessError): void => {
        console.error(`[Haptic] ${e.code} ${e.message}`);
      });
    } catch (e) {
      console.error(`[Haptic] ${JSON.stringify(e)}`);
    }
  }

  /** 严重质控告警：轻量提示震动（比普通点击稍长，不打断录音） */
  static alert(): void {
    try {
      const effect: vibrator.VibrateTime = { type: 'time', duration: 70 };
      const attr: vibrator.VibrateAttribute = { usage: 'notification' };
      vibrator.startVibration(effect, attr).catch((e: BusinessError): void => {
        console.error(`[Haptic] alert ${e.code} ${e.message}`);
      });
    } catch (e) {
      console.error(`[Haptic] alert ${JSON.stringify(e)}`);
    }
  }
}
