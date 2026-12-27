// 真实文件 I/O：应用沙箱内读写（TTS 音频、纪要导出、渲染产物、审计日志）。
// 使用 HarmonyOS @kit.CoreFileKit，不依赖任何 Node/原生库，保证 HAP 可编译。
import { fileIo } from '@kit.CoreFileKit';
import { common } from '@kit.AbilityKit';
import { util } from '@kit.ArkTS';

export class FileUtil {
  private static filesDir: string = '';
  private static cacheDir: string = '';
  private static ready: boolean = false;

  /** 应用启动时注入沙箱目录 */
  static init(context: common.UIAbilityContext): void {
    FileUtil.filesDir = context.filesDir;
    FileUtil.cacheDir = context.cacheDir;
    FileUtil.ready = true;
  }

  static isReady(): boolean {
    return FileUtil.ready;
  }

  static filesPath(rel: string): string {
    return `${FileUtil.filesDir}/${rel}`;
  }

  static filesDirPath(): string {
    return FileUtil.filesDir;
  }

  static cachePath(rel: string): string {
    return `${FileUtil.cacheDir}/${rel}`;
  }

  static exists(absPath: string): boolean {
    // 注意：accessSync 对不存在的路径不一定抛异常，会导致误判为存在；
    // 用 statSync 判断更可靠（不存在时抛 ENOENT）。
    try {
      fileIo.statSync(absPath);
      return true;
    } catch (e) {
      return false;
    }
  }

  /** 递归创建目录 */
  static ensureDir(dirPath: string): void {
    if (FileUtil.exists(dirPath)) {
      return;
    }
    try {
      fileIo.mkdirSync(dirPath, true);
    } catch (e) {
      // 并发创建时可能已存在，忽略
    }
  }

  /** 写入二进制（覆盖） */
  static writeBytes(absPath: string, data: ArrayBuffer): void {
    if (!FileUtil.ready) {
      throw new Error('FILE_UTIL_NOT_INITIALIZED');
    }
    // 兜底创建父目录，避免 openSync 因上级目录缺失抛出 13900002(ENOENT)
    const slash: number = absPath.lastIndexOf('/');
    if (slash > 0) {
      FileUtil.ensureDir(absPath.substring(0, slash));
    }
    const file: fileIo.File = fileIo.openSync(absPath,
      fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC);
    try {
      fileIo.writeSync(file.fd, data);
    } finally {
      fileIo.closeSync(file);
    }
  }

  /** 追加写入（审计日志 append-only） */
  static appendText(absPath: string, text: string): void {
    if (!FileUtil.ready) {
      throw new Error('FILE_UTIL_NOT_INITIALIZED');
    }
    const file: fileIo.File = fileIo.openSync(absPath,
      fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.APPEND);
    try {
      const enc: util.TextEncoder = new util.TextEncoder();
      fileIo.writeSync(file.fd, enc.encodeInto(text).buffer);
    } finally {
      fileIo.closeSync(file);
    }
  }

  static writeText(absPath: string, text: string): void {
    const enc: util.TextEncoder = new util.TextEncoder();
    const bytes: Uint8Array = enc.encodeInto(text);
    const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
    new Uint8Array(ab).set(bytes);
    FileUtil.writeBytes(absPath, ab);
  }

  static readBytes(absPath: string): ArrayBuffer {
    const file = fileIo.openSync(absPath, fileIo.OpenMode.READ_ONLY);
    try {
      const stat = fileIo.statSync(file.fd);
      const ab: ArrayBuffer = new ArrayBuffer(stat.size);
      const n: number = fileIo.readSync(file.fd, ab);
      return n < stat.size ? ab.slice(0, n) : ab;
    } finally {
      fileIo.closeSync(file);
    }
  }

  static readText(absPath: string): string {
    if (!FileUtil.exists(absPath)) {
      return '';
    }
    const stat: fileIo.Stat = fileIo.statSync(absPath);
    const size: number = stat.size;
    if (size <= 0) {
      return '';
    }
    const buf: ArrayBuffer = new ArrayBuffer(size);
    const file: fileIo.File = fileIo.openSync(absPath, fileIo.OpenMode.READ_ONLY);
    try {
      fileIo.readSync(file.fd, buf);
    } finally {
      fileIo.closeSync(file);
    }
    const dec: util.TextDecoder = util.TextDecoder.create('utf-8');
    return dec.decodeToString(new Uint8Array(buf));
  }

  /**
   * 原子写：同目录临时文件写入后 rename 替换。
   * rename 覆盖失败时采用“目标先改名为备份 → 临时文件改名目标 → 成功后删备份”策略，
   * 绝不先删除唯一目标文件；失败时尽量用备份恢复目标。
   */
  static atomicWriteBytes(absPath: string, data: ArrayBuffer): boolean {
    if (!FileUtil.ready) {
      return false;
    }
    const tmp: string = `${absPath}.tmp`;
    const bak: string = `${absPath}.bak`;
    try {
      FileUtil.writeBytes(tmp, data);
    } catch (e) {
      return false;
    }
    try {
      fileIo.renameSync(tmp, absPath);
      try {
        if (FileUtil.exists(bak)) {
          fileIo.unlinkSync(bak);
        }
      } catch (e) { /* 备份清理失败可忽略 */ }
      return true;
    } catch (firstErr) {
      // 目标可能已存在导致 rename 失败：先备份旧目标，绝不先删除唯一目标
      let movedBackup: boolean = false;
      try {
        if (FileUtil.exists(absPath)) {
          try {
            if (FileUtil.exists(bak)) {
              fileIo.unlinkSync(bak);
            }
          } catch (e) { /* 旧备份清理失败：继续尝试改名（可能失败） */ }
          fileIo.renameSync(absPath, bak);
          movedBackup = true;
        }
      } catch (bakErr) {
        movedBackup = false;
      }
      try {
        fileIo.renameSync(tmp, absPath);
        if (movedBackup) {
          try {
            if (FileUtil.exists(bak)) {
              fileIo.unlinkSync(bak);
            }
          } catch (e) { /* 忽略 */ }
        }
        return true;
      } catch (secondErr) {
        if (movedBackup && !FileUtil.exists(absPath)) {
          try {
            fileIo.renameSync(bak, absPath);
          } catch (restoreErr) { /* 保留备份与临时文件 */ }
        }
        return false;
      }
    }
  }

  static atomicWriteText(absPath: string, text: string): boolean {
    const enc: util.TextEncoder = new util.TextEncoder();
    const bytes: Uint8Array = enc.encodeInto(text);
    const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
    new Uint8Array(ab).set(bytes);
    return FileUtil.atomicWriteBytes(absPath, ab);
  }

  /** base64 → 文件（TTS 音频等） */
  static writeBase64(absPath: string, base64: string): void {
    const bytes: Uint8Array = new util.Base64Helper().decodeSync(base64);
    const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
    new Uint8Array(ab).set(bytes);
    FileUtil.writeBytes(absPath, ab);
  }
}
