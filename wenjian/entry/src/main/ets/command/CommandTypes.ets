// 统一语义指令：类型定义 + 纯匹配逻辑（无平台依赖，可被 Node 离线转译测试）。
// 权重：精确 100 > 前缀 85 > 子串 70 > 关键词词序 50 > 模糊 30；疑问句仅接受精确命中。

export type CmdScope = 'navigate' | 'settings' | 'operate' | 'scan';

export interface CmdDef {
  id: string;
  title: string;
  group: string;
  aliases: string[];
  keywords: string[];
  scope: CmdScope;
  needConfirm: boolean;
}

export interface MatchResult {
  def: CmdDef;
  score: number;
  kind: string;
  alias: string;
}

/** 同义词组：每组第一个词为规范化目标；文本与别名都会先规范化再比较。 */
export const SYNONYM_GROUPS: string[][] = [
  ['打开', '进入', '切到', '切换到', '跳转', '跳转到', '前往', '回到', '转到'],
  ['关闭', '退出', '关掉', '停用', '禁用'],
  ['设置', '配置', '偏好', '设定'],
  ['现场3d', '三维现场', '现场模拟', '看现场'],
  ['扫描', '扫描现场', '现场扫描'],
  ['重建', '三维重建'],
  ['思维图', '思维导图', '脑图'],
  ['纪要', '会议纪要'],
  ['知识库', '资料库'],
  ['文字', '文本'],
];

/** 去空白与中英文标点，转小写。 */
export function normalizeText(input: string): string {
  let s: string = input.toLowerCase();
  s = s.replace(/[　\s]/g, '');
  s = s.replace(/[，。！？、,.!?；;：:"'“”‘’（）()【】\[\]《》<>…—\-_\/\\~·`]/g, '');
  return s;
}

/** 规范化文本（去标点空白 + 同义词归一），作为次级匹配视图。 */
export function canonicalize(input: string): string {
  let s: string = normalizeText(input);
  for (let i: number = 0; i < SYNONYM_GROUPS.length; i++) {
    const g: string[] = SYNONYM_GROUPS[i];
    const canon: string = g[0];
    for (let j: number = 1; j < g.length; j++) {
      const variant: string = g[j];
      if (s.indexOf(variant) >= 0) {
        s = s.split(variant).join(canon);
      }
    }
  }
  return s;
}

/** 疑问句判定：含问号或疑问词，避免把“谁负责什么 / 有哪些决议”等问答误拦为指令。 */
export function isQuestionText(input: string): boolean {
  if (input.indexOf('?') >= 0 || input.indexOf('？') >= 0) {
    return true;
  }
  const n: string = normalizeText(input);
  const markers: string[] = [
    '什么', '哪些', '哪个', '哪项', '谁', '怎么', '怎样', '如何', '为什么', '为何',
    '吗', '多少', '是否', '能不能', '可不可以', '有没有', '是不是', '呢'
  ];
  for (let i: number = 0; i < markers.length; i++) {
    if (n.indexOf(markers[i]) >= 0) {
      return true;
    }
  }
  return false;
}

export function isConfirmWord(input: string): boolean {
  const n: string = normalizeText(input);
  const list: string[] = [
    '确认', '确定', '好', '好的', '好吧', '是', '是的', '执行', '同意', '可以',
    '行', '确认执行', '确定执行', 'ok', 'yes', '嗯', '嗯嗯', '确认吧'
  ];
  if (list.indexOf(n) >= 0) {
    return true;
  }
  return n.startsWith('确认执行') || n.startsWith('确定执行') ||
    (n.startsWith('确认') && n.length <= 6);
}

export function isCancelWord(input: string): boolean {
  const n: string = normalizeText(input);
  const list: string[] = ['取消', '算了', '不了', '不用', '放弃', '不要', 'no', 'cancel', '取消执行', '不执行', '别执行'];
  if (list.indexOf(n) >= 0) {
    return true;
  }
  return n.startsWith('取消') && n.length <= 6;
}

/** 字符级多重集重合度，仅用于短指令的保守模糊匹配。 */
function similar(a: string, b: string): boolean {
  const len: number = Math.max(a.length, b.length);
  if (len === 0) {
    return false;
  }
  const rest: string[] = b.split('');
  let hit: number = 0;
  for (let i: number = 0; i < a.length; i++) {
    const idx: number = rest.indexOf(a.charAt(i));
    if (idx >= 0) {
      rest.splice(idx, 1);
      hit++;
    }
  }
  return (hit / len) >= 0.75;
}

function better(best: MatchResult | null, cand: MatchResult): boolean {
  if (best === null) {
    return true;
  }
  if (cand.score > best.score) {
    return true;
  }
  if (cand.score === best.score && cand.alias.length > best.alias.length) {
    return true;
  }
  return false;
}

/** 在指令表中为自然语言文本寻找最高权重命中；未命中返回 null。 */
export function matchCommand(text: string, defs: CmdDef[]): MatchResult | null {
  const raw: string = text.trim();
  if (raw.length === 0) {
    return null;
  }
  const nt: string = normalizeText(raw);
  if (nt.length === 0) {
    return null;
  }
  const ct: string = canonicalize(raw);
  const question: boolean = isQuestionText(raw);
  let best: MatchResult | null = null;

  for (let d: number = 0; d < defs.length; d++) {
    const def: CmdDef = defs[d];
    const candidates: string[] = [];
    candidates.push(def.title);
    for (let i: number = 0; i < def.aliases.length; i++) {
      candidates.push(def.aliases[i]);
    }
    for (let c: number = 0; c < candidates.length; c++) {
      const na: string = normalizeText(candidates[c]);
      if (na.length === 0) {
        continue;
      }
      const ca: string = canonicalize(candidates[c]);
      let score: number = 0;
      let kind: string = '';
      if (nt === na || ct === ca) {
        score = 100;
        kind = 'exact';
      } else if (nt.startsWith(na) && nt.length <= na.length + 8) {
        score = 85;
        kind = 'prefix';
      } else if (ct.startsWith(ca) && ct.length <= ca.length + 8) {
        score = 85;
        kind = 'prefix';
      } else if (na.length >= 3 && nt.indexOf(na) >= 0 && nt.length <= na.length + 10) {
        score = 70;
        kind = 'substring';
      } else if (ca.length >= 3 && ct.indexOf(ca) >= 0 && ct.length <= ca.length + 10) {
        score = 70;
        kind = 'substring';
      } else if (na.length >= 4 && Math.abs(nt.length - na.length) <= 1 && nt.length <= 10 && similar(nt, na)) {
        score = 30;
        kind = 'fuzzy';
      }
      if (score <= 0) {
        continue;
      }
      if (question && kind !== 'exact') {
        continue;
      }
      const cand: MatchResult = { def: def, score: score, kind: kind, alias: na };
      if (better(best, cand)) {
        best = cand;
      }
    }
    if (def.keywords.length >= 2) {
      let all: boolean = true;
      for (let k: number = 0; k < def.keywords.length; k++) {
        const kw: string = def.keywords[k];
        const nk: string = normalizeText(kw);
        const ck: string = canonicalize(kw);
        if (nt.indexOf(nk) < 0 && ct.indexOf(ck) < 0) {
          all = false;
          break;
        }
      }
      if (all && !question && nt.length <= 18) {
        const cand: MatchResult = { def: def, score: 50, kind: 'keywords', alias: '' };
        if (better(best, cand)) {
          best = cand;
        }
      }
    }
  }
  return best;
}
