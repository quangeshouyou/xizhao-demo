// 端侧抽取式摘要：按关键词给句子打分，抽真实原句，不生成、不编造。
import { LocalNlp } from './LocalNlp';

export interface LocalChunk {
  topic: string;
  keyPoints: string[];
  decisions: string[];
}

interface Scored {
  text: string;
  score: number;
}

export class LocalSummary {
  private static sentences(text: string): string[] {
    return text.split(/[。；;！!，,\n]/)
      .map((s: string) => s.trim())
      .filter((s: string) => s.length >= 4);
  }

  static async chunk(text: string): Promise<LocalChunk> {
    let sents: string[] = LocalSummary.sentences(text);
    const cleaned: string = text.trim();
    if (sents.length === 0) {
      if (cleaned.length === 0) {
        return { topic: '讨论', keyPoints: [], decisions: [] };
      }
      // 极短片段（实时分段早期）：直接把原句作为要点，保证纪要即时可见
      const t: string = cleaned.length > 60 ? cleaned.substring(0, 60) : cleaned;
      return { topic: cleaned.substring(0, 12), keyPoints: [t], decisions: [] };
    }
    const keys: string[] = await LocalNlp.keywords(text, 8);
    const scored: Scored[] = [];
    for (const s of sents) {
      let hit: number = 0;
      for (const k of keys) {
        if (s.indexOf(k) >= 0) {
          hit += 1;
        }
      }
      scored.push({ text: s, score: hit * 10 + Math.min(s.length, 60) / 60 });
    }
    scored.sort((a: Scored, b: Scored): number => b.score - a.score);
    const points: string[] = [];
    for (let i: number = 0; i < Math.min(3, scored.length); i++) {
      const t: string = scored[i].text;
      points.push(t.length > 60 ? t.substring(0, 60) : t);
    }
    const decisions: string[] = [];
    for (const s of sents) {
      if (s.indexOf('决定') >= 0 || s.indexOf('确定') >= 0 || s.indexOf('结论') >= 0
        || s.indexOf('通过') >= 0 || s.indexOf('同意') >= 0) {
        decisions.push(s.length > 60 ? s.substring(0, 60) : s);
        if (decisions.length >= 2) {
          break;
        }
      }
    }
    if (points.length === 0) {
      const first: string = sents[0];
      points.push(first.length > 60 ? first.substring(0, 60) : first);
    }
    const topic: string = keys.length > 0
      ? keys.slice(0, 2).join('·')
      : (sents[0].length > 12 ? sents[0].substring(0, 12) : sents[0]);
    return { topic: topic, keyPoints: points, decisions: decisions };
  }

  static async overview(sentences: string[]): Promise<string> {
    const joined: string = sentences.join('。');
    const keys: string[] = await LocalNlp.keywords(joined, 6);
    const head: string = keys.length > 0 ? keys.join('、') : '本次会议';
    return `${head}等议题进行了讨论，共形成 ${sentences.length} 条要点。`;
  }
}
