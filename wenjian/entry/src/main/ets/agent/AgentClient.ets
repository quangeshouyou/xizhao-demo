// 桌面犀照 Agent 真实 HTTP 客户端（无 mock）。
// 契约：
//   GET  /ping
//   POST /agent/chat            {text, case_id} -> {ok, reply}
//   GET  /agent/events?since=N  -> {ok, events:[{seq,type,payload,created_at}]}
//   GET  /cases?limit=20        -> {ok, cases:[{id,case_no,title,status}]}
//   GET  /case/overview?case_id= -> {ok,...}
//   GET  /scene/annotations?case_id= -> {ok, annotations}
//   POST /vision/analyze        {image,mime,mode,case_id} -> {ok,text} 或 503
// 可选请求头 X-Sync-Token。
import { http } from '@kit.NetworkKit';
import { fileIo } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import {
  AGENT_MAX_IMAGE_BYTES,
  AGENT_TOKEN_REQUIRED_CODE,
  AGENT_TOKEN_REQUIRED_MESSAGE,
  AgentAnnotation,
  AgentCase,
  AgentCaseOverview,
  AgentConfig,
  AgentError,
  AgentEvent,
  AgentField,
  AgentGuardFinding,
  AgentGuardResult,
  AgentIngestFile,
  AgentMemoryItem,
  AgentMemoryList,
  AgentPing,
  AgentReflectIteration,
  AgentReflectResult,
  AgentTodo,
  agentBackendMessage,
  agentErrorMessage,
  agentFirstString,
  agentGetString,
  agentHttpMessage,
  agentValueText
} from './AgentTypes';

interface AgentHeaders {
  'Content-Type'?: string;
  'Accept'?: string;
  'X-Sync-Token'?: string;
}

interface AgentHttpResult {
  code: number;
  text: string;
}

interface AgentChatBody {
  text: string;
  case_id: string;
}

interface AgentVisionBody {
  image: string;
  mime: string;
  mode: string;
  case_id: string;
}

function trimSlash(url: string): string {
  let end: number = url.length;
  while (end > 0 && url.charAt(end - 1) === '/') {
    end--;
  }
  return url.substring(0, end);
}

export class AgentClient {
  private validateConfig(config: AgentConfig): string {
    const base: string = trimSlash(config.baseUrl.trim());
    if (base.length === 0) {
      throw new AgentError('AGENT_NOT_CONFIGURED', '未配置桌面犀照 Agent：请先填写基础地址并保存');
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      throw new AgentError('AGENT_INVALID_URL', '基础地址必须以 http:// 或 https:// 开头');
    }
    return base;
  }

  /** 除 /ping 外所有接口都要求同步令牌：为空时快速失败，不发网络请求 */
  private requireToken(config: AgentConfig): string {
    const token: string = config.token.trim();
    if (token.length === 0) {
      throw new AgentError(AGENT_TOKEN_REQUIRED_CODE, AGENT_TOKEN_REQUIRED_MESSAGE);
    }
    return token;
  }

  private headers(config: AgentConfig, json: boolean, allowAnonymous: boolean = false): AgentHeaders {
    const token: string = allowAnonymous ? config.token.trim() : this.requireToken(config);
    if (json) {
      if (token.length > 0) {
        return {
          'Content-Type': 'application/json',
          'Accept': 'application/json',
          'X-Sync-Token': token
        };
      }
      return { 'Content-Type': 'application/json', 'Accept': 'application/json' };
    }
    if (token.length > 0) {
      return { 'Accept': 'application/json', 'X-Sync-Token': token };
    }
    return { 'Accept': 'application/json' };
  }

  private async send(url: string, method: http.RequestMethod, header: AgentHeaders, body: string,
    connectTimeout: number, readTimeout: number): Promise<AgentHttpResult> {
    const req: http.HttpRequest = http.createHttp();
    try {
      let res: http.HttpResponse;
      if (method === http.RequestMethod.POST) {
        res = await req.request(url, {
          method: method,
          header: header,
          extraData: body,
          expectDataType: http.HttpDataType.STRING,
          connectTimeout: connectTimeout,
          readTimeout: readTimeout
        });
      } else {
        res = await req.request(url, {
          method: method,
          header: header,
          expectDataType: http.HttpDataType.STRING,
          connectTimeout: connectTimeout,
          readTimeout: readTimeout
        });
      }
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      return { code: res.responseCode, text: text };
    } catch (e) {
      if (e instanceof AgentError) {
        throw e;
      }
      throw new AgentError('AGENT_NETWORK',
        `网络请求失败：${agentErrorMessage(e)}。请检查网络连接、基础地址与证书。`);
    } finally {
      req.destroy();
    }
  }

  /** 发送原始二进制请求体（文件入库）；与 send 一样只返回真实响应 */
  private async sendBinary(url: string, header: AgentHeaders, body: ArrayBuffer,
    connectTimeout: number, readTimeout: number): Promise<AgentHttpResult> {
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.POST,
        header: header,
        extraData: body,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: connectTimeout,
        readTimeout: readTimeout
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      return { code: res.responseCode, text: text };
    } catch (e) {
      if (e instanceof AgentError) {
        throw e;
      }
      throw new AgentError('INGEST_NETWORK',
        `文件上传失败：${agentErrorMessage(e)}。请检查网络连接与入库地址。`);
    } finally {
      req.destroy();
    }
  }

  private validateIngestUrl(ingestBaseUrl: string): string {
    const base: string = trimSlash(ingestBaseUrl.trim());
    if (base.length === 0) {
      throw new AgentError('INGEST_NOT_CONFIGURED', '未配置文件入库服务地址（默认应为 Agent host:8767）');
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      throw new AgentError('INGEST_INVALID_URL', '入库地址必须以 http:// 或 https:// 开头');
    }
    return base;
  }

  private ingestHeaders(config: AgentConfig, contentType: string): AgentHeaders {
    // 入库接口（8767）除 /ping 外同样要求令牌：为空时快速失败，不发请求
    const token: string = this.requireToken(config);
    return { 'Content-Type': contentType, 'Accept': 'application/json', 'X-Sync-Token': token };
  }

  private readIngestSize(rec: Record<string, Object>): number {
    const keys: string[] = ['size', 'size_bytes', 'bytes'];
    for (const key of keys) {
      const raw: Object = rec[key];
      if (typeof raw === 'number') {
        return raw as number;
      }
      if (typeof raw === 'string') {
        const n: number = Number((raw as string).trim());
        if (!isNaN(n)) {
          return n;
        }
      }
    }
    return -1;
  }

  /** 读取字符串或对象字段的可读文本（对象转为中文可读摘要） */
  private readIngestText(rec: Record<string, Object>, keys: string[], max: number): string {
    for (const key of keys) {
      const raw: Object = rec[key];
      if (raw === undefined || raw === null) {
        continue;
      }
      if (typeof raw === 'string') {
        const str: string = (raw as string).trim();
        if (str.length > 0) {
          return str.length > max ? str.substring(0, max) : str;
        }
      } else {
        const text: string = agentValueText(raw, max);
        if (text.length > 0 && text !== '-') {
          return text;
        }
      }
    }
    return '';
  }

  private parseIngestFile(rec: Record<string, Object>): AgentIngestFile {
    return {
      id: agentFirstString(rec, ['id', 'file_id', 'fileId']),
      kind: agentFirstString(rec, ['kind', 'file_kind', 'type']),
      title: agentFirstString(rec, ['title', 'name', 'filename', 'file_name']),
      summary: agentFirstString(rec, ['summary', 'text', 'description']),
      text: this.readIngestText(rec, ['text', 'content', 'ocr_text', 'extracted_text'], 2000),
      meta: this.readIngestText(rec, ['meta', 'metadata'], 600),
      path: agentFirstString(rec, ['path', 'file_path', 'filePath', 'local_path', 'abs_path']),
      caseId: agentFirstString(rec, ['case_id', 'caseId']),
      linkedModule: agentFirstString(rec, ['linked_module', 'linkedModule', 'module']),
      linkedId: agentFirstString(rec, ['linked_id', 'linkedId', 'linked_object_id']),
      linkedObject: this.readIngestText(rec, ['linked_object', 'linkedObject'], 300),
      status: agentFirstString(rec, ['status', 'state']),
      error: agentFirstString(rec, ['error', 'message']),
      createdAt: agentFirstString(rec, ['created_at', 'createdAt']),
      sizeBytes: this.readIngestSize(rec)
    };
  }

  private parseObject(text: string): Record<string, Object> {
    try {
      const obj: Record<string, Object> = JSON.parse(text) as Record<string, Object>;
      if (typeof obj === 'object' && obj !== null) {
        return obj;
      }
    } catch (e) {
      // 交给统一错误处理
    }
    throw new AgentError('AGENT_BAD_RESPONSE', '后端返回了无法解析的 JSON');
  }

  /** GET /ping：连通性探测 */
  async ping(config: AgentConfig): Promise<AgentPing> {
    const base: string = this.validateConfig(config);
    const res: AgentHttpResult = await this.send(`${base}/ping`, http.RequestMethod.GET,
      this.headers(config, false, true), '', 6000, 8000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const t: string = res.text.trim();
    if (t.startsWith('{')) {
      const obj: Record<string, Object> = this.parseObject(t);
      if (obj['ok'] === false) {
        const msg: string = agentBackendMessage(t);
        throw new AgentError('AGENT_PING_FAILED', msg.length > 0 ? msg : '桌面 Agent 未就绪');
      }
    }
    return { ok: true, detail: '连接正常' };
  }

  /** POST /agent/chat：真实对话；case_id 供后端补充案件上下文 */
  async chat(config: AgentConfig, text: string, caseId: string): Promise<string> {
    const base: string = this.validateConfig(config);
    const body: AgentChatBody = { text: text, case_id: caseId };
    const res: AgentHttpResult = await this.send(`${base}/agent/chat`, http.RequestMethod.POST,
      this.headers(config, true), JSON.stringify(body), 10000, 120000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_CHAT_REJECTED', msg.length > 0 ? msg : '桌面 Agent 拒绝了本次对话');
    }
    const reply: string = agentGetString(obj, 'reply').trim();
    if (reply.length === 0) {
      throw new AgentError('AGENT_EMPTY_REPLY', '后端已响应，但未返回 reply 文本');
    }
    return reply;
  }

  /** GET /agent/events?since=N：拉取真实事件增量 */
  async fetchEvents(config: AgentConfig, since: number): Promise<AgentEvent[]> {
    const base: string = this.validateConfig(config);
    const res: AgentHttpResult = await this.send(`${base}/agent/events?since=${since}`,
      http.RequestMethod.GET, this.headers(config, false), '', 5000, 10000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_EVENTS_REJECTED', msg.length > 0 ? msg : '事件接口返回失败');
    }
    const out: AgentEvent[] = [];
    const raw: Object = obj['events'];
    if (!Array.isArray(raw)) {
      return out;
    }
    const arr: Object[] = raw as Object[];
    for (const item of arr) {
      if (typeof item !== 'object' || item === null) {
        continue;
      }
      const rec: Record<string, Object> = item as Record<string, Object>;
      let seq: number = 0;
      const rawSeq: Object = rec['seq'];
      if (typeof rawSeq === 'number') {
        seq = rawSeq as number;
      } else if (typeof rawSeq === 'string') {
        const n: number = Number((rawSeq as string).trim());
        if (!isNaN(n)) {
          seq = n;
        }
      }
      const type: string = agentGetString(rec, 'type');
      const rawPayload: Object = rec['payload'];
      const payload: Object | null = rawPayload === undefined ? null : rawPayload;
      const rawCreated: Object = rec['created_at'];
      const createdAt: string = rawCreated === undefined ? '' : agentValueText(rawCreated, 48);
      out.push({
        seq: seq,
        type: type.length > 0 ? type : 'event',
        payload: payload,
        createdAt: createdAt
      });
    }
    return out;
  }

  /** GET /cases?limit=20 */
  async fetchCases(config: AgentConfig): Promise<AgentCase[]> {
    const base: string = this.validateConfig(config);
    const res: AgentHttpResult = await this.send(`${base}/cases?limit=20`, http.RequestMethod.GET,
      this.headers(config, false), '', 8000, 15000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_CASES_REJECTED', msg.length > 0 ? msg : '案件接口返回失败');
    }
    const out: AgentCase[] = [];
    const raw: Object = obj['cases'];
    if (!Array.isArray(raw)) {
      return out;
    }
    const arr: Object[] = raw as Object[];
    for (const item of arr) {
      if (typeof item !== 'object' || item === null) {
        continue;
      }
      const rec: Record<string, Object> = item as Record<string, Object>;
      const id: string = agentFirstString(rec, ['id', 'case_id']);
      if (id.length === 0) {
        continue;
      }
      out.push({
        id: id,
        caseNo: agentFirstString(rec, ['case_no', 'caseNo', 'no']),
        title: agentFirstString(rec, ['title', 'name', 'summary']),
        status: agentFirstString(rec, ['status', 'state'])
      });
    }
    return out;
  }

  /** 把 overview 顶层字段转成真实可读行，不做任何推断（兼容嵌套 case/counts 与顶层摊平两种结构） */
  private buildOverviewFields(obj: Record<string, Object>): AgentField[] {
    const fields: AgentField[] = [];
    const used: string[] = ['ok'];
    // 把嵌套 case/counts 摊平到 merged，后端返回嵌套结构时也能正确显示中文标签
    const merged: Record<string, Object> = {};
    const topKeys: string[] = Object.keys(obj);
    for (const k of topKeys) {
      merged[k] = obj[k];
    }
    const nestedCase: Object = obj['case'];
    if (typeof nestedCase === 'object' && nestedCase !== null && !Array.isArray(nestedCase)) {
      const cr: Record<string, Object> = nestedCase as Record<string, Object>;
      for (const k of Object.keys(cr)) {
        if (merged[k] === undefined) {
          merged[k] = cr[k];
        }
      }
    }
    const counts: Object = obj['counts'];
    if (typeof counts === 'object' && counts !== null && !Array.isArray(counts)) {
      const cr: Record<string, Object> = counts as Record<string, Object>;
      if (merged['evidence_count'] === undefined && cr['evidence'] !== undefined) {
        merged['evidence_count'] = cr['evidence'];
      }
      if (merged['person_count'] === undefined && cr['persons'] !== undefined) {
        merged['person_count'] = cr['persons'];
      }
      if (merged['deadline_count'] === undefined && cr['deadlines'] !== undefined) {
        merged['deadline_count'] = cr['deadlines'];
      }
      if (merged['document_count'] === undefined && cr['documents'] !== undefined) {
        merged['document_count'] = cr['documents'];
      }
    }
    // 时间线事件数组不直接展示为 JSON 文本
    const skipKeys: string[] = ['case', 'counts', 'events', 'evidences'];
    const preferred: string[] = [
      'case_no', 'title', 'status', 'case_id', 'id',
      'evidence_count', 'document_count', 'deadline_count', 'event_count', 'timeline_count',
      'annotation_count', 'person_count',
      'owner', 'assignee', 'created_at', 'updated_at', 'description', 'summary'
    ];
    for (const key of preferred) {
      const v: Object = merged[key];
      if (v === undefined || v === null) {
        continue;
      }
      const text: string = agentValueText(v, 260);
      if (text === '-') {
        continue;
      }
      used.push(key);
      fields.push({ label: this.fieldLabel(key), value: text });
      if (fields.length >= 16) {
        return fields;
      }
    }
    const all: string[] = Object.keys(merged);
    for (const key of all) {
      if (key === 'ok' || used.indexOf(key) >= 0 || skipKeys.indexOf(key) >= 0) {
        continue;
      }
      const v: Object = merged[key];
      if (v === undefined || v === null) {
        continue;
      }
      const text: string = agentValueText(v, 260);
      if (text === '-') {
        continue;
      }
      fields.push({ label: this.fieldLabel(key), value: text });
      if (fields.length >= 16) {
        break;
      }
    }
    return fields;
  }

  private fieldLabel(key: string): string {
    if (key === 'case_no') {
      return '案件编号';
    }
    if (key === 'title') {
      return '案件名称';
    }
    if (key === 'status') {
      return '办理状态';
    }
    if (key === 'case_id' || key === 'id') {
      return '案件 ID';
    }
    if (key === 'evidence_count') {
      return '证据数量';
    }
    if (key === 'event_count' || key === 'timeline_count') {
      return '事件数量';
    }
    if (key === 'annotation_count') {
      return '场景标注数';
    }
    if (key === 'person_count') {
      return '关联人员数';
    }
    if (key === 'deadline_count') {
      return '期限数量';
    }
    if (key === 'document_count') {
      return '文书数量';
    }
    if (key === 'created_at') {
      return '创建时间';
    }
    if (key === 'updated_at') {
      return '更新时间';
    }
    if (key === 'description' || key === 'summary') {
      return '概要';
    }
    if (key === 'owner' || key === 'assignee') {
      return '负责人';
    }
    if (key === 'message') {
      return '服务信息';
    }
    return key;
  }

  /** GET /case/overview?case_id= */
  async fetchOverview(config: AgentConfig, caseId: string): Promise<AgentCaseOverview> {
    const base: string = this.validateConfig(config);
    const url: string = `${base}/case/overview?case_id=${encodeURIComponent(caseId)}`;
    const res: AgentHttpResult = await this.send(url, http.RequestMethod.GET,
      this.headers(config, false), '', 8000, 20000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_OVERVIEW_REJECTED', msg.length > 0 ? msg : '案件概要接口返回失败');
    }
    return { ok: true, fields: this.buildOverviewFields(obj) };
  }

  /** GET /scene/annotations?case_id= */
  async fetchAnnotations(config: AgentConfig, caseId: string): Promise<AgentAnnotation[]> {
    const base: string = this.validateConfig(config);
    const url: string = `${base}/scene/annotations?case_id=${encodeURIComponent(caseId)}`;
    const res: AgentHttpResult = await this.send(url, http.RequestMethod.GET,
      this.headers(config, false), '', 8000, 15000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_ANNOTATIONS_REJECTED', msg.length > 0 ? msg : '场景标注接口返回失败');
    }
    const out: AgentAnnotation[] = [];
    const raw: Object = obj['annotations'];
    if (Array.isArray(raw)) {
      const arr: Object[] = raw as Object[];
      for (let i: number = 0; i < arr.length && out.length < 30; i++) {
        const item: Object = arr[i];
        if (typeof item === 'string') {
          out.push({ key: `标注 ${i + 1}`, text: agentValueText(item as string, 160) });
        } else if (typeof item === 'object' && item !== null) {
          const rec: Record<string, Object> = item as Record<string, Object>;
          let text: string = agentFirstString(rec, ['text', 'content', 'description', 'name', 'label', 'type']);
          if (text.length === 0) {
            text = agentValueText(rec, 160);
          }
          const kind: string = agentFirstString(rec, ['type', 'kind', 'label']);
          out.push({
            key: kind.length > 0 ? kind : `标注 ${i + 1}`,
            text: agentValueText(text, 160)
          });
        }
      }
      return out;
    }
    if (typeof raw === 'object' && raw !== null) {
      const rec: Record<string, Object> = raw as Record<string, Object>;
      const keys: string[] = Object.keys(rec);
      for (const k of keys) {
        if (out.length >= 30) {
          break;
        }
        out.push({ key: k, text: agentValueText(rec[k], 160) });
      }
    }
    return out;
  }

  /** POST /ingest/file：原始字节入库；返回后端真实分类结果 */
  async ingestUpload(config: AgentConfig, ingestBaseUrl: string, caseId: string,
    fileName: string, data: ArrayBuffer): Promise<AgentIngestFile> {
    const base: string = this.validateIngestUrl(ingestBaseUrl);
    const url: string = `${base}/ingest/file?case_id=${encodeURIComponent(caseId)}&name=${encodeURIComponent(fileName)}`;
    const res: AgentHttpResult = await this.sendBinary(url,
      this.ingestHeaders(config, 'application/octet-stream'), data, 20000, 300000);
    if (res.code !== 200 && res.code !== 201) {
      const detail: string = agentBackendMessage(res.text);
      throw new AgentError(`INGEST_HTTP_${res.code}`,
        agentHttpMessage(res.code, detail));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('INGEST_REJECTED', msg.length > 0 ? msg : '后端拒绝了本次文件入库');
    }
    const raw: Object = obj['file'];
    if (raw === undefined || raw === null || typeof raw !== 'object') {
      throw new AgentError('INGEST_BAD_RESPONSE', '后端已响应，但未返回 file 对象');
    }
    return this.parseIngestFile(raw as Record<string, Object>);
  }

  /** GET /ingest/list?case_id=：显示真实入库文件 */
  async fetchIngestList(config: AgentConfig, ingestBaseUrl: string, caseId: string): Promise<AgentIngestFile[]> {
    const base: string = this.validateIngestUrl(ingestBaseUrl);
    const url: string = `${base}/ingest/list?case_id=${encodeURIComponent(caseId)}`;
    const res: AgentHttpResult = await this.send(url, http.RequestMethod.GET,
      this.ingestHeaders(config, 'application/json'), '', 10000, 30000);
    if (res.code !== 200) {
      throw new AgentError(`INGEST_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('INGEST_LIST_REJECTED', msg.length > 0 ? msg : '文件列表接口返回失败');
    }
    let raw: Object = obj['files'];
    if (!Array.isArray(raw)) {
      raw = obj['items'];
    }
    if (!Array.isArray(raw)) {
      raw = obj['data'];
    }
    const out: AgentIngestFile[] = [];
    if (!Array.isArray(raw)) {
      return out;
    }
    const arr: Object[] = raw as Object[];
    for (const item of arr) {
      if (typeof item !== 'object' || item === null) {
        continue;
      }
      const file: AgentIngestFile = this.parseIngestFile(item as Record<string, Object>);
      if (file.id.length === 0) {
        continue;
      }
      out.push(file);
    }
    return out;
  }

  /** GET /ingest/file?id=：单个文件摘要与关联 */
  async fetchIngestFile(config: AgentConfig, ingestBaseUrl: string, id: string): Promise<AgentIngestFile> {
    const base: string = this.validateIngestUrl(ingestBaseUrl);
    const url: string = `${base}/ingest/file?id=${encodeURIComponent(id)}`;
    const res: AgentHttpResult = await this.send(url, http.RequestMethod.GET,
      this.ingestHeaders(config, 'application/json'), '', 10000, 30000);
    if (res.code !== 200) {
      throw new AgentError(`INGEST_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('INGEST_FILE_REJECTED', msg.length > 0 ? msg : '文件详情接口返回失败');
    }
    const raw: Object = obj['file'];
    if (raw !== undefined && raw !== null && typeof raw === 'object') {
      return this.parseIngestFile(raw as Record<string, Object>);
    }
    // 兼容后端直接平铺文件字段
    const flat: AgentIngestFile = this.parseIngestFile(obj);
    if (flat.id.length === 0) {
      throw new AgentError('INGEST_BAD_RESPONSE', '后端已响应，但未返回文件详情');
    }
    return flat;
  }

  private readBase64(uri: string): string {
    let file: fileIo.File | null = null;
    try {
      file = fileIo.openSync(uri, fileIo.OpenMode.READ_ONLY);
      const stat: fileIo.Stat = fileIo.statSync(file.fd);
      if (stat.size <= 0) {
        throw new AgentError('AGENT_IMAGE_EMPTY', '拍摄照片为空文件，请重新拍照');
      }
      if (stat.size > AGENT_MAX_IMAGE_BYTES) {
        throw new AgentError('AGENT_IMAGE_TOO_LARGE',
          `拍摄照片超过 ${Math.floor(AGENT_MAX_IMAGE_BYTES / 1024 / 1024)}MB，无法上传`);
      }
      const buf: ArrayBuffer = new ArrayBuffer(stat.size);
      const dest: Uint8Array = new Uint8Array(buf);
      let offset: number = 0;
      while (offset < stat.size) {
        const chunk: ArrayBuffer = new ArrayBuffer(stat.size - offset);
        const n: number = fileIo.readSync(file.fd, chunk);
        if (n <= 0) {
          break;
        }
        dest.set(new Uint8Array(chunk, 0, n), offset);
        offset += n;
      }
      if (offset <= 0) {
        throw new AgentError('AGENT_IMAGE_EMPTY', '拍摄照片读取失败，请重新拍照');
      }
      if (offset < stat.size) {
        throw new AgentError('AGENT_IMAGE_READ', '拍摄照片读取不完整，请重新拍照');
      }
      return new util.Base64Helper().encodeToStringSync(dest);
    } catch (e) {
      if (e instanceof AgentError) {
        throw e;
      }
      throw new AgentError('AGENT_IMAGE_READ', `读取拍摄照片失败：${agentErrorMessage(e)}`);
    } finally {
      if (file !== null) {
        fileIo.closeSync(file);
      }
    }
  }

  /** POST /vision/analyze：真实上传相机 JPEG，返回后端分析文本 */
  async analyzeImage(config: AgentConfig, imageUri: string, caseId: string): Promise<string> {
    const base: string = this.validateConfig(config);
    const image: string = this.readBase64(imageUri);
    const body: AgentVisionBody = {
      image: image,
      mime: 'image/jpeg',
      mode: 'scene',
      case_id: caseId
    };
    const res: AgentHttpResult = await this.send(`${base}/vision/analyze`, http.RequestMethod.POST,
      this.headers(config, true), JSON.stringify(body), 20000, 180000);
    if (res.code === 503) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('VISION_UNAVAILABLE', msg.length > 0
        ? msg
        : '视觉分析服务不可用（HTTP 503）：请确认桌面端视觉模型已配置');
    }
    if (res.code !== 200) {
      throw new AgentError(`VISION_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('VISION_REJECTED', msg.length > 0 ? msg : '视觉分析请求被后端拒绝');
    }
    const text: string = agentGetString(obj, 'text').trim();
    if (text.length === 0) {
      throw new AgentError('VISION_EMPTY', '后端已响应，但未返回视觉分析文本');
    }
    return text;
  }

  /** 读取 JSON 字段的数字值（兼容字符串数字，缺失返回 fallback） */
  private readNumberField(obj: Record<string, Object>, keys: string[], fallback: number): number {
    for (const key of keys) {
      const raw: Object = obj[key];
      if (typeof raw === 'number') {
        return raw as number;
      }
      if (typeof raw === 'string') {
        const n: number = Number((raw as string).trim());
        if (!isNaN(n)) {
          return n;
        }
      }
    }
    return fallback;
  }

  /** 解析一条记忆（容错字段别名） */
  private parseMemoryItem(rec: Record<string, Object>, idx: number): AgentMemoryItem {
    const tags: string[] = [];
    const rawTags: Object = rec['tags'];
    if (Array.isArray(rawTags)) {
      const arr: Object[] = rawTags as Object[];
      for (const t of arr) {
        if (typeof t === 'string') {
          const s: string = (t as string).trim();
          if (s.length > 0 && tags.length < 8) {
            tags.push(s);
          }
        }
      }
    } else if (typeof rawTags === 'string') {
      const parts: string[] = (rawTags as string).split(',');
      for (const p of parts) {
        const s: string = p.trim();
        if (s.length > 0 && tags.length < 8) {
          tags.push(s);
        }
      }
    }
    const title: string = agentFirstString(rec, ['title', 'name', 'subject']);
    const content: string = agentFirstString(rec, ['content', 'text', 'memory', 'summary', 'body']);
    let mid: string = agentFirstString(rec, ['id', 'memory_id', 'memoryId']);
    if (mid.length === 0) {
      mid = `mem_${idx}`;
    }
    return {
      id: mid,
      caseId: agentFirstString(rec, ['case_id', 'caseId']),
      kind: agentFirstString(rec, ['kind', 'type', 'category']),
      title: title.length > 0 ? title : (content.length > 20 ? content.substring(0, 20) : content),
      content: content,
      tags: tags,
      importance: this.readNumberField(rec, ['importance', 'weight', 'score'], 0),
      source: agentFirstString(rec, ['source', 'origin', 'from']),
      createdAt: agentFirstString(rec, ['created_at', 'createdAt', 'ts'])
    };
  }

  /**
   * GET /agent/memory?case_id=&q=&limit=：案件记忆检索。
   * 契约：{ok:true, items:[{id,case_id,kind,title,content,tags,importance,source,created_at}], total:N}
   */
  async fetchMemory(config: AgentConfig, caseId: string, q: string, limit: number): Promise<AgentMemoryList> {
    const base: string = this.validateConfig(config);
    const params: string[] = [];
    const cid: string = caseId.trim();
    if (cid.length > 0) {
      params.push(`case_id=${encodeURIComponent(cid)}`);
    }
    const kw: string = q.trim();
    if (kw.length > 0) {
      params.push(`q=${encodeURIComponent(kw)}`);
    }
    params.push(`limit=${limit > 0 ? limit : 10}`);
    const url: string = `${base}/agent/memory?${params.join('&')}`;
    const res: AgentHttpResult = await this.send(url, http.RequestMethod.GET,
      this.headers(config, false), '', 8000, 20000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_MEMORY_REJECTED', msg.length > 0 ? msg : '记忆检索接口返回失败');
    }
    let raw: Object = obj['items'];
    if (!Array.isArray(raw)) {
      raw = obj['memories'];
    }
    if (!Array.isArray(raw)) {
      raw = obj['data'];
    }
    const out: AgentMemoryItem[] = [];
    if (Array.isArray(raw)) {
      const arr: Object[] = raw as Object[];
      for (let i: number = 0; i < arr.length && out.length < 50; i++) {
        const item: Object = arr[i];
        if (typeof item !== 'object' || item === null) {
          continue;
        }
        const mem: AgentMemoryItem = this.parseMemoryItem(item as Record<string, Object>, i + 1);
        if (mem.title.length === 0 && mem.content.length === 0) {
          continue;
        }
        out.push(mem);
      }
    }
    const total: number = this.readNumberField(obj, ['total', 'count'], out.length);
    return { items: out, total: total >= 0 ? total : out.length };
  }

  /**
   * POST /agent/reflect：Reflexion 深度复核。
   * 契约：{ok:true, llm:boolean, reflections:[{iter,critique,revised}], final, error?}；
   * LLM 不可用时可能返回 ok:false 或 llm:false，本方法如实回传，不伪造复核结果。
   */
  async reflect(config: AgentConfig, caseId: string, question: string, draft: string,
    maxIters: number): Promise<AgentReflectResult> {
    const base: string = this.validateConfig(config);
    const body: Record<string, Object> = {};
    body['question'] = question;
    if (draft.length > 0) {
      body['draft'] = draft;
    }
    const cid: string = caseId.trim();
    if (cid.length > 0) {
      body['case_id'] = cid;
    }
    body['max_iters'] = maxIters > 0 ? maxIters : 2;
    const res: AgentHttpResult = await this.send(`${base}/agent/reflect`, http.RequestMethod.POST,
      this.headers(config, true), JSON.stringify(body), 12000, 240000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    let error: string = agentFirstString(obj, ['error', 'message', 'detail']);
    if (error.length === 0 && obj['ok'] === false) {
      error = agentBackendMessage(res.text);
    }
    const okFlag: Object = obj['ok'];
    const llmFlag: Object = obj['llm'];
    let llm: boolean = true;
    if (typeof llmFlag === 'boolean') {
      llm = llmFlag as boolean;
    }
    if (okFlag === false) {
      llm = false;
    }
    const reflections: AgentReflectIteration[] = [];
    let rawRef: Object = obj['reflections'];
    if (!Array.isArray(rawRef)) {
      rawRef = obj['iters'];
    }
    if (!Array.isArray(rawRef)) {
      rawRef = obj['rounds'];
    }
    if (Array.isArray(rawRef)) {
      const arr: Object[] = rawRef as Object[];
      for (let i: number = 0; i < arr.length && reflections.length < 12; i++) {
        const item: Object = arr[i];
        if (typeof item === 'string') {
          reflections.push({
            iter: reflections.length + 1,
            critique: (item as string).trim(),
            revised: ''
          });
          continue;
        }
        if (typeof item !== 'object' || item === null) {
          continue;
        }
        const rec: Record<string, Object> = item as Record<string, Object>;
        const critique: string = agentFirstString(rec, ['critique', 'criticism', 'feedback', 'comment', 'review']);
        const revised: string = agentFirstString(rec, ['revised', 'revision', 'draft', 'content', 'text', 'answer']);
        const iter: number = this.readNumberField(rec, ['iter', 'round', 'index', 'i'], reflections.length + 1);
        if (critique.length === 0 && revised.length === 0) {
          continue;
        }
        reflections.push({ iter: iter > 0 ? iter : reflections.length + 1, critique: critique, revised: revised });
      }
    }
    let finalText: string = agentFirstString(obj, ['final', 'final_text', 'finalText', 'revised', 'final_answer']);
    if (finalText.length === 0 && llm && reflections.length > 0) {
      // 后端未单独返回 final 时，取最后一轮的真实 revised 作为最终稿
      for (let i: number = reflections.length - 1; i >= 0; i--) {
        if (reflections[i].revised.length > 0) {
          finalText = reflections[i].revised;
          break;
        }
      }
    }
    if (!llm && error.length === 0) {
      error = '后端未配置可用大模型（llm=false），AI 深度复核不可用';
    }
    return { llm: llm, reflections: reflections, final: llm ? finalText : '', error: error };
  }

  /**
   * POST /agent/guard/check：输入/输出安全护栏检查。
   * 契约：{ok:true, action:'allow'|'flag'|'block', findings:[{rule,severity,message}]}
   */
  async checkGuard(config: AgentConfig, text: string, direction: string): Promise<AgentGuardResult> {
    const base: string = this.validateConfig(config);
    const body: Record<string, Object> = {};
    body['text'] = text;
    body['direction'] = direction === 'output' ? 'output' : 'input';
    const res: AgentHttpResult = await this.send(`${base}/agent/guard/check`, http.RequestMethod.POST,
      this.headers(config, true), JSON.stringify(body), 8000, 15000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_GUARD_REJECTED', msg.length > 0 ? msg : '安全护栏接口返回失败');
    }
    let actionRaw: string = agentFirstString(obj, ['action', 'decision', 'verdict', 'result']);
    actionRaw = actionRaw.trim().toLowerCase();
    let action: string = 'allow';
    if (actionRaw === 'block' || actionRaw === 'deny' || actionRaw === 'denied' || actionRaw === 'reject') {
      action = 'block';
    } else if (actionRaw === 'flag' || actionRaw === 'warn' || actionRaw === 'warning') {
      action = 'flag';
    } else if (actionRaw === 'allow' || actionRaw === 'pass' || actionRaw === 'ok') {
      action = 'allow';
    } else if (obj['blocked'] === true) {
      action = 'block';
    }
    const findings: AgentGuardFinding[] = [];
    let raw: Object = obj['findings'];
    if (!Array.isArray(raw)) {
      raw = obj['hits'];
    }
    if (!Array.isArray(raw)) {
      raw = obj['rules'];
    }
    if (Array.isArray(raw)) {
      const arr: Object[] = raw as Object[];
      for (let i: number = 0; i < arr.length && findings.length < 20; i++) {
        const item: Object = arr[i];
        if (typeof item === 'string') {
          findings.push({ rule: '', severity: '', message: (item as string).trim() });
          continue;
        }
        if (typeof item !== 'object' || item === null) {
          continue;
        }
        const rec: Record<string, Object> = item as Record<string, Object>;
        const rule: string = agentFirstString(rec, ['rule', 'rule_id', 'ruleId', 'id', 'name', 'code']);
        const severity: string = agentFirstString(rec, ['severity', 'level', 'risk']);
        let message: string = agentFirstString(rec, ['message', 'msg', 'detail', 'reason', 'description']);
        if (message.length === 0) {
          message = agentValueText(rec, 120);
        }
        if (rule.length === 0 && message.length === 0) {
          continue;
        }
        findings.push({ rule: rule, severity: severity, message: message });
      }
    }
    return { action: action, findings: findings };
  }

  /** 解析一条 Agent 待办（兼容字段别名） */
  private parseTodo(rec: Record<string, Object>): AgentTodo {
    const priRaw: Object = rec['priority'];
    let priority: number = 2;
    if (typeof priRaw === 'number') {
      priority = priRaw as number;
    } else if (typeof priRaw === 'string') {
      const n: number = Number((priRaw as string).trim());
      if (!isNaN(n)) {
        priority = n;
      }
    }
    let status: string = agentFirstString(rec, ['status', 'state']);
    status = status.trim().toLowerCase();
    if (status.length === 0) {
      status = 'pending';
    }
    return {
      id: agentFirstString(rec, ['id', 'todo_id', 'todoId']),
      caseId: agentFirstString(rec, ['case_id', 'caseId']),
      runId: agentFirstString(rec, ['run_id', 'runId']),
      agent: agentFirstString(rec, ['agent', 'assignee', 'owner']),
      title: agentFirstString(rec, ['title', 'text', 'content', 'name']),
      status: status,
      priority: priority,
      createdAt: agentFirstString(rec, ['created_at', 'createdAt']),
      updatedAt: agentFirstString(rec, ['updated_at', 'updatedAt'])
    };
  }

  /**
   * GET /agent/todos?case_id=&status=&limit=：桌面 Agent 任务清单。
   * 实际后端返回：{ok, case_id, count, todos:[{id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta}]}
   */
  async fetchTodos(config: AgentConfig, caseId: string, status: string, limit: number): Promise<AgentTodo[]> {
    const base: string = this.validateConfig(config);
    const params: string[] = [];
    const cid: string = caseId.trim();
    if (cid.length > 0) {
      params.push(`case_id=${encodeURIComponent(cid)}`);
    }
    const st: string = status.trim();
    if (st.length > 0) {
      params.push(`status=${encodeURIComponent(st)}`);
    }
    params.push(`limit=${limit > 0 ? limit : 20}`);
    const url: string = `${base}/agent/todos?${params.join('&')}`;
    const res: AgentHttpResult = await this.send(url, http.RequestMethod.GET,
      this.headers(config, false), '', 8000, 15000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_TODOS_REJECTED', msg.length > 0 ? msg : '任务清单接口返回失败');
    }
    let raw: Object = obj['todos'];
    if (!Array.isArray(raw)) {
      raw = obj['items'];
    }
    if (!Array.isArray(raw)) {
      raw = obj['data'];
    }
    const out: AgentTodo[] = [];
    if (Array.isArray(raw)) {
      const arr: Object[] = raw as Object[];
      for (const item of arr) {
        if (typeof item !== 'object' || item === null) {
          continue;
        }
        const todo: AgentTodo = this.parseTodo(item as Record<string, Object>);
        if (todo.id.length === 0 || todo.title.length === 0) {
          continue;
        }
        out.push(todo);
      }
    }
    return out;
  }

  /** POST /agent/todos {action:'update', id, status}：更新任务状态（如标记完成） */
  async updateTodo(config: AgentConfig, id: string, status: string): Promise<AgentTodo | null> {
    const base: string = this.validateConfig(config);
    const body: Record<string, Object> = {};
    body['action'] = 'update';
    body['id'] = id;
    body['status'] = status;
    const res: AgentHttpResult = await this.send(`${base}/agent/todos`, http.RequestMethod.POST,
      this.headers(config, true), JSON.stringify(body), 8000, 15000);
    if (res.code !== 200) {
      throw new AgentError(`AGENT_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    if (obj['ok'] === false) {
      const msg: string = agentBackendMessage(res.text);
      throw new AgentError('AGENT_TODO_UPDATE_REJECTED', msg.length > 0 ? msg : '任务更新接口返回失败');
    }
    const raw: Object = obj['todo'];
    if (typeof raw === 'object' && raw !== null && !Array.isArray(raw)) {
      return this.parseTodo(raw as Record<string, Object>);
    }
    return null;
  }

  /** POST /meeting/sync：会议转写与纪要回传犀照，落桌面 meetings/utterances/minutes */
  async syncMeeting(config: AgentConfig, payload: Record<string, Object>): Promise<boolean> {
    const base: string = this.validateConfig(config);
    const res: AgentHttpResult = await this.send(`${base}/meeting/sync`, http.RequestMethod.POST,
      this.headers(config, true), JSON.stringify(payload), 8000, 30000);
    if (res.code !== 200) {
      throw new AgentError(`MEETING_SYNC_HTTP_${res.code}`,
        agentHttpMessage(res.code, agentBackendMessage(res.text)));
    }
    const obj: Record<string, Object> = this.parseObject(res.text);
    return obj['ok'] !== false;
  }
}

export const agentClient: AgentClient = new AgentClient();
