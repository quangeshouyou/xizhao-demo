// 文本去重：归一化 + 二元组 Jaccard，用于帧 OCR、纪要、思维图、待办。
export class TextDedup {
  static norm(s: string): string {
    return s.toLowerCase().replace(/[\s，。；、,.;:：""''（）()【】\[\]!！?？-]/g, '');
  }

  static similar(a: string, b: string): boolean {
    const x: string = TextDedup.norm(a);
    const y: string = TextDedup.norm(b);
    if (x.length === 0 || y.length === 0) {
      return false;
    }
    if (x === y) {
      return true;
    }
    if (x.length >= 8 && y.length >= 8 && (x.indexOf(y) >= 0 || y.indexOf(x) >= 0)) {
      return true;
    }
    if (x.length < 6 || y.length < 6) {
      return false;
    }
    const set = (s: string): Set<string> => {
      const out: Set<string> = new Set<string>();
      for (let i: number = 0; i < s.length - 1; i++) {
        out.add(s.substring(i, i + 2));
      }
      return out;
    };
    const sa: Set<string> = set(x);
    const sb: Set<string> = set(y);
    let inter: number = 0;
    sa.forEach((g: string): void => { if (sb.has(g)) { inter++; } });
    const union: number = sa.size + sb.size - inter;
    return union > 0 && inter / union >= 0.82;
  }

  static isDuplicate(text: string, recent: string[]): boolean {
    for (const r of recent) {
      if (TextDedup.similar(text, r)) {
        return true;
      }
    }
    return false;
  }

  static unique(list: string[]): string[] {
    const out: string[] = [];
    for (const item of list) {
      if (item.trim().length === 0 || TextDedup.isDuplicate(item, out)) {
        continue;
      }
      out.push(item.trim());
    }
    return out;
  }
}
