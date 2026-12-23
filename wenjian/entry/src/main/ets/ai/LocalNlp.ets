// 端侧语言处理：优先调用鸿蒙 NaturalLanguageKit（端侧分词/实体），失败时用本地规则分词。
import { textProcessing } from '@kit.NaturalLanguageKit';

const STOP: string[] = [
  '的', '了', '是', '在', '和', '与', '及', '或', '对', '把', '被', '让', '给',
  '这', '那', '个', '我们', '你们', '他们', '一个', '什么', '怎么', '为什么',
  '可以', '需要', '进行', '关于', '然后', '就是', '还是', '但是', '因为', '所以'
];

export class LocalNlp {
  private static inited: boolean = false;
  private static available: boolean = false;

  private static async ensure(): Promise<boolean> {
    if (LocalNlp.inited) {
      return LocalNlp.available;
    }
    LocalNlp.inited = true;
    try {
      LocalNlp.available = await textProcessing.init();
    } catch (e) {
      LocalNlp.available = false;
      console.error(`[LocalNlp] init failed: ${JSON.stringify(e)}`);
    }
    return LocalNlp.available;
  }

  static async words(text: string): Promise<string[]> {
    const ok: boolean = await LocalNlp.ensure();
    if (ok) {
      try {
        const segs: textProcessing.WordSegment[] = await textProcessing.getWordSegment(text);
        const out: string[] = [];
        for (const s of segs) {
          const w: string = s.word.trim();
          if (w.length > 0 && STOP.indexOf(w) < 0) {
            out.push(w);
          }
        }
        if (out.length > 0) {
          return out;
        }
      } catch (e) {
        console.error(`[LocalNlp] segment failed: ${JSON.stringify(e)}`);
      }
    }
    return LocalNlp.fallbackWords(text);
  }

  static async keywords(text: string, top: number): Promise<string[]> {
    const words: string[] = await LocalNlp.words(text);
    const count: Map<string, number> = new Map<string, number>();
    for (const w of words) {
      if (w.length < 2) {
        continue;
      }
      count.set(w, (count.get(w) ?? 0) + 1);
    }
    const keys: string[] = [];
    count.forEach((v: number, k: string): void => {
      keys.push(`${k}`);
    });
    keys.sort((a: string, b: string): number => (count.get(b) ?? 0) - (count.get(a) ?? 0));
    return keys.slice(0, top);
  }

  static isOnDevice(): boolean {
    return LocalNlp.available;
  }

  private static fallbackWords(text: string): string[] {
    const out: string[] = [];
    const chunks: string[] = text.split(/[^\u4e00-\u9fa5A-Za-z0-9]+/);
    for (const c of chunks) {
      if (c.length === 0) {
        continue;
      }
      if (/[\u4e00-\u9fa5]/.test(c)) {
        if (c.length <= 2) {
          out.push(c);
        } else {
          for (let i: number = 0; i < c.length - 1; i++) {
            const w: string = c.substring(i, i + 2);
            if (STOP.indexOf(w) < 0) {
              out.push(w);
            }
          }
        }
      } else {
        out.push(c.toLowerCase());
      }
    }
    return out;
  }
}
