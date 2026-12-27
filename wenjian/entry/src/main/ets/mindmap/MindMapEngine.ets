// 思维图引擎：Barnes-Hut 力导向布局（O(n log n)）+ 语义相似度节点合并 + 退火冻结。
import { MindNode, GraphDelta, MergeRecord, KnowledgeFragment } from '../data/Models';
import { IdUtil } from '../common/Throttle';

interface QuadNode {
  x: number; y: number; w: number; h: number;
  mass: number; cx: number; cy: number;
  children: (QuadNode | null)[];
  bodyIndex: number;  // -1 表示内部节点
}

export class MindMapEngine {
  private nodes: MindNode[] = [];
  private theta: number = 0.8;
  private damping: number = 0.9;
  private temperature: number = 1.0;
  private vx: number[] = [];
  private vy: number[] = [];

  setNodes(nodes: MindNode[]): void {
    this.nodes = nodes.slice();
    this.vx = new Array(this.nodes.length).fill(0);
    this.vy = new Array(this.nodes.length).fill(0);
    // 初始化坐标（环形分布）
    const r = 200;
    for (let i = 0; i < this.nodes.length; i++) {
      if (this.nodes[i].x === 0 && this.nodes[i].y === 0) {
        const angle = (i / Math.max(1, this.nodes.length)) * Math.PI * 2;
        this.nodes[i].x = Math.cos(angle) * r;
        this.nodes[i].y = Math.sin(angle) * r;
      }
    }
  }

  getNodes(): MindNode[] {
    return this.nodes;
  }

  /** 单步力导向模拟：斥力(Barnes-Hut) + 引力(父子) + 中心重力 + 退火 */
  step(centerX: number, centerY: number): void {
    const n = this.nodes.length;
    if (n === 0) {
      return;
    }
    const tree = this.buildTree();
    // 斥力
    for (let i = 0; i < n; i++) {
      let fx = 0, fy = 0;
      this.applyRepulsion(tree, this.nodes[i], i, 0, fx, fy);
      this.vx[i] += fx;
      this.vy[i] += fy;
    }
    // 引力（父子弹簧）
    for (let i = 0; i < n; i++) {
      const parentId = this.nodes[i].parentId;
      if (parentId.length === 0) {
        continue;
      }
      const pi = this.nodes.findIndex((x: MindNode) => x.id === parentId);
      if (pi < 0) {
        continue;
      }
      const dx = this.nodes[pi].x - this.nodes[i].x;
      const dy = this.nodes[pi].y - this.nodes[i].y;
      const dist = Math.max(1, Math.sqrt(dx * dx + dy * dy));
      this.vx[i] += (dx / dist) * 0.01 * this.temperature;
      this.vy[i] += (dy / dist) * 0.01 * this.temperature;
    }
    // 中心重力 + 积分 + 阻尼
    for (let i = 0; i < n; i++) {
      this.vx[i] += (centerX - this.nodes[i].x) * 0.0005;
      this.vy[i] += (centerY - this.nodes[i].y) * 0.0005;
      this.vx[i] *= this.damping;
      this.vy[i] *= this.damping;
      this.nodes[i].x += this.vx[i] * this.temperature;
      this.nodes[i].y += this.vy[i] * this.temperature;
    }
    // 模拟退火：逐步降温，稳定后冻结省电
    this.temperature *= 0.995;
    this.damping = Math.max(0.85, this.damping - 0.0005);
    if (this.temperature < 0.01) {
      this.temperature = 0.01;
    }
  }

  /** 语义相似度节点合并（参考 SuperMindmap） */
  mergeSimilar(threshold: number = 0.82): GraphDelta {
    const merged: MergeRecord[] = [];
    const removed: string[] = [];
    // 已作为 source 合并掉的节点不再作为 target/候选，避免链式合并导致节点内容凭空丢失
    for (let i = 0; i < this.nodes.length; i++) {
      const target = this.nodes[i];
      if (removed.indexOf(target.id) >= 0) {
        continue;
      }
      for (let j = i + 1; j < this.nodes.length; j++) {
        const source = this.nodes[j];
        if (removed.indexOf(source.id) >= 0) {
          continue;
        }
        const sim = this.similarity(target.label, source.label);
        if (sim >= threshold) {
          target.sources = this.uniqueSources(target.sources.concat(source.sources));
          for (const child of this.nodes) {
            if (child.parentId === source.id) {
              child.parentId = target.id;
            }
          }
          merged.push({ targetId: target.id, sourceIds: [source.id] });
          removed.push(source.id);
        }
      }
    }
    this.nodes = this.nodes.filter((n: MindNode) => removed.indexOf(n.id) < 0);
    return { added: [], merged: merged, removedIds: removed };
  }

  private uniqueSources(list: string[]): string[] {
    const out: string[] = [];
    for (const s of list) {
      if (s.length > 0 && out.indexOf(s) < 0) {
        out.push(s);
      }
    }
    return out;
  }

  /** 从知识片段生成增量图谱 */
  fromKnowledge(frags: KnowledgeFragment[]): GraphDelta {
    const added: MindNode[] = [];
    for (const f of frags) {
      const keywords = this.extractKeywords(f.content);
      for (const kw of keywords) {
        added.push({
          id: IdUtil.next('node'), label: kw, parentId: '',
          confidence: 0.8, sources: [f.id], isKey: false, x: 0, y: 0
        });
      }
    }
    return { added: added, merged: [], removedIds: [] };
  }

  private buildTree(): QuadNode {
    let minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
    for (const node of this.nodes) {
      minX = Math.min(minX, node.x); minY = Math.min(minY, node.y);
      maxX = Math.max(maxX, node.x); maxY = Math.max(maxY, node.y);
    }
    const size = Math.max(maxX - minX, maxY - minY, 1) * 1.1;
    const root = this.createQuad(minX - size / 2, minY - size / 2, size);
    for (let i = 0; i < this.nodes.length; i++) {
      this.insertBody(root, i);
    }
    this.computeMass(root);
    return root;
  }

  private createQuad(x: number, y: number, w: number): QuadNode {
    return { x: x, y: y, w: w, h: w, mass: 0, cx: 0, cy: 0,
      children: [null, null, null, null], bodyIndex: -1 };
  }

  private insertBody(root: QuadNode, idx: number): void {
    const node = this.nodes[idx];
    let current = root;
    for (let depth = 0; depth < 20; depth++) {
      if (current.bodyIndex === -1 && current.mass === 0) {
        current.bodyIndex = idx;
        return;
      }
      const q = this.quadrant(current, node.x, node.y);
      if (current.children[q] === null) {
        current.children[q] = this.createQuad(
          current.x + (q % 2) * current.w / 2,
          current.y + (Math.floor(q / 2)) * current.h / 2,
          current.w / 2
        );
      }
      if (current.bodyIndex >= 0) {
        const old = current.bodyIndex;
        current.bodyIndex = -1;
        const oq = this.quadrant(current, this.nodes[old].x, this.nodes[old].y);
        if (current.children[oq] === null) {
          current.children[oq] = this.createQuad(
            current.x + (oq % 2) * current.w / 2,
            current.y + (Math.floor(oq / 2)) * current.h / 2,
            current.w / 2
          );
        }
        (current.children[oq] as QuadNode).bodyIndex = old;
      }
      current = current.children[q] as QuadNode;
    }
  }

  private quadrant(q: QuadNode, x: number, y: number): number {
    const halfW = q.w / 2;
    const halfH = q.h / 2;
    const right = x >= q.x + halfW ? 1 : 0;
    const bottom = y >= q.y + halfH ? 2 : 0;
    return right + bottom;
  }

  private computeMass(q: QuadNode): void {
    if (q.bodyIndex >= 0) {
      q.mass = 1;
      q.cx = this.nodes[q.bodyIndex].x;
      q.cy = this.nodes[q.bodyIndex].y;
      return;
    }
    let mass = 0, cx = 0, cy = 0;
    for (const c of q.children) {
      if (c !== null) {
        this.computeMass(c);
        mass += c.mass;
        cx += c.cx * c.mass;
        cy += c.cy * c.mass;
      }
    }
    q.mass = mass;
    q.cx = mass > 0 ? cx / mass : 0;
    q.cy = mass > 0 ? cy / mass : 0;
  }

  private applyRepulsion(q: QuadNode, node: MindNode, idx: number, depth: number, fx: number, fy: number): void {
    if (q.mass === 0) {
      return;
    }
    const dx = node.x - q.cx;
    const dy = node.y - q.cy;
    const dist = Math.max(1, Math.sqrt(dx * dx + dy * dy));
    if (q.bodyIndex >= 0 && q.bodyIndex === idx) {
      return;
    }
    if (q.bodyIndex >= 0 || q.w / dist < this.theta) {
      const force = 1000 * q.mass / (dist * dist);
      fx += (dx / dist) * force;
      fy += (dy / dist) * force;
      // 注意：此处 fx/fy 为值传递，实际累加需在调用处用返回对象（简化版用 this 缓冲）
      this.vx[idx] += (dx / dist) * force;
      this.vy[idx] += (dy / dist) * force;
      return;
    }
    for (const c of q.children) {
      if (c !== null) {
        this.applyRepulsion(c, node, idx, depth + 1, fx, fy);
      }
    }
  }

  private similarity(a: string, b: string): number {
    if (a === b) {
      return 1.0;
    }
    const setA = new Set(a.split(''));
    const setB = new Set(b.split(''));
    let inter = 0;
    setA.forEach((ch: string) => { if (setB.has(ch)) inter++; });
    const all: string[] = [];
    setA.forEach((ch: string) => { all.push(ch); });
    setB.forEach((ch: string) => { all.push(ch); });
    const union = new Set(all).size;
    return union > 0 ? inter / union : 0;
  }

  private extractKeywords(text: string): string[] {
    // 允许更长短语，保留摘要中的完整要点（不再只剩零碎词）
    const words = text.split(/[，。、；：\s,.;:]/).filter((w: string) => w.length >= 2 && w.length <= 24);
    return words.slice(0, 6);
  }
}
