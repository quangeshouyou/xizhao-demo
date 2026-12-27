// 实时转写校对：直连 DeepSeek，只修正同音错别字与标点，不改变原意。
// 失败或未配置时原样返回，绝不阻塞字幕显示。
import { DeepSeekAdapter, ChatMessage } from '../adapters/DeepSeekAdapter';

const SYSTEM_PROMPT: string =
  '你是会议语音转写校对器。只做最小修改：把待校对的句子里的同音错别字改成正确的词，补全句末标点。\n' +
  '严格禁止：扩写、补全缺失信息、重复上文、合并句子、总结。输出必须与待校对句子长度相近，只包含这一句。\n' +
  '领域词（同音误识别必须改正）：犀照（新到/新找/新兆/西兆/七兆/西照/青岛/小赵/智照/辛照等→"犀照"）、' +
  '闻简（文件/文简/温简/闻见→"闻简"）、' +
  '3DGS、现场扫描、点云、勘查、足迹、指纹、证据链、笔录、嫌疑人、被害人、监控。\n' +
  '其余无法确定的内容保留原样，不要猜测替换。\n' +
  '示例：\n待校对：向你，现场扫描数据的，需要确保手机端。\n输出：第一项，现场扫描数据的，需要确保手机端。\n' +
  '示例：\n待校对：讨论七兆智能语言的下一步工作安排。\n输出：讨论犀照智能体的下一步工作安排。';

export class TextCorrector {
  private static inflight: number = 0;
  private static readonly MAX_INFLIGHT: number = 2;

  /** 用上文语境校对一句实时转写；失败返回原文 */
  static async correct(text: string, context: string): Promise<string> {
    const raw: string = text.trim();
    // 过短的碎片不纠错：缺乏上下文时模型极易扩写或猜错
    if (raw.length < 10) {
      return text;
    }
    const llm: DeepSeekAdapter = DeepSeekAdapter.getInstance();
    if (!llm.available() || TextCorrector.inflight >= TextCorrector.MAX_INFLIGHT) {
      return text;
    }
    TextCorrector.inflight++;
    try {
      const msgs: ChatMessage[] = [
        { role: 'system', content: SYSTEM_PROMPT },
        { role: 'user', content: `上文：${context}\n待校对：${raw}` }
      ];
      const out: string = await llm.chat(msgs);
      let fixed: string = out.trim();
      if (fixed.length >= 2 &&
        ((fixed.startsWith('"') && fixed.endsWith('"')) ||
          (fixed.startsWith('“') && fixed.endsWith('”')))) {
        fixed = fixed.substring(1, fixed.length - 1).trim();
      }
      // 防止扩写、串上文或解释性输出：长度必须与原句相近
      if (fixed.length === 0 || fixed.length > raw.length * 1.4 + 6) {
        return text;
      }
      // 只接受可靠修改：领域词纠正，或单字级别改正；其余保留原文
      const domains: string[] = ['犀照', '闻简', '3DGS', '点云', '现场扫描', '勘查', '足迹', '指纹',
        '证据链', '笔录', '嫌疑人', '被害人', '监控'];
      let domainHit: boolean = false;
      for (const k of domains) {
        if (fixed.indexOf(k) >= 0 && raw.indexOf(k) < 0) {
          domainHit = true;
          break;
        }
      }
      if (domainHit) {
        return fixed;
      }
      if (Math.abs(fixed.length - raw.length) <= 1 && TextCorrector.editDistance(raw, fixed) <= 1) {
        return fixed;
      }
      return text;
    } catch (e) {
      console.error(`[TextCorrector] ${JSON.stringify(e)}`);
      return text;
    } finally {
      TextCorrector.inflight--;
    }
  }

  private static editDistance(a: string, b: string): number {
    const n: number = a.length;
    const m: number = b.length;
    if (n === 0) {
      return m;
    }
    if (m === 0) {
      return n;
    }
    let prev: number[] = [];
    for (let j: number = 0; j <= m; j++) {
      prev.push(j);
    }
    for (let i: number = 1; i <= n; i++) {
      const cur: number[] = [i];
      for (let j: number = 1; j <= m; j++) {
        const cost: number = a.charAt(i - 1) === b.charAt(j - 1) ? 0 : 1;
        const v: number = Math.min(prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost);
        cur.push(v);
      }
      prev = cur;
    }
    return prev[m];
  }
}
