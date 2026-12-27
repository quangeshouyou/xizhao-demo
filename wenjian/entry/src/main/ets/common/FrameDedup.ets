// 画面去重：对抽帧做平均哈希（aHash），跳过相似画面，避免重复 OCR 与重复入会。
import { image } from '@kit.ImageKit';

export class FrameDedup {
  /** 读取 32×32 帧计算 1024 位平均哈希 */
  static async aHash(pm: image.PixelMap): Promise<string> {
    try {
      const info = await pm.getImageInfo();
      const w: number = info.size.width;
      const h: number = info.size.height;
      const buf: ArrayBuffer = new ArrayBuffer(w * h * 4);
      await pm.readPixelsToBuffer(buf);
      const u8: Uint8Array = new Uint8Array(buf);
      const lum: number[] = new Array<number>();
      let sum: number = 0;
      for (let i: number = 0; i < w * h; i++) {
        const r: number = u8[i * 4];
        const g: number = u8[i * 4 + 1];
        const b: number = u8[i * 4 + 2];
        const l: number = 0.299 * r + 0.587 * g + 0.114 * b;
        lum.push(l);
        sum += l;
      }
      if (lum.length === 0) {
        return '';
      }
      const avg: number = sum / lum.length;
      let bits: string = '';
      for (let i: number = 0; i < lum.length; i++) {
        bits += lum[i] >= avg ? '1' : '0';
      }
      return bits;
    } catch (e) {
      return '';
    }
  }

  /** 汉明距离 */
  static distance(a: string, b: string): number {
    const n: number = Math.min(a.length, b.length);
    let d: number = Math.abs(a.length - b.length);
    for (let i: number = 0; i < n; i++) {
      if (a.charAt(i) !== b.charAt(i)) {
        d++;
      }
    }
    return d;
  }

  /** 与近期画面相似则视为重复 */
  static isDuplicate(hash: string, recent: string[], threshold: number = 6): boolean {
    if (hash.length === 0) {
      return false;
    }
    for (const r of recent) {
      if (r.length > 0 && FrameDedup.distance(hash, r) <= threshold) {
        return true;
      }
    }
    return false;
  }
}
