// 端侧检索式问答：在纪要/摘要/原话/资料中检索最相关句子，给结论 + 依据，不生成、不编造。
import { meetingContext } from '../agents/MeetingContext';
import { LocalNlp } from './LocalNlp';
import { LocalModelClient } from './LocalModelClient';
import { ModelRouter } from './ModelRouter';

interface Passage {
  text: string;
  source: string;
  weight: number;
}

export class LocalAnswer {
  private static sentences(text: string): string[] {
    return text.split(/[。；;！!\n]/).map((s: string) => s.trim()).filter((s: string) => s.length >= 6);
  }

  private static corpus(): Passage[] {
    const out: Passage[] = [];
    const m = meetingContext.minutes;
    if (m !== null) {
      for (const s of LocalAnswer.sentences(m.overview)) {
        out.push({ text: s, source: '会议概要', weight: 1.3 });
      }
      for (const t of m.topics) {
        for (const p of t.keyPoints) {
          out.push({ text: p, source: `议题·${t.title}`, weight: 1.3 });
        }
      }
      for (const d of m.decisions) {
        out.push({ text: d.text, source: '决议', weight: 1.35 });
      }
      for (const a of m.actionItems) {
        out.push({
          text: `${a.description}（负责人：${a.ownerName.length > 0 ? a.ownerName : '待确认'}；时间：${a.dueText.length > 0 ? a.dueText : '待定'}）`,
          source: '待办', weight: 1.35
        });
      }
    }
    for (const s of meetingContext.summaries) {
      for (const p of s.keyPoints) {
        out.push({ text: p, source: `摘要·${s.topic}`, weight: 1.2 });
      }
      for (const d of s.decisions) {
        out.push({ text: d, source: `摘要决议·${s.topic}`, weight: 1.2 });
      }
    }
    const start: number = Math.max(0, meetingContext.utterances.length - 80);
    for (let i: number = start; i < meetingContext.utterances.length; i++) {
      const u = meetingContext.utterances[i];
      out.push({
        text: u.displayText,
        source: `发言·${meetingContext.speakerName(u.speakerIndex)}`,
        weight: 1.0
      });
    }
    const ks: number = Math.max(0, meetingContext.knowledge.length - 10);
    for (let i: number = ks; i < meetingContext.knowledge.length; i++) {
      const k = meetingContext.knowledge[i];
      for (const s of LocalAnswer.sentences(k.content.substring(0, 600))) {
        out.push({ text: s, source: `资料·${k.type}`, weight: 0.9 });
      }
    }
    return out.slice(-400);
  }

  static async answer(question: string): Promise<string> {
    const tokens: string[] = (await LocalNlp.words(question)).filter((w: string) => w.length >= 2);
    if (tokens.length === 0) {
      return '请把问题说得更具体一些，例如“预算由谁负责？”。';
    }
    const passages: Passage[] = LocalAnswer.corpus();
    if (passages.length === 0) {
      return '会议记录还是空的，先开始会议或上传资料。';
    }
    const scores: number[] = [];
    for (let i: number = 0; i < passages.length; i++) {
      scores.push(0);
    }
    const cand: number[] = [];
    for (let i: number = 0; i < passages.length; i++) {
      const p: Passage = passages[i];
      let hit: number = 0;
      for (const t of tokens) {
        if (p.text.indexOf(t) >= 0) {
          hit += 1;
        }
      }
      if (hit > 0) {
        scores[i] = (hit / Math.sqrt(tokens.length)) * p.weight;
        cand.push(i);
      }
    }
    let usedVector: boolean = false;
    // BGE-M3 语义检索：关键词命中优先，不足时补最近片段
    if (ModelRouter.decide('embedding').provider === '本地 BGE-M3' && await LocalModelClient.available()) {
      const picks: number[] = [];
      for (const i of cand) {
        if (picks.length < 40) {
          picks.push(i);
        }
      }
      if (picks.length < 20) {
        const start: number = Math.max(0, passages.length - (40 - picks.length));
        for (let i: number = start; i < passages.length; i++) {
          if (picks.indexOf(i) < 0) {
            picks.push(i);
          }
        }
      }
      if (picks.length > 0) {
        try {
          const texts: string[] = [question];
          for (const i of picks) {
            texts.push(passages[i].text);
          }
          const vecs: number[][] = await LocalModelClient.embed(texts);
          if (vecs.length === texts.length && vecs[0].length > 0) {
            usedVector = true;
            const qv: number[] = vecs[0];
            for (let k: number = 0; k < picks.length; k++) {
              const v: number[] = vecs[k + 1];
              let dot: number = 0;
              let na: number = 0;
              let nb: number = 0;
              const len: number = Math.min(qv.length, v.length);
              for (let d: number = 0; d < len; d++) {
                dot += qv[d] * v[d];
                na += qv[d] * qv[d];
                nb += v[d] * v[d];
              }
              const cos: number = na > 0 && nb > 0 ? dot / (Math.sqrt(na) * Math.sqrt(nb)) : 0;
              const i: number = picks[k];
              scores[i] = cos * 1.8 + (scores[i] > 0 ? 0.4 : 0);
            }
          }
        } catch (e) {
          console.error(`[LocalAnswer] bge failed: ${JSON.stringify(e)}`);
        }
      }
    }
    const idxs: number[] = [];
    for (let i: number = 0; i < scores.length; i++) {
      if (scores[i] > 0) {
        idxs.push(i);
      }
    }
    if (idxs.length === 0) {
      return '会议记录中没有提到这个问题。可以换个说法，或先把相关资料上传进来。';
    }
    const order: number[] = [];
    for (let i: number = 0; i < idxs.length; i++) {
      order.push(i);
    }
    // order 中是 idxs 的下标：必须比较候选真实分数 scores[idxs[x]]，不能误用 scores[x]
    order.sort((a: number, b: number): number => scores[idxs[b]] - scores[idxs[a]]);
    const topN: number = Math.min(3, order.length);
    let out: string = `结论：${passages[idxs[order[0]]].text}\n\n依据：`;
    for (let i: number = 0; i < topN; i++) {
      const p: Passage = passages[idxs[order[i]]];
      out += `\n- ${p.text}（${p.source}）`;
    }
    out += usedVector
      ? '\n\n（本次由端侧检索回答；向量模型 BGE-M3，未调用云端）'
      : '\n\n（本次由端侧检索回答；关键词匹配检索，未调用云端）';
    return out;
  }
}
