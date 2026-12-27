/* 犀照 · 业务工作区：真实 SQLite 列表 / 详情 / 表单 / 状态流转 */
const MODULES = { '助手': null, '案件': 'cases', '人员': 'persons', '证据': 'evidence', '文书': 'documents',
  '期限': 'deadlines', '财物': 'properties', '编排': 'agents', '会议': 'meetings', '审计': 'audit' };
const CREATE_LABEL = { cases: '新建案件', persons: '登记人员', evidence: '添加证据', documents: '起草文书',
  deadlines: '登记措施', properties: '登记财物', meetings: '新建会议' };
const CASE_STATUS = { ACCEPTED: '受案', FILED: '已立案', NOT_FILED: '不予立案', INVESTIGATING: '侦查中', TRANSFERRED: '已移送', SUPPLEMENT: '补充侦查', CLOSED: '已结案', ARCHIVED: '已归档' };
const EV_STATUS = { DISCOVERED: '发现', EXTRACTED: '提取', SEALED: '封存', SUBMITTED: '送检', TESTED: '鉴定', NOTIFIED: '告知', TRANSFERRED: '移送', ARCHIVED: '归档', REJECTED: '驳回' };
const DOC_STATUS = { DRAFT: '草稿', REVIEW: '审核中', APPROVED: '已批准', RETURNED: '已退回', SEALED: '已签章', SERVED: '已送达', ARCHIVED: '已归档', CANCELLED: '已作废' };
const PROP_STATUS = { SEIZED: '扣押', IN_CUSTODY: '保管', APPRAISED: '已估价', RETURNED: '已返还', TRANSFERRED: '已移送', DISPOSED: '已处置' };
const SEVERITY = { NORMAL: '一般', HIGH: '重大', CRITICAL: '特别重大' };
const CASE_TYPE_CN = { THEFT: '盗窃', FRAUD: '诈骗', ROBBERY: '抢劫', ASSAULT: '故意伤害', HOMICIDE: '故意杀人', DRUG: '毒品', TRAFFIC: '交通肇事', OTHER: '其他' };
let currentKey = 'cases', currentLabel = '案件', currentCols = [], currentRows = [], lastCases = [];
let currentCount = 0, currentTotal = 0;
let formDef = null, formExtraId = null;
let xFormBusy = false, xFormDirty = false, xFormMode = 'create', xFormEditKey = '', xFormEditId = '';
let xActionBusy = false;
let xAuditAllRows = null, xAuditAllCols = null, xAuditAllTotal = 0;
let xAuditServerSeq = 0, xAuditDebounce = null, xAuditFilterActive = false;
let xModuleSeq = 0, xDetailSeq = 0;
let xDetailCleanups = [];
function xregisterDetailCleanup(fn) {
  if (typeof fn === 'function') xDetailCleanups.push(fn);
}
function xrunDetailCleanups() {
  const arr = xDetailCleanups;
  xDetailCleanups = [];
  arr.forEach(fn => { try { fn(); } catch (e) {} });
}
/* 语义解析上下文：当前打开的详情（案件详情即 case_id），供 XZCmd.resolve 读取 */
function xzSetDetailCtx(key, id) {
  try {
    window.__xzDetail = {
      key: String(key || ''),
      id: String(id == null ? '' : id),
      case_id: key === 'cases' ? String(id == null ? '' : id) : '',
      at: Date.now()
    };
  } catch (e) {}
}
function xzClearDetailCtx() {
  try { window.__xzDetail = null; } catch (e) {}
}
window.xzClearDetailCtx = xzClearDetailCtx;

/* 登录态由 app.js 顶层 let loggedIn 维护（全局词法绑定） */
function xIsLoggedIn() {
  try { return typeof loggedIn !== 'undefined' && loggedIn === true; } catch (e) { return false; }
}

function xstatusText(v) {
  const EXTRA_STATUS = { ACTIVE: '进行中', COMPLETED: '已完成', COMPLETE: '已完成', OPEN: '办理中', PENDING: '待处理' };
  return CASE_STATUS[v] || EV_STATUS[v] || DOC_STATUS[v] || PROP_STATUS[v] || SEVERITY[v] || EXTRA_STATUS[v] || v || '—';
}
function xstatusTone(k, v) {
  if (k === 'severity') return v === 'CRITICAL' ? 'danger' : v === 'HIGH' ? 'warn' : '';
  if (/DONE|ARCHIVED|APPROVED|SEALED|SERVED|TESTED|NOTIFIED|TRANSFERRED/.test(v)) return 'ok';
  if (/REJECTED|NOT_FILED|CANCELLED|RETURNED/.test(v)) return 'danger';
  if (/REVIEW|SUBMITTED|SUPPLEMENT|PENDING/.test(v)) return 'warn';
  if (/INVESTIGATING|FILED|EXTRACTED|IN_CUSTODY/.test(v)) return 'violet';
  return '';
}
function xsetView(mode) {
  const isA = mode === 'assistant';
  if (isA) {
    try { if (typeof xpresenceLeave === 'function') xpresenceLeave(); } catch (e) {}
    try { if (typeof xlinkLeave === 'function') xlinkLeave(); } catch (e) {}
    try { if (typeof xsysLeave === 'function') xsysLeave(); } catch (e) {}
  }
  document.getElementById('workspace').hidden = isA;
  document.querySelectorAll('.stats-row').forEach(e => e.style.display = isA ? '' : 'none');
  document.querySelectorAll('.chat').forEach(e => e.style.display = isA ? '' : 'none');
  document.querySelectorAll('.bottom-grid').forEach(e => e.style.display = isA ? '' : 'none');
}
function xfieldDisplay(key, label, val) {
  const v = val == null ? '' : String(val);
  if (label === '状态') return xstatusText(v);
  if (label === '等级') return SEVERITY[v] || v;
  if (label === '类型' && key === 'cases') return CASE_TYPE_CN[v] || v;
  return v;
}
function xrenderLoadingRow(text) {
  const tbody = document.querySelector('#wsTable tbody');
  if (!tbody) return;
  tbody.innerHTML = '';
  const tr = document.createElement('tr');
  tr.className = 'ws-loading-row';
  const td = document.createElement('td');
  td.colSpan = Math.max(1, currentCols.length || 1);
  td.textContent = text || '加载中…';
  tr.appendChild(td);
  tbody.appendChild(tr);
}
function xrenderTable(rows) {
  const thead = document.querySelector('#wsTable thead');
  const tbody = document.querySelector('#wsTable tbody');
  thead.innerHTML = ''; tbody.innerHTML = '';
  const tr = document.createElement('tr');
  currentCols.forEach(c => { const th = document.createElement('th'); th.textContent = c.t; tr.appendChild(th); });
  thead.appendChild(tr);
  const frag = document.createDocumentFragment();
  rows.forEach(r => {
    const row = document.createElement('tr');
    currentCols.forEach(c => {
      const td = document.createElement('td');
      if (c.k === 'status' || c.k === 'severity') {
        const sp = document.createElement('span');
        sp.className = 'badge ' + xstatusTone(c.k, r[c.k]);
        sp.textContent = xstatusText(r[c.k]);
        td.appendChild(sp);
      } else if (c.k === 'due_at') {
        td.textContent = r[c.k] || '';
        if (r.status !== 'DONE' && r[c.k] && new Date(r[c.k].replace(' ', 'T')) < new Date()) {
          const sp = document.createElement('span');
          sp.className = 'badge danger'; sp.textContent = '已超期'; sp.style.marginLeft = '6px';
          td.appendChild(sp);
        }
      } else if (c.k === 'level') {
        const v = r[c.k] || '';
        const sp = document.createElement('span');
        sp.className = 'badge ' + (/已超期|T-4h/.test(v) ? 'danger' : /T-12h|T-24h/.test(v) ? 'warn' : /T-72h/.test(v) ? 'violet' : /已完成/.test(v) ? 'ok' : '');
        sp.textContent = v;
        td.appendChild(sp);
      } else {
        td.textContent = r[c.k] ?? '';
      }
      row.appendChild(td);
    });
    row.onclick = () => xopenDetail(r.id);
    frag.appendChild(row);
  });
  tbody.appendChild(frag);
  document.getElementById('wsEmpty').hidden = rows.length > 0;
  const total = currentTotal || currentRows.length;
  let sub = '共 ' + total + ' 条';
  if (currentRows.length < total) sub += '（当前加载 ' + currentRows.length + ' 条）';
  else if (rows.length < currentRows.length) sub += '（当前加载 ' + currentRows.length + ' 条）';
  if (rows.length !== currentRows.length) sub += ' · 筛选 ' + rows.length;
  sub += ' · 本地 SQLite';
  document.getElementById('wsSub').textContent = sub;
}
/* ---------- 智能体提案中心（编排模块顶部面板，真实接口 agent.proposals / agent.confirm） ---------- */
const XPROP_STATUS = { pending: '待确认', approved: '已批准执行', rejected: '已拒绝', failed: '执行失败' };
const XPROP_STATUS_TONE = { pending: 'warn', approved: 'ok', rejected: 'danger', failed: 'danger' };
let xPropBadgeBusy = false;
function xsetProposalBadge(pend) {
  const badge = document.getElementById('propRailBadge');
  if (!badge) return;
  const n = Number(pend) || 0;
  badge.textContent = n > 99 ? '99+' : String(n);
  badge.hidden = n <= 0;
  badge.title = '智能体提案待确认 ' + n + ' 条';
}
async function xrefreshProposalBadge() {
  if (!xIsLoggedIn() || xPropBadgeBusy) return;
  xPropBadgeBusy = true;
  let d = null;
  try { d = JSON.parse(await bridge.call('action', 'agent.proposals', JSON.stringify({}))); }
  catch (e) { d = null; }
  xPropBadgeBusy = false;
  if (!d || typeof d !== 'object' || d.ok === false || !Array.isArray(d.proposals)) return;
  xsetProposalBadge(d.proposals.filter(x => x.status === 'pending').length);
}
const XPROP_TOOL_LABEL = {
  case_transition: '流转案件状态', create_case: '新建案件', create_person: '登记人员', link_person: '关联人员',
  create_evidence: '添加证据', evidence_transition: '证据状态流转', create_measure: '登记强制措施期限',
  complete_deadline: '完成期限节点', create_property: '登记涉案财物', property_transition: '财物状态流转',
  draft_document: '起草文书', document_transition: '文书流转', create_meeting: '新建会议',
  add_utterance: '添加转写', generate_minutes: '生成会议纪要', generate_dossier: '生成组卷材料',
  extend_deadline: '延期期限', analyze_interrogation: '审讯智能分析', import_holidays: '导入节假日',
  update_scene_model: '更新现场模型参数'
};
let xProposalBusy = false;
let xProposalCache = [];
let xProposalLoading = false;
let xProposalRetry = false;
let xProposalRetryManual = false;


/* ---------- 编排页人类可读化：去掉原始代码/ID/JSON，只展示内容 ---------- */
const XCN_WORDS = {
  THEFT: '盗窃', FRAUD: '诈骗', ROBBERY: '抢劫', ASSAULT: '故意伤害', MURDER: '故意杀人', HOMICIDE: '故意杀人',
  DRUG: '毒品', TRAFFIC: '交通肇事', OTHER: '其他', NORMAL: '一般', HIGH: '高', CRITICAL: '紧急', LOW: '低', MEDIUM: '中',
  TRANSFERRED: '已移送', INVESTIGATING: '侦查中', ACCEPTED: '已受案', FILED: '已立案', CLOSED: '已结案', OPEN: '办理中',
  ACTIVE: '进行中', DONE: '已完成', PENDING: '待处理', APPROVED: '已批准', REJECTED: '已拒绝', FAILED: '失败',
  SUCCEEDED: '已完成', RUNNING: '运行中', QUEUED: '排队中', CANCELED: '已取消', CANCELLED: '已取消',
  MALE: '男', FEMALE: '女', INFO: '提示', WARN: '警告', ERROR: '错误', OK: '通过', SUSPENDED: '中止侦查',
  SEALED: '已封存', SERVED: '已送达', ARCHIVED: '已归档', DRAFT: '草稿', REVIEW: '审核中',
  PHYSICAL: '实物证据', ELECTRONIC: '电子数据', DOCUMENT: '书证', TESTIMONY: '证言', VIDEO: '视频', AUDIO: '音频', PHOTO: '照片'
};
const XSUG_TYPE_CN = {
  FILING_REVIEW: '受立案审查', POLICE_CALL_STRUCTURED: '接处警结构化', CLASSIFICATION_CANDIDATE: '案件分级建议',
  PORTRAIT_FEATURES: '画像特征', SCENE_CHECKLIST: '现场勘查检查表', RECONSTRUCTION_REQUIRED: '需开展三维重建',
  RELATION_SUMMARY: '关系分析摘要', TRAINING_REPORT: '培训报告', DISPATCH_SUGGESTION: '指挥调度建议',
  QUALITY_ASSESSMENT: '质量评估', EVIDENCE_GAP: '证据缺口提示', DEADLINE_REMINDER: '期限提醒',
  FINANCE_ANOMALY: '资金异常提示', INTERROGATION_FOCUS: '审讯要点'
};
const XKEY_CN = {
  title: '标题', name: '名称', type: '类型', kind: '类别', category: '类别', gender: '性别', age: '年龄', role: '身份',
  label: '标签', note: '备注', description: '描述', summary: '摘要', amount: '金额', quantity: '数量', count: '数量',
  status: '状态', reason: '原因', content: '内容', detail: '详情', message: '内容', priority: '优先级', confidence: '置信度',
  due_at: '截止时间', node_type: '期限节点', deadline: '期限', measure: '措施', person: '人员', evidence: '证据',
  meeting: '会议', document: '文书', property: '财物', location: '地点', address: '地址', time: '时间', date: '日期',
  legal_basis: '法律依据', from: '原状态', to: '新状态', new_status: '新状态', status_to: '新状态', days: '天数',
  hours: '小时', file: '文件', platform: '平台', account: '账号', phone: '电话', id_no: '身份证号', job: '职业',
  height: '身高', features: '特征', tool: '操作', args: '参数', result: '结果', score: '评分', level: '等级', unit: '单位',
  owner: '持有人', place: '地点', scene: '现场', weather: '天气', environment: '环境', action: '动作', target: '对象',
  start: '开始', end: '结束', start_time: '开始时间', end_time: '结束时间', remark: '备注'
};
let xCaseTitleMapCache = null;
function xcaseMapPut(map, rows) {
  (rows || []).forEach(c => {
    if (!c || !c.id) return;
    const t = (((c.case_no ? c.case_no + ' ' : '') + (c.title || '')) || '').trim();
    if (t) map[String(c.id)] = t;
  });
}
async function xensureCaseMap() {
  if (xCaseTitleMapCache) return xCaseTitleMapCache;
  const map = {};
  try { if (Array.isArray(xAgentCaseCache)) xcaseMapPut(map, xAgentCaseCache); } catch (e) {}
  if (!Object.keys(map).length) {
    try {
      const d = JSON.parse(await bridge.call('list', 'cases'));
      xcaseMapPut(map, (d && Array.isArray(d.rows)) ? d.rows : []);
    } catch (e) {}
  }
  if (Object.keys(map).length) xCaseTitleMapCache = map;
  return xCaseTitleMapCache || map;
}
function xcaseTitleOf(id) {
  const m = xCaseTitleMapCache || {};
  return m[String(id || '')] || '';
}
function xagentCn(code) {
  const XAGENT_CN = { intake: '接处警', filing: '受立案', intelligence: '情报', portrait: '画像', scene: '勘查',
    reconstruction: '重建', video: '视频', cyber: '电子数据', interrogation: '审讯', evidence: '证据', finance: '资金',
    property: '财物', deadline: '期限', document: '文书', dossier: '组卷', supervision: '监督', command: '指挥', training: '培训' };
  return XAGENT_CN[String(code || '')] || '';
}
function xcnWord(v) {
  const s = String(v || '').trim();
  return XCN_WORDS[s] || XCN_WORDS[s.toUpperCase()] || '';
}
function xhumanStripIds(s) {
  return String(s || '')
    .replace(/\b(case|prop|task|run|msg|ann|ev|dl|push|dev|agent|cmd|ir|pmsg|evidence)_[A-Za-z0-9]{5,}\b/g, ' ')
    .replace(/\b[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b/gi, ' ')
    .replace(/[ \t]{2,}/g, ' ')
    .replace(/ *\n */g, '\n')
    .trim();
}
function xstripJsonBlocks(s) {
  let out = '', i = 0;
  const str = String(s || '');
  const n = str.length;
  while (i < n) {
    if (str[i] === '{') {
      let depth = 0, inStr = false, esc = false, j = i;
      for (; j < n; j++) {
        const c = str[j];
        if (inStr) {
          if (esc) esc = false;
          else if (c === '\\') esc = true;
          else if (c === '"') inStr = false;
        } else if (c === '"') inStr = true;
        else if (c === '{') depth++;
        else if (c === '}') { depth--; if (depth === 0) break; }
      }
      i = (j < n) ? j + 1 : n;
      if (out && !/\s$/.test(out)) out += ' ';
      continue;
    }
    out += str[i++];
  }
  return out;
}
function xhumanizeValue(v) {
  if (v === null || v === undefined) return '';
  if (typeof v === 'string') { const w = xcnWord(v); return w || xhumanStripIds(v); }
  if (typeof v === 'number' || typeof v === 'boolean') return String(v);
  if (Array.isArray(v)) return v.map(xhumanizeValue).filter(Boolean).join('、');
  if (typeof v === 'object') {
    const bits = [];
    Object.keys(v).forEach(k => {
      if (/^(id|case_id|evidence_id|proposal_id|task_id|run_id|agent_code|agent|tool|session_id|device_id)$/i.test(k)) return;
      const val = xhumanizeValue(v[k]);
      if (!val) return;
      const key = XKEY_CN[k] || '';
      bits.push(key ? key + '：' + val : val);
    });
    return bits.join('；');
  }
  return '';
}
function xhumanizeText(raw, limit) {
  let s = String(raw == null ? '' : raw).trim();
  if (!s) return '';
  s = s.replace(/\\n/g, '\n').replace(/\\"/g, '"');
  if (s[0] === '{') {
    try {
      const o = JSON.parse(s);
      if (o && typeof o === 'object') {
        const inner = (typeof o.output === 'string' && o.output) || (typeof o.content === 'string' && o.content) ||
                      (typeof o.message === 'string' && o.message) || (typeof o.summary === 'string' && o.summary) || '';
        s = inner || xhumanizeValue(o);
      }
    } catch (e) {}
  }
  s = s.replace(/Agent\s*[:：]\s*([^\n（(]+)[（(][a-z_]+[）)]/g, '$1');
  s = s.replace(/【黑板·[a-z_]+】/g, '');
  s = xstripJsonBlocks(s);
  s = s.replace(/\[(info|warn|warning|error|critical|debug)\]/ig, '');
  s = s.replace(/[（(]\s*状态\s*([A-Z_]+)\s*[\/·]\s*类型\s*([A-Z_]+)\s*[)）]/g, function (m, a, b) {
    const ca = xcnWord(a), cb = xcnWord(b);
    if (!ca && !cb) return '';
    return '（' + [ca, cb].filter(Boolean).join('，') + '）';
  });
  s = s.replace(/等级\s*[:：]\s*([A-Z_]+)/g, function (m, a) { return '等级：' + (xcnWord(a) || a); });
  s = s.replace(/类型\s*[:：]\s*([A-Z_]+)/g, function (m, a) { return '类型：' + (xcnWord(a) || a); });
  s = s.replace(/状态\s*[:：]\s*([A-Z_]+)/g, function (m, a) { return '状态：' + (xcnWord(a) || a); });
  s = s.replace(/[（(]([A-Z_]{3,})[)）]/g, function (m, a) { return xcnWord(a) ? '（' + xcnWord(a) + '）' : ''; });
  s = s.replace(/\b[A-Z][A-Z_]{2,}\b/g, function (m) { return xcnWord(m) || ''; });
  s = s.replace(/\bdue_at\b/ig, '截止时间').replace(/\bcase_id\s*[=:]\s*/ig, '案件：')
       .replace(/\bdeadline id\s*[=:]?/ig, '').replace(/\bseq\s*(\d+)/ig, '第$1条')
       .replace(/\btrue\b|\bfalse\b/ig, '').replace(/\bnull\b/ig, '');
  s = xhumanStripIds(s);
  s = s.replace(/[（(]\s*[、,，;；\s]+[)）]/g, '').replace(/[：:]\s*$/gm, '').replace(/^[：:、，,；;\s]+/gm, '');
  s = s.replace(/[ \t]{2,}/g, ' ').replace(/ *\n */g, '\n').replace(/\n{3,}/g, '\n\n').trim();
  if (limit && s.length > limit) s = s.slice(0, limit) + '…';
  return s;
}
function xhumanizeSuggestion(raw) {
  let s = xhumanizeText(raw, 0);
  if (!s) return '';
  const parts = s.split(/[；;\n]+/);
  const seen = {};
  const out = [];
  parts.forEach(p => {
    let t = String(p || '').trim();
    if (!t) return;
    if (/^(true|false|null|undefined|-?\d+(\.\d+)?)$/i.test(t)) return;
    if (/^[a-z][a-z0-9_]*\s*[:=]/i.test(t)) return;
    t = t.replace(/\s+/g, ' ').trim();
    if (!t || seen[t]) return;
    seen[t] = 1;
    out.push(t);
  });
  s = out.join('；');
  s = s.replace(/[（(]\s*[、,，;；\s]+[)）]/g, '').replace(/[：:]\s*$/g, '').trim();
  if (s.length > 260) s = s.slice(0, 260) + '…';
  return s;
}
function xhumanizeArgs(tool, raw) {
  if (raw === null || raw === undefined || raw === '') return '';
  let o = null;
  try { o = JSON.parse(String(raw)); } catch (e) { return xhumanizeText(raw, 120); }
  if (!o || typeof o !== 'object' || Array.isArray(o)) return '';
  const parts = [];
  Object.keys(o).forEach(k => {
    const v = o[k];
    if (v === undefined || v === null || v === '') return;
    if (/^(id|case_id|evidence_id|meeting_id|person_id|proposal_id)$/i.test(k)) {
      if (k === 'case_id') { const t = xcaseTitleOf(v); if (t) parts.push('案件「' + t + '」'); }
      return;
    }
    let val;
    if (typeof v === 'object') val = xhumanizeValue(v);
    else {
      val = String(v);
      const w = xcnWord(val);
      if (w) val = w;
      if (/^[a-z]+_[A-Za-z0-9]{5,}$/.test(val) || /^[0-9a-f]{8}-[0-9a-f-]{20,}$/i.test(val)) return;
    }
    if (!val) return;
    const key = XKEY_CN[k] || '';
    parts.push(key ? key + '：' + val : val);
  });
  return parts.join(' · ');
}
function xfmtShortTime(s) {
  const t = String(s || '').trim();
  const m = t.match(/^\d{4}-(\d{2})-(\d{2})[ T](\d{2}):(\d{2})/);
  return m ? (m[1] + '-' + m[2] + ' ' + m[3] + ':' + m[4]) : t;
}

function xproposalToolText(tool) {
  const t = String(tool || '');
  return XPROP_TOOL_LABEL[t] || t || '未知工具';
}
function xproposalArgsText(raw) {
  const s = String(raw || '').trim();
  if (!s) return '{}';
  try { return JSON.stringify(JSON.parse(s)); } catch (e) { return s; }
}
function xrenderProposals(list, props) {
  list.innerHTML = '';
  if (!props.length) {
    const empty = document.createElement('div');
    empty.className = 'ap-empty';
    empty.textContent = '暂无提案 · 智能体运行产生的写操作提案会在此等待人工确认/拒绝';
    list.appendChild(empty);
    return;
  }
  props.forEach(p => {
    const item = document.createElement('div');
    item.className = 'ap-item';
    const head = document.createElement('div');
    head.className = 'ap-item-head';
    const st = String(p.status || '');
    const badge = document.createElement('span');
    badge.className = 'badge ' + (XPROP_STATUS_TONE[st] || '');
    badge.textContent = XPROP_STATUS[st] || '已处理';
    head.appendChild(badge);
    const tool = document.createElement('b');
    tool.className = 'ap-tool';
    tool.textContent = xproposalToolText(p.tool);
    const caseName = xcaseTitleOf(p.case_id);
    if (caseName) {
      const small = document.createElement('small');
      small.textContent = ' · 案件：' + caseName;
      tool.appendChild(small);
    }
    head.appendChild(tool);
    const time = document.createElement('span');
    time.className = 'ap-time';
    time.textContent = xfmtShortTime(p.created_at) + (p.decided_at ? ' → ' + xfmtShortTime(p.decided_at) : '');
    head.appendChild(time);
    item.appendChild(head);
    const argsText = xhumanizeArgs(p.tool, p.args);
    if (argsText) {
      const args = document.createElement('div');
      args.className = 'ap-args';
      args.textContent = argsText;
      item.appendChild(args);
    }
    const resText = p.result ? xhumanizeText(p.result, 240) : '';
    if (resText || p.decided_at) {
      const res = document.createElement('div');
      res.className = 'ap-result';
      res.textContent = (p.decided_at ? '处理时间：' + xfmtShortTime(p.decided_at) + (resText ? '\n' : '') : '') + (resText ? '结果：' + resText : '');
      item.appendChild(res);
    }
    if (st === 'pending') {
      const acts = document.createElement('div');
      acts.className = 'ap-item-actions';
      const okBtn = document.createElement('button');
      okBtn.className = 'act ok';
      okBtn.textContent = '批准执行';
      okBtn.onclick = () => xproposalDecide(p, true, list);
      const noBtn = document.createElement('button');
      noBtn.className = 'act danger';
      noBtn.textContent = '拒绝';
      noBtn.onclick = () => xproposalDecide(p, false, list);
      acts.appendChild(okBtn); acts.appendChild(noBtn);
      item.appendChild(acts);
    }
    list.appendChild(item);
  });
}
async function xpRefreshProposals(manual) {
  const list = document.getElementById('agentProposalList');
  if (!list) return;
  if (!xIsLoggedIn()) return;
  if (xProposalLoading) { xProposalRetry = true; if (manual) xProposalRetryManual = true; return; }
  xProposalLoading = true;
  let raw = '';
  try { raw = await bridge.call('action', 'agent.proposals', JSON.stringify({})); }
  catch (e) { raw = ''; }
  xProposalLoading = false;
  if (xProposalRetry) {
    const m = !!xProposalRetryManual;
    xProposalRetry = false; xProposalRetryManual = false;
    setTimeout(() => xpRefreshProposals(m), 120);
  }
  let d = null;
  try { d = JSON.parse(raw); } catch (e) { d = null; }
  if (!d || typeof d !== 'object') {
    if (!xProposalCache.length) {
      list.innerHTML = '';
      const em0 = document.createElement('div');
      em0.className = 'ap-empty';
      em0.textContent = '读取提案失败' + (raw ? '：' + String(raw).slice(0, 120) : '');
      list.appendChild(em0);
    }
    return;
  }
  if (d.ok === false) {
    if (!xProposalCache.length) {
      const msg = d.message || '后端返回失败';
      list.innerHTML = '';
      const em = document.createElement('div');
      em.className = 'ap-empty';
      em.textContent = '读取提案失败：' + msg;
      list.appendChild(em);
    }
    return;
  }
  const props = Array.isArray(d.proposals) ? d.proposals : [];
  xProposalCache = props;
  await xensureCaseMap();
  xrenderProposals(list, props);
  const pend = props.filter(x => x.status === 'pending').length;
  xsetProposalBadge(pend);
  const sub = document.getElementById('agentProposalSub');
  if (sub) sub.textContent = '待确认 ' + pend + ' · 已处理 ' + (props.length - pend) + ' · 写操作需人工确认后执行';
  const upd = document.getElementById('agentProposalUpdated');
  if (upd) upd.textContent = '更新于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
  if (manual) toast('提案列表已刷新');
}
async function xproposalDecide(p, approve, list) {
  if (xProposalBusy) { toast('正在处理上一条提案，请稍候'); return; }
  if (!p || !p.id) { toast('提案缺少 id'); return; }
  xProposalBusy = true;
  list.querySelectorAll('button').forEach(b => { b.disabled = true; });
  const st = document.getElementById('agentProposalSub');
  if (st) st.textContent = (approve ? '正在批准并执行提案…' : '正在拒绝提案…');
  let raw = '';
  try {
    raw = await bridge.call('action', 'agent.confirm', JSON.stringify({
      id: p.id, approve: !!approve, actor: (window.__xzUser || 'admin')
    }));
  } catch (e) { raw = ''; }
  let res = {};
  try { res = JSON.parse(raw); } catch (e) { res = { ok: false, message: raw || '后端未返回有效响应' }; }
  xProposalBusy = false;
  if (!res || typeof res !== 'object') res = { ok: false, message: String(res) };
  toast(res.message || (res.ok ? (approve ? '提案已批准并执行' : '提案已拒绝') : '提案处理失败'));
  await xpRefreshProposals(false);
  if (res.ok) {
    try { loadStats(); } catch (e) {}
    if (window.XZAvatar) { XZAvatar.setState('happy'); XZAvatar.nod(); setTimeout(() => XZAvatar.setState('idle'), 1500); }
  }
}

/* ---------- 审计追踪可视化（真实接口 list/detail/audit） ---------- */
function xauditFilteredRows() {
  if (currentKey !== 'audit') return currentRows;
  const faEl = document.getElementById('auditFilterAction');
  const fuEl = document.getElementById('auditFilterActor');
  const a = faEl ? faEl.value.trim().toLowerCase() : '';
  const u = fuEl ? fuEl.value.trim().toLowerCase() : '';
  if (!a && !u) return currentRows;
  return currentRows.filter(r => {
    const okA = !a || String(r.action || '').toLowerCase().includes(a);
    const okU = !u || String(r.actor || '').toLowerCase().includes(u);
    return okA && okU;
  });
}
function xauditQueryParams() {
  const faEl = document.getElementById('auditFilterAction');
  const fuEl = document.getElementById('auditFilterActor');
  const searchEl = document.getElementById('wsSearch');
  return {
    action: faEl ? faEl.value.trim() : '',
    actor: fuEl ? fuEl.value.trim() : '',
    q: searchEl ? searchEl.value.trim() : ''
  };
}
async function xqueryAuditServer(p) {
  if (!xIsLoggedIn() || currentKey !== 'audit') return;
  const seq = ++xAuditServerSeq;
  let raw = '';
  try { raw = await bridge.call('action', 'audit.query', JSON.stringify({ action: p.action, actor: p.actor, q: p.q, limit: 500, offset: 0 })); }
  catch (e) { raw = ''; }
  if (seq !== xAuditServerSeq || currentKey !== 'audit') return;
  let d = null;
  try { d = JSON.parse(raw); } catch (e) { d = null; }
  if (!d || typeof d !== 'object' || d.ok === false) {
    toast('审计查询失败：' + ((d && d.message) || String(raw || '后端无响应')));
    return;
  }
  xAuditFilterActive = true;
  if (Array.isArray(d.columns) && d.columns.length) currentCols = d.columns;
  currentRows = Array.isArray(d.rows) ? d.rows : [];
  const matched = typeof d.matched === 'number' ? d.matched : currentRows.length;
  currentTotal = matched;
  xrenderTable(currentRows);
  xrenderAuditToolbar();
}
function xapplyFilters() {
  const searchEl = document.getElementById('wsSearch');
  const q = searchEl ? searchEl.value.trim().toLowerCase() : '';
  if (currentKey === 'audit') {
    const p = xauditQueryParams();
    if (p.action || p.actor || p.q) {
      /* 审计筛选走服务端全量查询（避免只在已加载的最近 N 条里查找） */
      if (xAuditDebounce) clearTimeout(xAuditDebounce);
      xAuditDebounce = setTimeout(() => { xAuditDebounce = null; xqueryAuditServer(p); }, 180);
      return;
    }
    if (xAuditDebounce) { clearTimeout(xAuditDebounce); xAuditDebounce = null; }
    xAuditServerSeq++;
    if (xAuditFilterActive) {
      xAuditFilterActive = false;
      if (xAuditAllRows) {
        currentRows = xAuditAllRows;
        currentCols = xAuditAllCols || currentCols;
        currentTotal = xAuditAllTotal || currentRows.length;
      }
      xrenderAuditToolbar();
    }
    xrenderTable(currentRows);
    return;
  }
  let rows = xauditFilteredRows();
  if (q) rows = rows.filter(r => JSON.stringify(r).toLowerCase().includes(q));
  xrenderTable(rows);
}
function xauditChainNode(seq, hash) {
  const chip = document.createElement('span');
  chip.className = 'aud-chip';
  const seqSpan = document.createElement('span');
  const h = String(hash || '');
  seqSpan.textContent = '#' + (seq == null ? '—' : seq) + ' ' + (h ? (h.length >= 16 ? h + '…' : h) : '—');
  chip.appendChild(seqSpan);
  return chip;
}
function xrenderAuditToolbar() {
  if (currentKey !== 'audit') return;
  const cntEl = document.getElementById('auditStatCount');
  if (cntEl) cntEl.textContent = String(currentCount);
  // 最新一条：按 seq 数值最大者（列表按 seq DESC 返回，仍取最大值确保可靠）
  let latest = null, latestSeq = -Infinity;
  currentRows.forEach(r => {
    const s = Number(r.seq);
    if (Number.isFinite(s) && s > latestSeq) { latestSeq = s; latest = r; }
  });
  if (!latest && currentRows.length) latest = currentRows[0];
  const latestEl = document.getElementById('auditStatLatest');
  if (latestEl) {
    if (latest) {
      const txt = String(latest.at || '—');
      latestEl.textContent = txt;
      latestEl.title = '#' + (latest.seq || '') + ' · ' + (latest.at || '') + ' · ' + (latest.action || '') + ' · ' + (latest.actor || '');
    } else {
      latestEl.textContent = '暂无记录';
      latestEl.title = '';
    }
  }
  const chainEl = document.getElementById('auditChainPreview');
  if (chainEl) {
    chainEl.innerHTML = '';
    const rows = currentRows.slice(0, 20).slice().reverse(); // 取当前页前 20 条，按 seq 升序展示链
    if (!rows.length) {
      const em = document.createElement('span');
      em.className = 'aud-empty';
      em.textContent = '暂无审计记录';
      chainEl.appendChild(em);
    } else {
      rows.forEach((r, i) => {
        if (i > 0) {
          const arrow = document.createElement('span');
          arrow.className = 'aud-arrow';
          arrow.textContent = '→';
          chainEl.appendChild(arrow);
        }
        chainEl.appendChild(xauditChainNode(r.seq, r.hash));
      });
    }
  }
}
async function xrefreshAudit() {
  if (!xIsLoggedIn()) return;
  const my = ++xModuleSeq;
  let raw = '';
  let d = {};
  try { raw = await bridge.call('list', 'audit'); d = JSON.parse(raw); } catch (e) { d = {}; }
  if (my !== xModuleSeq || currentKey !== 'audit') return;
  if (!Array.isArray(d.rows) && raw) toast('审计列表读取失败：' + String(raw).replace(/^ERR[:\s]*/i, '').slice(0, 160));
  currentCols = d.columns || [];
  currentRows = d.rows || [];
  currentCount = typeof d.total === 'number' ? d.total : (typeof d.count === 'number' ? d.count : currentRows.length);
  currentTotal = currentCount;
  xAuditAllRows = currentRows;
  xAuditAllCols = currentCols;
  xAuditAllTotal = currentTotal;
  xAuditFilterActive = false;
  xAuditServerSeq++;
  const res = document.getElementById('auditVerifyResult');
  if (res) { res.textContent = ''; res.className = 'aud-verify-result'; }
  const at = document.getElementById('auditVerifiedAt');
  if (at) at.textContent = '';
  xapplyFilters();
  xrenderAuditToolbar();
  toast('审计列表已刷新');
}

async function xloadModule(key, label) {
  const my = ++xModuleSeq;
  currentKey = key; currentLabel = label;
  xsetView('module');
  document.getElementById('wsTitle').textContent = label;
  const btn = document.getElementById('wsCreate');
  btn.style.display = CREATE_LABEL[key] ? '' : 'none';
  btn.textContent = CREATE_LABEL[key] || '新建';
  document.getElementById('wsSearch').value = '';
  const faEl = document.getElementById('auditFilterAction');
  if (faEl) faEl.value = '';
  const fuEl = document.getElementById('auditFilterActor');
  if (fuEl) fuEl.value = '';
  const atb = document.getElementById('auditToolbar');
  if (atb) atb.hidden = key !== 'audit';
  const avr = document.getElementById('auditVerifyResult');
  if (avr) { avr.textContent = ''; avr.className = 'aud-verify-result'; }
  const avat = document.getElementById('auditVerifiedAt');
  if (avat) avat.textContent = '';
  const pp = document.getElementById('agentProposalPanel');
  if (pp) {
    pp.hidden = key !== 'agents';
    if (key === 'agents') xpRefreshProposals(false);
  }
  const dp = document.getElementById('agentDashboardPanel');
  if (dp) {
    dp.hidden = key !== 'agents';
    if (key === 'agents') {
      xAgentCaseCache = null;
      xadRefreshDashboard(false);
    }
  }
  const ep = document.getElementById('agentEvalPanel');
  if (ep) {
    ep.hidden = key !== 'agents';
    if (key === 'agents') xevalRestore();
  }
  const wp = document.getElementById('wenjianPresencePanel');
  if (wp) {
    wp.hidden = key !== 'agents';
    if (key === 'agents') xpresenceEnter(); else xpresenceLeave();
  }
  const lp = document.getElementById('linkagePanel');
  if (lp) {
    lp.hidden = key !== 'agents';
    if (key === 'agents') xlinkEnter(); else xlinkLeave();
  }
  const sp = document.getElementById('systemPanel');
  if (sp) {
    sp.hidden = key !== 'agents';
    if (key === 'agents') xsysEnter(); else xsysLeave();
  }
  let d = {}, raw = '';
  xrenderLoadingRow('正在读取' + label + '…');
  document.getElementById('wsSub').textContent = '加载中…';
  try { raw = await bridge.call('list', key); d = JSON.parse(raw); } catch (e) { d = {}; }
  if (my !== xModuleSeq) return;
  if (!Array.isArray(d.rows) && raw) toast(label + '加载失败：' + String(raw).replace(/^ERR[:\s]*/i, '').slice(0, 160));
  currentCols = d.columns || []; currentRows = d.rows || [];
  currentCount = typeof d.total === 'number' ? d.total : (typeof d.count === 'number' ? d.count : currentRows.length);
  currentTotal = currentCount;
  if (key === 'audit') {
    xAuditAllRows = currentRows;
    xAuditAllCols = currentCols;
    xAuditAllTotal = currentTotal;
    xAuditFilterActive = false;
    xAuditServerSeq++;
  }
  xapplyFilters();
  if (key === 'audit') xrenderAuditToolbar();
}

/* ---------- 会议音轨提取与转写 ---------- */
function xresampleTo16k(buf) {
  if (buf.sampleRate === 16000) return buf.getChannelData(0).slice(0);
  const ch0 = buf.getChannelData(0);
  const ch1 = buf.numberOfChannels > 1 ? buf.getChannelData(1) : null;
  const ratio = buf.sampleRate / 16000;
  const outLen = Math.floor(ch0.length / ratio);
  const out = new Float32Array(outLen);
  for (let i = 0; i < outLen; i++) {
    const pos = i * ratio;
    const i0 = Math.floor(pos), i1 = Math.min(ch0.length - 1, i0 + 1);
    const frac = pos - i0;
    const a = ch0[i0] * (1 - frac) + ch0[i1] * frac;
    const b = ch1 ? (ch1[i0] * (1 - frac) + ch1[i1] * frac) : a;
    out[i] = (a + b) / 2;
  }
  return out;
}
async function xextractAudioBuffer(file) {
  const isVideo = /^video\//.test(file.type) || /\.(mp4|mov|mkv|webm|avi)$/i.test(file.name);
  if (!isVideo) {
    const ab = await file.arrayBuffer();
    const ctx = new (window.AudioContext || window.webkitAudioContext)();
    try { return await ctx.decodeAudioData(ab); } finally { if (ctx.close) ctx.close(); }
  }
  // 视频：播放并录制其音轨（无外部依赖）
  const url = URL.createObjectURL(file);
  const video = document.createElement('video');
  video.src = url; video.playsInline = true; video.muted = false;
  await new Promise((res, rej) => { video.onloadedmetadata = res; video.onerror = () => rej(new Error('视频读取失败')); });
  const ctx = new (window.AudioContext || window.webkitAudioContext)();
  if (ctx.state === 'suspended') await ctx.resume();
  const src = ctx.createMediaElementSource(video);
  const dest = ctx.createMediaStreamDestination();
  src.connect(dest);
  const rec = new MediaRecorder(dest.stream, { mimeType: 'audio/webm' });
  const chunks = [];
  rec.ondataavailable = (e) => { if (e.data && e.data.size) chunks.push(e.data); };
  rec.start(300);
  video.currentTime = 0;
  await video.play();
  await new Promise((res) => { video.onended = res; });
  const stopped = new Promise((res) => { rec.onstop = res; });
  rec.stop();
  await stopped;
  const blob = new Blob(chunks, { type: 'audio/webm' });
  const arr = await blob.arrayBuffer();
  const out = await ctx.decodeAudioData(arr);
  try { ctx.close(); } catch (e) {}
  URL.revokeObjectURL(url);
  return out;
}
async function xuploadMeetingAudio(file, meetingId, statusEl, btn) {
  try {
    statusEl.textContent = '正在提取音轨…';
    const buf = await xextractAudioBuffer(file);
    statusEl.textContent = '正在重采样并编码 WAV…';
    const pcm = xresampleTo16k(buf);
    const wav = encodeWav([pcm], 16000);
    statusEl.textContent = '正在上传音频…';
    const begun = await bridge.call('media.begin', file.name);
    if (begun !== 'ok') { statusEl.textContent = begun || '上传初始化失败'; return; }
    const bytes = new Uint8Array(wav);
    const CHUNK = 384 * 1024;
    for (let off = 0; off < bytes.length; off += CHUNK) {
      const part = bytes.subarray(off, Math.min(bytes.length, off + CHUNK));
      let bin = '';
      for (let i = 0; i < part.length; i += 8192)
        bin += String.fromCharCode.apply(null, part.subarray(i, i + 8192));
      await bridge.call('media.chunk', btoa(bin));
      statusEl.textContent = '正在上传音频… ' + Math.round((off + part.length) / bytes.length * 100) + '%';
    }
    statusEl.textContent = '正在语音识别（需要豆包 ASR 配置）…';
    const text = await bridge.call('media.end');
    if (!text || text.indexOf('ERR:') === 0) { statusEl.textContent = text || '识别失败'; return; }
    statusEl.textContent = '识别完成，共 ' + text.length + ' 字，正在写入转写…';
    await bridge.call('action', 'meeting.addUtterance', JSON.stringify({ id: meetingId, text: text, speaker: 0 }));
    toast('音轨已转写');
    document.getElementById('detailLayer').classList.remove('show');
    xopenDetail(meetingId);
  } catch (e) {
    statusEl.textContent = '处理失败：' + e.message;
  }
}

function xreadDataUrl(file) {
  return new Promise((res, rej) => {
    const r = new FileReader();
    r.onload = () => res(String(r.result || ''));
    r.onerror = () => rej(new Error('读取图片失败'));
    r.readAsDataURL(file);
  });
}
function xrenderReconJob(el, job) {
  el.innerHTML = '';
  if (!job) return;
  const line = document.createElement('div');
  line.className = 'mm-status';
  line.textContent = '任务 ' + (job.id || '') + ' · ' + (job.status || '') + (job.error ? ' · ' + job.error : '');
  el.appendChild(line);
  let result = job.result || job.result_json || null;
  if (typeof result === 'string') { try { result = JSON.parse(result); } catch (e) { result = null; } }
  if (result && typeof result === 'object') {
    ['ply', 'glb', 'preview'].forEach(k => {
      if (result[k] && /^https?:\/\//.test(result[k])) {
        const a = document.createElement('a');
        a.href = result[k]; a.target = '_blank'; a.rel = 'noreferrer';
        a.textContent = k.toUpperCase() + ' 结果';
        a.style.marginRight = '10px'; a.style.fontSize = '11px';
        el.appendChild(a);
      }
    });
  }
  if (job.id && /succeeded/i.test(job.status || '')) {
    const b = document.createElement('button');
    b.className = 'act'; b.textContent = '归档为证据';
    b.style.marginTop = '6px';
    b.onclick = async () => {
      let r = {};
      try { r = JSON.parse(await bridge.call('action', 'recon.attach', JSON.stringify({ id: job.id }))); } catch (e) {}
      toast(r.message || '归档完成');
      if (r.ok) { loadStats(); }
    };
    el.appendChild(b);
  }
}
async function xvideoFrames(file, count) {
  const url = URL.createObjectURL(file);
  const v = document.createElement('video');
  v.src = url; v.muted = true; v.playsInline = true;
  await new Promise((res, rej) => { v.onloadedmetadata = res; v.onerror = () => rej(new Error('视频读取失败')); });
  const cv = document.createElement('canvas');
  cv.width = Math.min(1280, v.videoWidth || 720);
  cv.height = Math.round(cv.width * (v.videoHeight || 1080) / (v.videoWidth || 1280));
  const ctx = cv.getContext('2d');
  const out = [];
  const n = Math.max(2, Math.min(24, count || 12));
  for (let i = 0; i < n; i++) {
    const t = Math.min((v.duration || 1) * (i + 0.5) / n, Math.max(0, (v.duration || 1) - 0.05));
    await new Promise(res => { v.onseeked = res; v.currentTime = t; });
    ctx.drawImage(v, 0, 0, cv.width, cv.height);
    out.push(cv.toDataURL('image/jpeg', 0.85));
  }
  URL.revokeObjectURL(url);
  return out;
}
function xappendReconPanel(box, caseId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media';
  wrap.innerHTML = '<div class="mm-title">三维现场重建（3DGS 服务） · 支持照片或视频抽帧</div>' +
    '<input type="file" accept="image/*,video/*" multiple hidden>' +
    '<button class="act">选择现场照片/视频并提交重建</button>' +
    '<div class="mm-status"></div><div class="mm-status jobs"></div>';
  box.appendChild(wrap);
  const inp = wrap.querySelector('input');
  const btn = wrap.querySelector('button');
  const st = wrap.querySelector('.mm-status');
  const jobs = wrap.querySelector('.jobs');
  let reconDisposed = false;
  let reconTimer = null;
  function stopReconTimer() { if (reconTimer) { clearInterval(reconTimer); reconTimer = null; } }
  xregisterDetailCleanup(() => { reconDisposed = true; stopReconTimer(); });
  async function loadJobs() {
    try {
      const r = JSON.parse(await bridge.call('action', 'recon.list', JSON.stringify({ case_id: caseId })));
      if (reconDisposed) return;
      jobs.innerHTML = '';
      (r.jobs || []).slice(0, 5).forEach(j => {
        const row = document.createElement('div');
        row.className = 'mm-status';
        row.textContent = (j.created_at || '') + ' · ' + (j.status || '') + ' · ' + (j.id || '');
        jobs.appendChild(row);
      });
    } catch (e) {}
  }
  btn.onclick = () => inp.click();
  inp.onchange = async () => {
    const files = Array.from(inp.files || []);
    if (!files.length) return;
    st.textContent = '正在读取素材…';
    try {
      const images = [];
      for (const f of files) {
        const isVideo = /^video\//.test(f.type) || /\.(mp4|mov|mkv|webm|avi)$/i.test(f.name);
        if (isVideo) {
          st.textContent = '正在从视频抽帧…';
          const frames = await xvideoFrames(f, 12);
          for (const fr of frames) { if (images.length < 36) images.push(fr); }
        } else {
          images.push(await xreadDataUrl(f));
        }
      }
      if (!images.length) { st.textContent = '未读取到可用画面'; return; }
      st.textContent = '正在提交 ' + images.length + ' 帧至 3DGS 服务…';
      const r = JSON.parse(await bridge.call('action', 'recon.submit', JSON.stringify({ case_id: caseId, images: images })));
      if (reconDisposed) return;
      st.textContent = r.message || '已提交';
      if (r.job) {
        xrenderReconJob(st, r.job);
        let n = 0;
        stopReconTimer();
        reconTimer = setInterval(async () => {
          if (reconDisposed) { stopReconTimer(); return; }
          n++;
          try {
            const s = JSON.parse(await bridge.call('action', 'recon.status', JSON.stringify({ id: r.job.id })));
            if (reconDisposed) { stopReconTimer(); return; }
            if (s.job) xrenderReconJob(st, s.job);
            if (!s.job || /succeeded|failed|error/i.test(s.job.status || '') || n > 45) stopReconTimer();
          } catch (e) { if (n > 3) stopReconTimer(); }
        }, 4000);
      }
      loadJobs();
    } catch (e) { if (!reconDisposed) st.textContent = '提交失败：' + e.message; }
  };
  loadJobs();
}
/* ---------- 案件详情 · 多设备协同扫描（真实接口 scan.*） ---------- */
const XSCAN_SESS_LABEL = { open: '待接入', scanning: '扫描中', merging: '融合中', done: '已完成', closed: '已关闭' };
const XSCAN_SESS_TONE = { open: 'violet', scanning: 'warn', merging: 'warn', done: 'ok', closed: '' };
const XSCAN_FRAG_LABEL = { uploading: '上传中', verified: '已校验', queued: '排队中', aligned: '已配准', merged: '已融合', conflict: '冲突', rejected: '已拒绝' };
const XSCAN_FRAG_TONE = { uploading: 'warn', verified: 'violet', queued: '', aligned: 'violet', merged: 'ok', conflict: 'danger', rejected: 'danger' };
const XSCAN_PART_LABEL = { online: '在线', offline: '离线', scanning: '扫描中', idle: '空闲', joined: '已加入', done: '完成', uploading: '上传中', ready: '就绪', disconnected: '已断开' };
/* 公共 DOM 构造工具：所有文本节点一律走 textContent，避免 HTML 注入 */
function xel(tag, cls, text) {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined && text !== null) e.textContent = String(text);
  return e;
}
function xscanEl(tag, cls, text) { return xel(tag, cls, text); }
function xscanAddTd(tr, text, title) {
  const td = document.createElement('td');
  const v = (text === undefined || text === null || text === '') ? '—' : String(text);
  td.textContent = v;
  if (title) td.title = String(title);
  tr.appendChild(td);
  return td;
}
function xscanToday() {
  const d = new Date(), p = n => String(n).padStart(2, '0');
  return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate());
}
function xscanStatusOf(o) {
  return String((o && (o.status || o.state)) || '').toLowerCase();
}
function xscanIsActive(st) {
  if (!st) return false;
  return !/^(done|closed|completed|finished|failed|error|cancelled|canceled|rejected)$/.test(st);
}
function xscanShortId(id) {
  const s = String(id || '');
  if (!s) return '—';
  return s.length > 12 ? s.slice(0, 8) + '…' + s.slice(-3) : s;
}
function xscanFmtBytes(b) {
  const n = Number(b);
  if (!Number.isFinite(n) || n < 0) return '—';
  return (n / 1048576).toFixed(2) + ' MB';
}
function xscanFmtNum(v) {
  if (v === undefined || v === null || v === '') return '—';
  const n = Number(v);
  if (!Number.isFinite(n)) return String(v);
  return Math.abs(n) >= 100 ? n.toFixed(1) : n.toFixed(4);
}
function xscanParseObj(v) {
  if (v && typeof v === 'object') return v;
  if (typeof v === 'string' && v.trim()) {
    try { const o = JSON.parse(v); return o && typeof o === 'object' ? o : {}; } catch (e) {}
  }
  return {};
}
function xscanFragProgress(f) {
  const p = f && f.progress;
  if (p && typeof p === 'object') {
    const parts = [];
    ['phase', 'stage', 'step', 'frames', 'frame_count', 'received', 'total', 'chunks', 'received_chunks'].forEach(k => {
      if (p[k] !== undefined && p[k] !== null && p[k] !== '') {
        parts.push(typeof p[k] === 'string' ? p[k] : k + ' ' + p[k]);
      }
    });
    let pct = null;
    const cand = p.percent !== undefined ? p.percent : (p.pct !== undefined ? p.pct : p.ratio);
    if (cand !== undefined && cand !== null && cand !== '' && Number.isFinite(Number(cand))) {
      let n = Number(cand);
      if (p.percent === undefined && p.pct === undefined && n >= 0 && n <= 1) n *= 100;
      pct = Math.max(0, Math.min(100, Math.round(n)));
    } else if (Number.isFinite(Number(p.total)) && Number(p.total) > 0 && p.received !== undefined && Number.isFinite(Number(p.received))) {
      pct = Math.max(0, Math.min(100, Math.round(Number(p.received) / Number(p.total) * 100)));
    }
    return { pct, text: parts.join(' · ') };
  }
  if (typeof p === 'string' && p.trim()) {
    const s = p.trim();
    const m = s.match(/(-?\d+(?:\.\d+)?)\s*%$/);
    if (m) return { pct: Math.max(0, Math.min(100, Number(m[1]))), text: s };
    return { pct: null, text: s };
  }
  if (typeof p === 'number' && Number.isFinite(p)) {
    const n = (p >= 0 && p <= 1) ? p * 100 : p;
    return { pct: Math.max(0, Math.min(100, Math.round(n))), text: null };
  }
  if (f && Number(f.bytes) > 0 && f.received !== undefined && f.received !== null && Number.isFinite(Number(f.received))) {
    return { pct: Math.max(0, Math.min(100, Math.round(Number(f.received) / Number(f.bytes) * 100))), text: null };
  }
  const st = xscanStatusOf(f);
  const inferred = { merged: 100, aligned: 100, verified: 100, conflict: 100, rejected: 100, queued: 0 }[st];
  return { pct: (inferred === undefined ? null : inferred), text: null };
}
function xscanPartProgress(p) {
  const pr = p && p.progress;
  if (pr === undefined || pr === null || pr === '') return '—';
  if (typeof pr === 'object') {
    const parts = [];
    ['phase', 'stage', 'frames', 'frame_count', 'scanned', 'total_frames', 'chunks', 'percent'].forEach(k => {
      if (pr[k] !== undefined && pr[k] !== null && pr[k] !== '') {
        parts.push(typeof pr[k] === 'string' ? pr[k] : k + ' ' + pr[k]);
      }
    });
    return parts.length ? parts.join(' · ') : JSON.stringify(pr);
  }
  return String(pr);
}
async function xscanCopyText(text) {
  if (!text) return false;
  try {
    if (navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
      await navigator.clipboard.writeText(text);
      return true;
    }
  } catch (e) {}
  try {
    const ta = document.createElement('textarea');
    ta.value = text; ta.style.position = 'fixed'; ta.style.opacity = '0';
    document.body.appendChild(ta); ta.select();
    const ok = typeof document.execCommand === 'function' && document.execCommand('copy');
    document.body.removeChild(ta);
    return ok;
  } catch (e) { return false; }
}
function xappendScanPanel(box, caseId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media scan-panel';
  wrap.innerHTML =
    '<div class="mm-title">多设备协同扫描（鸿蒙设备加入同一会话，上传片段后在融合时配准对齐）</div>' +
    '<div class="scan-create">' +
      '<div class="cmp-row">' +
        '<input class="cmp-path scan-title" placeholder="会话标题" spellcheck="false">' +
        '<button class="act scan-create-btn">创建协同会话</button>' +
      '</div>' +
      '<div class="scan-hint">锚点说明：各设备应围绕同一组现场公共锚点（如墙角、门框、地面标定点）扫描；融合时后端按片段重叠区域配准到统一坐标系。创建会话时使用默认世界坐标，锚点/坐标系由设备端与后端按协议处理。</div>' +
      '<div class="mm-status scan-create-status"></div>' +
      '<div class="scan-joinbox" hidden>' +
        '<div class="scan-joinrow"><span class="scan-joinlabel">加入码</span><span class="scan-joincode"></span><button class="act scan-copy-btn">复制加入码</button></div>' +
        '<div class="scan-joinexp"></div>' +
        '<div class="scan-steps">参与步骤：① 鸿蒙端打开「扫描」页 → ② 进入「协同扫描」→ ③ 输入上方加入码加入本会话 → ④ 按现场分区/环绕采集并上传片段，等待本机点击「执行融合」。</div>' +
      '</div>' +
    '</div>' +
    '<div class="scan-list-head"><b>本案件协同会话</b><button class="act scan-reload-btn">刷新列表</button></div>' +
    '<div class="scan-list"></div>' +
    '<div class="scan-detail" hidden>' +
      '<div class="scan-detail-head"><b class="scan-detail-title"></b><span class="scan-detail-badges"></span>' +
        '<span class="scan-detail-acts"><button class="act scan-refresh-btn">刷新状态</button><button class="act scan-code-btn">查看加入码</button>' +
        '<label class="scan-force-wrap" style="display:inline-flex;align-items:center;gap:4px;font-size:12px;white-space:nowrap" title="勾选后调用 scan.merge 时传 force=true，忽略已融合/冲突片段缓存强制重试"><input type="checkbox" class="scan-force-cb"> 强制重试冲突片段（force）</label>' +
        '<button class="act scan-merge-btn">执行融合</button></span>' +
      '</div>' +
      '<div class="scan-detail-status mm-status"></div>' +
      '<div class="scan-detail-msg mm-status"></div>' +
      '<div class="scan-join-inline" hidden></div>' +
      '<div class="scan-sec"><h4>参与设备</h4><div class="scan-parts"></div></div>' +
      '<div class="scan-sec"><h4>上传片段</h4><div class="scan-frags"></div></div>' +
      '<div class="scan-merge-result" hidden></div>' +
    '</div>';
  box.appendChild(wrap);

  const titleInp = wrap.querySelector('.scan-title');
  const createBtn = wrap.querySelector('.scan-create-btn');
  const createSt = wrap.querySelector('.scan-create-status');
  const joinBox = wrap.querySelector('.scan-joinbox');
  const joinCodeEl = wrap.querySelector('.scan-joincode');
  const copyBtn = wrap.querySelector('.scan-copy-btn');
  const joinExpEl = wrap.querySelector('.scan-joinexp');
  const listEl = wrap.querySelector('.scan-list');
  const reloadBtn = wrap.querySelector('.scan-reload-btn');
  const detailEl = wrap.querySelector('.scan-detail');
  const detailTitle = wrap.querySelector('.scan-detail-title');
  const badgesEl = wrap.querySelector('.scan-detail-badges');
  const refreshBtn = wrap.querySelector('.scan-refresh-btn');
  const codeBtn = wrap.querySelector('.scan-code-btn');
  const mergeBtn = wrap.querySelector('.scan-merge-btn');
  const forceCb = wrap.querySelector('.scan-force-cb');
  const detailStatus = wrap.querySelector('.scan-detail-status');
  const detailMsg = wrap.querySelector('.scan-detail-msg');
  const joinInline = wrap.querySelector('.scan-join-inline');
  const partsEl = wrap.querySelector('.scan-parts');
  const fragsEl = wrap.querySelector('.scan-frags');
  const mergeResultEl = wrap.querySelector('.scan-merge-result');
  titleInp.value = '现场协同扫描-' + xscanToday();

  let disposed = false, pollTimer = null, listSeq = 0, detailSeq = 0;
  let sessions = [];
  let viewId = '', viewData = null, merging = false;
  let createdCode = '';

  function cleanup() {
    disposed = true;
    if (pollTimer) { clearTimeout(pollTimer); pollTimer = null; }
    listSeq++; detailSeq++;
  }
  xregisterDetailCleanup(cleanup);

  function setCreateStatus(text, cls) {
    if (disposed) return;
    createSt.textContent = text || '';
    createSt.className = 'mm-status scan-create-status' + (cls ? ' ' + cls : '');
  }
  function setDetailStatus(text) {
    if (disposed) return;
    detailStatus.textContent = text || '';
  }
  function setDetailMsg(text, cls) {
    if (disposed) return;
    detailMsg.textContent = text || '';
    detailMsg.className = 'mm-status scan-detail-msg' + (cls ? ' ' + cls : '');
  }
  function showJoin(code, expiresAt) {
    joinBox.hidden = false;
    joinCodeEl.textContent = code || '—';
    joinExpEl.textContent = expiresAt
      ? '过期时间：' + expiresAt + '（过期后需重新创建会话，或从会话详情点击「查看加入码」重新获取）'
      : '加入码有效期由后端会话控制；过期后请从会话详情点击「查看加入码」重新获取或重新创建会话。';
  }
  copyBtn.onclick = async () => {
    const ok = await xscanCopyText(joinCodeEl.textContent === '—' ? '' : joinCodeEl.textContent);
    if (typeof toast === 'function') toast(ok ? '加入码已复制到剪贴板' : '复制失败，请手动选择加入码复制');
  };

  function panelActive() {
    if (disposed) return false;
    if (!wrap.isConnected) return false;
    const dl = document.getElementById('detailLayer');
    return !!(dl && dl.classList.contains('show'));
  }
  function schedulePoll() {
    if (disposed || pollTimer) return;
    if (!panelActive()) return;
    pollTimer = setTimeout(pollTick, 3000);
  }

  function renderList() {
    if (disposed) return;
    listEl.innerHTML = '';
    if (!sessions.length) {
      listEl.appendChild(xscanEl('div', 'scan-empty', '本案件暂无协同扫描会话，可在上方填写标题后创建。'));
      return;
    }
    sessions.forEach(s => {
      if (!s || typeof s !== 'object') return;
      const st = xscanStatusOf(s);
      const card = xscanEl('div', 'scan-card');
      const head = xscanEl('div', 'scan-card-head');
      head.appendChild(xscanEl('span', 'scan-card-title', s.title || s.id || '未命名会话'));
      head.appendChild(xscanEl('span', 'badge ' + (XSCAN_SESS_TONE[st] || ''), XSCAN_SESS_LABEL[st] || (st || '未知')));
      if (s.merge_rev !== undefined && s.merge_rev !== null) head.appendChild(xscanEl('span', 'badge', 'merge_rev ' + s.merge_rev));
      card.appendChild(head);
      const pCount = s.participant_count !== undefined ? s.participant_count : (Array.isArray(s.participants) ? s.participants.length : '—');
      const fCount = s.fragment_count !== undefined ? s.fragment_count : (Array.isArray(s.fragments) ? s.fragments.length : '—');
      const meta = [];
      if (s.created_at) meta.push('创建 ' + s.created_at);
      if (s.updated_at) meta.push('更新 ' + s.updated_at);
      meta.push('设备 ' + pCount + ' · 片段 ' + fCount);
      meta.push('ID ' + xscanShortId(s.id));
      card.appendChild(xscanEl('div', 'scan-card-meta', meta.join(' · ')));
      const acts = xscanEl('div', 'scan-card-acts');
      const viewBtn = xscanEl('button', 'act', '查看详情');
      viewBtn.onclick = () => { openDetail(s.id); };
      acts.appendChild(viewBtn);
      card.appendChild(acts);
      listEl.appendChild(card);
    });
  }

  async function loadSessions(silent) {
    const my = ++listSeq;
    let r;
    try { r = await xcomplianceAction('scan.sessions', { case_id: String(caseId || '') }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== listSeq) return null;
    if (!r || r.ok === false) {
      listEl.innerHTML = '';
      listEl.appendChild(xscanEl('div', 'mm-status scan-err', '加载会话列表失败：' + ((r && (r.message || r.error)) || '未知错误')));
      return null;
    }
    sessions = Array.isArray(r.sessions) ? r.sessions : (Array.isArray(r.list) ? r.list : []);
    renderList();
    if (!silent && !viewId && sessions.some(s => xscanIsActive(xscanStatusOf(s)))) schedulePoll();
    return r;
  }

  function renderFragReport(f) {
    const rp = xscanParseObj(f && f.report);
    const pick = k => (rp[k] !== undefined && rp[k] !== null && rp[k] !== '') ? rp[k] : (f ? f[k] : undefined);
    const ov = pick('overlap'), inl = pick('inlier_ratio'), rmse = pick('rmse'), reason = pick('reason');
    const parts = [];
    if (ov !== undefined && ov !== null && ov !== '') parts.push('overlap ' + xscanFmtNum(ov));
    if (inl !== undefined && inl !== null && inl !== '') parts.push('inlier_ratio ' + xscanFmtNum(inl));
    if (rmse !== undefined && rmse !== null && rmse !== '') parts.push('rmse ' + xscanFmtNum(rmse));
    const el = xscanEl('div', 'scan-frag-report');
    if (!parts.length && !reason) {
      el.textContent = '暂无配准报告（融合或配准完成后显示 overlap / inlier_ratio / rmse / reason）。';
      return el;
    }
    el.appendChild(document.createTextNode('配准报告：' + (parts.length ? parts.join(' · ') : '—')));
    if (reason) {
      el.appendChild(document.createElement('br'));
      const b = xscanEl('b', '', '原因：');
      el.appendChild(b);
      el.appendChild(document.createTextNode(String(reason)));
    }
    return el;
  }

  function renderDetail() {
    if (disposed || !viewId || !viewData) return;
    const sess = (viewData.session && typeof viewData.session === 'object') ? viewData.session : viewData;
    const parts = Array.isArray(viewData.participants) ? viewData.participants : (Array.isArray(sess.participants) ? sess.participants : []);
    const frags = Array.isArray(viewData.fragments) ? viewData.fragments : (Array.isArray(sess.fragments) ? sess.fragments : []);
    const st = xscanStatusOf(sess);
    detailTitle.textContent = (sess.title || viewData.title || '协同会话') + ' · ' + xscanShortId(viewId);
    detailTitle.title = String(viewId);
    badgesEl.innerHTML = '';
    badgesEl.appendChild(xscanEl('span', 'badge ' + (XSCAN_SESS_TONE[st] || ''), XSCAN_SESS_LABEL[st] || (st || '未知')));
    if (sess.merge_rev !== undefined && sess.merge_rev !== null && sess.merge_rev !== '') {
      badgesEl.appendChild(xscanEl('span', 'badge', 'merge_rev ' + sess.merge_rev));
    }
    const sessResRaw = viewData.result !== undefined ? viewData.result : sess.result;
    const sessHasRes = sessResRaw !== undefined && sessResRaw !== null && sessResRaw !== '' &&
      (typeof sessResRaw !== 'object' || Object.keys(sessResRaw).length > 0);
    const ms = String(viewData.merge_status || sess.merge_status || (sessHasRes ? 'done' : ''));
    if (ms) {
      const mt = /done|ok|merged|success/i.test(ms) ? 'ok' : /conflict|fail|err/i.test(ms) ? 'danger' : 'warn';
      badgesEl.appendChild(xscanEl('span', 'badge ' + mt, '融合：' + ms));
    }
    const forceRaw = viewData.force !== undefined ? viewData.force : sess.force;
    if (forceRaw === true || forceRaw === 1 || /^(true|1|yes)$/i.test(String(forceRaw || ''))) {
      badgesEl.appendChild(xscanEl('span', 'badge warn', 'force 强制重试'));
    }
    const info = ['会话 ID：' + viewId];
    if (sess.created_at) info.push('创建 ' + sess.created_at);
    if (sess.updated_at) info.push('更新 ' + sess.updated_at);
    info.push('设备 ' + parts.length + ' · 片段 ' + frags.length);
    setDetailStatus(info.join(' · '));

    // 参与设备表
    partsEl.innerHTML = '';
    if (!parts.length) {
      partsEl.appendChild(xscanEl('div', 'scan-empty', '暂无参与设备（等待鸿蒙设备输入加入码接入）。'));
    } else {
      const table = document.createElement('table');
      table.className = 'scan-table';
      const thead = document.createElement('thead');
      thead.innerHTML = '<tr><th>设备 ID</th><th>名称</th><th>分区</th><th>状态</th><th>最近心跳</th><th>进度</th></tr>';
      table.appendChild(thead);
      const tb = document.createElement('tbody');
      parts.forEach(p => {
        if (!p || typeof p !== 'object') return;
        const tr = document.createElement('tr');
        const did = String(p.device_id || p.id || '');
        xscanAddTd(tr, xscanShortId(did), did);
        xscanAddTd(tr, p.name || '—');
        xscanAddTd(tr, p.slice_label || p.slice || '—');
        const pst = String(p.status || '').toLowerCase();
        const tdSt = document.createElement('td');
        if (p.status) {
          const tone = /online|active|scanning|ready|connected|ok/.test(pst) ? 'ok' : /offline|disconnect|lost|timeout/.test(pst) ? 'danger' : /busy|upload|sync/.test(pst) ? 'warn' : '';
          tdSt.appendChild(xscanEl('span', 'badge ' + tone, XSCAN_PART_LABEL[pst] || String(p.status)));
        } else tdSt.textContent = '—';
        tr.appendChild(tdSt);
        xscanAddTd(tr, p.last_hb_at || p.last_seen_at || '—');
        xscanAddTd(tr, xscanPartProgress(p));
        tb.appendChild(tr);
      });
      table.appendChild(tb);
      partsEl.appendChild(table);
    }

    // 片段列表
    fragsEl.innerHTML = '';
    if (!frags.length) {
      fragsEl.appendChild(xscanEl('div', 'scan-empty', '暂无上传片段（设备接入并采集上传后显示）。'));
    } else {
      frags.forEach(f => {
        if (!f || typeof f !== 'object') return;
        const card = xscanEl('div', 'scan-frag');
        const head = xscanEl('div', 'scan-frag-head');
        head.appendChild(xscanEl('span', 'scan-frag-name', f.name || f.filename || '未命名片段'));
        const fst = xscanStatusOf(f);
        head.appendChild(xscanEl('span', 'badge ' + (XSCAN_FRAG_TONE[fst] || ''), XSCAN_FRAG_LABEL[fst] || (fst || '未知')));
        const idEl = xscanEl('span', 'scan-frag-id', 'ID ' + xscanShortId(f.id));
        idEl.title = String(f.id || '');
        head.appendChild(idEl);
        card.appendChild(head);
        const meta = [];
        if (f.device_id) meta.push('设备 ' + xscanShortId(f.device_id));
        meta.push('大小 ' + xscanFmtBytes(f.bytes));
        if (f.created_at) meta.push('上传时间 ' + f.created_at);
        if (f.updated_at) meta.push('更新 ' + f.updated_at);
        card.appendChild(xscanEl('div', 'scan-frag-meta', meta.join(' · ')));
        const pr = xscanFragProgress(f);
        const prRow = xscanEl('div', 'scan-prog-row');
        const bar = xscanEl('div', 'scan-prog');
        const fillCls = fst === 'merged' ? ' ok' : fst === 'conflict' || fst === 'rejected' ? ' danger' : fst === 'uploading' ? ' warn' : '';
        const fill = xscanEl('div', 'scan-prog-fill' + fillCls);
        fill.style.width = (pr.pct === null ? 0 : pr.pct) + '%';
        bar.appendChild(fill);
        prRow.appendChild(bar);
        prRow.appendChild(xscanEl('span', 'scan-prog-val', pr.pct === null ? '—' : pr.pct + '%'));
        if (pr.text) prRow.appendChild(xscanEl('span', '', pr.text));
        card.appendChild(prRow);
        card.appendChild(renderFragReport(f));
        fragsEl.appendChild(card);
      });
    }
    // 兼容 /scan/session 顶层 result 或 session.result：若尚未展示融合结果则根据会话结果补渲染
    if (sessHasRes && mergeResultEl.hidden) {
      const payload = (typeof sessResRaw === 'string') ? { result: sessResRaw } : sessResRaw;
      renderMergeResult(payload);
    }
  }

  async function refreshSession(alsoList) {
    if (!viewId) return;
    const my = ++detailSeq, sid = viewId;
    let r;
    try { r = await xcomplianceAction('scan.session', { id: sid }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== detailSeq || sid !== viewId) return;
    if (!r || r.ok === false) {
      setDetailStatus('加载会话详情失败：' + ((r && (r.message || r.error)) || '未知错误'));
      return;
    }
    viewData = r;
    renderDetail();
    if (alsoList) loadSessions(true);
  }

  async function openDetail(id) {
    viewId = String(id);
    viewData = null;
    detailEl.hidden = false;
    mergeResultEl.hidden = true;
    mergeResultEl.innerHTML = '';
    joinInline.hidden = true;
    joinInline.innerHTML = '';
    setDetailMsg('');
    setDetailStatus('正在加载会话详情…');
    await refreshSession(false);
    if (!disposed && viewId) schedulePoll();
  }

  function xscanMergePayload(rRaw) {
    const src = (rRaw && typeof rRaw === 'object') ? rRaw : {};
    const out = Object.assign({}, src);
    const rp = xscanParseObj(src.result);
    ['merged_points', 'conflicts', 'fragments', 'force', 'result_path', 'reason'].forEach(k => {
      if (out[k] === undefined && rp[k] !== undefined) out[k] = rp[k];
    });
    return out;
  }

  function renderMergeResult(rRaw) {
    if (disposed) return;
    const r = xscanMergePayload(rRaw);
    mergeResultEl.innerHTML = '';
    mergeResultEl.hidden = false;
    mergeResultEl.appendChild(xscanEl('div', 'scan-merge-title', '融合结果'));
    const rp = xscanParseObj(r.result);
    const mergedPts = r.merged_points !== undefined ? r.merged_points : (rp.merged_points !== undefined ? rp.merged_points : '—');
    const confl = r.conflicts;
    let conflCount = 0, conflLines = [];
    if (Array.isArray(confl)) {
      conflCount = confl.length;
      conflLines = confl.slice(0, 5).map(c => typeof c === 'string' ? c : (c && typeof c === 'object' ? JSON.stringify(c) : String(c)));
    } else if (typeof confl === 'number') conflCount = confl;
    else if (confl && typeof confl === 'object') {
      conflCount = Array.isArray(confl.items) ? confl.items.length : Object.keys(confl).length;
      conflLines = [JSON.stringify(confl).slice(0, 300)];
    }
    const metaLines = ['合并点数 merged_points：' + mergedPts, '冲突 conflicts：' + conflCount];
    const forceFlag = r.force !== undefined ? r.force : rp.force;
    if (forceFlag !== undefined && forceFlag !== null && forceFlag !== '') {
      metaLines.push('force 强制重试：' + ((forceFlag === true || forceFlag === 1 || /^(true|1|yes)$/i.test(String(forceFlag))) ? '是' : '否'));
    }
    if (conflLines.length) metaLines.push('冲突摘要：' + conflLines.join(' | '));
    if (r.reason) metaLines.push('说明：' + r.reason);
    mergeResultEl.appendChild(xscanEl('div', 'scan-merge-meta', metaLines.join('\n')));
    const mfrags = Array.isArray(r.fragments) ? r.fragments : [];
    if (mfrags.length) {
      const table = document.createElement('table');
      table.className = 'scan-table';
      const thead = document.createElement('thead');
      thead.innerHTML = '<tr><th>片段</th><th>状态</th><th>overlap</th><th>inlier</th><th>rmse</th><th>原因</th></tr>';
      table.appendChild(thead);
      const tb = document.createElement('tbody');
      mfrags.forEach(f => {
        if (!f || typeof f !== 'object') return;
        const tr = document.createElement('tr');
        const fid = String(f.id || f.fragment_id || '');
        xscanAddTd(tr, xscanShortId(fid), fid);
        const fst = xscanStatusOf(f);
        const tdSt = document.createElement('td');
        if (f.status) tdSt.appendChild(xscanEl('span', 'badge ' + (XSCAN_FRAG_TONE[fst] || ''), XSCAN_FRAG_LABEL[fst] || String(f.status)));
        else tdSt.textContent = '—';
        tr.appendChild(tdSt);
        xscanAddTd(tr, xscanFmtNum(f.overlap));
        xscanAddTd(tr, xscanFmtNum(f.inlier_ratio !== undefined ? f.inlier_ratio : f.inlier));
        xscanAddTd(tr, xscanFmtNum(f.rmse));
        xscanAddTd(tr, f.reason || '—');
        tb.appendChild(tr);
      });
      table.appendChild(tb);
      mergeResultEl.appendChild(table);
    }
    const rpath = r.result_path || rp.result_path || (rp.result && rp.result.path) || '';
    if (rpath) {
      const wrapP = xscanEl('div', '');
      wrapP.appendChild(xscanEl('div', 'scan-frag-meta', '结果文件 result_path：'));
      wrapP.appendChild(xscanEl('div', 'scan-result-path', rpath));
      mergeResultEl.appendChild(wrapP);
      mergeResultEl.appendChild(xscanEl('div', 'scan-merge-note',
        '提示：当前 scan 接口未提供按本地路径直接传参加载 3D 的能力，请前往「现场 3D」的模型列表中查看/加载该结果文件。'));
    } else {
      mergeResultEl.appendChild(xscanEl('div', 'scan-merge-note', '后端未返回 result_path，融合结果仅保存在会话中。'));
    }
  }

  createBtn.onclick = async () => {
    if (createBtn.disabled) return;
    const title = (titleInp.value || '').trim() || ('现场协同扫描-' + xscanToday());
    createBtn.disabled = true;
    const old = createBtn.textContent;
    createBtn.textContent = '创建中…';
    setCreateStatus('正在创建协同会话…', '');
    let r;
    try { r = await xcomplianceAction('scan.create', { case_id: String(caseId || ''), title: title }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    createBtn.disabled = false;
    createBtn.textContent = old;
    if (disposed) return;
    if (!r || r.ok === false) {
      setCreateStatus('创建失败：' + ((r && (r.message || r.error)) || '未知错误'), 'err');
      return;
    }
    createdCode = r.join_code || '';
    showJoin(createdCode, r.join_expires_at || '');
    const sid = r.session_id || r.id || '';
    setCreateStatus('协同会话已创建' + (sid ? '（会话 ID：' + sid + '）' : '') +
      (r.chunk_size !== undefined && r.chunk_size !== null ? ' · 分片大小 ' + r.chunk_size : ''), 'ok');
    await loadSessions();
    if (sid) await openDetail(sid);
  };

  reloadBtn.onclick = () => { if (!reloadBtn.disabled) { reloadBtn.disabled = true; loadSessions(false).finally(() => { if (!disposed) reloadBtn.disabled = false; }); } };

  refreshBtn.onclick = async () => {
    if (refreshBtn.disabled || !viewId) return;
    refreshBtn.disabled = true;
    const old = refreshBtn.textContent;
    refreshBtn.textContent = '刷新中…';
    try {
      if (mergeResultEl.hidden === false) setDetailMsg('');
      await refreshSession(true);
      if (!disposed) schedulePoll();
    } finally {
      if (!disposed) { refreshBtn.disabled = false; refreshBtn.textContent = old; }
    }
  };

  codeBtn.onclick = async () => {
    if (codeBtn.disabled || !viewId) return;
    codeBtn.disabled = true;
    try {
      const r = await xcomplianceAction('scan.joinCode', { id: viewId });
      if (disposed) return;
      if (!r || r.ok === false) {
        setDetailMsg('获取加入码失败：' + ((r && (r.message || r.error)) || '未知错误'), 'err');
        return;
      }
      const code = r.join_code || (r.session && r.session.join_code) || createdCode || '';
      const exp = r.join_expires_at || r.expires_at || (r.session && r.session.join_expires_at) || '';
      joinInline.hidden = false;
      joinInline.innerHTML = '';
      joinInline.appendChild(xscanEl('span', 'scan-joinlabel', '当前加入码'));
      joinInline.appendChild(xscanEl('span', 'scan-joincode scan-joincode-sm', code || '—'));
      const cb = xscanEl('button', 'act', '复制加入码');
      cb.onclick = async () => {
        const okText = code || '';
        const ok = await xscanCopyText(okText);
        if (typeof toast === 'function') toast(ok ? '加入码已复制到剪贴板' : '复制失败，请手动选择加入码复制');
      };
      joinInline.appendChild(cb);
      joinInline.appendChild(xscanEl('span', 'scan-join-inline-exp', exp ? '过期时间：' + exp : '有效期由会话控制'));
    } finally {
      if (!disposed) codeBtn.disabled = false;
    }
  };

  mergeBtn.onclick = async () => {
    if (merging || mergeBtn.disabled || !viewId) return;
    merging = true;
    mergeBtn.disabled = true;
    const old = mergeBtn.textContent;
    mergeBtn.textContent = '融合中…';
    const force = !!(forceCb && forceCb.checked);
    setDetailMsg(force ? '正在执行多设备片段融合（强制重试冲突片段 force=true），请稍候…' : '正在执行多设备片段融合，请稍候…', '');
    let r;
    try { r = await xcomplianceAction('scan.merge', { session_id: viewId, force: force }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    merging = false;
    if (disposed) return;
    mergeBtn.disabled = false;
    mergeBtn.textContent = old;
    if (!r || r.ok === false) {
      setDetailMsg('融合失败：' + ((r && (r.message || r.error)) || '未知错误'), 'err');
      return;
    }
    setDetailMsg(force ? '融合完成（已提交 force 强制重试）。' : '融合完成。', 'ok');
    renderMergeResult(r);
    await refreshSession(false);
    if (!disposed) schedulePoll();
  };

  async function pollTick() {
    pollTimer = null;
    if (disposed || !panelActive()) return;
    let cont = false;
    try {
      if (viewId) {
        const sess = viewData ? ((viewData.session && typeof viewData.session === 'object') ? viewData.session : viewData) : {};
        const st = xscanStatusOf(sess);
        const frags = viewData && Array.isArray(viewData.fragments) ? viewData.fragments : [];
        const active = xscanIsActive(st) || frags.some(f => xscanIsActive(xscanStatusOf(f)));
        if (merging) { cont = true; }
        else if (active) {
          const my = ++detailSeq, sid = viewId;
          const r = await xcomplianceAction('scan.session', { id: sid });
          if (!disposed && my === detailSeq && sid === viewId && r && r.ok !== false) {
            viewData = r;
            renderDetail();
          }
          cont = true;
        } else {
          // 当前会话已结束：不轮询 scan.session，仅静默刷新列表以发现新的活动会话
          await loadSessions(true);
          cont = false;
        }
      } else {
        await loadSessions(true);
        cont = sessions.some(s => xscanIsActive(xscanStatusOf(s)));
      }
    } catch (e) { cont = true; }
    if (cont && panelActive()) schedulePoll();
  }

  // 初始加载
  loadSessions(false);
}
/** 本地视频动作/物理分析：逐帧灰度差分，给出运动强度、峰值时间、主运动区与轨迹趋势（无需联网） */
async function xzMotionReport(file) {
  const url = URL.createObjectURL(file);
  const v = document.createElement('video');
  v.src = url; v.muted = true; v.playsInline = true;
  await new Promise((res, rej) => { v.onloadedmetadata = res; v.onerror = () => rej(new Error('视频读取失败')); });
  try {
    const dur = Math.max(0.1, v.duration || 1);
    const W = 160, H = 90;
    const cv = document.createElement('canvas'); cv.width = W; cv.height = H;
    const ctx = cv.getContext('2d', { willReadFrequently: true });
    const N = Math.min(24, Math.max(6, Math.round(dur * 2)));
    const frames = [];
    for (let i = 0; i < N; i++) {
      const t = Math.min(dur * (i + 0.5) / N, Math.max(0, dur - 0.05));
      await new Promise(res => { v.onseeked = res; v.currentTime = t; });
      ctx.drawImage(v, 0, 0, W, H);
      const img = ctx.getImageData(0, 0, W, H).data;
      const gray = new Float32Array(W * H);
      for (let p = 0, q = 0; p < img.length; p += 4, q++) gray[q] = img[p] * 0.299 + img[p + 1] * 0.587 + img[p + 2] * 0.114;
      frames.push(gray);
    }
    const diffs = [];
    for (let i = 1; i < frames.length; i++) {
      let cxs = 0, cys = 0, wsum = 0;
      const a = frames[i - 1], b = frames[i];
      for (let y = 0; y < H; y++) {
        for (let x = 0; x < W; x++) {
          const d = Math.abs(b[y * W + x] - a[y * W + x]);
          if (d > 18) { cxs += x * d; cys += y * d; wsum += d; }
        }
      }
      diffs.push({
        t: (i + 0.5) / N * dur,
        energy: wsum / (W * H),
        cx: wsum ? cxs / wsum / W : 0.5,
        cy: wsum ? cys / wsum / H : 0.5
      });
    }
    const energies = diffs.map(d => d.energy);
    const maxE = Math.max.apply(null, energies);
    const avg = energies.reduce((s, x) => s + x, 0) / Math.max(1, energies.length);
    const peakIdx = energies.indexOf(maxE);
    const lines = ['【动作 / 物理分析（本地帧差）】'];
    lines.push('时长 ' + dur.toFixed(2) + 's，采样 ' + N + ' 帧（约 ' + (N / dur).toFixed(1) + ' 帧/秒）');
    if (maxE < 0.8) {
      lines.push('画面几乎静止：未检测到明显运动物体（静态拍摄、对象静止或极慢动作）。');
    } else {
      lines.push('平均运动强度 ' + avg.toFixed(2) + '，峰值 ' + maxE.toFixed(2) + ' 位于 ' + diffs[peakIdx].t.toFixed(2) + 's');
      const first = diffs[0], last = diffs[diffs.length - 1];
      const dx = last.cx - first.cx, dy = last.cy - first.cy;
      const dir = Math.abs(dx) < 0.06 && Math.abs(dy) < 0.06 ? '原地/小范围' :
        ((dx > 0 ? '自左向右' : '自右向左') + (dy > 0 ? '、向下' : '、向上'));
      lines.push('主运动区：起始 (' + (first.cx * 100).toFixed(0) + '%,' + (first.cy * 100).toFixed(0) + '%) → 结束 (' +
        (last.cx * 100).toFixed(0) + '%,' + (last.cy * 100).toFixed(0) + '%)，轨迹趋势：' + dir);
      const active = diffs.filter(d => d.energy > Math.max(1, avg * 1.4)).length;
      lines.push('活跃时段占比 ' + Math.round(active / diffs.length * 100) + '%（高于均值 1.4 倍的帧间）');
    }
    lines.push('用途：笔迹书写起止/速度、物体落点与移动轨迹、骰子等小物体状态变化的初步筛查；精确结论需结合视觉模型关键帧分析人工复核。');
    return lines.join('\n');
  } finally {
    try { URL.revokeObjectURL(url); } catch (e) {}
  }
}
function xappendVisionPanel(box, evidenceId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media';
  wrap.innerHTML = '<div class="mm-title">图片理解 / OCR / 人脸属性分析</div>' +
    '<div style="display:flex;gap:8px;align-items:center;margin-bottom:8px">' +
    '<select class="v-mode" style="flex:0 0 120px;padding:7px 8px;border-radius:8px;border:1px solid rgba(23,38,74,.12)">' +
    '<option value="scene">现场理解</option><option value="ocr">文字识别</option>' +
    '<option value="face">人脸属性</option><option value="document">文书识别</option></select>' +
    '<button class="act">选择图片/视频分析</button>' +
    '<button class="act face" style="margin-left:6px">人脸服务分析</button>' +
    '<button class="act motion" style="margin-left:6px">动作物理分析</button>' +
    '<input type="file" accept="image/*,video/*" hidden></div>' +
    '<div class="mm-status"></div><div class="mm-status hist" style="white-space:pre-wrap"></div>';
  box.appendChild(wrap);
  const sel = wrap.querySelector('.v-mode');
  const btn = wrap.querySelector('button.act');
  const faceBtn = wrap.querySelector('button.face');
  const motionBtn = wrap.querySelector('button.motion');
  const inp = wrap.querySelector('input');
  let faceMode = false;
  let motionMode = false;
  const st = wrap.querySelector('.mm-status');
  st.style.whiteSpace = 'pre-wrap';
  const hist = wrap.querySelector('.hist');
  async function loadHistory() {
    try {
      const r = JSON.parse(await bridge.call('action', 'vision.list', JSON.stringify({ evidence_id: evidenceId })));
      const arr = r.analyses || (Array.isArray(r) ? r : []);
      hist.textContent = arr.slice(0, 3).map(a => '[' + (a.kind || '') + '] ' + (a.result || '')).join('\n\n');
    } catch (e) {}
  }
  btn.onclick = () => { faceMode = false; motionMode = false; inp.click(); };
  faceBtn.onclick = () => { faceMode = true; motionMode = false; inp.click(); };
  motionBtn.onclick = () => { faceMode = false; motionMode = true; inp.click(); };
  inp.onchange = async () => {
    const f = (inp.files || [])[0];
    if (!f) return;
    st.textContent = '正在分析…';
    try {
      const isVideoFile = /^video\//.test(f.type) || /\.(mp4|mov|mkv|webm|avi)$/i.test(f.name);
      if (motionMode) {
        if (!isVideoFile) { st.textContent = '动作物理分析请选择视频文件（如笔迹书写、物体运动、骰子等录像）'; inp.value = ''; return; }
        st.textContent = '正在逐帧分析运动与物理特征…';
        const report = await xzMotionReport(f);
        const urls = await xvideoFrames(f, 4);
        const results = [];
        for (let i = 0; i < urls.length; i++) {
          const comma = urls[i].indexOf(',');
          const head = urls[i].slice(5).split(';')[0];
          const b64 = urls[i].substring(comma + 1);
          const r = JSON.parse(await bridge.call('action', 'vision.analyze',
            JSON.stringify({ evidence_id: evidenceId, image: b64, mime: head || 'image/jpeg', mode: 'scene' })));
          results.push('关键帧' + (i + 1) + '：' + (r.ok ? (r.message || '完成') : (r.message || '未配置视觉模型')));
        }
        st.textContent = report + '\n\n【视觉模型关键帧分析（需在设置中配置视觉服务）】\n' + results.join('\n');
        loadHistory();
        inp.value = '';
        return;
      }
      if (faceMode) {
        const dataUrl = await xreadDataUrl(f);
        const comma = dataUrl.indexOf(',');
        const head = dataUrl.slice(5).split(';')[0];
        const b64 = dataUrl.substring(comma + 1);
        const r = JSON.parse(await bridge.call('action', 'face.analyze',
          JSON.stringify({ evidence_id: evidenceId, image: b64, mime: head || 'image/jpeg' })));
        st.textContent = r.ok ? (r.message || '人脸服务已返回') : (r.message || '人脸服务失败');
        loadHistory();
        return;
      }
      const isVideo = /^video\//.test(f.type) || /\.(mp4|mov|mkv|webm|avi)$/i.test(f.name);
      const urls = isVideo ? await xvideoFrames(f, 4) : [await xreadDataUrl(f)];
      const results = [];
      for (let i = 0; i < urls.length; i++) {
        const comma = urls[i].indexOf(',');
        const head = urls[i].slice(5).split(';')[0];
        const b64 = urls[i].substring(comma + 1);
        const r = JSON.parse(await bridge.call('action', 'vision.analyze',
          JSON.stringify({ evidence_id: evidenceId, image: b64, mime: head || 'image/jpeg', mode: sel.value })));
        results.push((isVideo ? ('帧' + (i + 1) + '：') : '') + (r.ok ? (r.message || '完成') : (r.message || '失败')));
      }
      st.textContent = results.join('\n');
      loadHistory();
    } catch (e) { st.textContent = '分析失败：' + e.message; }
  };
  loadHistory();
}

/* ---------- 合规导出 / 证据哈希清单（真实接口 compliance.*） ---------- */
async function xcomplianceAction(name, args) {
  if (typeof bridge === 'undefined') return { ok: false, message: '消息桥不可用' };
  let raw = '';
  try { raw = await bridge.call('action', name, JSON.stringify(args || {})); }
  catch (e) { return { ok: false, message: '调用失败：' + (e && e.message ? e.message : e) }; }
  if (raw === null || raw === undefined || raw === '') return { ok: false, message: '后端未返回内容' };
  try {
    const o = JSON.parse(raw);
    if (o && typeof o === 'object') {
      if (o.ok === false && (o.code === 'E_RBAC_FORBIDDEN' || o.status === 403)) {
        try { if (typeof toast === 'function') toast(o.message || '权限不足（403）'); } catch (e) {}
      }
      return o;
    }
    return { ok: false, message: String(raw) };
  } catch (e) { return { ok: false, message: String(raw) }; }
}
function xcomplianceManifestLines(r) {
  const m = (r && r.manifest && typeof r.manifest === 'object') ? r.manifest : {};
  const ts = (r && r.timestamp && typeof r.timestamp === 'object') ? r.timestamp : null;
  const lines = [];
  const cnt = (m.count !== undefined) ? m.count : (r && r.files !== undefined ? r.files : (Array.isArray(m.files) ? m.files.length : 0));
  lines.push('哈希清单已生成（' + cnt + ' 个文件）');
  (Array.isArray(m.files) ? m.files : []).slice(0, 6).forEach(f => {
    if (!f || typeof f !== 'object') return;
    lines.push('文件：' + (f.path || ''));
    lines.push('  SHA-256：' + (f.sha256 || '—'));
    lines.push('  SM3：' + (f.sm3 || '—') + (f.size !== undefined ? ' · ' + f.size + ' 字节' : ''));
  });
  if (Array.isArray(m.files) && m.files.length > 6) lines.push('…其余 ' + (m.files.length - 6) + ' 个文件见清单 JSON');
  lines.push('总哈希 SHA-256：' + (m.total_sha256 || '—'));
  lines.push('总哈希 SM3：' + (m.total_sm3 || '—'));
  if (m.generated_at) lines.push('清单生成时间：' + m.generated_at);
  if (ts && (ts.status || ts.utc || ts.beijing || ts.seq)) {
    lines.push('本地可信时间戳：' + (ts.status || 'OK') +
      (ts.seq !== undefined ? ' · 链序号 #' + ts.seq : '') +
      (ts.utc ? ' · UTC ' + ts.utc : '') +
      (ts.beijing ? ' · 北京时间 ' + ts.beijing : ''));
  } else if (r && typeof r.timestamp === 'string' && r.timestamp) {
    lines.push('时间戳：' + r.timestamp);
  }
  return lines;
}
function xcrScoreColor(score) {
  return score >= 85 ? '#1e9e5a' : score >= 60 ? '#d98a1f' : '#d63c63';
}
function xcrScoreLabel(score) {
  return score >= 85 ? '良好' : score >= 60 ? '一般' : '待改进';
}
function xcrFmtTime(dt) {
  const p = n => String(n).padStart(2, '0');
  return dt.getFullYear() + '-' + p(dt.getMonth() + 1) + '-' + p(dt.getDate()) + ' ' +
    p(dt.getHours()) + ':' + p(dt.getMinutes()) + ':' + p(dt.getSeconds());
}
function xcrSortFindings(arr) {
  const rank = { critical: 0, warning: 1, info: 2 };
  return arr.slice().sort((a, b) => {
    const sa = String((a && a.severity) || '').toLowerCase();
    const sb = String((b && b.severity) || '').toLowerCase();
    const ra = rank[sa] === undefined ? 3 : rank[sa];
    const rb = rank[sb] === undefined ? 3 : rank[sb];
    return ra - rb;
  });
}
function xcrCollectIds(f) {
  const out = [], seen = {};
  const add = (kind, label, v) => {
    if (v === null || v === undefined || v === '') return;
    (Array.isArray(v) ? v : [v]).forEach(x => {
      if (x === null || x === undefined || x === '') return;
      const id = String(x);
      const key = kind + '|' + id;
      if (seen[key]) return;
      seen[key] = 1;
      out.push({ kind: kind, label: label, id: id });
    });
  };
  add('case', '案件', f.case_id);
  add('evidence', '证据', f.evidence_ids);
  add('document', '文书', f.document_ids);
  add('deadline', '期限', f.deadline_ids);
  add('meeting', '会议', f.meeting_ids);
  add('measure', '措施', f.measure_ids);
  return out;
}
function xcrRoundRect(ctx, x, y, w, h, r) {
  const rad = Math.min(r, w / 2, h / 2);
  ctx.beginPath();
  ctx.moveTo(x + rad, y);
  ctx.lineTo(x + w - rad, y);
  ctx.arcTo(x + w, y, x + w, y + rad, rad);
  ctx.lineTo(x + w, y + h - rad);
  ctx.arcTo(x + w, y + h, x + w - rad, y + h, rad);
  ctx.lineTo(x + rad, y + h);
  ctx.arcTo(x, y + h, x, y + h - rad, rad);
  ctx.lineTo(x, y + rad);
  ctx.arcTo(x, y, x + rad, y, rad);
  ctx.closePath();
}
function xcrJobKind(status) {
  const s = String(status || '').trim().toLowerCase();
  if (!s) return 'running';
  if (/^(done|completed|complete|succeed|succeeded|success|finished|ok)$/.test(s)) return 'done';
  if (/^(failed|fail|error|errored)$/.test(s)) return 'failed';
  if (/^(canceled|cancelled|cancel)$/.test(s)) return 'canceled';
  return 'running';
}
function xcrNumOrNull(v) {
  if (v === null || v === undefined || v === '') return null;
  const n = Number(v);
  return Number.isFinite(n) ? n : null;
}
function xcrMergeTaskInfo(prev, src) {
  const out = prev ? Object.assign({}, prev) : { total_docs: null, done_docs: null, total_pages: null, done_pages: null, pages: null, notes: null };
  if (!src || typeof src !== 'object') return out;
  const job = (src.job && typeof src.job === 'object') ? src.job : src;
  ['total_docs', 'done_docs', 'total_pages', 'done_pages'].forEach(k => {
    let n = xcrNumOrNull(job[k]);
    if (n === null && job !== src) n = xcrNumOrNull(src[k]);
    if (n !== null) out[k] = n;
  });
  if (Array.isArray(src.pages)) out.pages = src.pages.slice();
  else if (Array.isArray(job.pages)) out.pages = job.pages.slice();
  if (Array.isArray(src.notes)) out.notes = src.notes.slice();
  else if (Array.isArray(job.notes)) out.notes = job.notes.slice();
  return out;
}
function xcrPageMap(pages) {
  const map = {};
  (Array.isArray(pages) ? pages : []).forEach(p => {
    if (!p || typeof p !== 'object') return;
    const nm = p.doc_name ? String(p.doc_name) : '';
    if (p.doc_ref !== undefined && p.doc_ref !== null && p.doc_ref !== '') map[String(p.doc_ref)] = nm || String(p.doc_ref);
    if (nm) map[nm] = nm;
    if (p.document_id !== undefined && p.document_id !== null && p.document_id !== '' && !map[String(p.document_id)]) {
      map[String(p.document_id)] = nm || String(p.document_id);
    }
  });
  return map;
}
function xappendCaseReviewPanel(box, caseId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media';
  const head = document.createElement('div');
  head.className = 'cr-head';
  const title = document.createElement('div');
  title.className = 'mm-title';
  title.textContent = '卷宗六维审查（程序 / 证据 / 期限 / 文书 / 一致性 / 七何要素）';
  head.appendChild(title);
  const meta = document.createElement('span');
  meta.className = 'cr-meta';
  meta.textContent = '尚未执行';
  head.appendChild(meta);
  const btns = document.createElement('div');
  btns.className = 'cr-btns';
  const btnFast = document.createElement('button');
  btnFast.type = 'button';
  btnFast.className = 'act cr-btn-fast';
  btnFast.textContent = '快速审查（当前数据）';
  btnFast.title = '调用 case.review，仅基于当前案件数据快速同步审查';
  btns.appendChild(btnFast);
  const btnOcr = document.createElement('button');
  btnOcr.type = 'button';
  btnOcr.className = 'act cr-btn-ocr';
  btnOcr.textContent = '批量 OCR 审查（页面定位）';
  btnOcr.title = '调用 case.review.start，解析 ingested_files 本地文件并逐页 OCR 生成页码定位（可能耗时）';
  btns.appendChild(btnOcr);
  const btnCancel = document.createElement('button');
  btnCancel.type = 'button';
  btnCancel.className = 'act danger cr-btn-cancel';
  btnCancel.textContent = '取消任务';
  btnCancel.hidden = true;
  btns.appendChild(btnCancel);
  head.appendChild(btns);
  wrap.appendChild(head);
  const st = document.createElement('div');
  st.className = 'mm-status cr-status';
  st.style.whiteSpace = 'pre-wrap';
  st.textContent = '尚未执行卷宗审查。可点击「快速审查（当前数据）」基于当前数据同步审查；或点击「批量 OCR 审查（页面定位）」解析本案件 ingested_files 本地文件并逐页 OCR（可能耗时较长）。';
  wrap.appendChild(st);
  const progressEl = document.createElement('div');
  progressEl.className = 'cr-progress';
  progressEl.hidden = true;
  const progTrack = document.createElement('div');
  progTrack.className = 'cr-progress-track';
  const progFill = document.createElement('div');
  progFill.className = 'cr-progress-fill';
  progTrack.appendChild(progFill);
  progressEl.appendChild(progTrack);
  const progText = document.createElement('div');
  progText.className = 'cr-progress-text';
  progressEl.appendChild(progText);
  wrap.appendChild(progressEl);
  const resultEl = document.createElement('div');
  resultEl.className = 'cr-result';
  wrap.appendChild(resultEl);
  box.appendChild(wrap);

  let disposed = false, attempted = false;
  let chartCanvas = null, chartDims = [], chartRo = null;
  let mode = '';            // '' | 'fast' | 'ocr'
  let jobId = '';
  let jobRunning = false;
  let pollTimer = null;
  let pollCount = 0;
  let pollFailStreak = 0;
  let runSeq = 0;
  let cancelling = false;
  let taskInfo = null;
  let runT0 = 0;

  function drawChart() {
    if (disposed || !chartCanvas) return;
    const cw = Math.max(160, Math.round(chartCanvas.clientWidth || 320));
    const ch = Math.max(140, Math.round(chartCanvas.clientHeight || 172));
    const dpr = window.devicePixelRatio || 1;
    chartCanvas.width = Math.round(cw * dpr);
    chartCanvas.height = Math.round(ch * dpr);
    const ctx = chartCanvas.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, cw, ch);
    if (!chartDims.length) {
      ctx.font = '11px system-ui,"Microsoft YaHei",sans-serif';
      ctx.fillStyle = '#8b96ab';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.fillText('后端未返回六维维度评分数据', cw / 2, ch / 2);
      return;
    }
    const labelW = Math.min(118, Math.max(68, cw * 0.26));
    const valW = 38;
    const rowH = ch / chartDims.length;
    const barX = labelW + 8;
    const barMax = Math.max(30, cw - barX - valW);
    const barH = Math.min(14, Math.max(8, rowH * 0.42));
    chartDims.forEach((dim, i) => {
      const cy = i * rowH + rowH / 2;
      const rawScore = Number(dim.score);
      const hasScore = Number.isFinite(rawScore);
      const sc = hasScore ? Math.max(0, Math.min(100, rawScore)) : 0;
      const color = xcrScoreColor(sc);
      // 维度名称（超长截断显示）
      ctx.font = '11px system-ui,"Microsoft YaHei",sans-serif';
      ctx.textAlign = 'left';
      ctx.textBaseline = 'middle';
      ctx.fillStyle = '#33405c';
      let name = String(dim.name || dim.key || ('维度 ' + (i + 1)));
      while (name.length > 1 && ctx.measureText(name).width > labelW - 4) name = name.slice(0, -1);
      if (name !== String(dim.name || dim.key || '')) {
        const rawName = String(dim.name || dim.key || '');
        name = rawName.length > 1 ? rawName.slice(0, Math.max(1, name.length - 1)) + '…' : name;
      }
      ctx.fillText(name, 0, cy);
      // 轨道
      const barY = cy - barH / 2;
      ctx.fillStyle = 'rgba(23,38,74,.08)';
      xcrRoundRect(ctx, barX, barY, barMax, barH, barH / 2);
      ctx.fill();
      // 实际得分条
      const w = sc > 0 ? Math.max(3, barMax * sc / 100) : 0;
      if (w > 0) {
        ctx.fillStyle = color;
        xcrRoundRect(ctx, barX, barY, w, barH, barH / 2);
        ctx.fill();
      }
      // 分值
      ctx.font = '600 11px system-ui,"Microsoft YaHei",sans-serif';
      ctx.textAlign = 'right';
      ctx.fillStyle = color;
      ctx.fillText(hasScore ? String(rawScore) : '—', cw - 2, cy);
    });
  }

  function setButtons() {
    if (disposed) return;
    btnFast.disabled = !!mode;
    btnOcr.disabled = !!mode;
    btnFast.textContent = mode === 'fast' ? '正在快速审查…' : '快速审查（当前数据）';
    btnOcr.textContent = mode === 'ocr' ? (jobRunning ? '批量 OCR 审查中…' : '正在启动 OCR 审查…') : '批量 OCR 审查（页面定位）';
    btnCancel.hidden = !(jobRunning && mode === 'ocr');
    btnCancel.disabled = cancelling;
    btnCancel.textContent = cancelling ? '正在取消…' : '取消任务';
  }
  function setStatusTxt(text, err) {
    if (disposed) return;
    st.className = 'mm-status cr-status' + (err ? ' err' : '');
    st.textContent = text || '';
  }
  function setProgress(info) {
    if (disposed) return;
    if (!info) { progressEl.hidden = true; return; }
    progressEl.hidden = false;
    const totalPages = info.total_pages, donePages = info.done_pages;
    const totalDocs = info.total_docs, doneDocs = info.done_docs;
    let pct = 0, hasPct = false;
    if (totalPages !== null && totalPages !== undefined && totalPages > 0 && donePages !== null && donePages !== undefined) {
      pct = donePages / totalPages * 100; hasPct = true;
    } else if (totalDocs !== null && totalDocs !== undefined && totalDocs > 0 && doneDocs !== null && doneDocs !== undefined) {
      pct = doneDocs / totalDocs * 100; hasPct = true;
    }
    progFill.style.width = (hasPct ? Math.max(0, Math.min(100, pct)) : 0) + '%';
    const fmt = (a, b) => (a !== null && a !== undefined ? String(a) : '—') + '/' + (b !== null && b !== undefined ? String(b) : '—');
    const parts = [];
    if (info.stage) parts.push('阶段：' + info.stage);
    else if (info.status) parts.push('状态：' + info.status);
    parts.push('文档 ' + fmt(doneDocs, totalDocs));
    parts.push('页 ' + fmt(donePages, totalPages));
    if (info.jobId) parts.push('任务 ' + info.jobId);
    progText.textContent = parts.join(' · ');
  }
  function clearPoll() {
    if (pollTimer) { clearTimeout(pollTimer); pollTimer = null; }
  }
  function finishRun() {
    clearPoll();
    jobRunning = false;
    cancelling = false;
    pollCount = 0;
    pollFailStreak = 0;
    mode = '';
    jobId = '';
    if (!disposed) setButtons();
  }
  function parseResp(raw, callErr) {
    let r = null;
    try { r = JSON.parse(raw); } catch (e) { r = null; }
    if (!r || typeof r !== 'object') {
      let detail = '';
      if (callErr && callErr.message) detail = '（调用异常：' + callErr.message + '）';
      else if (raw) detail = '（' + String(raw).slice(0, 240) + '）';
      return { r: null, error: '后端未返回有效 JSON' + detail };
    }
    return { r: r, error: '' };
  }
  function failRun(msg, finishedAt, t0) {
    const fin = finishedAt || new Date();
    setStatusTxt(msg, true);
    if (t0 !== undefined) {
      meta.textContent = '执行时间 ' + xcrFmtTime(fin) + ' · 耗时 ' + Math.max(0, Math.round(performance.now() - t0)) + ' ms';
    } else {
      meta.textContent = '执行时间 ' + xcrFmtTime(fin);
    }
    attempted = true;
    setProgress(null);
    finishRun();
  }

  function renderResult(r, finishedAt, elapsedMs, tInfo) {
    resultEl.innerHTML = '';
    chartCanvas = null; chartDims = [];
    if (chartRo) { try { chartRo.disconnect(); } catch (e) {} chartRo = null; }
    const dims = Array.isArray(r.dimensions) ? r.dimensions.filter(d => d && typeof d === 'object') : [];
    chartDims = dims;
    const rawScore = Number(r.score);
    const hasScore = Number.isFinite(rawScore);
    const sc = hasScore ? Math.max(0, Math.min(100, Math.round(rawScore))) : 0;
    const color = xcrScoreColor(sc);

    // 综合评分进度条
    const scoreRow = document.createElement('div');
    scoreRow.className = 'cr-score-row';
    const valEl = document.createElement('div');
    valEl.className = 'cr-score-val';
    valEl.style.color = hasScore ? color : '#8b96ab';
    valEl.textContent = hasScore ? String(sc) : '—';
    const unit = document.createElement('span');
    unit.textContent = ' / 100';
    unit.style.fontSize = '11px';
    unit.style.color = '#8b96ab';
    unit.style.fontWeight = '400';
    valEl.appendChild(unit);
    scoreRow.appendChild(valEl);
    const barWrap = document.createElement('div');
    barWrap.className = 'cr-score-bar';
    const fill = document.createElement('div');
    fill.className = 'cr-score-fill';
    fill.style.background = hasScore ? color : '#b8c1d4';
    barWrap.appendChild(fill);
    scoreRow.appendChild(barWrap);
    const note = document.createElement('div');
    note.className = 'cr-score-note';
    const stats = (r.stats && typeof r.stats === 'object') ? r.stats : null;
    let noteTxt = hasScore ? ('综合评分 · ' + xcrScoreLabel(sc)) : '后端未返回综合评分';
    if (stats) {
      const parts = [];
      if (stats.total_findings !== undefined) parts.push('问题 ' + stats.total_findings + ' 项');
      if (stats.critical !== undefined) parts.push('严重 ' + stats.critical);
      if (stats.warning !== undefined) parts.push('警告 ' + stats.warning);
      if (stats.info !== undefined) parts.push('提示 ' + stats.info);
      if (parts.length) noteTxt += ' · ' + parts.join(' / ');
    }
    note.textContent = noteTxt;
    scoreRow.appendChild(note);
    resultEl.appendChild(scoreRow);
    requestAnimationFrame(() => { fill.style.width = sc + '%'; });

    // 六维条形图（Canvas，按 DPR 缩放）
    const chartWrap = document.createElement('div');
    chartWrap.className = 'cr-chart-wrap';
    const canvas = document.createElement('canvas');
    chartWrap.appendChild(canvas);
    resultEl.appendChild(chartWrap);
    chartCanvas = canvas;

    // 本次任务页解析统计（文档数 / 页数 / 各 method 计数 / notes 警告）
    if (tInfo) {
      const pages = Array.isArray(tInfo.pages) ? tInfo.pages : (Array.isArray(r.pages) ? r.pages : []);
      const notes = Array.isArray(tInfo.notes) ? tInfo.notes : (Array.isArray(r.notes) ? r.notes : []);
      const hasStats = tInfo.total_docs !== null || tInfo.total_docs !== undefined ||
        tInfo.total_pages !== null || tInfo.total_pages !== undefined ||
        pages.length || notes.length;
      if (hasStats) {
        const statBox = document.createElement('div');
        statBox.className = 'cr-task-stats';
        const parts = [];
        if (tInfo.total_docs !== null && tInfo.total_docs !== undefined) {
          parts.push('文档 ' + tInfo.total_docs + ' 份' +
            (tInfo.done_docs !== null && tInfo.done_docs !== undefined && tInfo.done_docs !== tInfo.total_docs ? '（已处理 ' + tInfo.done_docs + '）' : ''));
        }
        if (tInfo.total_pages !== null && tInfo.total_pages !== undefined) {
          parts.push('页数 ' + tInfo.total_pages + ' 页' +
            (tInfo.done_pages !== null && tInfo.done_pages !== undefined && tInfo.done_pages !== tInfo.total_pages ? '（已解析 ' + tInfo.done_pages + '）' : ''));
        }
        if (!parts.length && pages.length) {
          const docSet = {};
          pages.forEach(p => { if (p && p.doc_ref !== undefined && p.doc_ref !== null) docSet[String(p.doc_ref)] = 1; });
          parts.push('文档 ' + Object.keys(docSet).length + ' 份');
          parts.push('页数 ' + pages.length + ' 页');
        }
        const headLine = document.createElement('div');
        const bEl = document.createElement('b');
        bEl.textContent = '本次任务页解析统计：';
        headLine.appendChild(bEl);
        headLine.appendChild(document.createTextNode(parts.length ? parts.join(' · ') : '后端未返回文档/页数合计'));
        statBox.appendChild(headLine);
        if (pages.length) {
          const counts = {};
          pages.forEach(p => {
            if (!p || typeof p !== 'object') return;
            const m = String((p.method !== undefined && p.method !== null && p.method !== '') ? p.method : '未知方式');
            counts[m] = (counts[m] || 0) + 1;
          });
          const line = document.createElement('div');
          line.textContent = '解析方式：' + Object.keys(counts).map(k => k + ' ' + counts[k] + ' 页').join(' · ');
          statBox.appendChild(line);
        }
        const cleanNotes = notes.filter(x => x !== null && x !== undefined && String(x).trim());
        if (cleanNotes.length) {
          const nEl = document.createElement('div');
          nEl.className = 'cr-task-notes';
          nEl.textContent = cleanNotes.map(x => '⚠ ' + String(x)).join('\n');
          statBox.appendChild(nEl);
        }
        resultEl.appendChild(statBox);
      }
    }

    if (r.summary) {
      const sumEl = document.createElement('div');
      sumEl.className = 'cr-summary';
      sumEl.textContent = String(r.summary);
      resultEl.appendChild(sumEl);
    }

    // 按维度折叠问题
    const dimsEl = document.createElement('div');
    dimsEl.className = 'cr-dims';
    resultEl.appendChild(dimsEl);
    if (!dims.length) {
      const em = document.createElement('div');
      em.className = 'cr-empty-inline';
      em.textContent = '后端未返回维度审查数据。';
      dimsEl.appendChild(em);
    } else {
      dims.forEach((dim) => {
        const findings = Array.isArray(dim.findings) ? xcrSortFindings(dim.findings) : [];
        const dimScoreRaw = Number(dim.score);
        const dimScoreOk = Number.isFinite(dimScoreRaw);
        const dsc = dimScoreOk ? Math.max(0, Math.min(100, Math.round(dimScoreRaw))) : 0;
        const dColor = xcrScoreColor(dsc);
        const boxEl = document.createElement('div');
        boxEl.className = 'cr-dim' + (findings.length ? ' open' : '');
        const hBtn = document.createElement('button');
        hBtn.type = 'button';
        hBtn.className = 'cr-dim-head';
        const caret = document.createElement('span');
        caret.className = 'cr-caret';
        caret.textContent = '▶';
        hBtn.appendChild(caret);
        const nameEl = document.createElement('b');
        nameEl.textContent = String(dim.name || dim.key || '未命名维度');
        hBtn.appendChild(nameEl);
        const cntEl = document.createElement('span');
        cntEl.className = 'cr-dim-cnt';
        cntEl.textContent = '问题 ' + findings.length + ' 项';
        hBtn.appendChild(cntEl);
        const scoreEl = document.createElement('span');
        scoreEl.className = 'cr-dim-score';
        scoreEl.style.color = dimScoreOk ? dColor : '#8b96ab';
        scoreEl.textContent = (dimScoreOk ? String(dimScoreRaw) : '—') + ' 分';
        hBtn.appendChild(scoreEl);
        hBtn.onclick = () => boxEl.classList.toggle('open');
        boxEl.appendChild(hBtn);
        const bodyEl = document.createElement('div');
        bodyEl.className = 'cr-dim-body';
        if (!findings.length) {
          const em = document.createElement('div');
          em.className = 'cr-empty-inline';
          em.textContent = '该维度未命中问题规则' + (dimScoreOk ? '（得分 ' + dimScoreRaw + ' 分）' : '') + '。';
          bodyEl.appendChild(em);
        } else {
          findings.forEach((f) => {
            const sev = String((f && f.severity) || 'info').toLowerCase();
            const item = document.createElement('div');
            item.className = 'cr-finding' + (sev === 'critical' || sev === 'warning' ? ' ' + sev : '');
            const fh = document.createElement('div');
            fh.className = 'cr-find-head';
            const sevLabel = sev === 'critical' ? '严重' : sev === 'warning' ? '警告' : sev === 'info' ? '提示' : String(f.severity || '问题');
            const sevBadge = document.createElement('span');
            sevBadge.className = 'badge ' + (sev === 'critical' ? 'danger' : sev === 'warning' ? 'warn' : 'violet');
            sevBadge.textContent = sevLabel;
            fh.appendChild(sevBadge);
            const fTitle = document.createElement('b');
            fTitle.textContent = String(f.title || '（未命名问题）');
            fh.appendChild(fTitle);
            if (f.rule_id) {
              const rule = document.createElement('span');
              rule.className = 'cr-rule';
              rule.textContent = String(f.rule_id);
              fh.appendChild(rule);
            }
            item.appendChild(fh);
            if (f.detail) {
              const det = document.createElement('div');
              det.className = 'cr-find-detail';
              det.textContent = String(f.detail);
              item.appendChild(det);
            }
            const locs = Array.isArray(f.locations) ? f.locations.filter(x => x && typeof x === 'object') : [];
            if (locs.length) {
              const pageMap = xcrPageMap(tInfo && Array.isArray(tInfo.pages) ? tInfo.pages : (Array.isArray(r.pages) ? r.pages : []));
              const locList = document.createElement('div');
              locList.className = 'cr-loc-list';
              locs.forEach(loc => {
                const locEl = document.createElement('div');
                locEl.className = 'cr-loc';
                const lBtn = document.createElement('button');
                lBtn.type = 'button';
                lBtn.className = 'cr-loc-btn';
                const lCaret = document.createElement('span');
                lCaret.className = 'cr-caret';
                lCaret.textContent = '▶';
                lBtn.appendChild(lCaret);
                const lTag = document.createElement('span');
                lTag.className = 'cr-loc-tag';
                lTag.textContent = '定位';
                lBtn.appendChild(lTag);
                const docKey = (loc.document_id !== undefined && loc.document_id !== null && loc.document_id !== '') ? String(loc.document_id) : '';
                const docName = loc.doc_name ? String(loc.doc_name) : (docKey && pageMap[docKey] ? pageMap[docKey] : (docKey || '未知文书'));
                const pno = (loc.page_no !== undefined && loc.page_no !== null && loc.page_no !== '') ? String(loc.page_no) : '?';
                const lName = document.createElement('span');
                lName.className = 'cr-loc-name';
                lName.textContent = '文书 ' + docName + ' 第' + pno + '页';
                lBtn.appendChild(lName);
                lBtn.onclick = () => locEl.classList.toggle('open');
                locEl.appendChild(lBtn);
                const snip = document.createElement('div');
                snip.className = 'cr-loc-snippet';
                const snipMain = document.createElement('div');
                const snipTxt = (loc.snippet !== undefined && loc.snippet !== null && String(loc.snippet).trim()) ? String(loc.snippet) : '（该定位未返回片段文本）';
                snipMain.textContent = snipTxt;
                snip.appendChild(snipMain);
                const metaParts = [];
                if (docKey) metaParts.push('document_id=' + docKey);
                if (loc.locator !== undefined && loc.locator !== null && loc.locator !== '') {
                  metaParts.push('locator=' + (typeof loc.locator === 'string' ? loc.locator : JSON.stringify(loc.locator)));
                }
                if (metaParts.length) {
                  const lMeta = document.createElement('div');
                  lMeta.className = 'cr-loc-meta';
                  lMeta.textContent = metaParts.join(' · ');
                  snip.appendChild(lMeta);
                }
                locEl.appendChild(snip);
                locList.appendChild(locEl);
              });
              item.appendChild(locList);
            } else {
              const ids = xcrCollectIds(f);
              if (ids.length) {
                const idsEl = document.createElement('div');
                idsEl.className = 'cr-ids';
                ids.forEach(x => {
                  const b = document.createElement('span');
                  b.className = 'cr-id-badge' + (x.kind === 'case' ? '' : ' ' + x.kind);
                  b.textContent = x.label + ' ' + x.id;
                  b.title = x.label + ' ID：' + x.id;
                  idsEl.appendChild(b);
                });
                item.appendChild(idsEl);
              }
            }
            if (f.suggestion) {
              const sug = document.createElement('div');
              sug.className = 'cr-suggest';
              sug.textContent = '建议：' + String(f.suggestion);
              item.appendChild(sug);
            }
            bodyEl.appendChild(item);
          });
        }
        boxEl.appendChild(bodyEl);
        dimsEl.appendChild(boxEl);
      });
    }

    // 图表绘制与响应式（清理函数注册到详情生命周期）
    if (typeof ResizeObserver !== 'undefined') {
      chartRo = new ResizeObserver(() => { if (!disposed) drawChart(); });
      chartRo.observe(chartWrap);
    }
    if (!disposed) drawChart();
    meta.textContent = '执行时间 ' + xcrFmtTime(finishedAt) + ' · 耗时 ' + elapsedMs + ' ms';
  }

  async function runFast() {
    if (mode || disposed) return;
    mode = 'fast';
    attempted = true;
    jobRunning = false;
    cancelling = false;
    jobId = '';
    pollCount = 0; pollFailStreak = 0;
    clearPoll();
    setButtons();
    setProgress(null);
    setStatusTxt('正在快速审查当前卷宗数据（case.review）…');
    resultEl.innerHTML = '';
    chartCanvas = null; chartDims = [];
    if (chartRo) { try { chartRo.disconnect(); } catch (e) {} chartRo = null; }
    const my = ++runSeq;
    const t0 = performance.now();
    let raw = '', callErr = null;
    try {
      try { raw = await bridge.call('action', 'case.review', JSON.stringify({ case_id: caseId })); }
      catch (e) { callErr = e; raw = ''; }
      if (disposed || my !== runSeq) return;
      const finishedAt = new Date();
      const elapsedMs = Math.max(0, Math.round(performance.now() - t0));
      const pr = parseResp(raw, callErr);
      if (!pr.r) { failRun('快速审查失败：' + pr.error, finishedAt, t0); return; }
      const r = pr.r;
      if (!r.ok) { failRun('快速审查失败：' + (r.message || '后端返回失败'), finishedAt, t0); return; }
      setStatusTxt('快速审查完成');
      renderResult(r, finishedAt, elapsedMs, null);
      meta.textContent = '执行时间 ' + xcrFmtTime(finishedAt) + ' · 耗时 ' + elapsedMs + ' ms';
      finishRun();
    } catch (e) {
      if (disposed || my !== runSeq) return;
      failRun('快速审查异常：' + (e && e.message ? e.message : e), new Date(), t0);
    }
  }

  function schedulePoll(my, t0) {
    if (disposed || my !== runSeq || !jobId) return;
    if (pollCount >= 300) {
      failRun('批量 OCR 审查轮询超时：已轮询 300 次任务仍未结束（任务 ' + jobId + '），请稍后核对后端任务状态或重新发起。', new Date(), t0);
      return;
    }
    clearPoll();
    pollTimer = setTimeout(() => { pollTimer = null; pollOnce(my, t0); }, 1500);
  }

  async function pollOnce(my, t0) {
    if (disposed || my !== runSeq || !jobId) return;
    pollCount++;
    const jid = jobId;
    let raw = '', callErr = null;
    try { raw = await bridge.call('action', 'case.review.status', JSON.stringify({ job_id: jid })); }
    catch (e) { callErr = e; raw = ''; }
    if (disposed || my !== runSeq || jobId !== jid) return;
    const pr = parseResp(raw, callErr);
    if (!pr.r) {
      pollFailStreak++;
      if (pollFailStreak >= 3) {
        failRun('批量 OCR 审查进度查询失败（连续 ' + pollFailStreak + ' 次）：' + pr.error, new Date(), t0);
        return;
      }
      setStatusTxt('进度查询暂时失败（第 ' + pollFailStreak + ' 次），将重试：' + pr.error, true);
      schedulePoll(my, t0);
      return;
    }
    const s = pr.r;
    if (!s.ok) {
      const msg = s.message || '后端返回失败';
      if (/未知动作/.test(msg)) {
        failRun('批量 OCR 审查进度查询失败：' + msg + '（请确认后端已实现 case.review.status）', new Date(), t0);
        return;
      }
      pollFailStreak++;
      if (pollFailStreak >= 3) { failRun('批量 OCR 审查进度查询失败：' + msg, new Date(), t0); return; }
      setStatusTxt('进度查询失败（第 ' + pollFailStreak + ' 次），将重试：' + msg, true);
      schedulePoll(my, t0);
      return;
    }
    const job = (s.job && typeof s.job === 'object') ? s.job : s;
    if (!job.status && !job.stage && !job.id) {
      failRun('批量 OCR 审查进度查询失败：后端未返回任务状态字段', new Date(), t0);
      return;
    }
    pollFailStreak = 0;
    if (job.id && !jobId) jobId = String(job.id);
    taskInfo = xcrMergeTaskInfo(taskInfo, s);
    const kind = xcrJobKind(job.status);
    setProgress({
      stage: job.stage || '',
      status: job.status || '',
      total_docs: taskInfo.total_docs, done_docs: taskInfo.done_docs,
      total_pages: taskInfo.total_pages, done_pages: taskInfo.done_pages,
      jobId: jid
    });
    if (kind === 'running') {
      setStatusTxt('批量 OCR 审查执行中：' + (job.stage || job.status || 'running') +
        '（文档 ' + (taskInfo.done_docs !== null && taskInfo.done_docs !== undefined ? taskInfo.done_docs : '—') + '/' +
        (taskInfo.total_docs !== null && taskInfo.total_docs !== undefined ? taskInfo.total_docs : '—') +
        ' · 页 ' + (taskInfo.done_pages !== null && taskInfo.done_pages !== undefined ? taskInfo.done_pages : '—') + '/' +
        (taskInfo.total_pages !== null && taskInfo.total_pages !== undefined ? taskInfo.total_pages : '—') +
        ' · 已轮询 ' + pollCount + ' 次）');
      schedulePoll(my, t0);
      return;
    }
    clearPoll();
    jobRunning = false;
    cancelling = false;
    if (kind === 'failed') {
      failRun('批量 OCR 审查失败：' + (job.error || '任务执行失败' + (job.stage ? '（阶段：' + job.stage + '）' : '')), new Date(), t0);
      return;
    }
    if (kind === 'canceled') {
      setStatusTxt('批量 OCR 审查已取消（未生成审查结果）');
      meta.textContent = '执行时间 ' + xcrFmtTime(new Date());
      setProgress(null);
      finishRun();
      return;
    }
    await fetchFinalResult(my, t0);
  }

  async function fetchFinalResult(my, t0) {
    if (disposed || my !== runSeq) return;
    const jid = jobId;
    if (!jid) { failRun('读取审查结果失败：缺少 job_id', new Date(), t0); return; }
    setStatusTxt('批量 OCR 审查任务已完成，正在读取最终审查结果（case.review.result）…');
    let raw = '', callErr = null;
    try { raw = await bridge.call('action', 'case.review.result', JSON.stringify({ job_id: jid })); }
    catch (e) { callErr = e; raw = ''; }
    if (disposed || my !== runSeq) return;
    const finishedAt = new Date();
    const pr = parseResp(raw, callErr);
    if (!pr.r) { failRun('读取审查结果失败：' + pr.error, finishedAt, t0); return; }
    const rr = pr.r;
    if (!rr.ok) { failRun('读取审查结果失败：' + (rr.message || '后端返回失败'), finishedAt, t0); return; }
    const result = rr.result;
    if (!result || typeof result !== 'object') {
      failRun('读取审查结果失败：后端未返回 result 字段', finishedAt, t0);
      return;
    }
    taskInfo = xcrMergeTaskInfo(taskInfo, rr);
    if (Array.isArray(result.pages) || Array.isArray(result.notes)) taskInfo = xcrMergeTaskInfo(taskInfo, result);
    const elapsedMs = Math.max(0, Math.round(performance.now() - t0));
    setStatusTxt('批量 OCR 审查完成');
    renderResult(result, finishedAt, elapsedMs, taskInfo);
    meta.textContent = '执行时间 ' + xcrFmtTime(finishedAt) + ' · 耗时 ' + elapsedMs + ' ms';
    setProgress(null);
    finishRun();
  }

  async function runOcr() {
    if (mode || disposed) return;
    mode = 'ocr';
    attempted = true;
    jobRunning = false;
    cancelling = false;
    jobId = '';
    pollCount = 0; pollFailStreak = 0;
    clearPoll();
    taskInfo = null;
    setButtons();
    setProgress(null);
    resultEl.innerHTML = '';
    chartCanvas = null; chartDims = [];
    if (chartRo) { try { chartRo.disconnect(); } catch (e) {} chartRo = null; }
    runT0 = performance.now();
    const t0 = runT0;
    const my = ++runSeq;
    setStatusTxt('提示：批量 OCR 审查将解析本案件 ingested_files 本地文件（PDF/图片等），逐页 OCR 并生成页码定位，可能耗时较长；执行期间可点击「取消任务」。\n正在启动批量 OCR 审查（case.review.start）…');
    await new Promise(res => setTimeout(res, 30));
    if (disposed || my !== runSeq) return;
    let raw = '', callErr = null;
    try { raw = await bridge.call('action', 'case.review.start', JSON.stringify({ case_id: caseId })); }
    catch (e) { callErr = e; raw = ''; }
    if (disposed || my !== runSeq) return;
    const startedAt = new Date();
    const pr = parseResp(raw, callErr);
    if (!pr.r) { failRun('批量 OCR 审查启动失败：' + pr.error, startedAt, t0); return; }
    const r = pr.r;
    if (!r.ok) { failRun('批量 OCR 审查失败：' + (r.message || '后端返回失败'), startedAt, t0); return; }
    jobId = String(r.job_id || (r.job && r.job.id) || '');
    taskInfo = xcrMergeTaskInfo(null, r);
    const status = r.status || (r.job && r.job.status) || '';
    const kind = xcrJobKind(status);
    const hasResult = !!(r.result && typeof r.result === 'object');
    if (jobId) {
      setProgress({
        stage: r.stage || (r.job && r.job.stage) || '',
        status: status || 'running',
        total_docs: taskInfo.total_docs, done_docs: taskInfo.done_docs,
        total_pages: taskInfo.total_pages, done_pages: taskInfo.done_pages,
        jobId: jobId
      });
    }
    if (hasResult) {
      if (Array.isArray(r.result.pages) || Array.isArray(r.result.notes)) taskInfo = xcrMergeTaskInfo(taskInfo, r.result);
      const finishedAt = new Date();
      const elapsedMs = Math.max(0, Math.round(performance.now() - t0));
      setStatusTxt('批量 OCR 审查完成');
      renderResult(r.result, finishedAt, elapsedMs, taskInfo);
      meta.textContent = '执行时间 ' + xcrFmtTime(finishedAt) + ' · 耗时 ' + elapsedMs + ' ms';
      setProgress(null);
      finishRun();
      return;
    }
    if (!jobId) {
      failRun('批量 OCR 审查失败：后端未返回 job_id 与审查结果（status=' + (status || '空') + '）', startedAt, t0);
      return;
    }
    if (kind === 'failed') {
      failRun('批量 OCR 审查失败：' + (r.error || (r.job && r.job.error) || '任务失败'), startedAt, t0);
      return;
    }
    if (kind === 'canceled') {
      setStatusTxt('批量 OCR 审查已取消（未生成审查结果）');
      meta.textContent = '执行时间 ' + xcrFmtTime(startedAt);
      setProgress(null);
      finishRun();
      return;
    }
    if (kind === 'done') {
      await fetchFinalResult(my, t0);
      return;
    }
    jobRunning = true;
    setButtons();
    setStatusTxt('批量 OCR 审查任务已创建（任务 ' + jobId + '），正在轮询进度（case.review.status，每 1.5 秒）…');
    schedulePoll(my, t0);
  }

  btnFast.onclick = () => { runFast(); };
  btnOcr.onclick = () => { runOcr(); };
  btnCancel.onclick = async () => {
    if (disposed || !jobRunning || !jobId || cancelling) return;
    cancelling = true;
    setButtons();
    const jid = jobId;
    const my = runSeq;
    let raw = '', callErr = null;
    try { raw = await bridge.call('action', 'case.review.cancel', JSON.stringify({ job_id: jid })); }
    catch (e) { callErr = e; raw = ''; }
    if (disposed || my !== runSeq) return;
    const pr = parseResp(raw, callErr);
    if (!pr.r) {
      cancelling = false;
      setButtons();
      setStatusTxt('取消任务失败：' + pr.error, true);
      return;
    }
    const c = pr.r;
    if (!c.ok) {
      cancelling = false;
      setButtons();
      setStatusTxt('取消任务失败：' + (c.message || '后端返回失败'), true);
      return;
    }
    setStatusTxt('已请求取消任务：' + (c.message || '取消请求已提交') + '，等待任务状态更新…');
    setButtons();
    if (!pollTimer && !disposed && my === runSeq && jobRunning && jobId === jid && pollCount < 300) {
      pollTimer = setTimeout(() => { pollTimer = null; pollOnce(my, runT0); }, 400);
    }
  };

  function onResize() { if (!disposed) drawChart(); }
  window.addEventListener('resize', onResize);
  xregisterDetailCleanup(() => {
    disposed = true;
    runSeq++;
    clearPoll();
    jobRunning = false;
    cancelling = false;
    mode = '';
    jobId = '';
    try { if (chartRo) chartRo.disconnect(); } catch (e) {}
    chartRo = null;
    window.removeEventListener('resize', onResize);
    chartCanvas = null;
  });
  // 创新功能③：AI 智能补正闭环面板（由 innov_correct.js 注入到六维审查面板）
  try { if (window.XzInnovCorrect && window.XzInnovCorrect.attachPanel) window.XzInnovCorrect.attachPanel(wrap, caseId); } catch (e) {}
}
function xappendCompliancePanel(box, caseId, detail) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media';
  wrap.innerHTML = '<div class="mm-title">合规导出 · SHA-256 / SM3 哈希清单 · OFD · PDF/A · 卷宗打包</div>' +
    '<div class="cmp-row">' +
      '<button class="act" data-cmp="manifest">生成哈希清单(SHA-256/SM3)</button>' +
      '<button class="act" data-cmp="ofd">导出 OFD</button>' +
      '<button class="act" data-cmp="pdf">导出 PDF/A</button>' +
      '<button class="act" data-cmp="bundle">卷宗打包</button>' +
      '<button class="act" data-cmp="trace_pdf">导出推理链 PDF</button>' +
      '<button class="act" data-cmp="trace_ofd">导出推理链 OFD</button>' +
    '</div>' +
    '<div class="mm-status cmp-status">尚未执行合规导出。</div>';
  box.appendChild(wrap);
  const st = wrap.querySelector('.cmp-status');
  const btns = Array.from(wrap.querySelectorAll('button[data-cmp]'));
  let lastManifest = null;
  const fields = Array.isArray(detail && detail.fields) ? detail.fields : [];
  const caseTitle = (detail && detail.title) ? String(detail.title) : '犀照案件材料';
  function caseText() {
    const lines = [];
    fields.forEach(pair => {
      if (!Array.isArray(pair)) return;
      const v = String(pair[1] == null ? '' : pair[1]);
      if (v) lines.push(String(pair[0] || '') + '：' + v);
    });
    return lines.join('\n') || caseTitle;
  }
  function setStatus(text, cls) {
    st.textContent = text;
    st.className = 'mm-status cmp-status' + (cls ? ' ' + cls : '');
  }
  function lock(on) {
    btns.forEach(b => { b.disabled = on; b.style.opacity = on ? '.6' : ''; });
  }
  async function run(kind) {
    if (kind === 'manifest') {
      lock(true);
      setStatus('正在计算 SHA-256 / SM3 哈希清单…');
      const r = await xcomplianceAction('compliance.manifest', { case_id: caseId });
      lock(false);
      if (!r.ok) {
        setStatus('哈希清单生成失败：' + (r.message || '未知错误'), 'err');
        toast('哈希清单生成失败：' + (r.message || '未知错误'));
        return;
      }
      lastManifest = (r.manifest && typeof r.manifest === 'object') ? r.manifest : null;
      setStatus(xcomplianceManifestLines(r).join('\n'), 'ok');
      toast('哈希清单已生成');
      return;
    }
    if (kind === 'ofd' || kind === 'pdf') {
      const isPdf = kind === 'pdf';
      const label = isPdf ? 'PDF/A' : 'OFD';
      lock(true);
      setStatus('正在导出 ' + label + '（标题：' + caseTitle + '）…');
      const r = await xcomplianceAction(isPdf ? 'compliance.pdf' : 'compliance.ofd', { title: caseTitle, text: caseText() });
      lock(false);
      if (r.ok) {
        setStatus((r.message || (label + ' 已导出')) + '\n文件：' + (r.path || '—'), 'ok');
        toast(r.message || (label + ' 已导出'));
      } else {
        setStatus(label + ' 导出失败：' + (r.message || '未知错误'), 'err');
        toast(label + ' 导出失败：' + (r.message || '未知错误'));
      }
      return;
    }
    if (kind === 'bundle') {
      lock(true);
      setStatus('正在打包卷宗（复制入库文件 + 生成编号清单 + cover.ofd）…');
      const r = await xcomplianceAction('compliance.bundle', { case_id: caseId });
      lock(false);
      if (!r.ok) {
        setStatus('卷宗打包失败：' + (r.message || '未知错误'), 'err');
        toast('卷宗打包失败：' + (r.message || '未知错误'));
        return;
      }
      const m = (r.manifest && typeof r.manifest === 'object') ? r.manifest : null;
      const lines = [];
      lines.push(r.message || '卷宗已打包');
      lines.push('输出目录：' + (r.out_dir || '—'));
      lines.push('复制文件数：' + (r.copied !== undefined ? r.copied : '—'));
      if (m) {
        if (m.count !== undefined) lines.push('清单文件数：' + m.count);
        if (m.total_sha256) lines.push('清单总哈希 SHA-256：' + m.total_sha256);
        if (m.total_sm3) lines.push('清单总哈希 SM3：' + m.total_sm3);
      }
      setStatus(lines.join('\n'), 'ok');
      toast('卷宗已打包');
      return;
    }
    if (kind === 'trace_pdf' || kind === 'trace_ofd') {
      lock(true);
      setStatus('正在导出案件推理链与处置追踪报告…');
      const r = await xcomplianceAction(kind === 'trace_pdf' ? 'trace.export.pdf' : 'trace.export.ofd', { case_id: caseId });
      lock(false);
      if (r.ok) {
        setStatus((r.message || '推理链已导出') + '\n文件：' + (r.path || '—'), 'ok');
        toast(r.message || '推理链已导出');
      } else {
        setStatus('推理链导出失败：' + (r.message || '未知错误'), 'err');
        toast('推理链导出失败：' + (r.message || '未知错误'));
      }
    }
  }
  btns.forEach(b => { b.onclick = () => run(b.dataset.cmp); });
}
/* ---------- 案件详情 · 假设空间与反证分析（真实接口 hypothesis.analyze） ---------- */
const XHY_STATUS = { strong: '强支持 strong', plausible: '较可信 plausible', weak: '弱支持 weak' };
const XHY_STATUS_CLASS = { strong: 'ok', plausible: 'warn', weak: 'danger' };
function xhyNum(v) { const n = Number(v); return Number.isFinite(n) ? n : 0; }
function xhyPct(v) {
  const n = Math.abs(xhyNum(v));
  const p = n > 1 ? n : n * 100;
  return Math.max(0, Math.min(100, Math.round(p)));
}
function xhyFmt(v) { const n = xhyNum(v); return String(Math.round(n * 1000) / 1000); }
function xhySourceTypeLabel(t) {
  const s = String(t || '');
  const map = { evidence: '证据', document: '文书', utterance: '笔录/发言', event: '事件', timeline_fact: '时间线事实', case: '案件' };
  return map[s] || s || '来源';
}
function xhyPill(text, cls) {
  const sp = document.createElement('span');
  sp.className = 'hy-chip' + (cls ? ' ' + cls : '');
  sp.textContent = text;
  return sp;
}
function xhyEvidenceSection(title, items) {
  const arr = (Array.isArray(items) ? items : []).filter(x => x && typeof x === 'object');
  const sec = document.createElement('div');
  sec.className = 'hy-sec';
  const h = document.createElement('h4');
  h.textContent = title + '（' + arr.length + '）';
  sec.appendChild(h);
  if (!arr.length) {
    const em = document.createElement('div');
    em.className = 'hy-note';
    em.textContent = '后端未返回相关条目';
    sec.appendChild(em);
    return sec;
  }
  const list = document.createElement('div');
  list.className = 'hy-items';
  arr.forEach(it => {
    const wrap = document.createElement('div');
    wrap.className = 'hy-item-wrap';
    const btn = document.createElement('button');
    btn.type = 'button';
    btn.className = 'hy-item';
    btn.appendChild(xhyPill(xhySourceTypeLabel(it.source_type), 'type'));
    btn.appendChild(xhyPill(String(it.source_id == null ? '' : it.source_id), 'id'));
    if (it.keyword) btn.appendChild(xhyPill('关键词：' + String(it.keyword), 'kw'));
    const arrow = document.createElement('span');
    arrow.className = 'hy-item-arrow';
    arrow.textContent = '查看原文';
    btn.appendChild(arrow);
    const orig = document.createElement('div');
    orig.className = 'hy-item-orig';
    const origHead = String(it.source_type || '') + ' / ' + String(it.source_id == null ? '' : it.source_id) +
      (it.keyword ? ' · 关键词「' + it.keyword + '」' : '');
    const snip = it.snippet == null ? '' : String(it.snippet);
    orig.textContent = (origHead ? origHead + '\n' : '') + (snip || '（后端未返回原文片段）');
    btn.onclick = () => {
      const show = !orig.classList.contains('show');
      orig.classList.toggle('show', show);
      arrow.textContent = show ? '收起原文' : '查看原文';
    };
    wrap.appendChild(btn);
    wrap.appendChild(orig);
    list.appendChild(wrap);
  });
  sec.appendChild(list);
  return sec;
}
function xhyScoreRow(label, value, cls) {
  const row = document.createElement('div');
  row.className = 'hy-score-row';
  const lab = document.createElement('span');
  lab.className = 'hy-score-label';
  lab.textContent = label;
  const track = document.createElement('div');
  track.className = 'hy-bar';
  const fill = document.createElement('div');
  fill.className = 'hy-bar-fill ' + cls;
  fill.style.width = xhyPct(value) + '%';
  track.appendChild(fill);
  const val = document.createElement('span');
  val.className = 'hy-score-val ' + cls;
  val.textContent = xhyFmt(value);
  row.appendChild(lab); row.appendChild(track); row.appendChild(val);
  return row;
}
function xhyChecksSection(h, chal) {
  const covered = [];
  const unmet = [];
  const seenCovered = {}, seenUnmet = {};
  const addCovered = (check, ids) => {
    const s = String(check == null ? '' : check).trim();
    if (!s || seenCovered[s]) return;
    seenCovered[s] = 1;
    covered.push({ check: s, ids: Array.isArray(ids) ? ids.map(x => String(x)) : [] });
  };
  const addUnmet = (check, action) => {
    const s = String(check == null ? '' : check).trim();
    if (!s || seenUnmet[s]) return;
    seenUnmet[s] = 1;
    unmet.push({ check: s, action: String(action == null ? '' : action) });
  };
  if (chal && typeof chal === 'object') {
    (Array.isArray(chal.covered_checks) ? chal.covered_checks : []).forEach(c => {
      if (c && typeof c === 'object') addCovered(c.check || c.name, c.evidence_ids || c.ids);
      else addCovered(c, []);
    });
    (Array.isArray(chal.unmet_checks) ? chal.unmet_checks : []).forEach(c => {
      if (c && typeof c === 'object') addUnmet(c.check || c.name, c.suggested_action || c.action);
      else addUnmet(c, '');
    });
  }
  if (h && Array.isArray(h.missing_checks)) {
    h.missing_checks.forEach(c => {
      if (c && typeof c === 'object') addUnmet(c.check || c.name, c.suggested_action || c.action);
      else addUnmet(c, '');
    });
  }
  const sec = document.createElement('div');
  sec.className = 'hy-sec';
  const h4 = document.createElement('h4');
  h4.textContent = '待核查清单（已覆盖 ' + covered.length + ' · 应核查未见 ' + unmet.length + '）';
  sec.appendChild(h4);
  if (!covered.length && !unmet.length) {
    const em = document.createElement('div');
    em.className = 'hy-note';
    em.textContent = '暂无待核查项';
    sec.appendChild(em);
    return sec;
  }
  if (covered.length) {
    const sub = document.createElement('div');
    sub.className = 'hy-sub';
    sub.textContent = '已覆盖（带证据 ID）';
    sec.appendChild(sub);
    const list = document.createElement('div');
    list.className = 'hy-checks';
    covered.forEach(c => {
      const row = document.createElement('div');
      row.className = 'hy-check covered';
      const txt = document.createElement('div');
      txt.className = 'hy-check-text';
      txt.textContent = '✓ ' + c.check;
      row.appendChild(txt);
      if (c.ids.length) {
        const ids = document.createElement('div');
        ids.className = 'hy-check-ids';
        c.ids.forEach(id => {
          const sp = document.createElement('span');
          sp.className = 'cr-id-badge evidence';
          sp.textContent = id;
          ids.appendChild(sp);
        });
        row.appendChild(ids);
      } else {
        const ids = document.createElement('div');
        ids.className = 'hy-check-ids';
        ids.textContent = '（未返回 evidence_ids）';
        row.appendChild(ids);
      }
      list.appendChild(row);
    });
    sec.appendChild(list);
  }
  if (unmet.length) {
    const sub = document.createElement('div');
    sub.className = 'hy-sub';
    sub.textContent = '应核查但未见（含建议动作）';
    sec.appendChild(sub);
    const list = document.createElement('div');
    list.className = 'hy-checks';
    unmet.forEach(c => {
      const row = document.createElement('div');
      row.className = 'hy-check unmet';
      const txt = document.createElement('div');
      txt.className = 'hy-check-text';
      txt.textContent = '! ' + c.check;
      row.appendChild(txt);
      if (c.action) {
        const act = document.createElement('div');
        act.className = 'hy-check-action';
        act.textContent = '建议：' + c.action;
        row.appendChild(act);
      }
      list.appendChild(row);
    });
    sec.appendChild(list);
  }
  return sec;
}
function xhyRenderHypCard(h, idx, primaryId, chal) {
  const card = document.createElement('div');
  const id = (h.id === undefined || h.id === null) ? '' : String(h.id);
  const isPrimary = !!id && id === primaryId;
  card.className = 'hy-card' + (isPrimary ? ' primary' : '');
  const head = document.createElement('div');
  head.className = 'hy-card-head';
  if (isPrimary) {
    const pb = document.createElement('span');
    pb.className = 'badge violet';
    pb.textContent = '主假设';
    head.appendChild(pb);
  }
  const status = String(h.status || '').toLowerCase();
  const sb = document.createElement('span');
  sb.className = 'badge ' + (XHY_STATUS_CLASS[status] || '');
  sb.textContent = XHY_STATUS[status] || String(h.status || '未评级');
  head.appendChild(sb);
  const rank = document.createElement('span');
  rank.className = 'hy-rank';
  rank.textContent = '排名 #' + (idx + 1);
  head.appendChild(rank);
  const idEl = document.createElement('span');
  idEl.className = 'hy-id';
  idEl.textContent = id || '—';
  head.appendChild(idEl);
  const tp = document.createElement('span');
  tp.className = 'hy-type';
  tp.textContent = '类型：' + (h.type || 'other') +
    (h.source ? ' · 来源：' + (h.source === 'generated' ? '自动生成' : (h.source === 'input' ? '输入' : String(h.source))) : '');
  head.appendChild(tp);
  card.appendChild(head);
  const txt = document.createElement('div');
  txt.className = 'hy-card-text';
  txt.textContent = String(h.text || '（无假设文本）');
  card.appendChild(txt);
  const scores = document.createElement('div');
  scores.className = 'hy-scores';
  scores.appendChild(xhyScoreRow('支持度', h.support_score, 'sup'));
  scores.appendChild(xhyScoreRow('反驳度', h.refute_score, 'ref'));
  scores.appendChild(xhyScoreRow('净分', h.net_score, 'net' + (xhyNum(h.net_score) < 0 ? ' neg' : '')));
  card.appendChild(scores);
  card.appendChild(xhyEvidenceSection('支持证据', h.support_items));
  card.appendChild(xhyEvidenceSection('反驳证据', h.refute_items));
  card.appendChild(xhyChecksSection(h, chal));
  return card;
}
function xappendHypothesisPanel(box, caseId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media hy-panel';
  wrap.innerHTML = '<div class="hy-head">' +
      '<div class="mm-title" style="margin-bottom:0">假设空间与反证分析（竞争假设 · 支持/反驳评分 · 反证质疑）</div>' +
      '<button type="button" class="act hy-run">生成并评估竞争假设</button>' +
    '</div>' +
    '<div class="mm-status hy-status">尚未评估：点击「生成并评估竞争假设」基于本案件真实卷宗生成竞争假设并评估支持/反驳证据。</div>' +
    '<div class="hy-result"></div>';
  box.appendChild(wrap);
  const btn = wrap.querySelector('.hy-run');
  const st = wrap.querySelector('.hy-status');
  const resultEl = wrap.querySelector('.hy-result');
  let busy = false, disposed = false, done = false;
  xregisterDetailCleanup(() => { disposed = true; busy = false; });
  function setStatus(text, cls) {
    if (disposed) return;
    st.textContent = text || '';
    st.className = 'mm-status hy-status' + (cls ? ' ' + cls : '');
  }
  function renderResult(r) {
    resultEl.innerHTML = '';
    const disEl = document.createElement('div');
    disEl.className = 'hy-disclaimer';
    const lines = ['⚠ 仅供侦查分析参考，不构成事实认定，须人工核实'];
    const addDis = (arr) => {
      if (!arr) return;
      (Array.isArray(arr) ? arr : [arr]).forEach(x => {
        const s = String(x == null ? '' : x).trim();
        if (!s || s.indexOf('不构成事实认定') >= 0 || lines.indexOf(s) >= 0) return;
        lines.push('· ' + s);
      });
    };
    addDis(r.disclaimers);
    disEl.textContent = lines.join('\n');
    resultEl.appendChild(disEl);

    const list = Array.isArray(r.hypotheses) ? r.hypotheses.filter(h => h && typeof h === 'object') : [];
    if (!list.length) {
      const em = document.createElement('div');
      em.className = 'ap-empty';
      em.textContent = '后端未返回竞争假设（hypotheses 为空）。可检查案件是否已有证据/文书/笔录等卷宗数据后重新评估。';
      resultEl.appendChild(em);
      return;
    }
    const byId = {};
    list.forEach(h => { if (h.id !== undefined && h.id !== null) byId[String(h.id)] = h; });
    const ranking = Array.isArray(r.ranking) ? r.ranking.map(x => String(x)) : [];
    const ordered = [];
    const used = {};
    ranking.forEach(id => { if (byId[id] && !used[id]) { ordered.push(byId[id]); used[id] = 1; } });
    list.forEach(h => {
      const id = (h.id === undefined || h.id === null) ? '' : String(h.id);
      if (id && used[id]) return;
      ordered.push(h);
      if (id) used[id] = 1;
    });
    let primaryId = (r.primary_hypothesis_id === undefined || r.primary_hypothesis_id === null) ? '' : String(r.primary_hypothesis_id);
    if (!primaryId && ranking.length) primaryId = ranking[0];
    const chalById = {};
    if (Array.isArray(r.challenges)) r.challenges.forEach(c => {
      if (c && typeof c === 'object' && c.hypothesis_id !== undefined && c.hypothesis_id !== null)
        chalById[String(c.hypothesis_id)] = c;
    });
    const listEl = document.createElement('div');
    listEl.className = 'hy-list';
    ordered.forEach((h, i) => {
      const id = (h.id === undefined || h.id === null) ? '' : String(h.id);
      let chal = chalById[id] || null;
      if (!chal) {
        if (h.challenge && typeof h.challenge === 'object') chal = h.challenge;
        else if (Array.isArray(h.challenges) && h.challenges.length) chal = h.challenges[0];
        else if (h.covered_checks || h.unmet_checks) chal = h;
      }
      listEl.appendChild(xhyRenderHypCard(h, i, primaryId, chal));
    });
    resultEl.appendChild(listEl);
  }
  btn.onclick = async () => {
    if (busy || disposed) return;
    if (!caseId) { setStatus('缺少案件 ID，无法评估竞争假设。', 'err'); return; }
    busy = true;
    btn.disabled = true;
    btn.style.opacity = '.6';
    btn.textContent = '正在评估…';
    resultEl.innerHTML = '';
    setStatus('正在生成并评估竞争假设（读取案件/证据/文书/笔录/事件/时间线真实数据）…');
    let raw = '';
    try {
      try { raw = await bridge.call('action', 'hypothesis.analyze', JSON.stringify({ case_id: String(caseId) })); }
      catch (e) { raw = ''; }
      if (disposed) return;
      let r = null;
      try { r = JSON.parse(raw); } catch (e) { r = null; }
      if (!r || typeof r !== 'object') {
        setStatus('评估失败：后端未返回有效 JSON' + (raw ? '（' + String(raw).slice(0, 240) + '）' : '（无响应）'), 'err');
        return;
      }
      if (r.ok === false) {
        setStatus('评估失败：' + (r.message || r.error || '后端返回失败'), 'err');
        return;
      }
      renderResult(r);
      const hyps = Array.isArray(r.hypotheses) ? r.hypotheses : [];
      setStatus('评估完成：共 ' + hyps.length + ' 条竞争假设' +
        (r.primary_hypothesis_id ? ' · 主假设 ' + r.primary_hypothesis_id : '') +
        ' · 评分与证据条目均来自本机真实卷宗数据。');
      done = true;
    } finally {
      busy = false;
      if (!disposed) {
        btn.disabled = false;
        btn.style.opacity = '';
        btn.textContent = done ? '重新评估' : '生成并评估竞争假设';
      }
    }
  };
}
/* ---------- 案件详情 · AI 结论引用校验（真实接口 cite.verify） ---------- */
function xappendCiteVerifyPanel(box, caseId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media cite-panel';
  wrap.innerHTML = '<div class="mm-title">AI 结论引用校验（结论必须可回链证据 · 无引用降级/拒答）</div>' +
    '<textarea class="cite-input" rows="3" placeholder="粘贴一段 AI 结论文本（例如：嫌疑人于3月2日到案，详见 EV-0001）" spellcheck="false"></textarea>' +
    '<div class="cmp-row cite-actions">' +
      '<button type="button" class="act cite-run">校验引用</button>' +
      '<button type="button" class="act cite-clear">清空</button>' +
    '</div>' +
    '<div class="mm-status cite-status">尚未校验。</div>' +
    '<div class="cite-result"></div>';
  box.appendChild(wrap);
  const input = wrap.querySelector('.cite-input');
  const btn = wrap.querySelector('.cite-run');
  const clearBtn = wrap.querySelector('.cite-clear');
  const st = wrap.querySelector('.cite-status');
  const resultEl = wrap.querySelector('.cite-result');
  let busy = false, disposed = false;
  xregisterDetailCleanup(() => { disposed = true; busy = false; });
  function setStatus(text, cls) {
    if (disposed) return;
    st.textContent = text || '';
    st.className = 'mm-status cite-status' + (cls ? ' ' + cls : '');
  }
  function renderResult(r) {
    resultEl.innerHTML = '';
    const verified = r.verified === true;
    const top = document.createElement('div');
    top.className = 'cite-top';
    const verdict = document.createElement('span');
    verdict.className = 'cite-verdict ' + (verified ? 'ok' : 'err');
    verdict.textContent = verified ? '✓ 引用校验通过（verified=true）' : '✗ 引用校验未通过（verified=false）';
    top.appendChild(verdict);
    resultEl.appendChild(top);

    const valid = Array.isArray(r.valid_refs) ? r.valid_refs.filter(x => x && typeof x === 'object') : [];
    const invalid = Array.isArray(r.invalid_refs) ? r.invalid_refs : [];
    const warnings = Array.isArray(r.warnings) ? r.warnings : [];

    const sec = document.createElement('div');
    sec.className = 'cite-sec';
    const h4v = document.createElement('h4');
    h4v.textContent = '有效引用（' + valid.length + '）';
    sec.appendChild(h4v);
    if (!valid.length) {
      const em = document.createElement('div');
      em.className = 'hy-note';
      em.textContent = '未找到可溯源的有效证据引用';
      sec.appendChild(em);
    } else {
      const list = document.createElement('div');
      list.className = 'cite-list';
      valid.forEach(v => {
        const chip = document.createElement('span');
        chip.className = 'cite-ref valid';
        const rid = v.ref_id != null ? String(v.ref_id) : '';
        const rt = v.ref_type != null ? String(v.ref_type) : '';
        let txt = (rt ? '[' + rt + '] ' : '') + (rid || '（无 ref_id）');
        if (v.score !== undefined && v.score !== null) txt += ' · score ' + xhyFmt(v.score);
        if (v.method) txt += ' · ' + String(v.method);
        chip.textContent = txt;
        list.appendChild(chip);
      });
      sec.appendChild(list);
    }
    resultEl.appendChild(sec);

    const invalidSec = document.createElement('div');
    invalidSec.className = 'cite-sec';
    const h4i = document.createElement('h4');
    h4i.textContent = '无效/不存在引用（' + invalid.length + '）';
    invalidSec.appendChild(h4i);
    if (!invalid.length) {
      const em = document.createElement('div');
      em.className = 'hy-note';
      em.textContent = '无无效引用';
      invalidSec.appendChild(em);
    } else {
      const list = document.createElement('div');
      list.className = 'cite-list';
      invalid.forEach(x => {
        let txt = '';
        if (typeof x === 'string') txt = x;
        else if (x && typeof x === 'object') {
          const rid = x.ref_id != null ? String(x.ref_id) : (x.id != null ? String(x.id) : '');
          const rt = x.ref_type ? String(x.ref_type) : '';
          const reason = x.reason || x.message || '';
          txt = (rt ? '[' + rt + '] ' : '') + (rid || JSON.stringify(x)) + (reason ? ' · ' + reason : '');
        } else txt = String(x);
        const chip = document.createElement('span');
        chip.className = 'cite-ref invalid';
        chip.textContent = txt;
        list.appendChild(chip);
      });
      invalidSec.appendChild(list);
    }
    resultEl.appendChild(invalidSec);

    if (warnings.length) {
      const wSec = document.createElement('div');
      wSec.className = 'cite-sec';
      const h4w = document.createElement('h4');
      h4w.textContent = '警告（' + warnings.length + '）';
      wSec.appendChild(h4w);
      warnings.forEach(w => {
        const wd = document.createElement('div');
        wd.className = 'cite-warning';
        if (typeof w === 'string') wd.textContent = w;
        else if (w && typeof w === 'object') wd.textContent = w.message || w.text || w.warning || JSON.stringify(w);
        else wd.textContent = String(w);
        wSec.appendChild(wd);
      });
      resultEl.appendChild(wSec);
    }

    const rtnRaw = (r.reply_with_notice === undefined || r.reply_with_notice === null) ? '' : String(r.reply_with_notice);
    if (!verified) {
      const notice = document.createElement('div');
      notice.className = 'cite-notice err';
      notice.textContent = rtnRaw || '未找到可溯源证据引用，请人工核实后再采纳。';
      resultEl.appendChild(notice);
    } else if (rtnRaw) {
      const notice = document.createElement('div');
      notice.className = 'cite-notice';
      notice.textContent = rtnRaw;
      resultEl.appendChild(notice);
    }
  }
  btn.onclick = async () => {
    if (busy || disposed) return;
    const text = (input.value || '').trim();
    if (!text) { setStatus('请先粘贴一段 AI 结论文本，再点击「校验引用」。', 'err'); toast('请输入待校验的 AI 结论文本'); return; }
    if (!caseId) { setStatus('缺少案件 ID，无法校验引用。', 'err'); return; }
    busy = true;
    btn.disabled = true;
    btn.style.opacity = '.6';
    resultEl.innerHTML = '';
    setStatus('正在校验结论文本中的证据引用（对照本案件真实证据/文书/笔录索引）…');
    let raw = '';
    try {
      try { raw = await bridge.call('action', 'cite.verify', JSON.stringify({ case_id: String(caseId), text: text })); }
      catch (e) { raw = ''; }
      if (disposed) return;
      let r = null;
      try { r = JSON.parse(raw); } catch (e) { r = null; }
      if (!r || typeof r !== 'object') {
        setStatus('校验失败：后端未返回有效 JSON' + (raw ? '（' + String(raw).slice(0, 240) + '）' : '（无响应）'), 'err');
        return;
      }
      if (r.ok === false) {
        setStatus('校验失败：' + (r.message || r.error || '后端返回失败'), 'err');
        return;
      }
      renderResult(r);
      const vCount = Array.isArray(r.valid_refs) ? r.valid_refs.length : 0;
      const iCount = Array.isArray(r.invalid_refs) ? r.invalid_refs.length : 0;
      setStatus((r.verified === true ? '校验通过：' : '校验未通过：') + '有效引用 ' + vCount + ' 条 · 无效引用 ' + iCount + ' 条。', r.verified === true ? 'ok' : 'err');
    } finally {
      busy = false;
      if (!disposed) { btn.disabled = false; btn.style.opacity = ''; }
    }
  };
  clearBtn.onclick = () => {
    if (busy || disposed) return;
    input.value = '';
    resultEl.innerHTML = '';
    setStatus('尚未校验。');
    input.focus();
  };
}
function xpathFromDetailFields(fields) {
  const isPath = (v) => /^[A-Za-z]:[\\/]/.test(v) || /^\\\\/.test(v) || /^\/(?:[^\s]+\/)*[^\s]+$/.test(v);
  let fallback = '';
  for (const pair of (fields || [])) {
    if (!Array.isArray(pair)) continue;
    const k = String(pair[0] || ''), v = String(pair[1] || '').trim();
    if (!v) continue;
    if (/路径|path|model|文件/i.test(k) && isPath(v)) return v;
    if (!fallback && isPath(v)) fallback = v;
  }
  return fallback;
}
/* 证物条目详情：优先走消息桥 action evidence.detail（若后端已提供则无需跨源 HTTP/令牌）；
 * 回退本机 8766 /evidence/detail 时，若已配置同步令牌则附带 X-Sync-Token（通过 sync.token 读取）。 */
async function xevidenceDetailJson(evidenceId) {
  if (evidenceId === null || evidenceId === undefined || evidenceId === '') return null;
  const id = String(evidenceId);
  if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') {
    try {
      const raw = await bridge.call('action', 'evidence.detail', JSON.stringify({ id: id }));
      if (raw && typeof raw === 'object') {
        if (raw.ok !== false) return raw;
      } else if (raw && typeof raw === 'string') {
        let j = null;
        try { j = JSON.parse(raw); } catch (e) { j = null; }
        if (j && typeof j === 'object' && j.ok !== false) return j;
      }
    } catch (e) {}
  }
  if (typeof fetch !== 'function') return null;
  let token = '';
  if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') {
    try {
      const t = await bridge.call('sync.token');
      if (t && typeof t === 'string') {
        const s = t.trim();
        if (s && !/^ERR\b/i.test(s)) token = s;
      }
    } catch (e) {}
  }
  const url = (window.__xzApiBase || 'http://127.0.0.1:8766') + '/evidence/detail?id=' + encodeURIComponent(id);
  async function tryFetch(withToken) {
    const ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null;
    const timer = setTimeout(() => { try { if (ctrl) ctrl.abort(); } catch (e) {} }, 2500);
    try {
      const opt = { cache: 'no-store', signal: ctrl ? ctrl.signal : undefined };
      if (withToken && token) opt.headers = { 'X-Sync-Token': token };
      const res = await fetch(url, opt);
      if (res && res.ok) {
        const j = await res.json();
        if (j && typeof j === 'object') return j;
      }
    } catch (e) {}
    finally { clearTimeout(timer); }
    return null;
  }
  if (token) {
    const j = await tryFetch(true);
    if (j) return j;
  }
  return await tryFetch(false);
}
async function xresolveEvidencePath(evidenceId, detail) {
  if (detail && typeof detail === 'object') {
    const direct = detail.model_path || detail.path || '';
    if (direct) return { path: String(direct), source: '证据详情 model_path' };
  }
  const fromFields = xpathFromDetailFields(detail && detail.fields);
  if (fromFields) return { path: fromFields, source: '证据详情字段' };
  try {
    const j = await xevidenceDetailJson(evidenceId);
    const mp = j && (j.model_path || j.path || '');
    if (mp) return { path: String(mp), source: '证物条目 model_path' };
  } catch (e) {}
  return { path: '', source: '' };
}
function xappendEvidenceCompliancePanel(box, evidenceId, detail) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media';
  wrap.innerHTML = '<div class="mm-title">证据文件哈希清单与校验（SHA-256 / SM3 · 合规链）</div>' +
    '<div class="cmp-row">' +
      '<input class="cmp-path" placeholder="证据文件/模型路径（自动从证据详情或证物条目 model_path 获取）" spellcheck="false">' +
      '<button class="act" data-ev="manifest">生成哈希清单</button>' +
      '<button class="act" data-ev="verify">校验清单</button>' +
    '</div>' +
    '<div class="mm-status cmp-status">正在定位证据文件路径…</div>';
  box.appendChild(wrap);
  const inp = wrap.querySelector('.cmp-path');
  const st = wrap.querySelector('.cmp-status');
  const btnM = wrap.querySelector('[data-ev="manifest"]');
  const btnV = wrap.querySelector('[data-ev="verify"]');
  let lastManifest = null;
  function setStatus(text, cls) {
    st.textContent = text;
    st.className = 'mm-status cmp-status' + (cls ? ' ' + cls : '');
  }
  (async () => {
    const r = await xresolveEvidencePath(evidenceId, detail);
    if (r.path) {
      if (!inp.value.trim()) inp.value = r.path;
      setStatus('已定位证据文件（' + r.source + '）：' + r.path);
    } else {
      setStatus('未自动找到证据文件路径：可填写证据原始文件路径或 3D 模型 model_path 后生成哈希清单。');
    }
  })();
  btnM.onclick = async () => {
    if (btnM.disabled) return;
    let path = inp.value.trim();
    if (!path) {
      const r0 = await xresolveEvidencePath(evidenceId, detail);
      if (r0.path) { inp.value = r0.path; path = r0.path; }
    }
    if (!path) {
      setStatus('未找到证据文件路径（model_path）：请在输入框填写证据原始文件或三维模型路径后重试。', 'err');
      return;
    }
    inp.value = path;
    btnM.disabled = true; btnV.disabled = true;
    setStatus('正在计算 SHA-256 / SM3 哈希清单：' + path);
    const r = await xcomplianceAction('compliance.manifest', { files: [path] });
    btnM.disabled = false; btnV.disabled = false;
    if (!r.ok) {
      setStatus('哈希清单生成失败：' + (r.message || '未知错误'), 'err');
      toast('哈希清单生成失败：' + (r.message || '未知错误'));
      return;
    }
    lastManifest = (r.manifest && typeof r.manifest === 'object') ? r.manifest : null;
    const lines = xcomplianceManifestLines(r);
    lines.push('校验：点击「校验清单」重新计算并比对 SHA-256 / SM3。');
    setStatus(lines.join('\n'), 'ok');
    toast('哈希清单已生成');
  };
  btnV.onclick = async () => {
    if (btnV.disabled) return;
    if (!lastManifest) { setStatus('请先点击「生成哈希清单」，再执行校验。', 'err'); return; }
    btnM.disabled = true; btnV.disabled = true;
    setStatus('正在校验清单与文件一致性…');
    const path = inp.value.trim();
    const args = { manifest: JSON.stringify(lastManifest) };
    if (path) args.files = [path];
    const r = await xcomplianceAction('compliance.verify', args);
    btnM.disabled = false; btnV.disabled = false;
    const rp = (r.report && typeof r.report === 'object') ? r.report : null;
    if (!rp) {
      const msg = r.message || (typeof r.report === 'string' ? r.report : '后端未返回校验报告');
      setStatus((r.ok ? '校验完成' : '校验失败') + '：' + msg, r.ok ? 'ok' : 'err');
      toast((r.ok ? '校验完成' : '校验失败') + '：' + msg);
      return;
    }
    const lines = [];
    lines.push((rp.ok && r.ok ? '校验通过：' : '校验失败：') + (rp.summary || r.message || ''));
    if (rp.checked !== undefined) {
      lines.push('检查 ' + rp.checked + ' 个文件 · 一致 ' + (rp.ok_count || 0) +
        ' · 缺失 ' + (rp.missing_count || 0) + ' · 变更 ' + (rp.changed_count || 0) +
        ' · 清单外 ' + (rp.extra_count || 0) +
        (rp.manifest_total_ok === false ? ' · 清单总哈希被篡改' : ''));
    }
    if (Array.isArray(rp.missing) && rp.missing.length) lines.push('缺失文件：' + rp.missing.join('；'));
    if (Array.isArray(rp.changed) && rp.changed.length) {
      lines.push('变更文件：' + rp.changed.map(c => (typeof c === 'string') ? c : ((c && c.path ? c.path : '') + (c && c.reason ? '（' + c.reason + '）' : ''))).join('；'));
    }
    if (Array.isArray(rp.extra) && rp.extra.length) lines.push('清单外文件：' + rp.extra.join('；'));
    const good = !!(rp.ok && r.ok);
    setStatus(lines.join('\n'), good ? 'ok' : 'err');
    toast(good ? '哈希清单校验通过' : '哈希清单校验未通过');
  };
}

/* ---------- 案件全景知识图谱（真实接口 kg.*，纯 Canvas 2D） ---------- */
const XKG_TYPE_COLOR = {
  case: '#7c5cff', 案件: '#7c5cff',
  person: '#ff7fb2', 人员: '#ff7fb2', suspect: '#ff5da2', 嫌疑人: '#ff5da2', victim: '#f472b6', 被害人: '#f472b6', witness: '#fb7185', 证人: '#fb7185',
  evidence: '#38bdf8', 证据: '#38bdf8', 物证: '#38bdf8',
  document: '#4ade80', 文书: '#4ade80',
  deadline: '#ffc466', 期限: '#ffc466',
  property: '#f59e0b', 财物: '#f59e0b',
  meeting: '#a78bfa', 会议: '#a78bfa', 审讯: '#a78bfa',
  agent: '#60a5fa', 智能体: '#60a5fa', task: '#60a5fa', 任务: '#60a5fa',
  event: '#94a3b8', 事件: '#94a3b8',
  location: '#34d399', 地点: '#34d399', 现场: '#34d399',
  phone: '#22d3ee', 车辆: '#f472b6', vehicle: '#f472b6'
};
const XKG_FALLBACK = ['#7c5cff', '#38bdf8', '#ff7fb2', '#4ade80', '#ffc466', '#a78bfa', '#f472b6', '#34d399', '#fb923c', '#60a5fa'];
function xkgTypeColor(type) {
  const t = String(type || '其他');
  if (XKG_TYPE_COLOR[t]) return XKG_TYPE_COLOR[t];
  const low = t.toLowerCase();
  if (XKG_TYPE_COLOR[low]) return XKG_TYPE_COLOR[low];
  let h = 0;
  for (let i = 0; i < t.length; i++) h = (h * 31 + t.charCodeAt(i)) >>> 0;
  return XKG_FALLBACK[h % XKG_FALLBACK.length];
}
function xkgNormGraph(d) {
  const rawNodes = Array.isArray(d && d.nodes) ? d.nodes : [];
  const rawEdges = Array.isArray(d && d.edges) ? d.edges : [];
  const nodes = rawNodes.filter(n => n && typeof n === 'object' && n.id !== undefined).map(n => ({
    id: String(n.id), type: String(n.type || '其他'), label: String(n.label || n.id),
    subtitle: n.subtitle != null ? String(n.subtitle) : '', ref_id: n.ref_id != null ? String(n.ref_id) : '',
    metadata: n.metadata !== undefined ? n.metadata : null, x: 0, y: 0, vx: 0, vy: 0
  }));
  const edges = rawEdges.filter(e => e && typeof e === 'object').map((e, i) => {
    const from = e.from ?? e.src ?? '';
    const to = e.to ?? e.dst ?? '';
    return {
      id: String(e.id != null ? e.id : ('e' + i)), from: String(from), to: String(to),
      type: e.type != null ? String(e.type) : '', label: e.label != null ? String(e.label) : (e.type != null ? String(e.type) : ''),
      confidence: e.confidence, source: e.source != null ? String(e.source) : ''
    };
  }).filter(e => e.from && e.to);
  return { nodes, edges };
}
function xkgComputeLayout(nodes) {
  if (!nodes.length) return;
  const countByType = {};
  nodes.forEach(n => { const t = n.type || '其他'; countByType[t] = (countByType[t] || 0) + 1; });
  const types = Object.keys(countByType).sort((a, b) => countByType[b] - countByType[a]);
  const rootTypes = types.filter(t => /^(case|案件)$/i.test(t));
  const ordered = rootTypes.concat(types.filter(t => rootTypes.indexOf(t) < 0));
  const groups = {};
  nodes.forEach(n => { const t = n.type || '其他'; if (!groups[t]) groups[t] = []; groups[t].push(n); });
  let ring = 0;
  ordered.forEach((t, ti) => {
    const arr = groups[t] || [];
    const isRoot = rootTypes.indexOf(t) >= 0;
    const r = isRoot ? 0 : 165 * (++ring);
    arr.forEach((n, i) => {
      if (r === 0) {
        if (arr.length === 1) { n.x = 0; n.y = 0; }
        else { const a = (i / arr.length) * Math.PI * 2; n.x = Math.cos(a) * 80; n.y = Math.sin(a) * 80; }
      } else {
        const a = ti * 0.63 + (i / arr.length) * Math.PI * 2;
        n.x = Math.cos(a) * r; n.y = Math.sin(a) * r;
      }
    });
  });
  for (let it = 0; it < 42; it++) {
    for (let i = 0; i < nodes.length; i++) {
      const a = nodes[i];
      for (let j = i + 1; j < nodes.length; j++) {
        const b = nodes[j];
        let dx = b.x - a.x, dy = b.y - a.y;
        let d = Math.hypot(dx, dy);
        const minD = 68;
        if (d < minD) {
          if (d < 0.01) { dx = (Math.random() - 0.5); dy = (Math.random() - 0.5); d = Math.hypot(dx, dy) || 1; }
          const push = (minD - d) / d * 0.5;
          a.x -= dx * push; a.y -= dy * push;
          b.x += dx * push; b.y += dy * push;
        }
      }
    }
  }
}
function xappendCaseOverview(box, caseId, detail) {
  const wrap = document.createElement('div');
  wrap.className = 'kg-overview';
  wrap.innerHTML = '<div class="kgo-head"><b>案件工作台概览</b><span></span></div>' +
    '<div class="kgo-grid">' +
      '<div><span>图谱节点</span><b data-kgo="nodes">加载中…</b></div>' +
      '<div><span>关系边</span><b data-kgo="edges">加载中…</b></div>' +
      '<div><span>未解决冲突</span><b data-kgo="conflicts">加载中…</b></div>' +
      '<div><span>模拟画像</span><b data-kgo="portraits">加载中…</b></div>' +
      '<div><span>最近事件</span><b data-kgo="events">—</b></div>' +
    '</div>';
  const sub = wrap.querySelector('.kgo-head span');
  sub.textContent = '案件 ' + caseId;
  /* 模拟画像快捷入口：带入本案打开模拟画像室 */
  {
    const headEl = wrap.querySelector('.kgo-head');
    const ptBtn = document.createElement('button');
    ptBtn.type = 'button'; ptBtn.className = 'act'; ptBtn.textContent = '模拟画像室';
    ptBtn.title = '打开本案模拟画像室（自动带入案件）';
    ptBtn.style.marginLeft = '8px';
    ptBtn.onclick = () => {
      try {
        if (window.XzPortrait && typeof window.XzPortrait.open === 'function') window.XzPortrait.open(caseId);
        else if (typeof toast === 'function') toast('模拟画像模块未加载');
      } catch (e) {}
    };
    if (headEl) headEl.appendChild(ptBtn);
  }
  /* 真实读取本案画像成果数量（失败显示 —，不造假） */
  (async function loadPortraitCount() {
    const elP = wrap.querySelector('[data-kgo="portraits"]');
    if (!elP) return;
    try {
      const r = await xwjApiJson('/portrait/list?case_id=' + encodeURIComponent(caseId) + '&limit=20', { method: 'GET' }, 6000);
      const arr = (r && r.portraits) || [];
      if (!arr.length) { elP.textContent = '0 张'; return; }
      const scenes = arr.filter(x => x && x.target_type === 'scene').length;
      elP.textContent = arr.length + ' 张' + (scenes ? '（现场还原 ' + scenes + '）' : '（无现场还原图）');
      elP.title = arr.slice(0, 5).map(x => (x && x.name) || '').filter(Boolean).join('、');
    } catch (e) { elP.textContent = '—'; }
  })();
  const evEl = wrap.querySelector('[data-kgo="events"]');
  let timeline = '';
  const fields = Array.isArray(detail && detail.fields) ? detail.fields : [];
  for (const pair of fields) {
    if (Array.isArray(pair) && String(pair[0] || '') === '时间线') timeline = String(pair[1] || '');
  }
  const lines = timeline.split(/\r?\n/).map(s => s.trim()).filter(Boolean);
  const recent = lines.length ? lines.slice(-3).join('；') : '';
  evEl.textContent = recent || '暂无业务事件记录';
  evEl.title = recent || '暂无业务事件记录';
  box.appendChild(wrap);
  const refs = {
    setGraph(nodes, edges, conflictCount) {
      wrap.querySelector('[data-kgo="nodes"]').textContent = String(nodes);
      wrap.querySelector('[data-kgo="edges"]').textContent = String(edges);
      wrap.querySelector('[data-kgo="conflicts"]').textContent = String(conflictCount);
    },
    setError(msg) {
      ['nodes', 'edges', 'conflicts'].forEach(k => { wrap.querySelector('[data-kgo="' + k + '"]').textContent = '—'; });
      sub.textContent = '案件 ' + caseId + ' · ' + msg;
    }
  };
  return refs;
}
function xappendKgPanel(box, caseId, overview) {
  const wrap = document.createElement('div');
  wrap.className = 'kg-panel';
  wrap.innerHTML =
    '<div class="kg-head">' +
      '<div class="kg-title"><b>案件全景知识图谱</b><span id="kgSub">正在读取图谱…</span></div>' +
      '<div class="kg-search"><input id="kgSearch" placeholder="搜索节点标签 / 类型 / ID" spellcheck="false">' +
      '<button class="act" id="kgSearchBtn">搜索节点</button></div>' +
    '</div>' +
    '<div class="kg-actions">' +
      '<button class="act" id="kgRefresh">刷新图谱</button>' +
      '<button class="act" id="kgRebuild">重新构建</button>' +
      '<button class="act" id="kgRevalidate">治理重验</button>' +
      '<button class="act" id="kgExport">导出图谱 PNG</button>' +
      '<div class="kg-tabs" id="kgTabs">' +
        '<button data-kgtab="summary">摘要</button>' +
        '<button data-kgtab="graph" class="on">图谱</button>' +
        '<button data-kgtab="edges">边列表</button>' +
      '</div>' +
    '</div>' +
    '<div class="kg-meta" id="kgMeta">节点 0 · 边 0 · 未解决冲突 0</div>' +
    '<div class="kg-legend" id="kgLegend"></div>' +
    '<div class="kg-view" id="kgView">' +
      '<div class="kg-tab-pane" data-pane="graph">' +
        '<canvas id="kgCanvas"></canvas>' +
        '<div class="kg-empty" id="kgEmpty">暂无图谱数据</div>' +
        '<div class="kg-hint">拖动节点 · 拖动画布平移 · 滚轮缩放 · 点击节点高亮相邻边并查看详情</div>' +
      '</div>' +
      '<div class="kg-tab-pane" data-pane="summary" hidden><div class="kg-scroll" id="kgSummary"><div class="kg-kv">加载中…</div></div></div>' +
      '<div class="kg-tab-pane" data-pane="edges" hidden><div class="kg-scroll" id="kgEdgeList"><div class="kg-kv">加载中…</div></div></div>' +
    '</div>' +
    '<div class="kg-status" id="kgStatus"></div>' +
    '<div class="kg-node-detail" id="kgNodeDetail">点击节点查看详情（标签 / 类型 / 副标题 / 引用 ID / 元数据）</div>' +
    '<div class="kg-conflicts">' +
      '<div class="kg-conflicts-head"><b>未解决冲突</b><span id="kgConflictCount">—</span></div>' +
      '<div class="kg-conflict-list" id="kgConflictList"><div class="kg-empty-list">加载中…</div></div>' +
    '</div>';
  box.appendChild(wrap);

  const q = (s) => wrap.querySelector(s);
  const canvas = q('#kgCanvas');
  const viewEl = q('#kgView');
  const emptyEl = q('#kgEmpty');
  const statusEl = q('#kgStatus');
  const subEl = q('#kgSub');
  const metaEl = q('#kgMeta');
  const legendEl = q('#kgLegend');
  const sumEl = q('#kgSummary');
  const edgesEl = q('#kgEdgeList');
  const detailEl = q('#kgNodeDetail');
  const conflictListEl = q('#kgConflictList');
  const conflictCountEl = q('#kgConflictCount');
  const searchInp = q('#kgSearch');

  let nodes = [], edges = [];
  let conflicts = [];
  let nodeById = {};
  let selectedId = null;
  let hlQuery = '';
  let serverMatch = null;
  let transform = { x: 0, y: 0, k: 1 };
  let drag = null;
  let seq = 0;
  let fitted = false;
  let disposed = false;
  let dpr = 1;

  function setStatus(text, cls) {
    statusEl.textContent = text || '';
    statusEl.className = 'kg-status' + (cls ? ' ' + cls : '');
  }
  function canvasSize() {
    const r = canvas.getBoundingClientRect();
    return { w: Math.max(1, Math.round(r.width)), h: Math.max(1, Math.round(r.height)) };
  }
  function resizeCanvas() {
    const r = canvas.getBoundingClientRect();
    if (!r.width || !r.height) return;
    dpr = window.devicePixelRatio || 1;
    canvas.width = Math.max(1, Math.round(r.width * dpr));
    canvas.height = Math.max(1, Math.round(r.height * dpr));
    if (!fitted && nodes.length) fitView();
    draw();
  }
  function fitView() {
    if (!nodes.length) return;
    const r = canvas.getBoundingClientRect();
    if (!r.width || !r.height) return;
    let minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
    nodes.forEach(n => {
      if (n.x < minX) minX = n.x; if (n.x > maxX) maxX = n.x;
      if (n.y < minY) minY = n.y; if (n.y > maxY) maxY = n.y;
    });
    const bw = Math.max(120, maxX - minX), bh = Math.max(120, maxY - minY);
    const k = Math.max(0.3, Math.min(1.6, Math.min((r.width - 150) / bw, (r.height - 140) / bh)));
    transform.k = k;
    transform.x = r.width / 2 - ((minX + maxX) / 2) * k;
    transform.y = r.height / 2 - ((minY + maxY) / 2) * k;
    fitted = true;
  }
  function localMatch(n) {
    if (!hlQuery) return null;
    const hay = (n.label + ' ' + n.type + ' ' + n.subtitle + ' ' + n.ref_id + ' ' + (n.metadata ? JSON.stringify(n.metadata) : '')).toLowerCase();
    return hay.indexOf(hlQuery) >= 0;
  }
  function isMatched(n) {
    const lm = localMatch(n);
    if (lm === null && !serverMatch) return null;
    if (lm) return true;
    return !!(serverMatch && serverMatch.has(n.id));
  }
  function draw() {
    if (disposed) return;
    const r = canvas.getBoundingClientRect();
    if (!r.width || !r.height) return;
    const curDpr = window.devicePixelRatio || 1;
    if (dpr !== curDpr || canvas.width !== Math.round(r.width * curDpr) || canvas.height !== Math.round(r.height * curDpr)) {
      dpr = curDpr;
      canvas.width = Math.round(r.width * dpr);
      canvas.height = Math.round(r.height * dpr);
    }
    const ctx = canvas.getContext('2d');
    const cw = r.width, ch = r.height, k = transform.k, tx = transform.x, ty = transform.y;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, cw, ch);
    if (!nodes.length) return;
    const searching = !!hlQuery || !!serverMatch;
    const matched = new Set();
    if (searching) nodes.forEach(n => { if (isMatched(n)) matched.add(n.id); });
    const adj = new Set();
    if (selectedId) edges.forEach((e, i) => { if (e.from === selectedId || e.to === selectedId) adj.add(i); });

    edges.forEach((e, i) => {
      const a = nodeById[e.from], b = nodeById[e.to];
      if (!a || !b) return;
      const ax = a.x * k + tx, ay = a.y * k + ty, bx = b.x * k + tx, by = b.y * k + ty;
      const isAdj = selectedId && adj.has(i);
      const bothMatched = searching && matched.has(e.from) && matched.has(e.to);
      const oneMatched = searching && (matched.has(e.from) || matched.has(e.to));
      ctx.beginPath();
      ctx.moveTo(ax, ay); ctx.lineTo(bx, by);
      if (isAdj) { ctx.strokeStyle = 'rgba(124,92,255,.9)'; ctx.lineWidth = 2.4; }
      else if (searching && bothMatched) { ctx.strokeStyle = 'rgba(56,189,248,.85)'; ctx.lineWidth = 2; }
      else if (searching) { ctx.strokeStyle = 'rgba(148,163,184,.16)'; ctx.lineWidth = 1; }
      else { ctx.strokeStyle = 'rgba(100,116,139,.38)'; ctx.lineWidth = 1.1; }
      ctx.stroke();
      const alpha = searching && !bothMatched && !oneMatched ? 0.15 : 1;
      if (isAdj || (bothMatched) || k >= 1.15) {
        const label = e.label || e.type;
        if (label) {
          const mx = (ax + bx) / 2, my = (ay + by) / 2;
          ctx.save();
          ctx.globalAlpha = alpha;
          ctx.font = (isAdj ? '600 ' : '') + '10px system-ui,"Microsoft YaHei",sans-serif';
          const tw = ctx.measureText(label).width;
          ctx.fillStyle = 'rgba(255,255,255,.86)';
          ctx.fillRect(mx - tw / 2 - 3, my - 7, tw + 6, 13);
          ctx.fillStyle = isAdj ? '#4a53c0' : '#64748b';
          ctx.textAlign = 'center'; ctx.textBaseline = 'middle';
          ctx.fillText(label, mx, my);
          ctx.restore();
        }
      }
    });

    nodes.forEach(n => {
      const sx = n.x * k + tx, sy = n.y * k + ty;
      const m = searching ? matched.has(n.id) : true;
      const dimmed = searching && !m;
      const isSel = n.id === selectedId;
      const isRoot = /^(case|案件)$/i.test(n.type || '');
      const rad = (isRoot ? 19 : 14) * Math.max(0.75, Math.min(1.3, k));
      const color = xkgTypeColor(n.type);
      ctx.save();
      ctx.globalAlpha = dimmed ? 0.18 : 1;
      if (isSel) {
        ctx.beginPath(); ctx.arc(sx, sy, rad + 7, 0, Math.PI * 2);
        ctx.fillStyle = 'rgba(124,92,255,.18)'; ctx.fill();
        ctx.beginPath(); ctx.arc(sx, sy, rad + 3, 0, Math.PI * 2);
        ctx.strokeStyle = '#7c5cff'; ctx.lineWidth = 2.4; ctx.stroke();
      } else if (searching && m) {
        ctx.beginPath(); ctx.arc(sx, sy, rad + 5, 0, Math.PI * 2);
        ctx.strokeStyle = 'rgba(56,189,248,.85)'; ctx.lineWidth = 2; ctx.stroke();
      }
      ctx.beginPath(); ctx.arc(sx, sy, rad, 0, Math.PI * 2);
      ctx.fillStyle = color; ctx.fill();
      ctx.lineWidth = 1.6; ctx.strokeStyle = 'rgba(255,255,255,.92)'; ctx.stroke();
      if (!dimmed) {
        const label = n.label.length > 18 ? n.label.slice(0, 18) + '…' : n.label;
        ctx.font = (isSel ? '600 ' : '') + '11px system-ui,"Microsoft YaHei",sans-serif';
        ctx.textAlign = 'center'; ctx.textBaseline = 'top';
        ctx.lineWidth = 3; ctx.strokeStyle = 'rgba(255,255,255,.92)';
        ctx.strokeText(label, sx, sy + rad + 3);
        ctx.fillStyle = isSel ? '#2b2f8f' : '#1b2436';
        ctx.fillText(label, sx, sy + rad + 3);
        if (k >= 0.72) {
          ctx.font = '9px system-ui,"Microsoft YaHei",sans-serif';
          ctx.fillStyle = '#7a879f';
          ctx.fillText(n.type, sx, sy + rad + 17);
        }
      }
      ctx.restore();
    });
  }
  function hitNode(px, py) {
    const k = transform.k, tx = transform.x, ty = transform.y;
    let best = null, bestD = Infinity;
    for (let i = nodes.length - 1; i >= 0; i--) {
      const n = nodes[i];
      const sx = n.x * k + tx, sy = n.y * k + ty;
      const d = Math.hypot(px - sx, py - sy);
      const rad = (/^(case|案件)$/i.test(n.type || '') ? 19 : 14) * Math.max(0.75, Math.min(1.3, k)) + 4;
      if (d <= rad && d < bestD) { best = n; bestD = d; }
    }
    return best;
  }
  function showNodeDetail(n) {
    if (!n) {
      detailEl.textContent = '点击节点查看详情（标签 / 类型 / 副标题 / 引用 ID / 元数据）';
      return;
    }
    let metaText = '—';
    if (n.metadata !== null && n.metadata !== undefined && n.metadata !== '') {
      if (typeof n.metadata === 'string') metaText = n.metadata;
      else { try { metaText = JSON.stringify(n.metadata, null, 2); } catch (e) { metaText = String(n.metadata); } }
    }
    detailEl.textContent =
      '标签：' + (n.label || n.id) + '\n' +
      '类型：' + (n.type || '—') + '\n' +
      '副标题：' + (n.subtitle || '—') + '\n' +
      '引用 ID：' + (n.ref_id || '—') + '\n' +
      '节点 ID：' + n.id + '\n' +
      '元数据：' + metaText;
  }
  function updateMeta() {
    const unresolved = conflicts.filter(c => !/^(resolved|ignored|adopted|dismissed)$/i.test(String(c.status || ''))).length;
    metaEl.textContent = '节点 ' + nodes.length + ' · 边 ' + edges.length + ' · 未解决冲突 ' + unresolved;
    return unresolved;
  }
  function renderLegend() {
    legendEl.innerHTML = '';
    const counts = {};
    nodes.forEach(n => { const t = n.type || '其他'; counts[t] = (counts[t] || 0) + 1; });
    Object.keys(counts).sort((a, b) => counts[b] - counts[a]).forEach(t => {
      const sp = document.createElement('span');
      const dot = document.createElement('i');
      dot.style.background = xkgTypeColor(t);
      sp.appendChild(dot);
      sp.appendChild(document.createTextNode(t + ' × ' + counts[t]));
      legendEl.appendChild(sp);
    });
  }
  function renderSummary(gRes) {
    sumEl.innerHTML = '';
    const counts = {};
    nodes.forEach(n => { const t = n.type || '其他'; counts[t] = (counts[t] || 0) + 1; });
    const chipTitle = document.createElement('div');
    chipTitle.className = 'kg-kv';
    chipTitle.textContent = '节点类型统计';
    sumEl.appendChild(chipTitle);
    const grid = document.createElement('div');
    grid.className = 'kg-chip-grid';
    Object.keys(counts).sort((a, b) => counts[b] - counts[a]).forEach(t => {
      const chip = document.createElement('span');
      chip.className = 'kg-chip';
      const dot = document.createElement('i');
      dot.style.background = xkgTypeColor(t);
      chip.appendChild(dot);
      chip.appendChild(document.createTextNode(t + '：' + counts[t]));
      grid.appendChild(chip);
    });
    if (!Object.keys(counts).length) {
      const em = document.createElement('div'); em.className = 'kg-empty-list'; em.textContent = '暂无节点'; grid.appendChild(em);
    }
    sumEl.appendChild(grid);
    const ecounts = {};
    edges.forEach(e => { const t = e.type || '关系'; ecounts[t] = (ecounts[t] || 0) + 1; });
    const lines = ['关系边类型统计'];
    Object.keys(ecounts).sort((a, b) => ecounts[b] - ecounts[a]).forEach(t => lines.push('· ' + t + '：' + ecounts[t]));
    if (!edges.length) lines.push('（暂无关系边）');
    if (gRes && gRes.stats !== undefined && gRes.stats !== null) {
      lines.push('', '后端 stats：');
      if (typeof gRes.stats === 'string') lines.push(gRes.stats);
      else { try { lines.push(JSON.stringify(gRes.stats, null, 2)); } catch (e) { lines.push(String(gRes.stats)); } }
    }
    if (gRes && gRes.case_id) lines.push('', '案件 ID：' + gRes.case_id);
    if (gRes && gRes.conflicts_count !== undefined) lines.push('冲突数（后端）：' + gRes.conflicts_count);
    const kv = document.createElement('div');
    kv.className = 'kg-kv';
    kv.textContent = lines.join('\n');
    sumEl.appendChild(kv);
  }
  function renderEdgeList() {
    edgesEl.innerHTML = '';
    if (!edges.length) {
      const em = document.createElement('div'); em.className = 'kg-kv'; em.textContent = '暂无关系边'; edgesEl.appendChild(em); return;
    }
    edges.forEach(e => {
      const a = nodeById[e.from], b = nodeById[e.to];
      const row = document.createElement('div');
      row.className = 'kg-edge-row';
      const main = document.createElement('div');
      main.className = 'kg-edge-main';
      main.textContent = (a ? a.label : e.from) + ' → ' + (b ? b.label : e.to);
      const label = document.createElement('div');
      label.className = 'kg-edge-sub';
      label.textContent = (e.label || e.type || '关系') + (e.confidence !== undefined && e.confidence !== null ? ' · 置信度 ' + e.confidence : '') + (e.source ? ' · 来源 ' + e.source : '');
      row.appendChild(main); row.appendChild(label);
      edgesEl.appendChild(row);
    });
  }
  function renderConflicts(cErr) {
    conflictListEl.innerHTML = '';
    if (cErr) {
      const em = document.createElement('div'); em.className = 'kg-empty-list'; em.textContent = cErr; conflictListEl.appendChild(em);
    }
    const open = conflicts.filter(c => !/^(resolved|ignored|adopted|dismissed)$/i.test(String(c.status || '')));
    conflictCountEl.textContent = '未解决 ' + open.length + ' / 全部 ' + conflicts.length;
    if (!open.length) {
      const em = document.createElement('div');
      em.className = 'kg-empty-list';
      em.textContent = conflicts.length ? '全部冲突已处理' : (cErr ? '' : '暂无冲突记录');
      conflictListEl.appendChild(em);
      return 0;
    }
    open.forEach(c => {
      const item = document.createElement('div');
      item.className = 'kg-conflict-item';
      const main = document.createElement('div');
      main.className = 'kgc-main';
      main.textContent = (c.subject || '（未知主体）') + ' · ' + (c.predicate || '（未知谓词）');
      const vals = document.createElement('div');
      vals.className = 'kgc-vals';
      vals.textContent = '旧值：' + (c.old_object == null || c.old_object === '' ? '—' : String(c.old_object)) +
        '\n新值：' + (c.new_object == null || c.new_object === '' ? '—' : String(c.new_object)) +
        (c.created_at ? '\n创建：' + c.created_at : '') + (c.status ? ' · 状态 ' + c.status : '');
      const acts = document.createElement('div');
      acts.className = 'kgc-acts';
      const bOld = document.createElement('button');
      bOld.className = 'act'; bOld.textContent = '采用旧值';
      const bNew = document.createElement('button');
      bNew.className = 'act ok'; bNew.textContent = '采用新值';
      const doResolve = async (choose) => {
        if (bOld.disabled) return;
        bOld.disabled = true; bNew.disabled = true;
        setStatus('正在处理冲突（' + (choose === 'old' ? '采用旧值' : '采用新值') + '）…');
        const r = await xcomplianceAction('kg.resolve', { id: c.id, choose: choose });
        if (r.ok) {
          setStatus(r.message || '冲突已处理', 'ok');
          toast(r.message || '冲突已处理');
          await loadGraph(false);
        } else {
          bOld.disabled = false; bNew.disabled = false;
          setStatus('冲突处理失败：' + (r.message || '未知错误'), 'err');
          toast('冲突处理失败：' + (r.message || '未知错误'));
        }
      };
      bOld.onclick = () => doResolve('old');
      bNew.onclick = () => doResolve('new');
      acts.appendChild(bOld); acts.appendChild(bNew);
      if (c.id) {
        const idSpan = document.createElement('span');
        idSpan.style.cssText = 'font-size:10px;color:#8b96ab';
        idSpan.textContent = c.id;
        acts.appendChild(idSpan);
      }
      item.appendChild(main); item.appendChild(vals); item.appendChild(acts);
      conflictListEl.appendChild(item);
    });
    return open.length;
  }
  function updateTabVisibility() {
    const btn = wrap.querySelector('#kgTabs button.on');
    const tab = btn ? btn.dataset.kgtab : 'graph';
    wrap.querySelectorAll('.kg-tab-pane').forEach(p => { p.hidden = p.dataset.pane !== tab; });
    if (tab === 'graph') setTimeout(() => { resizeCanvas(); draw(); }, 0);
  }
  async function loadGraph(manual) {
    const my = ++seq;
    setStatus('正在读取知识图谱…');
    subEl.textContent = '正在读取图谱…';
    const [gRes, cRes] = await Promise.all([
      xcomplianceAction('kg.graph', { case_id: caseId }),
      xcomplianceAction('kg.conflicts', { case_id: caseId })
    ]);
    if (my !== seq || disposed) return;
    let conflictErr = '';
    if (cRes && cRes.ok && Array.isArray(cRes.conflicts)) conflicts = cRes.conflicts;
    else if (cRes && cRes.ok) conflicts = [];
    else { conflicts = []; conflictErr = '读取冲突失败：' + ((cRes && cRes.message) || '后端未返回有效响应'); }
    if (!gRes || !gRes.ok) {
      nodes = []; edges = []; nodeById = {}; selectedId = null; fitted = false;
      draw();
      const msg = (gRes && gRes.message) || '后端未返回有效响应';
      emptyEl.textContent = '读取知识图谱失败：' + msg;
      emptyEl.classList.add('show');
      subEl.textContent = '读取失败';
      setStatus('读取知识图谱失败：' + msg, 'err');
      updateMeta(); renderLegend(); renderSummary(null); renderEdgeList(); renderConflicts(conflictErr);
      if (overview) overview.setError('图谱读取失败');
      if (manual) toast('知识图谱刷新失败：' + msg);
      return;
    }
    const g = xkgNormGraph(gRes);
    nodes = g.nodes; edges = g.edges;
    nodeById = {};
    nodes.forEach(n => { nodeById[n.id] = n; });
    selectedId = null; serverMatch = null; fitted = false;
    xkgComputeLayout(nodes);
    if (nodes.length) {
      emptyEl.classList.remove('show');
      subEl.textContent = '案件 ' + caseId + ' · 节点 ' + nodes.length + ' · 边 ' + edges.length;
    } else {
      emptyEl.textContent = '本案暂无可视化图谱节点（kg.graph 返回空）';
      emptyEl.classList.add('show');
      subEl.textContent = '案件 ' + caseId + ' · 暂无节点';
    }
    renderLegend(); renderSummary(gRes); renderEdgeList();
    const unresolved = renderConflicts(conflictErr);
    updateMeta();
    conflictCountEl.textContent = '未解决 ' + unresolved + ' / 全部 ' + conflicts.length;
    if (overview) overview.setGraph(nodes.length, edges.length, unresolved);
    showNodeDetail(null);
    resizeCanvas();
    fitView();
    draw();
    if (manual) setStatus('图谱已刷新', 'ok');
    else if (!nodes.length) setStatus('图谱为空：' + ((gRes && gRes.stats && typeof gRes.stats === 'object') ? (gRes.stats.message || '后端无节点数据') : '后端无节点数据'));
  }

  canvas.addEventListener('pointerdown', (e) => {
    if (e.button !== 0) return;
    const r = canvas.getBoundingClientRect();
    const px = e.clientX - r.left, py = e.clientY - r.top;
    const n = hitNode(px, py);
    try { canvas.setPointerCapture(e.pointerId); } catch (err) {}
    if (n) drag = { kind: 'node', node: n, sx: px, sy: py, moved: false, startX: n.x, startY: n.y };
    else drag = { kind: 'pan', sx: px, sy: py, tx: transform.x, ty: transform.y, moved: false };
    canvas.classList.add('dragging');
  });
  canvas.addEventListener('pointermove', (e) => {
    if (!drag) return;
    const r = canvas.getBoundingClientRect();
    const px = e.clientX - r.left, py = e.clientY - r.top;
    const dx = px - drag.sx, dy = py - drag.sy;
    if (Math.abs(dx) + Math.abs(dy) > 3) drag.moved = true;
    if (drag.kind === 'node') {
      drag.node.x = drag.startX + dx / transform.k;
      drag.node.y = drag.startY + dy / transform.k;
      draw();
    } else {
      transform.x = drag.tx + dx;
      transform.y = drag.ty + dy;
      draw();
    }
  });
  function endDrag(e) {
    if (!drag) return;
    const d = drag; drag = null;
    canvas.classList.remove('dragging');
    try { canvas.releasePointerCapture(e.pointerId); } catch (err) {}
    if (d.kind === 'node' && !d.moved) {
      selectedId = (selectedId === d.node.id) ? null : d.node.id;
      showNodeDetail(selectedId ? d.node : null);
      draw();
    }
  }
  canvas.addEventListener('pointerup', endDrag);
  canvas.addEventListener('pointercancel', () => { drag = null; canvas.classList.remove('dragging'); });
  canvas.addEventListener('wheel', (e) => {
    e.preventDefault();
    const r = canvas.getBoundingClientRect();
    const mx = e.clientX - r.left, my = e.clientY - r.top;
    const oldK = transform.k;
    const newK = Math.max(0.25, Math.min(3, oldK * (e.deltaY < 0 ? 1.12 : 0.89)));
    if (newK === oldK) return;
    const wx = (mx - transform.x) / oldK, wy = (my - transform.y) / oldK;
    transform.k = newK;
    transform.x = mx - wx * newK;
    transform.y = my - wy * newK;
    draw();
  }, { passive: false });

  q('#kgTabs').querySelectorAll('button').forEach(b => {
    b.onclick = () => {
      q('#kgTabs').querySelectorAll('button').forEach(x => x.classList.remove('on'));
      b.classList.add('on');
      updateTabVisibility();
    };
  });
  q('#kgRefresh').onclick = () => loadGraph(true);
  q('#kgRebuild').onclick = async () => {
    setStatus('正在重新构建知识图谱…');
    const r = await xcomplianceAction('kg.rebuild', { case_id: caseId });
    if (r.ok) {
      setStatus(r.message || '知识图谱已重新构建', 'ok');
      toast(r.message || '知识图谱已重新构建');
      await loadGraph(false);
    } else {
      setStatus('重新构建失败：' + (r.message || '后端不支持 kg.rebuild 或处理失败'), 'err');
      toast('重新构建失败：' + (r.message || '未知错误'));
    }
  };
  q('#kgRevalidate').onclick = async () => {
    setStatus('正在进行治理重验…');
    const r = await xcomplianceAction('kg.revalidate', { case_id: caseId });
    if (r.ok) {
      const msg = (r.message || '治理重验完成') + (r.expired !== undefined ? ' · 过期 ' + r.expired + ' 条' : '');
      setStatus(msg, 'ok');
      toast(msg);
      await loadGraph(false);
    } else {
      setStatus('治理重验失败：' + (r.message || '未知错误'), 'err');
      toast('治理重验失败：' + (r.message || '未知错误'));
    }
  };
  q('#kgExport').onclick = () => {
    if (!nodes.length) { toast('暂无图谱可导出'); return; }
    try {
      draw();
      const out = document.createElement('canvas');
      out.width = canvas.width; out.height = canvas.height;
      const c2 = out.getContext('2d');
      c2.fillStyle = '#f4f8ff';
      c2.fillRect(0, 0, out.width, out.height);
      c2.drawImage(canvas, 0, 0);
      const url = out.toDataURL('image/png');
      const a = document.createElement('a');
      a.href = url;
      a.download = 'kg-' + String(caseId).replace(/[^\w.-]/g, '_') + '.png';
      document.body.appendChild(a); a.click(); a.remove();
      setStatus('图谱 PNG 已导出', 'ok');
    } catch (e) { setStatus('导出失败：' + e.message, 'err'); }
  };
  searchInp.addEventListener('input', () => {
    hlQuery = searchInp.value.trim().toLowerCase();
    serverMatch = null;
    draw();
    if (hlQuery) {
      const n = nodes.filter(x => isMatched(x)).length;
      setStatus('本地过滤：高亮 ' + n + ' / ' + nodes.length + ' 个节点');
    } else setStatus('');
  });
  searchInp.addEventListener('keydown', (e) => { if (e.key === 'Enter') q('#kgSearchBtn').click(); });
  q('#kgSearchBtn').onclick = async () => {
    const rawQ = searchInp.value.trim();
    hlQuery = rawQ.toLowerCase();
    if (!rawQ) { serverMatch = null; draw(); setStatus(''); return; }
    setStatus('正在搜索节点…');
    const r = await xcomplianceAction('kg.search', { case_id: caseId, q: rawQ });
    if (r.ok) {
      const arr = Array.isArray(r.nodes) ? r.nodes : [];
      serverMatch = new Set(arr.map(n => String(n.id)));
      const union = new Set();
      nodes.forEach(n => { if (isMatched(n)) union.add(n.id); });
      serverMatch = union;
      draw();
      setStatus('图谱搜索命中 ' + union.size + ' 个节点' + (arr.length && !union.size ? '（结果不在当前图谱中）' : ''), union.size ? 'ok' : '');
    } else {
      serverMatch = null;
      draw();
      const localN = nodes.filter(x => isMatched(x)).length;
      setStatus('后端搜索失败：' + (r.message || '未知错误') + ' · 已按本地标签高亮 ' + localN + ' 个节点', 'err');
    }
  };

  let ro = null;
  if (typeof ResizeObserver !== 'undefined') {
    ro = new ResizeObserver(() => { if (!disposed) resizeCanvas(); });
    ro.observe(viewEl);
  }
  window.addEventListener('resize', resizeCanvas);
  window.__kgCleanup = () => {
    disposed = true; seq++;
    try { if (ro) ro.disconnect(); } catch (e) {}
    window.removeEventListener('resize', resizeCanvas);
  };

  updateTabVisibility();
  loadGraph(false);
}

/* ---------- 智能体运行看板（真实接口 agent.tasks / suggestions / blackboard） ---------- */
const XAD_TASK_TONE = { SUCCEEDED: 'ok', RUNNING: 'violet', FAILED: 'danger', QUEUED: 'warn', CANCELED: 'danger', CANCELLED: 'danger' };
const XAD_TASK_LABEL = { SUCCEEDED: '已完成', RUNNING: '运行中', FAILED: '失败', QUEUED: '排队中', CANCELED: '已取消', CANCELLED: '已取消' };
let xAgentCaseCache = null;
let xAgentDashSeq = 0;
function xadEmpty(el, text) {
  el.innerHTML = '';
  const d = document.createElement('div');
  d.className = 'ad-empty'; d.textContent = text;
  el.appendChild(d);
}
function xadRenderTasks(res) {
  const el = document.getElementById('agentTaskList');
  const cnt = document.getElementById('agentTaskCount');
  if (!el) return;
  if (!res || !res.ok) {
    xadEmpty(el, '读取任务失败：' + ((res && res.message) || '后端未返回有效响应'));
    if (cnt) cnt.textContent = '—';
    return;
  }
  const arr = Array.isArray(res.tasks) ? res.tasks : (Array.isArray(res.items) ? res.items : []);
  if (cnt) cnt.textContent = '共 ' + arr.length + ' 条';
  el.innerHTML = '';
  if (!arr.length) { xadEmpty(el, '暂无任务记录'); return; }
  arr.forEach(t => {
    const item = document.createElement('div');
    item.className = 'ad-item';
    const head = document.createElement('div');
    head.className = 'ad-item-head';
    const st = String(t.status || '').toUpperCase();
    const badge = document.createElement('span');
    badge.className = 'badge ' + (XAD_TASK_TONE[st] || '');
    badge.textContent = XAD_TASK_LABEL[st] || '状态未知';
    head.appendChild(badge);
    const code = document.createElement('b');
    code.textContent = xagentCn(t.agent_code) || '智能体任务';
    head.appendChild(code);
    const time = document.createElement('span');
    time.className = 'ad-time';
    time.textContent = xfmtShortTime(t.created_at || '');
    head.appendChild(time);
    item.appendChild(head);
    const caseName = xcaseTitleOf(t.case_id);
    if (caseName) {
      const sub = document.createElement('div');
      sub.className = 'ad-sub';
      sub.textContent = '案件：' + caseName;
      item.appendChild(sub);
    }
    const out = document.createElement('div');
    out.className = 'ad-out';
    const text = xhumanizeText(String(t.output || t.error || '').trim(), 200);
    out.textContent = text || '（暂无输出）';
    if (text) out.title = text;
    item.appendChild(out);
    el.appendChild(item);
  });
}
function xadRenderSuggestions(res) {
  const el = document.getElementById('agentSugList');
  const cnt = document.getElementById('agentSugCount');
  if (!el) return;
  if (!res || !res.ok) {
    xadEmpty(el, '读取建议失败：' + ((res && res.message) || '后端未返回有效响应'));
    if (cnt) cnt.textContent = '—';
    return;
  }
  const arr = Array.isArray(res.suggestions) ? res.suggestions : (Array.isArray(res.items) ? res.items : []);
  if (cnt) cnt.textContent = '共 ' + arr.length + ' 条';
  el.innerHTML = '';
  if (!arr.length) { xadEmpty(el, '暂无智能体建议'); return; }
  arr.forEach(s => {
    const item = document.createElement('div');
    item.className = 'ad-item';
    const head = document.createElement('div');
    head.className = 'ad-item-head';
    const badge = document.createElement('span');
    badge.className = 'badge violet';
    badge.textContent = XSUG_TYPE_CN[String(s.type || '')] || '智能体建议';
    head.appendChild(badge);
    const cfRaw = Number(s.confidence);
    if (s.confidence !== undefined && s.confidence !== null && s.confidence !== '' && Number.isFinite(cfRaw)) {
      const conf = document.createElement('b');
      conf.textContent = '置信度 ' + Math.round((cfRaw <= 1 ? cfRaw * 100 : cfRaw)) + '%';
      head.appendChild(conf);
    }
    const tm = xfmtShortTime(s.created_at || '');
    if (tm) {
      const time = document.createElement('span');
      time.className = 'ad-time';
      time.textContent = tm;
      head.appendChild(time);
    }
    item.appendChild(head);
    const body = document.createElement('div');
    body.className = 'ad-out';
    const text = xhumanizeSuggestion(String(s.content || ''));
    body.textContent = text;
    if (text) body.title = text;
    item.appendChild(body);
    el.appendChild(item);
  });
}
function xadRenderBlackboard(res, caseId) {
  const el = document.getElementById('agentBbList');
  const cnt = document.getElementById('agentBbCount');
  if (!el) return;
  if (!caseId) {
    if (cnt) cnt.textContent = '需选择案件';
    xadEmpty(el, '共享黑板按案件存储：请在上方选择案件后查看（全部案件视图仅展示任务与建议）');
    return;
  }
  if (!res || !res.ok) {
    xadEmpty(el, '读取共享黑板失败：' + ((res && res.message) || '后端未返回有效响应'));
    if (cnt) cnt.textContent = '—';
    return;
  }
  const arr = Array.isArray(res.board) ? res.board : (Array.isArray(res.items) ? res.items : []);
  if (cnt) cnt.textContent = '共 ' + arr.length + ' 条';
  el.innerHTML = '';
  if (!arr.length) { xadEmpty(el, '该案件暂无共享黑板记录'); return; }
  arr.forEach((b, idx) => {
    const box = document.createElement('div');
    box.className = 'ad-bb';
    const head = document.createElement('button');
    head.type = 'button';
    head.className = 'ad-bb-head';
    const caret = document.createElement('span');
    caret.className = 'ad-caret'; caret.textContent = '▶';
    const name = document.createElement('b');
    name.textContent = xagentCn(b.agent_code) || ('智能体 ' + (idx + 1));
    const upd = document.createElement('span');
    upd.textContent = xfmtShortTime(b.updated_at || '');
    head.appendChild(caret); head.appendChild(name); head.appendChild(upd);
    const body = document.createElement('div');
    body.className = 'ad-bb-body';
    body.textContent = xhumanizeText(b.content || '', 1200) || '（暂无内容）';
    head.onclick = () => box.classList.toggle('open');
    box.appendChild(head); box.appendChild(body);
    el.appendChild(box);
  });
}
async function xadFillCases(sel) {
  if (!sel) return;
  if (!xAgentCaseCache) {
    try {
      const d = JSON.parse(await bridge.call('list', 'cases'));
      xAgentCaseCache = Array.isArray(d.rows) ? d.rows : [];
      xCaseTitleMapCache = xCaseTitleMapCache || {};
      xcaseMapPut(xCaseTitleMapCache, xAgentCaseCache);
    } catch (e) { xAgentCaseCache = []; }
  }
  const cur = sel.value;
  sel.innerHTML = '<option value="">全部案件（全局）</option>';
  xAgentCaseCache.forEach(c => {
    const op = document.createElement('option');
    op.value = c.id;
    op.textContent = (c.case_no ? c.case_no + ' ' : '') + (c.title || c.id);
    sel.appendChild(op);
  });
  if (cur) {
    const ok = Array.from(sel.options).some(o => o.value === cur);
    if (ok) sel.value = cur;
  }
}
async function xadRefreshDashboard(manual) {
  const panel = document.getElementById('agentDashboardPanel');
  if (!panel || panel.hidden) return;
  if (!xIsLoggedIn()) return;
  const sel = document.getElementById('agentDashCase');
  await xadFillCases(sel);
  await xensureCaseMap();
  const cid = sel ? (sel.value || '') : '';
  const my = ++xAgentDashSeq;
  const upd = document.getElementById('agentDashUpdated');
  if (manual && upd) upd.textContent = '刷新中…';
  const argsLimit = (cid ? { case_id: cid, limit: 20 } : { limit: 20 });
  const [tRes, sRes, bRes] = await Promise.all([
    xcomplianceAction('agent.tasks', argsLimit),
    xcomplianceAction('agent.suggestions', argsLimit),
    cid ? xcomplianceAction('agent.blackboard', { case_id: cid }) : Promise.resolve(null)
  ]);
  if (my !== xAgentDashSeq) return;
  const p2 = document.getElementById('agentDashboardPanel');
  if (!p2 || p2.hidden) return;
  xadRenderTasks(tRes);
  xadRenderSuggestions(sRes);
  xadRenderBlackboard(bRes, cid);
  const sub = document.getElementById('agentDashSub');
  const selTxt = (sel && sel.selectedIndex >= 0 && sel.options[sel.selectedIndex]) ? sel.options[sel.selectedIndex].textContent : '全部案件（全局）';
  if (sub) sub.textContent = selTxt + ' · 最近任务 / 智能体建议 / 共享黑板';
  if (upd) upd.textContent = '更新于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
  if (manual) toast('智能体运行看板已刷新');
}

/* ---------- 会议详情 · 审讯质控告警（真实接口 interrogation.qc / interrogation.qc.run） ---------- */
function xqcFmtTime(ms) {
  const n = Number(ms);
  if (!Number.isFinite(n) || n < 0) return '00:00';
  const total = Math.floor(n / 1000);
  const mm = String(Math.floor(total / 60)).padStart(2, '0');
  const ss = String(total % 60).padStart(2, '0');
  return mm + ':' + ss;
}
function xqcParseIds(v) {
  if (Array.isArray(v)) return v.map(x => String(x));
  if (typeof v === 'string') {
    const s = v.trim();
    if (!s) return [];
    try { const a = JSON.parse(s); if (Array.isArray(a)) return a.map(x => String(x)); } catch (e) {}
    return s.split(',').map(x => x.trim()).filter(Boolean);
  }
  return [];
}
function xqcComputeStats(alerts, stats) {
  const out = { total: 0, critical: 0, warn: 0, info: 0, requires_review: 0 };
  const s = (stats && typeof stats === 'object') ? stats : null;
  let used = false;
  if (s) {
    ['total', 'critical', 'warn', 'info', 'requires_review'].forEach(k => {
      const n = Number(s[k]);
      if (Number.isFinite(n)) { out[k] = n; used = true; }
    });
  }
  if (!used || out.total === 0 && alerts.length > 0) {
    out.total = 0; out.critical = 0; out.warn = 0; out.info = 0; out.requires_review = 0;
    alerts.forEach(a => {
      out.total++;
      const sev = String((a && a.severity) || '').toLowerCase();
      if (sev === 'critical') out.critical++;
      else if (sev === 'warn') out.warn++;
      else out.info++;
      if (a && a.requires_human_review) out.requires_review++;
    });
  }
  return out;
}
function xqcFieldFromDetail(detail, names) {
  const fields = Array.isArray(detail && detail.fields) ? detail.fields : [];
  for (const pair of fields) {
    if (!Array.isArray(pair)) continue;
    const k = String(pair[0] || '').trim();
    const v = String(pair[1] || '').trim();
    if (v && names.some(n => k.toLowerCase() === n.toLowerCase())) return v;
  }
  return '';
}
function xappendMeetingQcPanel(box, meetingId, detail) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media qc-panel';
  wrap.innerHTML =
    '<div class="mm-title">审讯质控告警</div>' +
    '<div class="cmp-row">' +
      '<button class="act" data-qc="run">重跑质控</button>' +
      '<span class="mm-status qc-status" style="margin-top:0"></span>' +
    '</div>' +
    '<div class="qc-stats"></div>' +
    '<div class="qc-list"></div>';
  box.appendChild(wrap);
  const st = wrap.querySelector('.qc-status');
  const statsEl = wrap.querySelector('.qc-stats');
  const listEl = wrap.querySelector('.qc-list');
  const btnRun = wrap.querySelector('[data-qc="run"]');
  const caseId = (detail && detail.case_id) ? String(detail.case_id)
    : xqcFieldFromDetail(detail, ['案件 ID', '案件ID', 'case_id']);
  let busy = false, seq = 0;
  function setStatus(text, cls) {
    st.textContent = text || '';
    st.className = 'mm-status qc-status' + (cls ? ' ' + cls : '');
  }
  function qcArgs() {
    const a = {};
    if (meetingId) a.meeting_id = meetingId;
    else if (caseId) a.case_id = caseId;
    return a;
  }
  function renderQc(r) {
    const alerts = Array.isArray(r.alerts) ? r.alerts.slice() : [];
    const stats = xqcComputeStats(alerts, r.stats);
    statsEl.innerHTML = '';
    const items = [
      ['total', '总计', stats.total, ''],
      ['critical', '严重', stats.critical, 'critical'],
      ['warn', '警告', stats.warn, 'warn'],
      ['info', '提示', stats.info, ''],
      ['review', '需人工复核', stats.requires_review, '']
    ];
    items.forEach(it => {
      const sp = document.createElement('span');
      sp.className = 'qc-stat' + (it[3] ? ' ' + it[3] : '');
      sp.appendChild(document.createTextNode(it[1]));
      const b = document.createElement('b');
      b.textContent = String(it[2]);
      sp.appendChild(b);
      statsEl.appendChild(sp);
    });
    listEl.innerHTML = '';
    if (!alerts.length) {
      const em = document.createElement('div');
      em.className = 'ap-empty';
      em.textContent = '未发现质控告警';
      listEl.appendChild(em);
    } else {
      alerts.forEach(a => {
        if (!a || typeof a !== 'object') return;
        const sev = String(a.severity || 'info').toLowerCase();
        const sevText = sev === 'critical' ? '严重' : sev === 'warn' ? '警告' : '提示';
        const tone = sev === 'critical' ? 'danger' : sev === 'warn' ? 'warn' : 'violet';
        const card = document.createElement('div');
        card.className = 'qc-alert ' + (sev === 'critical' ? 'critical' : sev === 'warn' ? 'warn' : '');
        const head = document.createElement('div');
        head.className = 'qc-alert-head';
        const badge = document.createElement('span');
        badge.className = 'badge ' + tone;
        badge.textContent = sevText;
        head.appendChild(badge);
        const name = document.createElement('b');
        name.textContent = a.title || a.rule_name || a.rule_id || '质控告警';
        head.appendChild(name);
        const rid = document.createElement('span');
        rid.className = 'qc-rule-id';
        rid.textContent = (a.rule_id || '') + (a.rule_name && a.title ? ' · ' + a.rule_name : '');
        head.appendChild(rid);
        const tm = document.createElement('span');
        tm.className = 'qc-time';
        tm.textContent = xqcFmtTime(a.time_ms);
        tm.title = 'time_ms=' + (a.time_ms === undefined ? '' : a.time_ms);
        head.appendChild(tm);
        if (a.requires_human_review) {
          const rv = document.createElement('span');
          rv.className = 'badge warn qc-review';
          rv.textContent = '需人工复核';
          head.appendChild(rv);
        }
        card.appendChild(head);
        const ids = xqcParseIds(a.utterance_ids);
        if (ids.length) {
          const idsEl = document.createElement('div');
          idsEl.className = 'qc-ids';
          ids.forEach(id => {
            const chip = document.createElement('span');
            chip.className = 'qc-id';
            chip.textContent = '转写 ' + id;
            idsEl.appendChild(chip);
          });
          card.appendChild(idsEl);
        }
        if (a.detail) {
          const dt = document.createElement('div');
          dt.className = 'qc-detail';
          dt.textContent = String(a.detail);
          card.appendChild(dt);
        }
        if (a.suggestion) {
          const sg = document.createElement('div');
          sg.className = 'qc-suggest';
          sg.textContent = '建议：' + String(a.suggestion);
          card.appendChild(sg);
        }
        const metaParts = [];
        if (a.source) metaParts.push('来源 ' + a.source);
        if (a.status) metaParts.push('状态 ' + a.status);
        if (a.created_at) metaParts.push(a.created_at);
        if (metaParts.length) {
          const meta = document.createElement('div');
          meta.className = 'qc-meta';
          meta.textContent = metaParts.join(' · ');
          card.appendChild(meta);
        }
        listEl.appendChild(card);
      });
    }
    const extra = [];
    extra.push('告警 ' + alerts.length + ' 条');
    if (r.generated_at) extra.push('生成于 ' + r.generated_at);
    setStatus(extra.join(' · '), 'ok');
  }
  async function fetchQc(run) {
    if (busy || !wrap.isConnected) return;
    busy = true;
    const my = ++seq;
    btnRun.disabled = true;
    setStatus(run ? '正在重跑质控规则…' : '正在读取质控告警…');
    let r = null;
    try { r = await xcomplianceAction(run ? 'interrogation.qc.run' : 'interrogation.qc', qcArgs()); }
    catch (e) { r = { ok: false, message: (e && e.message) || String(e) }; }
    if (my !== seq || !wrap.isConnected) { busy = false; return; }
    btnRun.disabled = false;
    if (!r || r.ok === false) {
      const msg = (r && (r.message || r.error)) || '后端未返回有效结果';
      setStatus((run ? '质控重跑失败：' : '质控告警读取失败：') + msg, 'err');
      toast((run ? '质控重跑失败：' : '质控告警读取失败：') + msg);
      busy = false;
      return;
    }
    if (run && !Array.isArray(r.alerts)) {
      busy = false;
      await fetchQc(false);
      return;
    }
    renderQc(r);
    busy = false;
    if (run) toast('质控已重跑');
  }
  btnRun.onclick = () => { fetchQc(true); };
  fetchQc(false);
}

/* ---------- 编排模块 · 评测回放平台（真实接口 eval.run） ---------- */
const XEVAL_METRIC_LABEL = {
  reviewRecall: '审查规则召回率', reviewFalsePositive: '审查规则误报率', caseScoreInRange: '案件评分命中区间',
  proposalExpectation: '提案期望匹配率', qcRuleMatch: '质控规则命中率', qcFalsePositive: '质控规则误报率',
  agentFindingMatch: '智能体发现匹配率', passRate: '整体通过率'
};
let xEvalLastResult = null;
let xEvalBusy = false;
function xevalFmtMetric(v) {
  if (v === null || v === undefined) return '—';
  const n = Number(v);
  if (!Number.isFinite(n)) return String(v);
  if (n >= 0 && n <= 1) return (n * 100).toFixed(1) + '%';
  return String(n);
}
function xevalMetricPct(v) {
  if (v === null || v === undefined) return null;
  const n = Number(v);
  if (!Number.isFinite(n)) return null;
  if (n >= 0 && n <= 1) return Math.max(0, Math.min(100, n * 100));
  if (n > 1 && n <= 100) return Math.max(0, Math.min(100, n));
  return null;
}
function xevalCaseFindingsText(findings) {
  if (findings === null || findings === undefined) return '';
  if (typeof findings === 'string') return findings;
  if (Array.isArray(findings)) {
    if (!findings.length) return '';
    return findings.map(f => {
      if (f === null || f === undefined) return '';
      if (typeof f === 'string') return f;
      if (typeof f === 'object') {
        const bits = [];
        if (f.check) bits.push(String(f.check));
        if (f.message) bits.push(String(f.message));
        if (f.expected !== undefined) bits.push('期望=' + (typeof f.expected === 'object' ? JSON.stringify(f.expected) : String(f.expected)));
        if (f.actual !== undefined) bits.push('实际=' + (typeof f.actual === 'object' ? JSON.stringify(f.actual) : String(f.actual)));
        if (bits.length) return '· ' + bits.join(' | ');
        try { return '· ' + JSON.stringify(f); } catch (e) { return '· ' + String(f); }
      }
      return String(f);
    }).filter(Boolean).join('\n');
  }
  if (typeof findings === 'object') {
    try { return JSON.stringify(findings, null, 2); } catch (e) { return String(findings); }
  }
  return String(findings);
}
function xevalRenderResult(r, targetBody) {
  const body = targetBody || document.getElementById('agentEvalBody');
  if (!body) return;
  body.innerHTML = '';
  if (!r || r.ok === false) {
    const em = document.createElement('div');
    em.className = 'mm-status cmp-status err';
    em.textContent = '评测运行失败：' + ((r && (r.message || r.error)) || '后端未返回有效报告');
    body.appendChild(em);
    return;
  }
  const total = Number(r.total) || 0;
  const passed = Number(r.passed) || 0;
  const failed = Number(r.failed) || 0;
  const skipped = Number(r.skipped) || 0;
  const sum = document.createElement('div');
  sum.className = 'ae-summary';
  [['总数', total, ''], ['通过', passed, 'ok'], ['失败', failed, failed > 0 ? 'danger' : ''], ['跳过', skipped, skipped > 0 ? 'warn' : '']].forEach(it => {
    const c = document.createElement('span');
    c.className = 'ae-counter' + (it[2] ? ' ' + it[2] : '');
    c.appendChild(document.createTextNode(it[0]));
    const b = document.createElement('b');
    b.textContent = String(it[1]);
    c.appendChild(b);
    sum.appendChild(c);
  });
  const xEvalModeCn = { full: '全量评测', golden: '黄金集评测', quick: '快速评测', offline: '离线评测', regress: '回归评测' };
  const modeCn = xEvalModeCn[String(r.mode || '')] || '';
  if (modeCn) {
    const m = document.createElement('span');
    m.className = 'ae-counter';
    m.appendChild(document.createTextNode('模式'));
    const b = document.createElement('b');
    b.textContent = modeCn;
    m.appendChild(b);
    sum.appendChild(m);
  }
  body.appendChild(sum);

  const metrics = (r.metrics && typeof r.metrics === 'object') ? r.metrics : {};
  const passMetric = metrics.passRate;
  const passPctRaw = xevalMetricPct(passMetric);
  let passPct = passPctRaw;
  if (passPct === null) {
    const denom = total - skipped;
    passPct = denom > 0 ? (passed / denom * 100) : null;
  }
  const rateWrap = document.createElement('div');
  rateWrap.className = 'ae-rate-wrap';
  const rateLab = document.createElement('span');
  rateLab.className = 'ae-rate-label';
  rateLab.textContent = '通过率';
  const rateBar = document.createElement('div');
  rateBar.className = 'ae-rate-bar';
  const rateFill = document.createElement('div');
  rateFill.className = 'ae-rate-fill' + (passPct !== null && passPct < 60 ? ' low' : '');
  rateFill.style.width = (passPct === null ? 0 : Math.max(0, Math.min(100, passPct))) + '%';
  rateBar.appendChild(rateFill);
  const rateVal = document.createElement('span');
  rateVal.className = 'ae-rate-val';
  rateVal.textContent = passPct === null ? '—' : passPct.toFixed(1) + '%';
  rateWrap.appendChild(rateLab); rateWrap.appendChild(rateBar); rateWrap.appendChild(rateVal);
  body.appendChild(rateWrap);

  const mSec = document.createElement('div');
  mSec.className = 'ae-sec';
  const mh = document.createElement('h3');
  mh.textContent = '关键指标';
  const mCount = document.createElement('span');
  mCount.textContent = Object.keys(metrics).length + ' 项';
  mh.appendChild(mCount);
  mSec.appendChild(mh);
  const mList = document.createElement('div');
  mList.className = 'ae-metrics';
  const mKeys = Object.keys(metrics);
  if (!mKeys.length) {
    const em = document.createElement('div');
    em.className = 'ap-empty';
    em.textContent = '后端未返回指标数据';
    mList.appendChild(em);
  } else {
    mKeys.forEach(k => {
      const v = metrics[k];
      const row = document.createElement('div');
      row.className = 'ae-metric';
      const nm = document.createElement('span');
      nm.className = 'ae-metric-name';
      nm.textContent = XEVAL_METRIC_LABEL[k] || '其他指标';
      const bar = document.createElement('div');
      bar.className = 'ae-metric-bar';
      const fill = document.createElement('div');
      fill.className = 'ae-metric-fill';
      const pct = xevalMetricPct(v);
      fill.style.width = (pct === null ? 0 : pct) + '%';
      bar.appendChild(fill);
      const val = document.createElement('span');
      val.className = 'ae-metric-val';
      val.textContent = xevalFmtMetric(v);
      row.appendChild(nm); row.appendChild(bar); row.appendChild(val);
      mList.appendChild(row);
    });
  }
  mSec.appendChild(mList);
  body.appendChild(mSec);

  const cases = Array.isArray(r.cases) ? r.cases : [];
  const failedCases = cases.filter(c => c && /^(fail|failed|error)$/i.test(String(c.status || '')));
  const cSec = document.createElement('div');
  cSec.className = 'ae-sec';
  const ch = document.createElement('h3');
  ch.textContent = '失败用例（' + failedCases.length + '）';
  const cCount = document.createElement('span');
  cCount.textContent = '共 ' + cases.length + ' 个用例';
  ch.appendChild(cCount);
  cSec.appendChild(ch);
  const cList = document.createElement('div');
  cList.className = 'ae-cases';
  if (!failedCases.length) {
    const em = document.createElement('div');
    em.className = 'ap-empty';
    em.textContent = cases.length ? '无失败用例' : '暂无评测用例明细';
    cList.appendChild(em);
  } else {
    failedCases.forEach((c, ci) => {
      const card = document.createElement('div');
      card.className = 'ae-case';
      const head = document.createElement('div');
      head.className = 'ae-case-head';
      const stb = document.createElement('span');
      stb.className = 'badge danger';
      stb.textContent = '未通过';
      head.appendChild(stb);
      const idb = document.createElement('b');
      idb.textContent = String(c.title || c.name || ('用例 ' + (ci + 1)));
      head.appendChild(idb);
      if (c.checks !== undefined) {
        const cat = document.createElement('span');
        cat.className = 'ae-case-cat';
        cat.textContent = '检查 ' + c.checks + ' 项';
        head.appendChild(cat);
      }
      card.appendChild(head);
      const ftxt = xhumanizeText(xevalCaseFindingsText(c.findings), 320);
      if (ftxt) {
        const fd = document.createElement('div');
        fd.className = 'ae-case-findings';
        fd.textContent = ftxt;
        card.appendChild(fd);
      }
      cList.appendChild(card);
    });
  }
  cSec.appendChild(cList);
  body.appendChild(cSec);
}
function xevalRestore() {
  if (xEvalLastResult) xevalRenderResult(xEvalLastResult, document.getElementById('agentEvalBody'));
}
async function xevalRun() {
  if (xEvalBusy) return;
  const btn = document.getElementById('agentEvalRun');
  const body = document.getElementById('agentEvalBody');
  const upd = document.getElementById('agentEvalUpdated');
  if (!body) return;
  xEvalBusy = true;
  if (btn) { btn.disabled = true; btn.textContent = '评测运行中…'; }
  if (upd) upd.textContent = '运行中…';
  body.innerHTML = '<div class="ap-empty">正在运行黄金集评测，可能需要数秒…</div>';
  let r = null;
  try { r = await xcomplianceAction('eval.run', {}); }
  catch (e) { r = { ok: false, message: (e && e.message) || String(e) }; }
  xEvalBusy = false;
  if (btn) { btn.disabled = false; btn.textContent = '运行黄金集评测'; }
  if (!r || r.ok === false) {
    xEvalLastResult = null;
    const msg = (r && (r.message || r.error)) || '后端未返回有效报告';
    if (upd) upd.textContent = '失败于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
    const errBody = document.getElementById('agentEvalBody');
    if (errBody) {
      errBody.innerHTML = '';
      const em = document.createElement('div');
      em.className = 'mm-status cmp-status err';
      em.textContent = '评测运行失败：' + msg;
      errBody.appendChild(em);
    }
    toast('评测运行失败：' + msg);
    return;
  }
  xEvalLastResult = r;
  xevalRenderResult(r, document.getElementById('agentEvalBody'));
  const sub = document.getElementById('agentEvalSub');
  if (sub) sub.textContent = '黄金集评测' + (r.mode ? ' · 模式 ' + r.mode : '') + (r.generated_at ? ' · 生成于 ' + r.generated_at : '');
  if (upd) upd.textContent = '完成于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
  toast('黄金集评测完成：通过 ' + (Number(r.passed) || 0) + ' / 失败 ' + (Number(r.failed) || 0));
}

/* ---------- 证据详情 · 电子取证解析（真实接口 forensics.*） ---------- */
const XFX_PLUGINS = [
  { id: '', name: '自动识别插件' },
  { id: 'apk', name: 'APK 安装包 (apk)' },
  { id: 'pcap', name: 'PCAP 流量包 (pcap)' },
  { id: 'evtx', name: 'Windows 事件日志 EVTX (evtx)' },
  { id: 'mobile', name: '移动设备备份 (mobile)' },
  { id: 'ufdr', name: 'UFDR 取证报告 (ufdr)' }
];
const XFX_STATUS_LABEL = {
  queued: '排队中', pending: '排队中', running: '解析中', processing: '解析中',
  done: '已完成', succeeded: '已完成', completed: '已完成', success: '已完成',
  failed: '失败', error: '失败', partial: '部分完成', canceled: '已取消', cancelled: '已取消'
};
function xfxExtractJob(r) {
  if (!r || typeof r !== 'object') return null;
  if (r.job && typeof r.job === 'object') return r.job;
  if (Array.isArray(r.jobs) && r.jobs.length) return r.jobs[0];
  if (r.job_id) return Object.assign({ id: r.job_id }, r);
  if (r.id !== undefined && r.id !== null && r.id !== '') {
    if (r.status || r.state || r.progress !== undefined || r.evidence_id || r.plugin_id) return r;
    return { id: r.id, status: r.status || r.state || '' };
  }
  return null;
}
function xfxStatusOf(job) {
  if (!job || typeof job !== 'object') return '';
  const j = (job.job && typeof job.job === 'object') ? job.job : job;
  return String(j.status || j.state || '').toLowerCase();
}
function xfxFmtProgress(p) {
  const n = Number(p);
  if (!Number.isFinite(n)) return String(p);
  if (n >= 0 && n <= 1) return Math.round(n * 100) + '%';
  return Math.round(n) + '%';
}
function xfxJobCounts(job, raw) {
  const out = {};
  const consume = (obj) => {
    if (!obj || typeof obj !== 'object') return;
    ['entity_count', 'entities_count', 'total_entities', 'entities_total', 'entity_total'].forEach(k => {
      if (out.count === undefined && typeof obj[k] === 'number') out.count = obj[k];
    });
    ['counts', 'stats', 'summary'].forEach(k => {
      if (obj[k] && typeof obj[k] === 'object') {
        const c = obj[k];
        if (out.count === undefined) {
          ['entities', 'entity_count', 'entity_total', 'total'].forEach(kk => {
            if (out.count === undefined && typeof c[kk] === 'number') out.count = c[kk];
          });
        }
        if (!out.byType && c.by_type && typeof c.by_type === 'object') out.byType = c.by_type;
        if (!out.byType && c.types && typeof c.types === 'object') out.byType = c.types;
      }
    });
    if (!out.byType && obj.by_type && typeof obj.by_type === 'object') out.byType = obj.by_type;
  };
  consume(job);
  if (job && typeof job === 'object') consume(job.result);
  consume(raw);
  return out;
}
function xappendForensicsPanel(box, evidenceId, detail) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media fx-panel';
  const optsHtml = XFX_PLUGINS.map(p => '<option value="' + p.id + '">' + p.name + '</option>').join('');
  wrap.innerHTML = '<div class="mm-title">电子取证解析（APK / PCAP / EVTX / 移动备份 / UFDR）</div>' +
    '<div class="fx-row">' +
      '<select class="fx-plugin" title="解析插件">' + optsHtml + '</select>' +
      '<input class="cmp-path fx-path" placeholder="本地证据文件绝对路径（可选；留空则按 evidence_id 关联）" spellcheck="false">' +
      '<button class="act fx-run">解析（自动识别插件）</button>' +
    '</div>' +
    '<div class="mm-status fx-status">尚未提交取证解析任务。</div>' +
    '<div class="fx-job" hidden></div>' +
    '<div class="fx-entities"></div>' +
    '<div class="fx-more" hidden><button class="act fx-more-btn">加载更多实体</button></div>';
  box.appendChild(wrap);
  const sel = wrap.querySelector('.fx-plugin');
  const pathInp = wrap.querySelector('.fx-path');
  const runBtn = wrap.querySelector('.fx-run');
  const st = wrap.querySelector('.fx-status');
  const jobEl = wrap.querySelector('.fx-job');
  const entEl = wrap.querySelector('.fx-entities');
  const moreWrap = wrap.querySelector('.fx-more');
  const moreBtn = wrap.querySelector('.fx-more-btn');
  const FX_LIMIT = 20;
  let disposed = false, timer = null, pollSeq = 0, busy = false;
  let caseId = '';
  let currentJob = null, jobId = '';
  let entities = [], entTotal = null, entBusy = false, lastPageFull = false;

  function cleanup() {
    disposed = true;
    pollSeq++;
    if (timer) { clearTimeout(timer); timer = null; }
  }
  xregisterDetailCleanup(cleanup);

  function setStatus(text, cls) {
    if (disposed) return;
    st.textContent = text || '';
    st.className = 'mm-status fx-status' + (cls ? ' ' + cls : '');
  }
  function clearTimer() { if (timer) { clearTimeout(timer); timer = null; } }
  function pickCaseId(d) {
    if (d && d.case_id) return String(d.case_id);
    return xqcFieldFromDetail(d, ['案件 ID', '案件ID', 'case_id', '所属案件ID']);
  }
  async function resolveCaseId() {
    caseId = pickCaseId(detail);
    if (!caseId && !disposed) {
      try {
        const j = await xevidenceDetailJson(evidenceId);
        if (!disposed && j && j.case_id) caseId = String(j.case_id);
      } catch (e) {}
    }
    if (!caseId && !disposed) {
      try {
        const row = (Array.isArray(currentRows) ? currentRows : []).find(r => r && String(r.id) === String(evidenceId));
        const caseNo = row && row.case_no ? String(row.case_no) : '';
        if (caseNo) {
          let d = null;
          try { d = JSON.parse(await bridge.call('list', 'cases')); } catch (e) { d = null; }
          const cr = (d && Array.isArray(d.rows)) ? d.rows : [];
          const hit = cr.find(c => c && String(c.case_no || '') === caseNo);
          if (hit && hit.id) caseId = String(hit.id);
        }
      } catch (e) {}
    }
  }
  async function loadPlugins() {
    try {
      const r = await xcomplianceAction('forensics.plugins', {});
      if (disposed) return;
      if (r && r.ok !== false && Array.isArray(r.plugins) && r.plugins.length) {
        const cur = sel.value;
        sel.innerHTML = '';
        const auto = document.createElement('option');
        auto.value = ''; auto.textContent = '自动识别插件';
        sel.appendChild(auto);
        r.plugins.forEach(p => {
          const o = document.createElement('option');
          if (typeof p === 'string') { o.value = p; o.textContent = p; }
          else if (p && typeof p === 'object') {
            o.value = String(p.id || p.plugin_id || p.code || '');
            o.textContent = String(p.name || p.label || p.id || p.plugin_id || p.code || '');
          }
          if (o.value) sel.appendChild(o);
        });
        if (cur) { try { sel.value = cur; } catch (e) {} }
      }
    } catch (e) {}
  }
  function renderJob(job, raw) {
    if (disposed) return;
    const j = (job && typeof job === 'object') ? job : {};
    const sRaw = xfxStatusOf(job);
    const lines = [];
    const jid = j.id || jobId;
    if (jid) lines.push('任务 ID：' + jid);
    lines.push('状态：' + (XFX_STATUS_LABEL[sRaw] || sRaw || '未知') + (sRaw ? '（' + sRaw + '）' : ''));
    const pg = (j.progress !== undefined && j.progress !== null) ? j.progress : (j.percent !== undefined ? j.percent : (raw && raw.progress));
    if (pg !== undefined && pg !== null && pg !== '') lines.push('进度：' + xfxFmtProgress(pg));
    const ec = j.error_code || (j.result && j.result.error_code) || (raw && raw.error_code);
    if (ec) lines.push('错误码：' + ec);
    const errMsg = j.error || j.message || ((raw && (raw.error || raw.message)) || '');
    if (errMsg) lines.push('错误信息：' + errMsg);
    const c = xfxJobCounts(j, raw);
    if (c.count !== undefined) lines.push('实体计数：' + c.count);
    if (c.byType && typeof c.byType === 'object') {
      const parts = Object.keys(c.byType).map(k => k + ' ' + c.byType[k]);
      if (parts.length) lines.push('按类型：' + parts.join(' · '));
    }
    jobEl.hidden = false;
    jobEl.textContent = lines.join('\n');
  }
  function renderEntities() {
    if (disposed) return;
    entEl.innerHTML = '';
    if (!entities.length) {
      if (currentJob) {
        const em = document.createElement('div');
        em.className = 'ap-empty';
        em.textContent = '未解析出实体';
        entEl.appendChild(em);
      }
      moreWrap.hidden = true;
      return;
    }
    entities.forEach(e => {
      if (!e || typeof e !== 'object') return;
      const item = document.createElement('div');
      item.className = 'fx-entity';
      const head = document.createElement('div');
      head.className = 'fx-entity-head';
      const tp = document.createElement('span');
      tp.className = 'fx-entity-type';
      tp.textContent = String(e.type || 'unknown');
      head.appendChild(tp);
      const lb = document.createElement('b');
      lb.textContent = String(e.label || e.name || e.value || '（无标签）');
      head.appendChild(lb);
      if (e.confidence !== undefined && e.confidence !== null && e.confidence !== '') {
        const cf = document.createElement('span');
        cf.className = 'fx-entity-conf';
        const cn = Number(e.confidence);
        cf.textContent = '置信度 ' + (Number.isFinite(cn) ? (cn >= 0 && cn <= 1 ? Math.round(cn * 100) + '%' : String(cn)) : String(e.confidence));
        head.appendChild(cf);
      }
      item.appendChild(head);
      const subs = [];
      if (e.source_file) subs.push('来源文件：' + e.source_file);
      if (e.locator) subs.push('定位：' + e.locator);
      if (subs.length) {
        const sub = document.createElement('div');
        sub.className = 'fx-entity-sub';
        sub.textContent = subs.join(' · ');
        item.appendChild(sub);
      }
      entEl.appendChild(item);
    });
    const hasMore = entTotal !== null ? entities.length < entTotal : lastPageFull;
    moreWrap.hidden = !hasMore;
  }
  async function loadEntities(reset) {
    if (disposed || entBusy) return;
    if (!caseId) {
      if (reset) {
        entities = []; entTotal = null; moreWrap.hidden = true;
        entEl.innerHTML = '';
        const em = document.createElement('div');
        em.className = 'ap-empty';
        em.textContent = '未获取到案件 ID（case_id），无法调用 forensics.entities 加载实体列表';
        entEl.appendChild(em);
      }
      return;
    }
    entBusy = true;
    const offset = reset ? 0 : entities.length;
    setStatus(reset ? '正在加载解析实体列表…' : '正在加载更多实体…');
    let r = null;
    try { r = await xcomplianceAction('forensics.entities', { case_id: caseId, limit: FX_LIMIT, offset: offset }); }
    catch (e) { r = { ok: false, message: (e && e.message) || String(e) }; }
    if (disposed) { entBusy = false; return; }
    if (!r || r.ok === false) {
      entBusy = false;
      if (reset) {
        entities = []; entEl.innerHTML = '';
        const em = document.createElement('div');
        em.className = 'ap-empty';
        em.style.color = '#a32857';
        em.textContent = '实体列表加载失败：' + ((r && (r.message || r.error)) || '未知错误');
        entEl.appendChild(em);
        moreWrap.hidden = true;
      }
      setStatus('解析任务状态已获取，但实体列表加载失败：' + ((r && (r.message || r.error)) || '未知错误'), 'err');
      return;
    }
    const arr = Array.isArray(r.entities) ? r.entities : (Array.isArray(r.items) ? r.items : []);
    if (reset) entities = arr.slice(); else entities = entities.concat(arr);
    lastPageFull = arr.length >= FX_LIMIT;
    const tot = (r.total !== undefined && r.total !== null) ? Number(r.total) : ((r.count !== undefined && r.count !== null) ? Number(r.count) : NaN);
    if (Number.isFinite(tot)) entTotal = tot;
    else if (reset) entTotal = null;
    entBusy = false;
    renderEntities();
    setStatus('实体 ' + entities.length + (entTotal !== null ? ' / ' + entTotal : '') + ' 条');
  }
  function finishJob(job, raw) {
    if (disposed) return;
    const s = xfxStatusOf(job) || 'done';
    busy = false;
    runBtn.disabled = false;
    const ec = job.error_code || (job.result && job.result.error_code) || (raw && raw.error_code) || '';
    const emsg = job.error || job.message || (raw && (raw.error || raw.message)) || '';
    if (job.case_id) caseId = String(job.case_id);
    else if (raw && raw.case_id) caseId = String(raw.case_id);
    const jEnt = Array.isArray(job.entities) ? job.entities
      : (job.result && Array.isArray(job.result.entities) ? job.result.entities
      : (raw && Array.isArray(raw.entities) ? raw.entities : null));
    const partial = s === 'partial';
    if (partial) setStatus('解析部分完成' + (ec ? '（错误码 ' + ec + '）' : '') + (emsg ? '：' + emsg : ''), (ec || emsg) ? 'err' : 'ok');
    else setStatus('解析完成', 'ok');
    if (caseId) {
      loadEntities(true);
    } else if (jEnt) {
      entities = jEnt.slice(0, FX_LIMIT);
      lastPageFull = jEnt.length >= FX_LIMIT;
      entTotal = jEnt.length;
      currentJob = job;
      renderEntities();
      setStatus('解析' + (partial ? '部分' : '') + '完成 · 实体 ' + entities.length + ' 条（来自任务结果）', 'ok');
    } else {
      entities = []; entTotal = null; currentJob = job;
      renderEntities();
      const em = document.createElement('div');
      em.className = 'ap-empty';
      em.textContent = '解析' + (partial ? '部分' : '') + '完成，但未获取到 case_id，无法加载实体列表';
      entEl.appendChild(em);
      moreWrap.hidden = true;
    }
  }
  function failJob(job, raw) {
    busy = false;
    runBtn.disabled = false;
    const ec = (job && (job.error_code || (job.result && job.result.error_code))) || (raw && raw.error_code) || '';
    const emsg = (job && (job.error || job.message)) || (raw && (raw.error || raw.message)) || '';
    const bits = [];
    if (ec) bits.push('错误码 ' + ec);
    if (emsg) bits.push(emsg);
    setStatus('解析失败' + (bits.length ? '：' + bits.join(' · ') : ''), 'err');
  }
  function schedulePoll(id) {
    const my = ++pollSeq;
    let count = 0;
    const tick = async () => {
      if (disposed || my !== pollSeq) return;
      count++;
      let r = null;
      try { r = await xcomplianceAction('forensics.job', { id: id }); }
      catch (e) { r = { ok: false, message: (e && e.message) || String(e) }; }
      if (disposed || my !== pollSeq) return;
      if (!r || r.ok === false) {
        const msg = (r && (r.message || r.error)) || '未知错误';
        setStatus('查询解析任务失败：' + msg, 'err');
        busy = false; runBtn.disabled = false;
        return;
      }
      const job = xfxExtractJob(r) || r;
      currentJob = (job && typeof job === 'object') ? job : { id: id, status: '' };
      if (currentJob.case_id) caseId = String(currentJob.case_id);
      renderJob(currentJob, r);
      const s = xfxStatusOf(currentJob);
      if (s === 'done' || s === 'succeeded' || s === 'completed' || s === 'success' || s === 'partial') { finishJob(currentJob, r); return; }
      if (s === 'failed' || s === 'error' || s === 'canceled' || s === 'cancelled') { failJob(currentJob, r); return; }
      if (count >= 60) {
        setStatus('轮询超时（已轮询 60 次），最后状态：' + (s || '未知'), 'err');
        busy = false; runBtn.disabled = false;
        return;
      }
      setStatus('解析任务' + (XFX_STATUS_LABEL[s] || s || '处理中') + ' · 2 秒后继续查询（第 ' + count + ' 次）');
      timer = setTimeout(tick, 2000);
    };
    timer = setTimeout(tick, 2000);
  }
  runBtn.onclick = async () => {
    if (busy || disposed) return;
    busy = true;
    entBusy = false;
    pollSeq++;
    clearTimer();
    runBtn.disabled = true;
    entities = []; entTotal = null; lastPageFull = false; currentJob = null; jobId = '';
    entEl.innerHTML = ''; moreWrap.hidden = true; jobEl.hidden = true; jobEl.textContent = '';
    setStatus('正在提交取证解析任务…');
    const args = { evidence_id: evidenceId };
    if (caseId) args.case_id = caseId;
    const pathVal = pathInp.value.trim();
    if (pathVal) args.path = pathVal;
    const pv = sel.value;
    if (pv) args.plugin_id = pv;
    let r = null;
    try { r = await xcomplianceAction('forensics.parse', args); }
    catch (e) { r = { ok: false, message: (e && e.message) || String(e) }; }
    if (disposed) return;
    if (!r || r.ok === false) {
      const msg = (r && (r.message || r.error || r.error_code)) || '后端未返回有效结果';
      setStatus('取证解析提交失败：' + msg, 'err');
      toast('取证解析提交失败：' + msg);
      busy = false; runBtn.disabled = false;
      return;
    }
    if (r.case_id) caseId = String(r.case_id);
    const job = xfxExtractJob(r);
    if (!job) {
      const arr = Array.isArray(r.entities) ? r.entities : null;
      if (arr) {
        entities = arr.slice();
        lastPageFull = arr.length >= FX_LIMIT;
        entTotal = arr.length;
        currentJob = { id: '', status: 'done', entities: arr };
        renderEntities();
        setStatus('解析完成 · 实体 ' + entities.length + ' 条', 'ok');
        busy = false; runBtn.disabled = false;
        return;
      }
      setStatus('后端未返回任务 ID（响应缺少 job/id）', 'err');
      busy = false; runBtn.disabled = false;
      return;
    }
    currentJob = job;
    if (job.case_id) caseId = String(job.case_id);
    jobId = String(job.id || r.job_id || '');
    if (!jobId) {
      setStatus('后端未返回任务 ID（响应缺少 job.id）', 'err');
      busy = false; runBtn.disabled = false;
      return;
    }
    renderJob(job, r);
    const s = xfxStatusOf(job);
    if (s === 'done' || s === 'succeeded' || s === 'completed' || s === 'success' || s === 'partial') { finishJob(job, r); return; }
    if (s === 'failed' || s === 'error' || s === 'canceled' || s === 'cancelled') { failJob(job, r); return; }
    setStatus('解析任务已提交（' + jobId + '）· 状态：' + (XFX_STATUS_LABEL[s] || s || 'queued') + ' · 每 2 秒轮询');
    schedulePoll(jobId);
  };
  moreBtn.onclick = () => { loadEntities(false); };
  resolveCaseId();
  loadPlugins();
}

/* 审计详情哈希链增强：仅使用 detail 接口真实返回的字段（时间/操作人/动作/对象/对象ID/前哈希/本哈希/详情） */
function xappendAuditDetail(box, id, d) {
  const fields = Array.isArray(d && d.fields) ? d.fields : [];
  if (!fields.length) {
    const em = document.createElement('div');
    em.className = 'mm-status';
    em.textContent = '未读取到审计事件 #' + id + ' 的详情字段（后端未返回数据）。';
    box.appendChild(em);
    return;
  }
  const map = {};
  fields.forEach(pair => { if (Array.isArray(pair)) map[String(pair[0] || '')] = String(pair[1] == null ? '' : pair[1]); });
  const prev = map['前哈希'];
  const hash = map['本哈希'];
  if (prev === undefined && hash === undefined) return;
  const card = document.createElement('div');
  card.className = 'aud-detail-chain';
  const h = document.createElement('h4');
  h.textContent = 'SHA-256 哈希链 · 审计事件 #' + id;
  card.appendChild(h);
  function hashRow(label, value) {
    const row = document.createElement('div');
    row.className = 'aud-detail-hash';
    const sp = document.createElement('span');
    sp.textContent = label + (value === 'GENESIS' ? '（创世值 GENESIS）' : '');
    const code = document.createElement('code');
    code.textContent = value || '—';
    row.appendChild(sp); row.appendChild(code);
    return row;
  }
  if (prev !== undefined) card.appendChild(hashRow('前哈希 prev_hash', prev));
  const arrow = document.createElement('div');
  arrow.className = 'aud-detail-arrow';
  arrow.textContent = '↓';
  card.appendChild(arrow);
  if (hash !== undefined) card.appendChild(hashRow('本哈希 hash', hash));
  const note = document.createElement('div');
  note.className = 'aud-detail-hash';
  const nsp = document.createElement('span');
  nsp.textContent = '哈希输入：prev_hash|seq|actor|action|resource|resource_id|at|detail（SHA-256）；可在审计模块点击「校验哈希链」复验整链。';
  note.appendChild(nsp);
  card.appendChild(note);
  box.appendChild(card);
}

/* ---------- 案件详情 · 移动采集（闻简/便携端回传，真实接口 capture.*） ---------- */
const XCAP_KINDS = ['photo', 'document', 'portrait', 'vehicle', 'evidence', 'footprint', 'video', 'barcode', 'other'];
const XCAP_KIND_LABEL = {
  photo: '照片', document: '文档', portrait: '人像', vehicle: '车辆', evidence: '物证',
  footprint: '足迹', video: '视频', barcode: '条码', other: '其他'
};
const XCAP_CHECK_ITEMS = [
  { label: '方位照', aliases: ['方位', '方位照', 'azimuth', 'direction', 'bearing'] },
  { label: '概貌照', aliases: ['概貌', '概貌照', 'overview', 'scene', 'general'] },
  { label: '中心照', aliases: ['中心', '中心照', 'center', 'central'] },
  { label: '细目照', aliases: ['细目', '细目照', 'detail', 'closeup', 'close_up', 'macro'] }
];
function xcapEl(tag, cls, text) {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined && text !== null) e.textContent = String(text);
  return e;
}
function xcapParseObj(v) {
  if (v && typeof v === 'object' && !Array.isArray(v)) return v;
  if (typeof v === 'string' && v.trim()) {
    try { const o = JSON.parse(v); return (o && typeof o === 'object' && !Array.isArray(o)) ? o : {}; } catch (e) {}
  }
  return {};
}
function xcapFmtBytes(b) {
  const n = Number(b);
  if (!Number.isFinite(n) || n < 0) return '—';
  if (n === 0) return '0 B';
  if (n < 1024) return n + ' B';
  if (n < 1048576) return (n / 1024).toFixed(1) + ' KB';
  return (n / 1048576).toFixed(2) + ' MB';
}
function xcapFmtNum(v) {
  if (v === undefined || v === null || v === '') return '';
  const n = Number(v);
  if (!Number.isFinite(n)) return String(v);
  return Math.abs(n) >= 100 ? n.toFixed(1) : n.toFixed(3);
}
function xcapSourceText(src) {
  const s = String(src || '').trim();
  if (!s) return '';
  const low = s.toLowerCase();
  if (/wenjian|闻简|pda|portable|mobile|handheld/.test(low)) return '闻简';
  if (/desktop|pc|犀照桌面|桌面/.test(low)) return '桌面';
  return s;
}
function xcapTypeRaw(c) {
  const m = xcapParseObj(c && c.meta);
  return String((c && c.capture_type) || m.capture_type || (c && c.type) || '').trim();
}
function xcapTypeLabel(t) {
  const s = String(t || '').trim();
  if (!s) return '';
  const low = s.toLowerCase();
  for (const it of XCAP_CHECK_ITEMS) {
    if (it.aliases.some(a => low === a || low.includes(a))) return it.label;
  }
  return s;
}
function xcapCheckTruthy(v) {
  if (v === true) return true;
  if (v === false || v === null || v === undefined) return false;
  if (typeof v === 'number') return v > 0;
  if (typeof v === 'string') {
    const s = v.trim().toLowerCase();
    return !!s && !/^(0|false|no|none|null|未|无|否)$/.test(s);
  }
  if (typeof v === 'object') {
    if (v.done === true || v.ok === true || v.complete === true || v.completed === true) return true;
    if (Number(v.count) > 0 || Number(v.total) > 0) return true;
    if (v.count === 0 || v.total === 0) return false;
    return false;
  }
  return false;
}
function xcapChecklistState(summaryChecklist, captures) {
  const cl = xcapParseObj(summaryChecklist);
  const clKeys = Object.keys(cl);
  const list = Array.isArray(captures) ? captures : [];
  return XCAP_CHECK_ITEMS.map(item => {
    let done = false;
    let found = false;
    for (const k of clKeys) {
      const kl = k.toLowerCase();
      if (item.aliases.some(a => kl === a || kl.includes(a) || (a.length > 1 && a.includes(kl) && kl.length > 1))) {
        found = true;
        if (xcapCheckTruthy(cl[k])) done = true;
      }
    }
    if (!found) {
      done = list.some(c => {
        const raw = xcapTypeRaw(c).toLowerCase();
        if (!raw) return false;
        return item.aliases.some(a => raw === a || raw.includes(a));
      });
    }
    return { label: item.label, done };
  });
}
async function xcapOpenEvidence(evidenceCode, evidenceId) {
  const code = String(evidenceCode || '').trim();
  const eid = String(evidenceId || '').trim();
  const q = code || eid;
  const dl = document.getElementById('detailLayer');
  if (dl) dl.classList.remove('show');
  xzClearDetailCtx();
  try { if (typeof window.__kgCleanup === 'function') window.__kgCleanup(); } catch (e) {}
  window.__kgCleanup = null;
  xrunDetailCleanups();
  document.querySelectorAll('.rail-btn').forEach(x => x.classList.toggle('active', x.dataset.mod === '证据'));
  const pt = document.getElementById('pageTitle');
  if (pt) pt.innerHTML = '证据 <span class="tag">LOCAL DATA</span>';
  try { await xloadModule('evidence', '证据'); } catch (e) {}
  const search = document.getElementById('wsSearch');
  const tbl = document.querySelector('#wsTable tbody');
  function applyQuery(v) {
    if (!search) return 0;
    search.value = v;
    try { xapplyFilters(); } catch (e) {}
    return tbl ? tbl.querySelectorAll('tr').length : 0;
  }
  if (!q) {
    if (typeof toast === 'function') toast('已切换到证据模块');
    return;
  }
  let hits = applyQuery(q);
  if (!hits && code && eid && eid !== code) hits = applyQuery(eid);
  if (typeof toast === 'function') {
    toast(hits > 0
      ? ('已切换到证据模块并筛选 "' + q + '"，命中 ' + hits + ' 条')
      : ('已切换到证据模块，当前列表未匹配到 "' + q + '"（可尝试刷新证据列表）'));
  }
}
function xappendCapturePanel(box, caseId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media cap-panel';
  wrap.innerHTML =
    '<div class="cap-head">' +
      '<div class="mm-title">移动采集（闻简回传 · 闻简端扫描页现场照相/文档/标尺测量/视频等上传后显示在此）</div>' +
      '<button class="act cap-refresh-btn">刷新</button>' +
    '</div>' +
    '<div class="cap-stats"></div>' +
    '<div class="cap-filter cmp-row">' +
      '<select class="cap-kind-sel cap-select" title="按采集类型（kind）筛选">' +
        '<option value="">全部类型</option>' +
        XCAP_KINDS.map(k => '<option value="' + k + '">' + XCAP_KIND_LABEL[k] + '（' + k + '）</option>').join('') +
      '</select>' +
      '<input class="cap-type-inp cap-input" placeholder="按 capture_type（方位照/概貌/中心/细目等）文本过滤" spellcheck="false">' +
      '<span class="cap-count-hint mm-status" style="margin-top:0"></span>' +
    '</div>' +
    '<div class="mm-status cap-status" style="margin-top:0"></div>' +
    '<div class="capcard-grid"></div>';
  box.appendChild(wrap);

  const statsEl = wrap.querySelector('.cap-stats');
  const refreshBtn = wrap.querySelector('.cap-refresh-btn');
  const kindSel = wrap.querySelector('.cap-kind-sel');
  const typeInp = wrap.querySelector('.cap-type-inp');
  const countHint = wrap.querySelector('.cap-count-hint');
  const statusEl = wrap.querySelector('.cap-status');
  const gridEl = wrap.querySelector('.capcard-grid');

  let disposed = false, pollTimer = null, loadSeq = 0, loading = false;
  let captures = [];
  let summaryData = null, summaryErr = '';
  let listErr = '';
  let hasData = false, userEngaged = false;
  let lastRenderSig = '';
  const expandedIds = new Set();
  const previewMap = new Map(); // id -> { state:'ok'|'err', url, msg }

  function cleanup() {
    disposed = true;
    if (pollTimer) { clearInterval(pollTimer); pollTimer = null; }
    loadSeq++;
  }
  xregisterDetailCleanup(cleanup);

  function panelActive() {
    if (disposed) return false;
    if (!wrap.isConnected) return false;
    const dl = document.getElementById('detailLayer');
    if (!dl || !dl.classList.contains('show')) return false;
    if (document.visibilityState && document.visibilityState !== 'visible') return false;
    return true;
  }
  function setStatus(text, cls) {
    if (disposed) return;
    statusEl.textContent = text || '';
    statusEl.className = 'mm-status cap-status' + (cls ? ' ' + cls : '');
  }

  function getKindCounts() {
    if (summaryData && summaryData.by_kind && typeof summaryData.by_kind === 'object') {
      const o = {};
      Object.keys(summaryData.by_kind).forEach(k => {
        const n = Number(summaryData.by_kind[k]);
        if (Number.isFinite(n)) o[k] = n;
      });
      if (Object.keys(o).length) return o;
    }
    const o = {};
    captures.forEach(c => {
      const k = String((c && c.kind) || 'other').trim() || 'other';
      o[k] = (o[k] || 0) + (c && c.count !== undefined && Number.isFinite(Number(c.count)) ? Number(c.count) : 1);
    });
    return o;
  }
  function getTypeCounts() {
    if (summaryData && summaryData.by_capture_type && typeof summaryData.by_capture_type === 'object') {
      const o = {};
      Object.keys(summaryData.by_capture_type).forEach(k => {
        const n = Number(summaryData.by_capture_type[k]);
        if (Number.isFinite(n)) {
          const label = xcapTypeLabel(k) || k;
          o[label] = (o[label] || 0) + n;
        }
      });
      if (Object.keys(o).length) return o;
    }
    const o = {};
    captures.forEach(c => {
      const t = xcapTypeLabel(xcapTypeRaw(c)) || '未标注';
      o[t] = (o[t] || 0) + 1;
    });
    return o;
  }

  function renderStats() {
    if (disposed) return;
    statsEl.innerHTML = '';
    const total = (summaryData && Number.isFinite(Number(summaryData.total)))
      ? Number(summaryData.total)
      : captures.length;
    // 总条数
    const cardTotal = xcapEl('div', 'cap-stat');
    cardTotal.appendChild(xcapEl('div', 'cap-stat-title', '总条数'));
    cardTotal.appendChild(xcapEl('div', 'cap-stat-val', String(total)));
    statsEl.appendChild(cardTotal);
    // 按 kind
    const cardKind = xcapEl('div', 'cap-stat');
    cardKind.appendChild(xcapEl('div', 'cap-stat-title', '按 kind 计数'));
    const kindWrap = xcapEl('div', 'cap-chips');
    const kc = getKindCounts();
    const kKeys = Object.keys(kc);
    if (!kKeys.length) kindWrap.appendChild(xcapEl('span', 'cap-chip', '暂无'));
    else kKeys.forEach(k => kindWrap.appendChild(xcapEl('span', 'cap-chip', (XCAP_KIND_LABEL[k] || k) + ' ' + kc[k])));
    cardKind.appendChild(kindWrap);
    statsEl.appendChild(cardKind);
    // 按 capture_type
    const cardType = xcapEl('div', 'cap-stat');
    cardType.appendChild(xcapEl('div', 'cap-stat-title', '按方位/类型计数'));
    const typeWrap = xcapEl('div', 'cap-chips');
    const tc = getTypeCounts();
    const tKeys = Object.keys(tc);
    if (!tKeys.length) typeWrap.appendChild(xcapEl('span', 'cap-chip', '暂无'));
    else tKeys.forEach(k => typeWrap.appendChild(xcapEl('span', 'cap-chip', k + ' ' + tc[k])));
    cardType.appendChild(typeWrap);
    statsEl.appendChild(cardType);
    // 检查表（4 项常见现场照相）
    const cardCheck = xcapEl('div', 'cap-stat');
    cardCheck.appendChild(xcapEl('div', 'cap-stat-title', '现场照相检查表（4 项）'));
    const checkState = xcapChecklistState(summaryData ? summaryData.checklist : null, captures);
    const doneCnt = checkState.filter(x => x.done).length;
    const prog = xcapEl('div', 'cap-prog');
    const fill = xcapEl('div', 'cap-prog-fill');
    fill.style.width = Math.round(doneCnt / checkState.length * 100) + '%';
    prog.appendChild(fill);
    cardCheck.appendChild(prog);
    const grid = xcapEl('div', 'cap-check-grid');
    checkState.forEach(x => grid.appendChild(xcapEl('span', 'cap-check-item' + (x.done ? ' done' : ''), (x.done ? '✓ ' : '○ ') + x.label)));
    cardCheck.appendChild(grid);
    cardCheck.appendChild(xcapEl('div', 'cap-stat-title', '完成度 ' + doneCnt + ' / ' + checkState.length));
    statsEl.appendChild(cardCheck);
  }

  function getFiltered() {
    const kind = kindSel ? kindSel.value : '';
    const tq = typeInp ? typeInp.value.trim().toLowerCase() : '';
    return captures.filter(c => {
      if (!c || typeof c !== 'object') return false;
      if (kind && String(c.kind || '') !== kind) return false;
      if (tq) {
        const t = String(xcapTypeRaw(c) || '').toLowerCase();
        const tl = xcapTypeLabel(xcapTypeRaw(c)).toLowerCase();
        if (!t.includes(tq) && !tl.includes(tq)) return false;
      }
      return true;
    });
  }

  async function loadPreview(item, thumbEl, btn, msgEl, imgEl) {
    if (disposed) return;
    const id = String(item.id || '');
    if (!id) { msgEl.textContent = '无记录 ID，无法预览'; msgEl.hidden = false; return; }
    userEngaged = true;
    const cached = previewMap.get(id);
    if (cached && cached.state === 'ok') {
      imgEl.src = cached.url; imgEl.hidden = false; thumbEl.classList.add('has-img');
      btn.hidden = true; msgEl.hidden = true;
      return;
    }
    btn.disabled = true; btn.textContent = '加载中…'; msgEl.hidden = true;
    let r;
    try { r = await xcomplianceAction('capture.image', { id: item.id }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed) return;
    if (r && r.ok && r.base64) {
      const mime = r.mime || item.mime || 'image/jpeg';
      const url = 'data:' + mime + ';base64,' + r.base64;
      previewMap.set(id, { state: 'ok', url: url });
      imgEl.src = url; imgEl.hidden = false;
      thumbEl.classList.add('has-img');
      btn.hidden = true; msgEl.hidden = true;
      btn.disabled = false; btn.textContent = '加载预览';
      return;
    }
    const m = (r && (r.message || r.error)) || '';
    const isLarge = /过大|太大|too\s*large|exceed|limit|8\s*MB/i.test(String(m));
    const msg = (isLarge ? '文件过大，无法在线预览' : '无预览') + (m ? '：' + m : '');
    previewMap.set(id, { state: 'err', msg: msg });
    btn.disabled = false; btn.textContent = '重试预览';
    msgEl.textContent = msg; msgEl.hidden = false;
  }

  function renderDetail(item, detailEl) {
    detailEl.innerHTML = '';
    const meta = xcapParseObj(item.meta);
    const kind = String(item.kind || 'other');
    const capType = xcapTypeLabel(xcapTypeRaw(item) || '');
    const source = xcapSourceText(meta.source || item.source);

    // ---- META 关键信息 ----
    const kvWrap = xcapEl('div', 'cap-sec');
    kvWrap.appendChild(xcapEl('h4', null, 'META 关键信息'));
    const kv = xcapEl('div', 'cap-kv');
    let kvCount = 0;
    function addKv(k, v) {
      if (v === undefined || v === null || v === '') return;
      kv.appendChild(xcapEl('div', 'k', k));
      const val = xcapEl('div', null, String(v));
      kv.appendChild(val);
      kvCount++;
    }
    addKv('采集类型', kind + (XCAP_KIND_LABEL[kind] ? '（' + XCAP_KIND_LABEL[kind] + '）' : ''));
    if (capType) addKv('类别 capture_type', capType);
    if (source) addKv('来源', source);
    // GPS
    const gps = meta.gps !== undefined ? meta.gps : meta.GPS;
    if (gps && typeof gps === 'object') {
      const lat = gps.lat !== undefined ? gps.lat : (gps.latitude !== undefined ? gps.latitude : gps.lat_deg);
      const lng = gps.lng !== undefined ? gps.lng : (gps.lon !== undefined ? gps.lon : (gps.longitude !== undefined ? gps.longitude : gps.lon_deg));
      const acc = gps.accuracy !== undefined ? gps.accuracy : (gps.acc !== undefined ? gps.acc : gps.acc_m);
      if (lat !== undefined || lng !== undefined) {
        addKv('GPS 经纬度', (lng !== undefined ? '经度 ' + lng : '经度 —') + ' · ' + (lat !== undefined ? '纬度 ' + lat : '纬度 —'));
      }
      if (acc !== undefined && acc !== null && acc !== '') addKv('GPS 精度', acc + (/m|米/.test(String(acc)) ? '' : ' m'));
    } else if (gps && String(gps).trim()) {
      addKv('GPS', String(gps));
    } else if (meta.lat !== undefined || meta.lng !== undefined || meta.latitude !== undefined || meta.longitude !== undefined) {
      const lat = meta.lat !== undefined ? meta.lat : meta.latitude;
      const lng = meta.lng !== undefined ? meta.lng : meta.longitude;
      addKv('GPS 经纬度', (lng !== undefined ? '经度 ' + lng : '经度 —') + ' · ' + (lat !== undefined ? '纬度 ' + lat : '纬度 —'));
      if (meta.gps_accuracy !== undefined) addKv('GPS 精度', meta.gps_accuracy);
    }
    // 朝向 azimuth
    let azimuth = meta.azimuth;
    if (azimuth === undefined && meta.orientation && typeof meta.orientation === 'object') azimuth = meta.orientation.azimuth;
    if (azimuth === undefined && meta.orientation && typeof meta.orientation === 'string') {
      const m = meta.orientation.match(/-?\d+(?:\.\d+)?/);
      if (m) azimuth = Number(m[0]);
    }
    if (azimuth !== undefined && azimuth !== null && azimuth !== '') {
      const n = Number(azimuth);
      addKv('朝向 azimuth', Number.isFinite(n) ? (n.toFixed(1) + '°') : String(azimuth));
    } else if (typeof meta.orientation === 'string' && meta.orientation.trim()) {
      addKv('朝向', meta.orientation);
    }
    // 亮度 / 清晰度
    if (meta.brightness !== undefined && meta.brightness !== null && meta.brightness !== '') addKv('亮度 brightness', xcapFmtNum(meta.brightness));
    if (meta.sharpness !== undefined && meta.sharpness !== null && meta.sharpness !== '') addKv('清晰度 sharpness', xcapFmtNum(meta.sharpness));
    if (meta.width !== undefined || meta.height !== undefined) {
      addKv('尺寸', (meta.width !== undefined ? meta.width : '—') + ' × ' + (meta.height !== undefined ? meta.height : '—'));
    }
    if (meta.device) addKv('设备', typeof meta.device === 'object' ? JSON.stringify(meta.device) : meta.device);
    const wmText = meta.watermark_text !== undefined ? meta.watermark_text : meta.watermark;
    if (wmText) addKv('watermark_text', wmText);
    if (item.mime) addKv('MIME', item.mime);
    if (item.size !== undefined) addKv('文件大小', xcapFmtBytes(item.size));
    if (item.created_at) addKv('入库时间', item.created_at);
    if (meta.captured_at) addKv('采集时间', meta.captured_at);
    if (item.evidence_code) addKv('证据编号', item.evidence_code);
    if (item.evidence_id) addKv('证据 ID', item.evidence_id);
    if (!kvCount) addKv('meta', '（无）');
    kvWrap.appendChild(kv);
    detailEl.appendChild(kvWrap);

    // ---- 测量结果 ----
    let measured = meta.measured;
    if (!Array.isArray(measured)) measured = meta.measurements || meta.measure;
    if (Array.isArray(measured) && measured.length) {
      const sec = xcapEl('div', 'cap-sec');
      sec.appendChild(xcapEl('h4', null, '标尺测量结果（' + measured.length + ' 项）'));
      const tbl = xcapEl('table', 'cap-table');
      const thead = document.createElement('thead');
      const trh = document.createElement('tr');
      ['标签', '长度 (cm)', '备注'].forEach(h => trh.appendChild(xcapEl('th', null, h)));
      thead.appendChild(trh); tbl.appendChild(thead);
      const tbody = document.createElement('tbody');
      measured.forEach(m => {
        const tr = document.createElement('tr');
        if (m && typeof m === 'object') {
          tr.appendChild(xcapEl('td', null, m.label !== undefined ? m.label : (m.name || '—')));
          tr.appendChild(xcapEl('td', null, m.length_cm !== undefined ? m.length_cm : (m.length !== undefined ? m.length : '—')));
          tr.appendChild(xcapEl('td', null, m.note !== undefined ? m.note : ''));
        } else {
          tr.appendChild(xcapEl('td', null, String(m)));
          tr.appendChild(xcapEl('td', null, '—'));
          tr.appendChild(xcapEl('td', null, ''));
        }
        tbody.appendChild(tr);
      });
      tbl.appendChild(tbody);
      sec.appendChild(tbl);
      detailEl.appendChild(sec);
    }

    // ---- OCR 文本 ----
    const ocr = meta.ocr_text !== undefined ? meta.ocr_text : (meta.ocr !== undefined ? meta.ocr : '');
    if (ocr !== undefined && ocr !== null && String(ocr).trim()) {
      const sec = xcapEl('div', 'cap-sec');
      sec.appendChild(xcapEl('h4', null, 'OCR 文本'));
      const tools = xcapEl('div', 'cap-ocr-tools');
      const toggleBtn = xcapEl('button', 'act', '折叠/展开');
      const copyBtn = xcapEl('button', 'act', '复制 OCR 文本');
      tools.appendChild(toggleBtn); tools.appendChild(copyBtn);
      const pre = xcapEl('pre', 'cap-ocr', String(ocr));
      toggleBtn.onclick = (e) => { e.stopPropagation(); pre.hidden = !pre.hidden; };
      copyBtn.onclick = async (e) => {
        e.stopPropagation();
        const ok = await xscanCopyText(String(ocr));
        if (typeof toast === 'function') toast(ok ? 'OCR 文本已复制' : '复制失败，请手动选择复制');
      };
      sec.appendChild(tools);
      sec.appendChild(pre);
      detailEl.appendChild(sec);
    }

    // ---- 条码 / 水印 ----
    const barcode = meta.barcode_text !== undefined ? meta.barcode_text : (item.barcode_text !== undefined ? item.barcode_text : '');
    if (barcode !== undefined && barcode !== null && String(barcode).trim()) {
      const sec = xcapEl('div', 'cap-sec');
      sec.appendChild(xcapEl('h4', null, '条码文本'));
      const row = xcapEl('div', 'cap-kv');
      row.appendChild(xcapEl('div', 'k', 'barcode_text'));
      row.appendChild(xcapEl('div', null, String(barcode)));
      sec.appendChild(row);
      detailEl.appendChild(sec);
    }
    if (wmText) {
      const sec = xcapEl('div', 'cap-sec');
      sec.appendChild(xcapEl('h4', null, '水印'));
      const pre = xcapEl('pre', 'cap-ocr', typeof wmText === 'object' ? JSON.stringify(wmText) : String(wmText));
      sec.appendChild(pre);
      detailEl.appendChild(sec);
    }

    // ---- 操作 ----
    const acts = xcapEl('div', 'cap-detail-acts');
    const evBtn = xcapEl('button', 'act', '在证据模块查看');
    const hasEv = !!(item.evidence_code || item.evidence_id);
    if (!hasEv) {
      evBtn.disabled = true;
      evBtn.title = '该采集记录未关联证据编号';
    } else {
      evBtn.title = '切换到证据模块并按 ' + (item.evidence_code || item.evidence_id) + ' 过滤';
      evBtn.onclick = (e) => { e.stopPropagation(); xcapOpenEvidence(item.evidence_code, item.evidence_id); };
    }
    acts.appendChild(evBtn);
    const copyIdBtn = xcapEl('button', 'act', '复制记录 ID');
    copyIdBtn.onclick = async (e) => {
      e.stopPropagation();
      const ok = await xscanCopyText(String(item.id || ''));
      if (typeof toast === 'function') toast(ok ? '记录 ID 已复制' : '复制失败');
    };
    acts.appendChild(copyIdBtn);
    detailEl.appendChild(acts);
  }

  function renderList() {
    if (disposed) return;
    gridEl.innerHTML = '';
    const filtered = getFiltered();
    if (countHint) countHint.textContent = captures.length
      ? ('显示 ' + filtered.length + ' / 共 ' + captures.length + ' 条')
      : '';
    if (!captures.length) {
      if (listErr) {
        gridEl.appendChild(xcapEl('div', 'mm-status cap-err', listErr));
      } else {
        gridEl.appendChild(xcapEl('div', 'cap-empty', '暂无移动采集记录 · 闻简端扫描页现场照相/文档/标尺测量/视频等上传后显示在此'));
      }
      return;
    }
    if (!filtered.length) {
      gridEl.appendChild(xcapEl('div', 'cap-empty', '当前筛选条件下无匹配记录，可调整 kind 或 capture_type 过滤条件。'));
      return;
    }
    filtered.forEach(item => {
      if (!item || typeof item !== 'object') return;
      const id = String(item.id || '');
      const meta = xcapParseObj(item.meta);
      const kind = String(item.kind || 'other');
      const capType = xcapTypeLabel(xcapTypeRaw(item) || '');
      const source = xcapSourceText(meta.source || item.source);
      const isOpen = expandedIds.has(id);

      const card = xcapEl('div', 'cap-card' + (isOpen ? ' open' : ''));
      const top = xcapEl('div', 'cap-card-top');

      // ---- 缩略图区（懒加载） ----
      const thumb = xcapEl('div', 'cap-thumb');
      const img = document.createElement('img');
      img.alt = item.title ? String(item.title) : '采集预览';
      img.hidden = true;
      const prevBtn = xcapEl('button', 'act', '加载预览');
      const msgEl = xcapEl('div', 'cap-thumb-msg');
      msgEl.hidden = true;
      const cached = previewMap.get(id);
      if (cached && cached.state === 'ok') {
        img.src = cached.url; img.hidden = false;
        thumb.classList.add('has-img');
        prevBtn.hidden = true;
      } else {
        if (cached && cached.state === 'err') {
          msgEl.textContent = cached.msg; msgEl.hidden = false;
          prevBtn.textContent = '重试预览';
        }
        thumb.appendChild(prevBtn);
      }
      thumb.appendChild(img);
      if (!cached || cached.state !== 'ok') thumb.appendChild(msgEl);
      prevBtn.onclick = (e) => {
        e.stopPropagation();
        loadPreview(item, thumb, prevBtn, msgEl, img);
      };
      top.appendChild(thumb);

      // ---- 主信息区 ----
      const main = xcapEl('div', 'cap-card-main');
      main.appendChild(xcapEl('div', 'cap-card-title', item.title || ('采集记录 ' + (id ? id.slice(0, 8) : ''))));
      const badges = xcapEl('div', 'cap-card-badges');
      badges.appendChild(xcapEl('span', 'badge violet', (XCAP_KIND_LABEL[kind] || kind) + ' · ' + kind));
      if (capType) badges.appendChild(xcapEl('span', 'badge', capType));
      if (source) badges.appendChild(xcapEl('span', 'badge ' + (source === '闻简' ? 'ok' : ''), '来源：' + source));
      main.appendChild(badges);

      const metaLines = [];
      if (meta.captured_at || item.created_at) metaLines.push('时间 ' + (meta.captured_at || item.created_at));
      if (item.evidence_code) metaLines.push('证据编号 ' + item.evidence_code);
      if (item.size !== undefined && item.size !== null) metaLines.push('大小 ' + xcapFmtBytes(item.size));
      if (metaLines.length) main.appendChild(xcapEl('div', 'cap-card-meta', metaLines.join(' · ')));

      const sha = String(item.sha256 || '');
      if (sha) {
        const shaRow = xcapEl('div', 'cap-card-meta');
        const shaSpan = xcapEl('span', 'cap-sha', 'SHA256 ' + sha.slice(0, 16) + (sha.length > 16 ? '…' : ''));
        shaSpan.title = '完整 SHA256：' + sha + '（点击复制）';
        shaSpan.onclick = async (e) => {
          e.stopPropagation();
          const ok = await xscanCopyText(sha);
          if (typeof toast === 'function') toast(ok ? '完整 SHA256 已复制' : '复制失败，请手动选择复制');
        };
        shaRow.appendChild(shaSpan);
        main.appendChild(shaRow);
      }
      top.appendChild(main);
      card.appendChild(top);

      // ---- 展开详情 ----
      const detail = xcapEl('div', 'cap-detail');
      detail.hidden = !isOpen;
      let detailRendered = false;
      function ensureDetail() {
        if (!detailRendered) { renderDetail(item, detail); detailRendered = true; }
      }
      if (isOpen) ensureDetail();
      card.onclick = (e) => {
        if (e.target.closest('.cap-detail')) return;
        if (e.target.closest('button') || e.target.closest('img')) {
          if (e.target.closest('button')) return;
        }
        userEngaged = true;
        if (expandedIds.has(id)) {
          expandedIds.delete(id);
          detail.hidden = true;
          card.classList.remove('open');
        } else {
          expandedIds.add(id);
          ensureDetail();
          detail.hidden = false;
          card.classList.add('open');
        }
      };
      card.appendChild(detail);
      gridEl.appendChild(card);
    });
  }

  async function loadAll(silent) {
    if (disposed) return;
    if (loading) return;
    loading = true;
    const my = ++loadSeq;
    if (!silent) setStatus('正在加载移动采集数据（capture.list / capture.summary）…');
    let listRes, sumRes;
    try {
      const pair = await Promise.all([
        xcomplianceAction('capture.list', { case_id: String(caseId || ''), limit: 200 }),
        xcomplianceAction('capture.summary', { case_id: String(caseId || '') })
      ]);
      listRes = pair[0]; sumRes = pair[1];
    } catch (e) {
      listRes = { ok: false, message: String(e && e.message ? e.message : e) };
      sumRes = { ok: false, message: String(e && e.message ? e.message : e) };
    }
    if (disposed || my !== loadSeq) { loading = false; return; }
    loading = false;

    // 列表
    if (!listRes || listRes.ok === false) {
      const m = (listRes && (listRes.message || listRes.error)) || '未知错误';
      listErr = '加载移动采集记录失败：' + m;
      captures = [];
      hasData = false;
    } else {
      listErr = '';
      captures = Array.isArray(listRes.captures) ? listRes.captures
        : (Array.isArray(listRes.list) ? listRes.list
          : (Array.isArray(listRes.items) ? listRes.items : []));
      hasData = captures.length > 0;
    }
    // 汇总
    if (sumRes && sumRes.ok !== false) {
      summaryData = sumRes;
      summaryErr = '';
    } else {
      summaryData = null;
      summaryErr = (sumRes && (sumRes.message || sumRes.error)) || '统计接口未返回有效数据';
    }

    const sig = JSON.stringify({ c: captures, s: summaryData, le: listErr, se: summaryErr });
    if (!silent || sig !== lastRenderSig) {
      renderStats();
      renderList();
      lastRenderSig = sig;
    }

    const now = new Date();
    const ts = String(now.getHours()).padStart(2, '0') + ':' + String(now.getMinutes()).padStart(2, '0') + ':' + String(now.getSeconds()).padStart(2, '0');
    if (listErr) {
      setStatus(listErr, 'cap-err');
    } else {
      let txt = '已更新 ' + ts + ' · 共 ' + captures.length + ' 条';
      if (summaryErr) txt += ' · 统计接口异常：' + summaryErr + '（已根据列表本地统计）';
      setStatus(txt, summaryErr ? 'cap-err' : '');
    }
  }

  refreshBtn.onclick = () => { if (!loading) loadAll(false); };
  kindSel.onchange = () => { userEngaged = true; renderList(); };
  typeInp.oninput = () => { userEngaged = true; renderList(); };

  // 初始加载
  loadAll(false);

  // 每 5s 自动轮询：仅当面板可见、详情打开、页面可见，且已有数据或用户已展开/交互
  pollTimer = setInterval(() => {
    if (!panelActive()) return;
    if (!hasData && !userEngaged) return;
    loadAll(true);
  }, 5000);
}

/* ---------- 案件详情 · 采集会话与卷宗工作台（真实接口 capture.session/timeline/template/review/seal/dossier/package） ---------- */
function xappendCapturePlatformPanel(box, caseId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media cap-panel cp-panel';
  wrap.innerHTML =
    '<div class="cap-head">' +
      '<div class="mm-title">采集会话与卷宗工作台（会话/时间线 · 检查表模板 · OCR 人工复核 · 封签核对 · 卷宗与证据链包）</div>' +
    '</div>' +
    '<div class="cp-tabs">' +
      '<button class="cp-tab active" data-tab="session">会话与时间线</button>' +
      '<button class="cp-tab" data-tab="template">检查表模板</button>' +
      '<button class="cp-tab" data-tab="review">OCR 人工复核</button>' +
      '<button class="cp-tab" data-tab="seal">封签条码核对</button>' +
      '<button class="cp-tab" data-tab="dossier">卷宗与证据链包</button>' +
    '</div>' +
    '<div class="cp-panes">' +
      '<div class="cp-pane" data-pane="session">' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-title">采集会话</div>' +
          '<div class="cmp-row cp-row">' +
            '<input class="cap-input cp-inp cp-sess-title" placeholder="会话标题（可选）" spellcheck="false">' +
            '<button class="act cp-sess-create">创建会话</button>' +
            '<button class="act cp-sess-refresh">刷新会话</button>' +
          '</div>' +
          '<div class="mm-status cp-status cp-sess-create-status" style="margin-top:0"></div>' +
          '<div class="mm-status cp-status cp-sess-status" style="margin-top:0"></div>' +
          '<div class="cp-sess-list"></div>' +
          '<div class="cp-sess-detail" hidden></div>' +
        '</div>' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-head">' +
            '<div class="cp-sub-title">案件时间线</div>' +
            '<button class="act cp-tl-refresh">刷新时间线</button>' +
          '</div>' +
          '<div class="mm-status cp-status cp-tl-status" style="margin-top:0"></div>' +
          '<div class="cp-tl"></div>' +
        '</div>' +
      '</div>' +
      '<div class="cp-pane" data-pane="template" hidden>' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-head">' +
            '<div class="cp-sub-title">检查表模板管理</div>' +
            '<div class="cp-tpl-tools">' +
              '<button class="act cp-tpl-new">新建模板</button>' +
              '<button class="act cp-tpl-refresh">刷新模板</button>' +
            '</div>' +
          '</div>' +
          '<div class="mm-status cp-status cp-tpl-status" style="margin-top:0"></div>' +
          '<div class="cp-tpl-list"></div>' +
          '<div class="cp-tpl-form" hidden>' +
            '<div class="cp-form-title"></div>' +
            '<div class="cmp-row cp-row">' +
              '<input class="cap-input cp-inp cp-tpl-name" placeholder="模板名称" spellcheck="false">' +
            '</div>' +
            '<table class="cap-table cp-tpl-table">' +
              '<thead><tr><th>key</th><th>名称 name</th><th>目标 target</th><th>提示 hint</th><th>操作</th></tr></thead>' +
              '<tbody></tbody>' +
            '</table>' +
            '<div class="cp-row-acts">' +
              '<button class="act cp-tpl-addrow">添加检查项</button>' +
              '<button class="act cp-tpl-save">保存模板</button>' +
              '<button class="act cp-tpl-cancel">取消编辑</button>' +
            '</div>' +
            '<div class="mm-status cp-status cp-tpl-form-status" style="margin-top:0"></div>' +
            '<div class="cp-hint">保存后鸿蒙端（闻简）下次拉取模板时生效；未指定 case_id 的模板为全局模板。</div>' +
          '</div>' +
        '</div>' +
      '</div>' +
      '<div class="cp-pane" data-pane="review" hidden>' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-head">' +
            '<div class="cp-sub-title">OCR 人工复核队列</div>' +
            '<div class="cp-tpl-tools">' +
              '<select class="cap-select cp-rv-status-sel" title="按复核状态筛选">' +
                '<option value="">全部状态</option>' +
                '<option value="pending">待复核</option>' +
                '<option value="confirmed">已确认</option>' +
                '<option value="rejected">已拒绝</option>' +
              '</select>' +
              '<button class="act cp-rv-refresh">刷新队列</button>' +
            '</div>' +
          '</div>' +
          '<div class="mm-status cp-status cp-rv-status" style="margin-top:0"></div>' +
          '<div class="cp-rv-list"></div>' +
        '</div>' +
      '</div>' +
      '<div class="cp-pane" data-pane="seal" hidden>' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-title">封签 / 扣押条码核对</div>' +
          '<div class="cp-hint">每行输入或粘贴一个条码（封签码/扣押条码）。</div>' +
          '<textarea class="cp-ta cp-seal-codes" placeholder="每行一个条码，例如：&#10;SEAL-2026-0001&#10;SEAL-2026-0002" spellcheck="false"></textarea>' +
          '<div class="cmp-row cp-row">' +
            '<input class="cap-input cp-inp cp-seal-note" placeholder="备注（可选，随核对记录保存）" spellcheck="false">' +
            '<button class="act cp-seal-load">从采集记录载入条码</button>' +
            '<button class="act cp-seal-verify">核对</button>' +
          '</div>' +
          '<div class="mm-status cp-status cp-seal-status" style="margin-top:0"></div>' +
          '<div class="cp-seal-result" hidden></div>' +
        '</div>' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-head">' +
            '<div class="cp-sub-title">核对历史</div>' +
            '<button class="act cp-checks-refresh">刷新历史</button>' +
          '</div>' +
          '<div class="mm-status cp-status cp-checks-status" style="margin-top:0"></div>' +
          '<div class="cp-checks-list"></div>' +
        '</div>' +
      '</div>' +
      '<div class="cp-pane" data-pane="dossier" hidden>' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-title">照片卷宗</div>' +
          '<div class="cmp-row cp-row">' +
            '<input class="cap-input cp-inp cp-dossier-title" placeholder="卷宗标题（可选）" spellcheck="false">' +
            '<button class="act cp-dossier-gen">生成照片卷宗</button>' +
          '</div>' +
          '<div class="mm-status cp-status cp-dossier-status" style="margin-top:0"></div>' +
          '<div class="cp-dossier-result" hidden></div>' +
        '</div>' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-title">证据链导出包</div>' +
          '<div class="cmp-row cp-row">' +
            '<button class="act cp-pkg-export">导出证据链包</button>' +
          '</div>' +
          '<div class="mm-status cp-status cp-pkg-status" style="margin-top:0"></div>' +
          '<div class="cp-pkg-result" hidden></div>' +
        '</div>' +
        '<div class="cp-sub">' +
          '<div class="cp-sub-title">导出包校验</div>' +
          '<div class="cmp-row cp-row">' +
            '<input class="cap-input cp-inp cp-pkg-verify-path" placeholder="证据链包路径（导出后自动填入）" spellcheck="false">' +
            '<button class="act cp-pkg-verify">校验证据包</button>' +
          '</div>' +
          '<div class="mm-status cp-status cp-pkg-verify-status" style="margin-top:0"></div>' +
          '<div class="cp-pkg-verify-result" hidden></div>' +
        '</div>' +
      '</div>' +
    '</div>';
  box.appendChild(wrap);

  const tabs = Array.from(wrap.querySelectorAll('.cp-tab'));
  const panes = Array.from(wrap.querySelectorAll('.cp-pane'));

  // ---- 通用工具 ----
  let disposed = false, pollTimer = null;
  const seq = {
    sessions: 0, sessionDetail: 0, timeline: 0, templates: 0,
    review: 0, seal: 0, checks: 0, dossier: 0, pkgExport: 0, pkgVerify: 0
  };

  function panelActive() {
    if (disposed) return false;
    if (!wrap.isConnected) return false;
    const dl = document.getElementById('detailLayer');
    if (!dl || !dl.classList.contains('show')) return false;
    if (document.visibilityState && document.visibilityState !== 'visible') return false;
    return true;
  }
  function cpSetStatus(el, text, tone) {
    if (disposed || !el) return;
    el.textContent = text || '';
    el.classList.remove('cp-err', 'cp-ok');
    if (tone === 'err') el.classList.add('cp-err');
    else if (tone === 'ok') el.classList.add('cp-ok');
  }
  function cpErr(r, fb) {
    if (r && typeof r === 'object') {
      const m = r.message || r.error || r.msg || r.detail;
      if (m !== undefined && m !== null && String(m).trim()) {
        return typeof m === 'string' ? m : (function () { try { return JSON.stringify(m); } catch (e) { return String(m); } })();
      }
    }
    return fb || '未知错误';
  }
  function cpStr(v) {
    if (v === undefined || v === null) return '';
    if (typeof v === 'string') return v;
    if (typeof v === 'object') {
      try { return JSON.stringify(v); } catch (e) { return String(v); }
    }
    return String(v);
  }
  function cpDetailText(d) {
    if (d === undefined || d === null || d === '') return '';
    if (typeof d === 'string') return d;
    try { return JSON.stringify(d, null, 2); } catch (e) { return String(d); }
  }
  function cpParseArr(v) {
    if (Array.isArray(v)) return v;
    if (typeof v === 'string' && v.trim()) {
      const s = v.trim();
      if (s.charAt(0) === '[') {
        try { const o = JSON.parse(s); if (Array.isArray(o)) return o; } catch (e) {}
      }
      return s.split(/[\r\n,;，；]+/).map(x => x.trim()).filter(Boolean);
    }
    return [];
  }
  function cpTimeText(v) {
    if (v === undefined || v === null || v === '') return '—';
    const s = String(v).trim();
    if (/^\d{10,13}$/.test(s)) {
      let n = Number(s);
      if (s.length === 10) n *= 1000;
      const d = new Date(n);
      if (!isNaN(d.getTime())) {
        const p = x => String(x).padStart(2, '0');
        return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' ' +
          p(d.getHours()) + ':' + p(d.getMinutes()) + ':' + p(d.getSeconds());
      }
    }
    return s;
  }
  function cpNowText() {
    const d = new Date();
    const p = x => String(x).padStart(2, '0');
    return p(d.getHours()) + ':' + p(d.getMinutes()) + ':' + p(d.getSeconds());
  }
  function cpCopyBtn(getText, label, toastMsg) {
    const b = xcapEl('button', 'act', label || '复制');
    b.onclick = async (e) => {
      e.stopPropagation();
      const text = typeof getText === 'function' ? getText() : getText;
      const ok = await xscanCopyText(String(text == null ? '' : text));
      if (typeof toast === 'function') toast(ok ? (toastMsg || '已复制') : '复制失败，请手动选择复制');
    };
    return b;
  }
  function cpIdChip(id, label) {
    const s = String(id == null ? '' : id);
    const c = xcapEl('span', 'cp-idchip', (label ? label + ' ' : '') + (s || '—'));
    if (s) {
      c.title = '点击复制：' + s;
      c.onclick = async (e) => {
        e.stopPropagation();
        const ok = await xscanCopyText(s);
        if (typeof toast === 'function') toast(ok ? '已复制：' + s : '复制失败，请手动选择复制');
      };
    }
    return c;
  }
  function cpJsonPre(obj) {
    let s;
    if (obj === undefined || obj === null) s = '（无）';
    else if (typeof obj === 'string') s = obj || '（无）';
    else { try { s = JSON.stringify(obj, null, 2); } catch (e) { s = String(obj); } }
    if (s && s.length > 6000) s = s.slice(0, 6000) + '\n…（已截断）';
    return xcapEl('pre', 'cp-json', s);
  }
  function appendListBlock(parent, title, arr, cls) {
    const list = cpParseArr(arr);
    const block = xcapEl('div', 'cp-list-block ' + cls);
    block.appendChild(xcapEl('div', 'cp-list-block-title', title + '（' + list.length + '）'));
    if (!list.length) block.appendChild(xcapEl('div', 'cp-code-item', '（无）'));
    else list.forEach(v => {
      const t = cpStr(v);
      block.appendChild(xcapEl('div', 'cp-code-item', t === '' ? '（空）' : t));
    });
    parent.appendChild(block);
  }
  function appendResRow(parent, label, node) {
    const row = xcapEl('div', 'cp-res-row');
    row.appendChild(xcapEl('span', 'cp-res-label', label));
    row.appendChild(node);
    parent.appendChild(row);
    return row;
  }
  function appendPathRow(parent, label, path) {
    const row = xcapEl('div', 'cp-res-row');
    row.appendChild(xcapEl('span', 'cp-res-label', label));
    const p = xcapEl('span', 'cp-pathchip', path ? String(path) : '—');
    row.appendChild(p);
    if (path) row.appendChild(cpCopyBtn(() => path, '复制路径', '路径已复制'));
    parent.appendChild(row);
    return row;
  }
  function appendAnswer(parent, label, text, okTone) {
    const row = xcapEl('div', 'cp-res-row');
    row.appendChild(xcapEl('span', 'cp-res-label', label));
    row.appendChild(xcapEl('span', 'badge ' + (okTone ? 'ok' : ''), text));
    parent.appendChild(row);
    return row;
  }
  function cleanup() {
    disposed = true;
    if (pollTimer) { clearInterval(pollTimer); pollTimer = null; }
    Object.keys(seq).forEach(k => { seq[k]++; });
    sessionsLoading = false;
    timelineLoading = false;
    tplLoading = false;
    rvLoading = false;
    sealLoading = false;
    checksLoading = false;
    dossierBusy = false;
    pkgExportBusy = false;
    pkgVerifyBusy = false;
    createBusy = false;
  }
  xregisterDetailCleanup(cleanup);

  // ================= 1. 会话与时间线 =================
  const sessTitleInp = wrap.querySelector('.cp-sess-title');
  const sessCreateBtn = wrap.querySelector('.cp-sess-create');
  const sessRefreshBtn = wrap.querySelector('.cp-sess-refresh');
  const sessCreateStatus = wrap.querySelector('.cp-sess-create-status');
  const sessStatusEl = wrap.querySelector('.cp-sess-status');
  const sessListEl = wrap.querySelector('.cp-sess-list');
  const sessDetailEl = wrap.querySelector('.cp-sess-detail');
  const tlRefreshBtn = wrap.querySelector('.cp-tl-refresh');
  const tlStatusEl = wrap.querySelector('.cp-tl-status');
  const tlEl = wrap.querySelector('.cp-tl');

  let sessions = [];
  let sessionsLoading = false, createBusy = false, sessErr = '';
  let selectedSessionId = '';
  let timelineLoading = false;
  const expandedTlKeys = new Set();

  function cpSessionStatus(status) {
    const s = String(status || '').trim();
    const low = s.toLowerCase();
    if (!s || /^(open|active|running|ongoing)$/.test(low)) return { text: '进行中', cls: 'ok' };
    if (/^(closed|close|ended|done|finished)$/.test(low)) return { text: '已关闭', cls: '' };
    return { text: s, cls: '' };
  }
  function isSessionClosed(status) {
    return /^(closed|close|ended|done|finished)$/i.test(String(status || '').trim());
  }

  function renderSessions() {
    if (disposed) return;
    sessListEl.innerHTML = '';
    if (sessErr && !sessions.length) {
      sessListEl.appendChild(xcapEl('div', 'cp-empty cp-err', '加载会话失败：' + sessErr));
      return;
    }
    if (!sessions.length) {
      sessListEl.appendChild(xcapEl('div', 'cp-empty', '暂无采集会话 · 输入标题后点击「创建会话」新建'));
      return;
    }
    sessions.forEach(s => {
      if (!s || typeof s !== 'object') return;
      const id = String(s.id || '');
      const closed = isSessionClosed(s.status);
      const card = xcapEl('div', 'cp-sess-card' + (id && id === selectedSessionId ? ' active' : ''));
      const head = xcapEl('div', 'cp-sess-head');
      head.appendChild(xcapEl('div', 'cp-sess-name', s.title || ('会话 ' + (id ? id.slice(0, 8) : '未命名'))));
      const st = cpSessionStatus(s.status);
      head.appendChild(xcapEl('span', 'badge ' + st.cls, st.text));
      card.appendChild(head);
      const meta = xcapEl('div', 'cp-meta',
        '创建 ' + cpTimeText(s.created_at) + ' · 创建人 ' + (s.created_by || '—') +
        (s.closed_at ? ' · 关闭 ' + cpTimeText(s.closed_at) : ''));
      card.appendChild(meta);
      const idRow = xcapEl('div', 'cp-res-row');
      idRow.appendChild(cpIdChip(id, 'ID'));
      card.appendChild(idRow);
      const acts = xcapEl('div', 'cp-item-acts');
      const viewBtn = xcapEl('button', 'act', '查看');
      viewBtn.disabled = !id;
      viewBtn.onclick = () => {
        if (disposed || !id) return;
        selectedSessionId = id;
        renderSessions();
        loadSessionDetail(id, false);
      };
      const closeBtn = xcapEl('button', 'act danger', '关闭');
      closeBtn.disabled = !id || closed;
      closeBtn.onclick = () => closeSession(id, closeBtn);
      acts.appendChild(viewBtn);
      acts.appendChild(closeBtn);
      card.appendChild(acts);
      sessListEl.appendChild(card);
    });
  }

  async function loadSessions(silent) {
    if (disposed || sessionsLoading) return;
    sessionsLoading = true;
    const my = ++seq.sessions;
    if (!silent) cpSetStatus(sessStatusEl, '正在加载会话列表（capture.sessions）…');
    let r;
    try { r = await xcomplianceAction('capture.sessions', { case_id: String(caseId || '') }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.sessions) { sessionsLoading = false; return; }
    sessionsLoading = false;
    if (!r || r.ok === false) {
      sessErr = cpErr(r);
      if (!sessions.length) { sessions = []; renderSessions(); }
      cpSetStatus(sessStatusEl, '加载会话失败：' + sessErr, 'err');
      return;
    }
    sessErr = '';
    sessions = Array.isArray(r.sessions) ? r.sessions
      : (Array.isArray(r.items) ? r.items : (Array.isArray(r.list) ? r.list : []));
    renderSessions();
    cpSetStatus(sessStatusEl, '共 ' + sessions.length + ' 个会话' + (silent ? ' · 已更新' : ''));
  }

  async function createSession() {
    if (disposed || createBusy) return;
    createBusy = true;
    sessCreateBtn.disabled = true;
    const title = sessTitleInp.value.trim();
    const args = { case_id: String(caseId || '') };
    if (title) args.title = title;
    cpSetStatus(sessCreateStatus, '正在创建会话（capture.session.create）…');
    let r;
    try { r = await xcomplianceAction('capture.session.create', args); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed) return;
    createBusy = false;
    sessCreateBtn.disabled = false;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(sessCreateStatus, '创建会话失败：' + m, 'err');
      if (typeof toast === 'function') toast('创建会话失败：' + m);
      return;
    }
    const sid = String(r.session_id || (r.session && r.session.id) || '');
    cpSetStatus(sessCreateStatus, '会话已创建' + (r.title ? '：' + r.title : '') + (sid ? '（' + sid + '）' : ''), 'ok');
    sessTitleInp.value = '';
    if (typeof toast === 'function') toast('会话已创建');
    await loadSessions(true);
    if (disposed) return;
    if (sid) {
      selectedSessionId = sid;
      renderSessions();
      loadSessionDetail(sid, false);
    }
  }

  async function closeSession(id, btn) {
    if (disposed || !id) return;
    if (btn) btn.disabled = true;
    cpSetStatus(sessStatusEl, '正在关闭会话（capture.session.close）…');
    let r;
    try { r = await xcomplianceAction('capture.session.close', { id: String(id) }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed) return;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(sessStatusEl, '关闭会话失败：' + m, 'err');
      if (btn) btn.disabled = false;
      if (typeof toast === 'function') toast('关闭会话失败：' + m);
      return;
    }
    if (typeof toast === 'function') toast(r.message || '会话已关闭');
    cpSetStatus(sessStatusEl, r.message || '会话已关闭', 'ok');
    await loadSessions(true);
    if (disposed) return;
    if (selectedSessionId && String(selectedSessionId) === String(id)) loadSessionDetail(id, true);
  }

  function renderSessionDetail(data) {
    if (disposed) return;
    const r = data && typeof data === 'object' ? data : {};
    const sess = (r.session && typeof r.session === 'object') ? r.session : r;
    const caps = Array.isArray(r.captures) ? r.captures : (Array.isArray(r.list) ? r.list : []);
    const evs = Array.isArray(r.events) ? r.events : [];
    const id = String(sess.id || '');
    sessDetailEl.innerHTML = '';
    const head = xcapEl('div', 'cp-detail-head');
    head.appendChild(xcapEl('div', 'cp-detail-title', sess.title || ('会话 ' + (id ? id.slice(0, 8) : ''))));
    const st = cpSessionStatus(sess.status);
    head.appendChild(xcapEl('span', 'badge ' + st.cls, st.text));
    if (id) head.appendChild(cpIdChip(id, 'ID'));
    sessDetailEl.appendChild(head);
    const kv = xcapEl('div', 'cp-kv');
    const addKv = (k, v) => {
      if (v === undefined || v === null || v === '') return;
      kv.appendChild(xcapEl('div', 'k', k));
      kv.appendChild(xcapEl('div', null, String(v)));
    };
    addKv('会话 ID', id || '—');
    addKv('状态', sess.status || '—');
    addKv('创建人', sess.created_by || '—');
    addKv('创建时间', cpTimeText(sess.created_at));
    if (sess.closed_at) addKv('关闭时间', cpTimeText(sess.closed_at));
    sessDetailEl.appendChild(kv);

    // 采集列表
    const capSec = xcapEl('div', 'cp-sub-title', '会话内采集（' + caps.length + '）');
    sessDetailEl.appendChild(capSec);
    if (!caps.length) {
      sessDetailEl.appendChild(xcapEl('div', 'cp-empty', '该会话暂无采集记录'));
    } else {
      const list = xcapEl('div', 'cp-mini-list');
      caps.forEach(c => {
        if (!c || typeof c !== 'object') return;
        const it = xcapEl('div', 'cp-mini-item');
        const h = xcapEl('div', 'cp-mini-head');
        h.appendChild(xcapEl('div', 'cp-mini-title', c.title || ('采集 ' + String(c.id || '').slice(0, 8))));
        const kd = String(c.kind || 'other');
        h.appendChild(xcapEl('span', 'badge violet', (XCAP_KIND_LABEL[kd] || kd) + ' · ' + kd));
        const ct = xcapTypeLabel(xcapTypeRaw(c));
        if (ct) h.appendChild(xcapEl('span', 'badge', ct));
        h.appendChild(xcapEl('span', 'cp-mini-time', cpTimeText(c.created_at || (xcapParseObj(c.meta).captured_at))));
        it.appendChild(h);
        if (c.id) {
          const row = xcapEl('div', 'cp-res-row');
          row.appendChild(cpIdChip(c.id, 'ID'));
          it.appendChild(row);
        }
        list.appendChild(it);
      });
      sessDetailEl.appendChild(list);
    }

    // 事件列表
    const evSec = xcapEl('div', 'cp-sub-title', '会话事件（' + evs.length + '）');
    sessDetailEl.appendChild(evSec);
    if (!evs.length) {
      sessDetailEl.appendChild(xcapEl('div', 'cp-empty', '该会话暂无事件记录'));
    } else {
      const list = xcapEl('div', 'cp-mini-list');
      evs.forEach(ev => {
        if (!ev || typeof ev !== 'object') return;
        const it = xcapEl('div', 'cp-mini-item');
        const h = xcapEl('div', 'cp-mini-head');
        h.appendChild(xcapEl('div', 'cp-mini-title', ev.title || ev.kind || ev.event_type || '事件'));
        const k = String(ev.kind || ev.event_type || ev.type || '').trim();
        if (k) h.appendChild(xcapEl('span', 'badge', k));
        h.appendChild(xcapEl('span', 'cp-mini-time', cpTimeText(ev.time !== undefined ? ev.time : (ev.created_at || ev.at))));
        it.appendChild(h);
        if (ev.ref_id) {
          const row = xcapEl('div', 'cp-res-row');
          row.appendChild(cpIdChip(ev.ref_id, 'ref_id'));
          it.appendChild(row);
        }
        const det = cpDetailText(ev.detail);
        if (det) it.appendChild(xcapEl('pre', 'cp-json', det.length > 3000 ? det.slice(0, 3000) + '\n…' : det));
        list.appendChild(it);
      });
      sessDetailEl.appendChild(list);
    }
  }

  async function loadSessionDetail(id, silent) {
    if (disposed || !id) return;
    const my = ++seq.sessionDetail;
    sessDetailEl.hidden = false;
    if (!silent) {
      sessDetailEl.innerHTML = '';
      sessDetailEl.appendChild(xcapEl('div', 'cp-empty', '正在加载会话详情（capture.session）…'));
    }
    let r;
    try { r = await xcomplianceAction('capture.session', { id: String(id) }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.sessionDetail) return;
    if (!r || r.ok === false) {
      sessDetailEl.innerHTML = '';
      sessDetailEl.appendChild(xcapEl('div', 'cp-empty cp-err', '加载会话详情失败：' + cpErr(r)));
      return;
    }
    renderSessionDetail(r);
  }

  // 时间线
  function tlKindInfo(kind) {
    const k = String(kind || '').trim();
    if (k === 'capture') return { label: '采集', cls: 'violet' };
    if (k === 'event') return { label: '会话事件', cls: 'ok' };
    if (k === 'case_event') return { label: '案件事件', cls: 'warn' };
    if (!k) return { label: '记录', cls: '' };
    return { label: k, cls: '' };
  }
  function renderTimeline(items, errText) {
    if (disposed) return;
    tlEl.innerHTML = '';
    if (errText) {
      tlEl.appendChild(xcapEl('div', 'cp-empty cp-err', errText));
      return;
    }
    if (!items || !items.length) {
      tlEl.appendChild(xcapEl('div', 'cp-empty', '暂无时间线记录'));
      return;
    }
    items.forEach((it, idx) => {
      if (!it || typeof it !== 'object') return;
      const kind = String(it.kind || it.type || '').trim();
      const ki = tlKindInfo(kind);
      const item = xcapEl('div', 'cp-tl-item' + (kind ? ' k-' + kind.replace(/[^a-zA-Z0-9_]/g, '') : ''));
      const head = xcapEl('div', 'cp-tl-head');
      head.appendChild(xcapEl('span', 'badge ' + ki.cls, ki.label));
      head.appendChild(xcapEl('div', 'cp-tl-title', it.title || it.name || ('记录 ' + cpStr(it.id))));
      const time = it.time !== undefined ? it.time : (it.created_at !== undefined ? it.created_at : (it.at !== undefined ? it.at : it.ts));
      head.appendChild(xcapEl('span', 'cp-tl-time', cpTimeText(time)));
      item.appendChild(head);
      const ref = it.ref_id !== undefined && it.ref_id !== null && it.ref_id !== '' ? String(it.ref_id) : '';
      const detText = cpDetailText(it.detail);
      if (ref || detText) {
        const row = xcapEl('div', 'cp-res-row');
        if (ref) row.appendChild(cpIdChip(ref, 'ref_id'));
        if (detText) {
          const tlKey = String(it.id || '') || ('idx-' + idx + '|' + kind + '|' + cpStr(time) + '|' + cpStr(it.title || ''));
          const pre = xcapEl('pre', 'cp-tl-detail', detText);
          pre.hidden = !expandedTlKeys.has(tlKey);
          const tog = xcapEl('button', 'act cp-detail-toggle', pre.hidden ? '展开详情' : '收起详情');
          tog.onclick = (e) => {
            e.stopPropagation();
            pre.hidden = !pre.hidden;
            tog.textContent = pre.hidden ? '展开详情' : '收起详情';
            if (pre.hidden) expandedTlKeys.delete(tlKey);
            else expandedTlKeys.add(tlKey);
          };
          row.appendChild(tog);
          item.appendChild(row);
          item.appendChild(pre);
        } else {
          item.appendChild(row);
        }
      }
      tlEl.appendChild(item);
    });
  }
  async function loadTimeline(silent) {
    if (disposed || timelineLoading) return;
    timelineLoading = true;
    const my = ++seq.timeline;
    if (!silent) cpSetStatus(tlStatusEl, '正在加载时间线（capture.timeline）…');
    let r;
    try { r = await xcomplianceAction('capture.timeline', { case_id: String(caseId || ''), limit: 100 }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.timeline) { timelineLoading = false; return; }
    timelineLoading = false;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(tlStatusEl, '加载时间线失败：' + m, 'err');
      renderTimeline([], '时间线加载失败：' + m);
      return;
    }
    const items = Array.isArray(r.timeline) ? r.timeline
      : (Array.isArray(r.items) ? r.items : (Array.isArray(r.list) ? r.list : []));
    renderTimeline(items);
    cpSetStatus(tlStatusEl, '已更新 ' + cpNowText() + ' · 共 ' + items.length + ' 条' + (silent ? '（自动刷新）' : ''));
  }

  sessCreateBtn.onclick = () => createSession();
  sessRefreshBtn.onclick = () => { if (sessRefreshBtn.disabled) return; loadSessions(false); };
  tlRefreshBtn.onclick = () => { if (tlRefreshBtn.disabled) return; loadTimeline(false); };

  // ================= 2. 检查表模板 =================
  const tplNewBtn = wrap.querySelector('.cp-tpl-new');
  const tplRefreshBtn = wrap.querySelector('.cp-tpl-refresh');
  const tplStatusEl = wrap.querySelector('.cp-tpl-status');
  const tplListEl = wrap.querySelector('.cp-tpl-list');
  const tplFormEl = wrap.querySelector('.cp-tpl-form');
  const tplFormTitle = wrap.querySelector('.cp-form-title');
  const tplNameInp = wrap.querySelector('.cp-tpl-name');
  const tplTbody = wrap.querySelector('.cp-tpl-table tbody');
  const tplAddRowBtn = wrap.querySelector('.cp-tpl-addrow');
  const tplSaveBtn = wrap.querySelector('.cp-tpl-save');
  const tplCancelBtn = wrap.querySelector('.cp-tpl-cancel');
  const tplFormStatus = wrap.querySelector('.cp-tpl-form-status');

  let templates = [];
  let tplLoading = false, tplSaveBusy = false, tplErr = '';
  let tplEditing = null; // { id, case_id, version } | null
  let tplRows = [];      // [{key,name,target,hint}]

  function tplSourceText(t) {
    const cid = String((t && t.case_id) || '').trim();
    if (!cid || /^(global|\*|all|_global)$/i.test(cid)) return '全局模板';
    if (cid === String(caseId || '')) return '本案专属';
    return '其他案件（' + cid + '）';
  }
  function normalizeTplItems(items) {
    const arr = Array.isArray(items) ? items : cpParseArr(items);
    const out = [];
    arr.forEach(it => {
      if (!it || typeof it !== 'object') return;
      out.push({
        key: cpStr(it.key !== undefined ? it.key : (it.id !== undefined ? it.id : '')),
        name: cpStr(it.name !== undefined ? it.name : (it.label !== undefined ? it.label : (it.title !== undefined ? it.title : ''))),
        target: cpStr(it.target !== undefined ? it.target : ''),
        hint: cpStr(it.hint !== undefined ? it.hint : '')
      });
    });
    return out;
  }
  function renderTemplates() {
    if (disposed) return;
    tplListEl.innerHTML = '';
    if (tplErr && !templates.length) {
      tplListEl.appendChild(xcapEl('div', 'cp-empty cp-err', '加载模板失败：' + tplErr));
      return;
    }
    if (!templates.length) {
      tplListEl.appendChild(xcapEl('div', 'cp-empty', '暂无检查表模板 · 点击「新建模板」创建'));
      return;
    }
    templates.forEach(t => {
      if (!t || typeof t !== 'object') return;
      const id = String(t.id || '');
      const items = Array.isArray(t.items) ? t.items : cpParseArr(t.items);
      const editing = tplEditing && id && String(tplEditing.id || '') === id;
      const card = xcapEl('div', 'cp-tpl-card' + (editing ? ' active' : ''));
      const head = xcapEl('div', 'cp-tpl-card-head');
      head.appendChild(xcapEl('div', 'cp-tpl-name', t.name || ('模板 ' + id.slice(0, 8))));
      if (t.version !== undefined && t.version !== null && t.version !== '') {
        head.appendChild(xcapEl('span', 'badge violet', 'v' + t.version));
      }
      card.appendChild(head);
      const meta = xcapEl('div', 'cp-meta',
        '项数 ' + items.length + ' · 来源：' + tplSourceText(t) +
        (t.updated_at ? ' · 更新 ' + cpTimeText(t.updated_at) : ''));
      card.appendChild(meta);
      if (t.id) {
        const row = xcapEl('div', 'cp-res-row');
        row.appendChild(cpIdChip(t.id, 'ID'));
        card.appendChild(row);
      }
      const acts = xcapEl('div', 'cp-item-acts');
      const editBtn = xcapEl('button', 'act', '编辑');
      editBtn.onclick = () => openTemplateEditor(t);
      acts.appendChild(editBtn);
      card.appendChild(acts);
      tplListEl.appendChild(card);
    });
  }
  function renderTplRows() {
    if (disposed) return;
    tplTbody.innerHTML = '';
    tplRows.forEach((r, idx) => {
      const tr = document.createElement('tr');
      const mkCell = (field, ph) => {
        const td = document.createElement('td');
        const inp = document.createElement('input');
        inp.className = 'cp-cell-inp';
        inp.spellcheck = false;
        inp.placeholder = ph;
        inp.value = r[field] || '';
        inp.oninput = () => { tplRows[idx][field] = inp.value; };
        td.appendChild(inp);
        tr.appendChild(td);
      };
      mkCell('key', 'key');
      mkCell('name', '名称');
      mkCell('target', 'target');
      mkCell('hint', 'hint');
      const tdDel = document.createElement('td');
      const del = xcapEl('button', 'act cp-rv-del', '删除');
      del.onclick = () => {
        tplRows.splice(idx, 1);
        renderTplRows();
      };
      tdDel.appendChild(del);
      tr.appendChild(tdDel);
      tplTbody.appendChild(tr);
    });
  }
  function openTemplateEditor(t) {
    if (disposed) return;
    if (t) {
      const cid = String(t.case_id || '').trim();
      tplEditing = {
        id: String(t.id || ''),
        case_id: cid,
        version: t.version
      };
      tplNameInp.value = t.name || '';
      tplRows = normalizeTplItems(t.items);
      if (!tplRows.length) tplRows.push({ key: '', name: '', target: '', hint: '' });
      tplFormTitle.textContent = '编辑模板' + (tplEditing.id ? '（ID ' + tplEditing.id + ' · ' + tplSourceText(t) + '）' : '');
    } else {
      tplEditing = { id: '', case_id: String(caseId || ''), version: '' };
      tplNameInp.value = '';
      tplRows = [{ key: '', name: '', target: '', hint: '' }];
      tplFormTitle.textContent = '新建模板（本案专属）';
    }
    cpSetStatus(tplFormStatus, '');
    tplFormEl.hidden = false;
    renderTplRows();
    renderTemplates();
  }
  function closeTemplateEditor() {
    tplEditing = null;
    tplRows = [];
    tplFormEl.hidden = true;
    cpSetStatus(tplFormStatus, '');
    renderTemplates();
  }
  async function loadTemplates(silent) {
    if (disposed || tplLoading) return;
    tplLoading = true;
    const my = ++seq.templates;
    if (!silent) cpSetStatus(tplStatusEl, '正在加载检查表模板（capture.templates）…');
    let r;
    try { r = await xcomplianceAction('capture.templates', { case_id: String(caseId || '') }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.templates) { tplLoading = false; return; }
    tplLoading = false;
    if (!r || r.ok === false) {
      tplErr = cpErr(r);
      if (!templates.length) { templates = []; renderTemplates(); }
      cpSetStatus(tplStatusEl, '加载模板失败：' + tplErr, 'err');
      return;
    }
    tplErr = '';
    templates = Array.isArray(r.templates) ? r.templates
      : (Array.isArray(r.items) ? r.items : (Array.isArray(r.list) ? r.list : []));
    renderTemplates();
    cpSetStatus(tplStatusEl, '共 ' + templates.length + ' 个模板（本案专属 + 全局）' + (silent ? ' · 已更新' : ''));
  }
  async function saveTemplate() {
    if (disposed || !tplEditing || tplSaveBusy) return;
    const name = tplNameInp.value.trim();
    if (!name) {
      cpSetStatus(tplFormStatus, '请填写模板名称', 'err');
      return;
    }
    const items = [];
    for (let i = 0; i < tplRows.length; i++) {
      const r = tplRows[i] || {};
      const key = String(r.key || '').trim();
      const nm = String(r.name || '').trim();
      const target = String(r.target || '').trim();
      const hint = String(r.hint || '').trim();
      if (!key && !nm && !target && !hint) continue;
      if (!key || !nm) {
        cpSetStatus(tplFormStatus, '第 ' + (i + 1) + ' 行缺少 key 或名称 name', 'err');
        return;
      }
      items.push({ key: key, name: nm, target: target, hint: hint });
    }
    if (!items.length) {
      cpSetStatus(tplFormStatus, '至少填写一个检查项（key / name）', 'err');
      return;
    }
    const args = { name: name, items: items };
    if (tplEditing.id) args.id = String(tplEditing.id);
    const cid = tplEditing.id ? String(tplEditing.case_id || '') : String(caseId || '');
    if (cid) args.case_id = cid;
    tplSaveBusy = true;
    tplSaveBtn.disabled = true;
    cpSetStatus(tplFormStatus, '正在保存模板（capture.template.save）…');
    let r;
    try { r = await xcomplianceAction('capture.template.save', args); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed) return;
    tplSaveBusy = false;
    tplSaveBtn.disabled = false;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(tplFormStatus, '保存模板失败：' + m, 'err');
      if (typeof toast === 'function') toast('保存模板失败：' + m);
      return;
    }
    const saved = (r.template && typeof r.template === 'object') ? r.template : null;
    if (saved) {
      tplEditing.id = String(saved.id || tplEditing.id || '');
      tplEditing.case_id = String(saved.case_id || tplEditing.case_id || '');
      tplEditing.version = saved.version !== undefined ? saved.version : tplEditing.version;
      tplFormTitle.textContent = '编辑模板' + (tplEditing.id ? '（ID ' + tplEditing.id + ' · ' + tplSourceText(saved) + '）' : '');
    }
    cpSetStatus(tplFormStatus, '模板已保存' + (saved && saved.version !== undefined && saved.version !== null ? '（版本 v' + saved.version + '）' : '') + ' · 鸿蒙端下次拉取后生效', 'ok');
    if (typeof toast === 'function') toast('模板已保存，鸿蒙端拉取后生效');
    await loadTemplates(true);
    if (disposed) return;
    if (tplEditing && !tplEditing.id) {
      const found = templates.find(x => x && String(x.name || '') === name &&
        (String(x.case_id || '') === String(caseId || '') || !String(x.case_id || '')));
      if (found) {
        tplEditing.id = String(found.id || '');
        tplEditing.case_id = String(found.case_id || '');
        tplEditing.version = found.version !== undefined ? found.version : tplEditing.version;
        tplFormTitle.textContent = '编辑模板（ID ' + tplEditing.id + ' · ' + tplSourceText(found) + '）';
        renderTemplates();
      }
    }
  }

  tplNewBtn.onclick = () => openTemplateEditor(null);
  tplRefreshBtn.onclick = () => { if (tplRefreshBtn.disabled) return; loadTemplates(false); };
  tplAddRowBtn.onclick = () => {
    if (disposed) return;
    tplRows.push({ key: '', name: '', target: '', hint: '' });
    renderTplRows();
  };
  tplCancelBtn.onclick = () => closeTemplateEditor();
  tplSaveBtn.onclick = () => saveTemplate();

  // ================= 3. OCR 人工复核队列 =================
  const rvStatusSel = wrap.querySelector('.cp-rv-status-sel');
  const rvRefreshBtn = wrap.querySelector('.cp-rv-refresh');
  const rvStatusEl = wrap.querySelector('.cp-rv-status');
  const rvListEl = wrap.querySelector('.cp-rv-list');
  let rvLoading = false, rvErr = '', rvItems = [];

  function rvOcrRows(meta) {
    const m = xcapParseObj(meta);
    let raw = m.ocr_fields !== undefined ? m.ocr_fields : (m.ocrFields !== undefined ? m.ocrFields : null);
    if (raw === null && m.ocr && typeof m.ocr === 'object' && m.ocr.fields !== undefined) raw = m.ocr.fields;
    const rows = [];
    if (raw && typeof raw === 'object' && !Array.isArray(raw)) {
      Object.keys(raw).forEach(k => rows.push({ key: k, value: cpStr(raw[k]) }));
    } else if (Array.isArray(raw)) {
      raw.forEach(x => {
        if (x && typeof x === 'object') {
          rows.push({
            key: cpStr(x.key !== undefined ? x.key : (x.name !== undefined ? x.name : (x.field !== undefined ? x.field : ''))),
            value: cpStr(x.value !== undefined ? x.value : (x.val !== undefined ? x.val : (x.text !== undefined ? x.text : '')))
          });
        } else {
          rows.push({ key: '', value: cpStr(x) });
        }
      });
    }
    return rows;
  }
  function rvRawOcr(meta) {
    const m = xcapParseObj(meta);
    let v = m.ocr_text !== undefined ? m.ocr_text
      : (m.ocr !== undefined ? m.ocr
        : (m.ocr_raw !== undefined ? m.ocr_raw
          : (m.raw_text !== undefined ? m.raw_text : m.text)));
    if (v && typeof v === 'object' && !Array.isArray(v) && v.text !== undefined) v = v.text;
    if (v === undefined || v === null) return '';
    return typeof v === 'string' ? v : cpDetailText(v);
  }
  function renderReview() {
    if (disposed) return;
    rvListEl.innerHTML = '';
    if (rvErr && !rvItems.length) {
      rvListEl.appendChild(xcapEl('div', 'cp-empty cp-err', '加载复核队列失败：' + rvErr));
      return;
    }
    if (!rvItems.length) {
      rvListEl.appendChild(xcapEl('div', 'cp-empty', '当前筛选条件下暂无待复核记录'));
      return;
    }
    rvItems.forEach(item => {
      if (!item || typeof item !== 'object') return;
      const captureId = String(item.capture_id || item.id || '');
      const meta = xcapParseObj(item.meta);
      const card = xcapEl('div', 'cp-rv-item');
      const head = xcapEl('div', 'cp-rv-head');
      head.appendChild(xcapEl('div', 'cp-rv-title', item.title || ('采集记录 ' + captureId.slice(0, 8))));
      const kd = String(item.kind || '').trim();
      if (kd) head.appendChild(xcapEl('span', 'badge violet', (XCAP_KIND_LABEL[kd] || kd) + ' · ' + kd));
      const ct = xcapTypeLabel(String(item.capture_type || meta.capture_type || '').trim());
      if (ct) head.appendChild(xcapEl('span', 'badge', ct));
      head.appendChild(xcapEl('span', 'cp-mini-time', cpTimeText(item.created_at || meta.captured_at)));
      card.appendChild(head);
      if (captureId) {
        const row = xcapEl('div', 'cp-res-row');
        row.appendChild(cpIdChip(captureId, 'capture_id'));
        card.appendChild(row);
      }

      // OCR 字段表格（可编辑）
      card.appendChild(xcapEl('div', 'cp-rv-sub', 'OCR 识别字段（可编辑）'));
      const tbl = xcapEl('table', 'cap-table cp-rv-table');
      const thead = document.createElement('thead');
      const trh = document.createElement('tr');
      ['字段名', '字段值', '操作'].forEach(h => trh.appendChild(xcapEl('th', null, h)));
      thead.appendChild(trh);
      tbl.appendChild(thead);
      const tbody = document.createElement('tbody');
      tbl.appendChild(tbody);
      function addFieldRow(keyVal, valVal) {
        const tr = document.createElement('tr');
        const tdK = document.createElement('td');
        const inpK = document.createElement('input');
        inpK.className = 'cp-cell-inp cp-rv-key';
        inpK.placeholder = '字段名';
        inpK.spellcheck = false;
        inpK.value = keyVal || '';
        tdK.appendChild(inpK);
        const tdV = document.createElement('td');
        const inpV = document.createElement('input');
        inpV.className = 'cp-cell-inp cp-rv-val';
        inpV.placeholder = '字段值';
        inpV.spellcheck = false;
        inpV.value = valVal || '';
        tdV.appendChild(inpV);
        const tdD = document.createElement('td');
        const del = xcapEl('button', 'act cp-rv-del', '删除');
        del.onclick = () => { tr.remove(); };
        tdD.appendChild(del);
        tr.appendChild(tdK); tr.appendChild(tdV); tr.appendChild(tdD);
        tbody.appendChild(tr);
      }
      const initRows = rvOcrRows(meta);
      if (!initRows.length) addFieldRow('', '');
      else initRows.forEach(r => addFieldRow(r.key, r.value));
      card.appendChild(tbl);
      const addFieldBtn = xcapEl('button', 'act cp-rv-del', '添加字段行');
      addFieldBtn.onclick = () => addFieldRow('', '');
      card.appendChild(addFieldBtn);

      // OCR 原文摘要
      card.appendChild(xcapEl('div', 'cp-rv-sub', 'OCR 原文摘要'));
      const rawOcr = rvRawOcr(meta);
      card.appendChild(rawOcr
        ? xcapEl('pre', 'cap-ocr', rawOcr.length > 4000 ? rawOcr.slice(0, 4000) + '\n…（已截断）' : rawOcr)
        : xcapEl('div', 'cp-empty', 'meta 中未提供 OCR 原文（ocr_text / ocr）'));

      // 备注
      const noteInp = document.createElement('input');
      noteInp.className = 'cap-input cp-inp cp-rv-note';
      noteInp.placeholder = '备注 / 驳回原因（可选）';
      noteInp.spellcheck = false;
      noteInp.style.width = '100%';
      card.appendChild(noteInp);

      const cardStatus = xcapEl('div', 'mm-status cp-status', '');
      cardStatus.style.marginTop = '0';

      function collectFields() {
        const out = {};
        tbody.querySelectorAll('tr').forEach(tr => {
          const k = tr.querySelector('.cp-rv-key');
          const v = tr.querySelector('.cp-rv-val');
          if (!k || !v) return;
          const key = k.value.trim();
          if (!key) return;
          out[key] = v.value;
        });
        return out;
      }
      const btnRow = xcapEl('div', 'cp-item-acts');
      const okBtn = xcapEl('button', 'act ok', '确认无误');
      const rejBtn = xcapEl('button', 'act danger', '驳回/标记无效');
      let busy = false;
      async function submit(action) {
        if (disposed || busy) return;
        if (!captureId) {
          cpSetStatus(cardStatus, '缺少 capture_id，无法提交', 'err');
          return;
        }
        busy = true;
        okBtn.disabled = true; rejBtn.disabled = true;
        cpSetStatus(cardStatus, '正在提交（capture.review.confirm · ' + action + '）…');
        const args = { capture_id: item.capture_id || item.id, action: action };
        if (action === 'confirm') args.fields = collectFields();
        const note = noteInp.value.trim();
        if (note) args.note = note;
        let r;
        try { r = await xcomplianceAction('capture.review.confirm', args); }
        catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
        if (disposed) return;
        busy = false;
        okBtn.disabled = false; rejBtn.disabled = false;
        if (!r || r.ok === false) {
          const m = cpErr(r);
          cpSetStatus(cardStatus, (action === 'confirm' ? '确认失败：' : '驳回失败：') + m, 'err');
          if (typeof toast === 'function') toast((action === 'confirm' ? '确认失败：' : '驳回失败：') + m);
          return;
        }
        if (typeof toast === 'function') toast(r.message || (action === 'confirm' ? '已确认无误' : '已驳回/标记无效'));
        await loadReview(true);
      }
      okBtn.onclick = () => submit('confirm');
      rejBtn.onclick = () => submit('reject');
      btnRow.appendChild(okBtn);
      btnRow.appendChild(rejBtn);
      card.appendChild(btnRow);
      card.appendChild(cardStatus);
      rvListEl.appendChild(card);
    });
  }
  async function loadReview(silent) {
    if (disposed || rvLoading) return;
    rvLoading = true;
    const my = ++seq.review;
    if (!silent) cpSetStatus(rvStatusEl, '正在加载 OCR 复核队列（capture.review.list）…');
    const args = { case_id: String(caseId || '') };
    const st = rvStatusSel ? rvStatusSel.value : '';
    if (st) args.status = st;
    let r;
    try { r = await xcomplianceAction('capture.review.list', args); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.review) { rvLoading = false; return; }
    rvLoading = false;
    if (!r || r.ok === false) {
      rvErr = cpErr(r);
      if (!rvItems.length) { rvItems = []; renderReview(); }
      cpSetStatus(rvStatusEl, '加载复核队列失败：' + rvErr, 'err');
      return;
    }
    rvErr = '';
    rvItems = Array.isArray(r.items) ? r.items
      : (Array.isArray(r.list) ? r.list : (Array.isArray(r.review) ? r.review : []));
    renderReview();
    cpSetStatus(rvStatusEl, '共 ' + rvItems.length + ' 条复核记录' + (st ? '（筛选：' + (rvStatusSel.options[rvStatusSel.selectedIndex] ? rvStatusSel.options[rvStatusSel.selectedIndex].text : st) + '）' : '') + (silent ? ' · 已更新' : ''));
  }
  if (rvStatusSel) rvStatusSel.onchange = () => { if (disposed) return; loadReview(false); };
  rvRefreshBtn.onclick = () => { if (rvRefreshBtn.disabled) return; loadReview(false); };

  // ================= 4. 封签 / 扣押条码核对 =================
  const sealCodesTa = wrap.querySelector('.cp-seal-codes');
  const sealNoteInp = wrap.querySelector('.cp-seal-note');
  const sealLoadBtn = wrap.querySelector('.cp-seal-load');
  const sealVerifyBtn = wrap.querySelector('.cp-seal-verify');
  const sealStatusEl = wrap.querySelector('.cp-seal-status');
  const sealResultEl = wrap.querySelector('.cp-seal-result');
  const checksRefreshBtn = wrap.querySelector('.cp-checks-refresh');
  const checksStatusEl = wrap.querySelector('.cp-checks-status');
  const checksListEl = wrap.querySelector('.cp-checks-list');
  let sealLoading = false, sealLoadBusy = false;
  let checksLoading = false, checksErr = '', sealChecks = [];
  const expandedCheckIds = new Set();

  function renderSealResult(r) {
    if (disposed) return;
    sealResultEl.innerHTML = '';
    const matched = cpParseArr(r.matched);
    const missing = cpParseArr(r.missing);
    const unexpected = cpParseArr(r.unexpected);
    let consistent = missing.length === 0 && unexpected.length === 0;
    const conclRaw = (r.conclusion !== undefined && r.conclusion !== null) ? String(r.conclusion).trim() : '';
    if (conclRaw && /不一致|不匹配|不符|mismatch|fail|不通过|error/i.test(conclRaw)) consistent = false;
    else if (conclRaw && /一致|匹配|通过|ok|pass|match/i.test(conclRaw)) consistent = consistent; // trust count check unless explicit failure
    const head = xcapEl('div', 'cp-res-head');
    head.appendChild(xcapEl('span', 'badge ' + (consistent ? 'ok' : 'danger'), consistent ? '一致' : '不一致'));
    if (conclRaw) head.appendChild(xcapEl('span', 'cp-meta', '结论：' + conclRaw));
    if (r.check_id) head.appendChild(cpIdChip(r.check_id, 'check_id'));
    sealResultEl.appendChild(head);
    const counts = xcapEl('div', 'cp-chips');
    const expectedCount = r.expected_count !== undefined ? r.expected_count : '—';
    const scannedCount = r.scanned_count !== undefined ? r.scanned_count : '—';
    counts.appendChild(xcapEl('span', 'cp-chip', '应扫 ' + expectedCount));
    counts.appendChild(xcapEl('span', 'cp-chip', '实扫 ' + scannedCount));
    counts.appendChild(xcapEl('span', 'cp-chip', '匹配 ' + matched.length));
    counts.appendChild(xcapEl('span', 'cp-chip', '缺失 ' + missing.length));
    counts.appendChild(xcapEl('span', 'cp-chip', '多余 ' + unexpected.length));
    sealResultEl.appendChild(counts);
    appendListBlock(sealResultEl, '匹配 matched（绿）', matched, 'matched');
    appendListBlock(sealResultEl, '缺失 missing（红）', missing, 'missing');
    appendListBlock(sealResultEl, '多余 unexpected（橙）', unexpected, 'unexpected');
    sealResultEl.hidden = false;
  }
  async function verifySeal() {
    if (disposed || sealLoading) return;
    const codes = sealCodesTa.value.split(/\r?\n/).map(s => s.trim()).filter(Boolean);
    if (!codes.length) {
      cpSetStatus(sealStatusEl, '请至少输入一个条码（每行一个）', 'err');
      sealResultEl.hidden = true;
      return;
    }
    const note = sealNoteInp.value.trim();
    const args = { case_id: String(caseId || ''), scanned_codes: codes };
    if (note) args.note = note;
    sealLoading = true;
    sealVerifyBtn.disabled = true;
    cpSetStatus(sealStatusEl, '正在核对条码（capture.seal.verify）…');
    const my = ++seq.seal;
    let r;
    try { r = await xcomplianceAction('capture.seal.verify', args); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.seal) { sealLoading = false; sealVerifyBtn.disabled = false; return; }
    sealLoading = false;
    sealVerifyBtn.disabled = false;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(sealStatusEl, '条码核对失败：' + m, 'err');
      sealResultEl.hidden = true;
      sealResultEl.innerHTML = '';
      if (typeof toast === 'function') toast('条码核对失败：' + m);
      return;
    }
    renderSealResult(r);
    cpSetStatus(sealStatusEl, '核对完成（' + cpNowText() + '）');
    if (typeof toast === 'function') toast('条码核对完成');
    loadChecks(true);
  }
  async function loadBarcodesFromCaptures() {
    if (disposed || sealLoadBusy) return;
    sealLoadBusy = true;
    sealLoadBtn.disabled = true;
    cpSetStatus(sealStatusEl, '正在读取采集记录（capture.list）…');
    let r;
    try { r = await xcomplianceAction('capture.list', { case_id: String(caseId || ''), limit: 200 }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed) return;
    sealLoadBusy = false;
    sealLoadBtn.disabled = false;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(sealStatusEl, '载入采集条码失败：' + m, 'err');
      return;
    }
    const caps = Array.isArray(r.captures) ? r.captures
      : (Array.isArray(r.list) ? r.list : (Array.isArray(r.items) ? r.items : []));
    const codes = [];
    const seen = {};
    const addCode = v => {
      if (v === undefined || v === null) return;
      let s = String(v).trim();
      if (!s) return;
      if (seen[s]) return;
      seen[s] = 1;
      codes.push(s);
    };
    caps.forEach(c => {
      if (!c || typeof c !== 'object') return;
      const m = xcapParseObj(c.meta);
      [c.barcode_text, c.seal_code, c.barcode, m.barcode_text, m.seal_code, m.seal_code_text].forEach(addCode);
      [c.seal_codes, m.seal_codes].forEach(arr => cpParseArr(arr).forEach(addCode));
    });
    if (!codes.length) {
      cpSetStatus(sealStatusEl, '未在采集记录（' + caps.length + ' 条）中找到 barcode_text / seal_codes 字段', 'err');
      return;
    }
    sealCodesTa.value = codes.join('\n');
    cpSetStatus(sealStatusEl, '已从采集记录载入 ' + codes.length + ' 个条码', 'ok');
  }
  function renderChecks() {
    if (disposed) return;
    checksListEl.innerHTML = '';
    if (checksErr && !sealChecks.length) {
      checksListEl.appendChild(xcapEl('div', 'cp-empty cp-err', '加载核对历史失败：' + checksErr));
      return;
    }
    if (!sealChecks.length) {
      checksListEl.appendChild(xcapEl('div', 'cp-empty', '暂无封签核对历史'));
      return;
    }
    sealChecks.forEach(c => {
      if (!c || typeof c !== 'object') return;
      const id = String(c.id || '');
      const matched = cpParseArr(c.matched);
      const missing = cpParseArr(c.missing);
      const unexpected = cpParseArr(c.unexpected);
      const consistent = missing.length === 0 && unexpected.length === 0;
      const card = xcapEl('div', 'cp-check-card');
      const head = xcapEl('div', 'cp-res-head');
      head.appendChild(xcapEl('span', 'badge ' + (consistent ? 'ok' : 'danger'), consistent ? '一致' : '不一致'));
      head.appendChild(xcapEl('span', 'cp-mini-time', cpTimeText(c.created_at)));
      if (id) head.appendChild(cpIdChip(id, 'ID'));
      card.appendChild(head);
      if (c.note) card.appendChild(xcapEl('div', 'cp-meta', '备注：' + c.note));
      const chips = xcapEl('div', 'cp-chips');
      chips.appendChild(xcapEl('span', 'cp-chip', '匹配 ' + matched.length));
      chips.appendChild(xcapEl('span', 'cp-chip', '缺失 ' + missing.length));
      chips.appendChild(xcapEl('span', 'cp-chip', '多余 ' + unexpected.length));
      card.appendChild(chips);
      const detail = xcapEl('div');
      detail.hidden = !expandedCheckIds.has(id || ('idx-' + sealChecks.indexOf(c)));
      appendListBlock(detail, '匹配 matched', matched, 'matched');
      appendListBlock(detail, '缺失 missing', missing, 'missing');
      appendListBlock(detail, '多余 unexpected', unexpected, 'unexpected');
      const key = id || ('idx-' + sealChecks.indexOf(c));
      const toggle = xcapEl('button', 'act cp-detail-toggle', detail.hidden ? '展开差异' : '收起差异');
      toggle.onclick = () => {
        detail.hidden = !detail.hidden;
        toggle.textContent = detail.hidden ? '展开差异' : '收起差异';
        if (detail.hidden) expandedCheckIds.delete(key);
        else expandedCheckIds.add(key);
      };
      card.appendChild(toggle);
      card.appendChild(detail);
      checksListEl.appendChild(card);
    });
  }
  async function loadChecks(silent) {
    if (disposed || checksLoading) return;
    checksLoading = true;
    const my = ++seq.checks;
    if (!silent) cpSetStatus(checksStatusEl, '正在加载核对历史（capture.seal.checks）…');
    let r;
    try { r = await xcomplianceAction('capture.seal.checks', { case_id: String(caseId || '') }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.checks) { checksLoading = false; return; }
    checksLoading = false;
    if (!r || r.ok === false) {
      checksErr = cpErr(r);
      if (!sealChecks.length) { sealChecks = []; renderChecks(); }
      cpSetStatus(checksStatusEl, '加载核对历史失败：' + checksErr, 'err');
      return;
    }
    checksErr = '';
    sealChecks = Array.isArray(r.checks) ? r.checks
      : (Array.isArray(r.items) ? r.items : (Array.isArray(r.list) ? r.list : []));
    renderChecks();
    cpSetStatus(checksStatusEl, '共 ' + sealChecks.length + ' 条核对记录' + (silent ? ' · 已更新' : ''));
  }
  sealVerifyBtn.onclick = () => verifySeal();
  sealLoadBtn.onclick = () => loadBarcodesFromCaptures();
  checksRefreshBtn.onclick = () => { if (checksRefreshBtn.disabled) return; loadChecks(false); };

  // ================= 5. 照片卷宗与证据链导出包 =================
  const dossierTitleInp = wrap.querySelector('.cp-dossier-title');
  const dossierGenBtn = wrap.querySelector('.cp-dossier-gen');
  const dossierStatusEl = wrap.querySelector('.cp-dossier-status');
  const dossierResultEl = wrap.querySelector('.cp-dossier-result');
  const pkgExportBtn = wrap.querySelector('.cp-pkg-export');
  const pkgStatusEl = wrap.querySelector('.cp-pkg-status');
  const pkgResultEl = wrap.querySelector('.cp-pkg-result');
  const pkgVerifyPathInp = wrap.querySelector('.cp-pkg-verify-path');
  const pkgVerifyBtn = wrap.querySelector('.cp-pkg-verify');
  const pkgVerifyStatusEl = wrap.querySelector('.cp-pkg-verify-status');
  const pkgVerifyResultEl = wrap.querySelector('.cp-pkg-verify-result');
  let dossierBusy = false, pkgExportBusy = false, pkgVerifyBusy = false;

  function cpChecklistInfo(cl) {
    const out = [];
    if (Array.isArray(cl)) {
      cl.forEach(it => {
        if (it && typeof it === 'object') {
          const label = cpStr(it.label !== undefined ? it.label : (it.name !== undefined ? it.name : (it.key !== undefined ? it.key : (it.item !== undefined ? it.item : it.title))));
          const dv = it.done !== undefined ? it.done : (it.checked !== undefined ? it.checked : (it.ok !== undefined ? it.ok : (it.status !== undefined ? it.status : it.complete)));
          out.push({ text: label || '项', done: xcapCheckTruthy(dv) });
        } else {
          out.push({ text: cpStr(it) || '项', done: false });
        }
      });
    } else if (cl && typeof cl === 'object') {
      Object.keys(cl).forEach(k => out.push({ text: String(k), done: xcapCheckTruthy(cl[k]) }));
    }
    if (!out.length) return null;
    return { total: out.length, done: out.filter(x => x.done).length, chips: out };
  }
  function countOf(v) {
    if (Array.isArray(v)) return v.length;
    if (typeof v === 'number' && Number.isFinite(v)) return v;
    if (v && typeof v === 'object' && v.count !== undefined && Number.isFinite(Number(v.count))) return Number(v.count);
    return null;
  }
  function renderDossierResult(r) {
    if (disposed) return;
    dossierResultEl.innerHTML = '';
    appendPathRow(dossierResultEl, 'PDF 路径', r.pdf_path);
    appendPathRow(dossierResultEl, 'OFD 路径', r.ofd_path);
    const capCnt = countOf(r.captures);
    const capRow = xcapEl('div', 'cp-res-row');
    capRow.appendChild(xcapEl('span', 'cp-res-label', '采集数'));
    capRow.appendChild(xcapEl('span', 'badge violet', capCnt === null ? '—' : String(capCnt)));
    dossierResultEl.appendChild(capRow);
    const clInfo = cpChecklistInfo(r.checklist);
    const clRow = xcapEl('div', 'cp-res-row');
    clRow.appendChild(xcapEl('span', 'cp-res-label', '检查表'));
    if (!clInfo) {
      clRow.appendChild(xcapEl('span', 'cp-meta', '（无检查表数据）'));
      dossierResultEl.appendChild(clRow);
    } else {
      clRow.appendChild(xcapEl('span', 'badge ' + (clInfo.done === clInfo.total ? 'ok' : 'warn'), '完成 ' + clInfo.done + ' / ' + clInfo.total));
      dossierResultEl.appendChild(clRow);
      const chips = xcapEl('div', 'cp-chips');
      clInfo.chips.forEach(x => chips.appendChild(xcapEl('span', 'cp-chip' + (x.done ? ' done' : ''), (x.done ? '✓ ' : '○ ') + x.text)));
      dossierResultEl.appendChild(chips);
    }
    dossierResultEl.appendChild(xcapEl('div', 'cp-res-label', 'MANIFEST 摘要'));
    dossierResultEl.appendChild(cpJsonPre(r.manifest));
    dossierResultEl.hidden = false;
  }
  async function generateDossier() {
    if (disposed || dossierBusy) return;
    dossierBusy = true;
    dossierGenBtn.disabled = true;
    const title = dossierTitleInp.value.trim();
    const args = { case_id: String(caseId || '') };
    if (title) args.title = title;
    cpSetStatus(dossierStatusEl, '正在生成照片卷宗（capture.dossier）…');
    const my = ++seq.dossier;
    let r;
    try { r = await xcomplianceAction('capture.dossier', args); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.dossier) { dossierBusy = false; dossierGenBtn.disabled = false; return; }
    dossierBusy = false;
    dossierGenBtn.disabled = false;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(dossierStatusEl, '生成照片卷宗失败：' + m, 'err');
      dossierResultEl.hidden = true;
      dossierResultEl.innerHTML = '';
      if (typeof toast === 'function') toast('生成照片卷宗失败：' + m);
      return;
    }
    renderDossierResult(r);
    cpSetStatus(dossierStatusEl, '照片卷宗已生成（' + cpNowText() + '）', 'ok');
    if (typeof toast === 'function') toast('照片卷宗已生成');
  }
  function renderPkgResult(r) {
    if (disposed) return;
    pkgResultEl.innerHTML = '';
    appendPathRow(pkgResultEl, '导出包路径', r.path);
    const fileCnt = countOf(r.files);
    const cntRow = xcapEl('div', 'cp-res-row');
    cntRow.appendChild(xcapEl('span', 'cp-res-label', '文件数'));
    cntRow.appendChild(xcapEl('span', 'badge violet', fileCnt === null ? '—' : String(fileCnt)));
    pkgResultEl.appendChild(cntRow);
    if (Array.isArray(r.files) && r.files.length) {
      const fl = xcapEl('div', 'cp-chips');
      r.files.slice(0, 12).forEach(f => {
        const t = (f && typeof f === 'object') ? cpStr(f.path || f.name || f.file || f) : cpStr(f);
        if (t) fl.appendChild(xcapEl('span', 'cp-chip', t));
      });
      if (r.files.length > 12) fl.appendChild(xcapEl('span', 'cp-chip', '…共 ' + r.files.length + ' 个'));
      pkgResultEl.appendChild(fl);
    }
    const shaRow = xcapEl('div', 'cp-res-row');
    shaRow.appendChild(xcapEl('span', 'cp-res-label', 'package_sha256'));
    shaRow.appendChild(xcapEl('span', 'cp-pathchip', r.package_sha256 ? String(r.package_sha256) : '—'));
    if (r.package_sha256) shaRow.appendChild(cpCopyBtn(() => r.package_sha256, '复制哈希', 'package_sha256 已复制'));
    pkgResultEl.appendChild(shaRow);
    pkgResultEl.appendChild(xcapEl('div', 'cp-res-label', 'MANIFEST 摘要'));
    pkgResultEl.appendChild(cpJsonPre(r.manifest));
    pkgResultEl.hidden = false;
  }
  async function exportPackage() {
    if (disposed || pkgExportBusy) return;
    pkgExportBusy = true;
    pkgExportBtn.disabled = true;
    cpSetStatus(pkgStatusEl, '正在导出证据链包（capture.package.export）…');
    const my = ++seq.pkgExport;
    let r;
    try { r = await xcomplianceAction('capture.package.export', { case_id: String(caseId || '') }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.pkgExport) { pkgExportBusy = false; pkgExportBtn.disabled = false; return; }
    pkgExportBusy = false;
    pkgExportBtn.disabled = false;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(pkgStatusEl, '导出证据链包失败：' + m, 'err');
      pkgResultEl.hidden = true;
      pkgResultEl.innerHTML = '';
      if (typeof toast === 'function') toast('导出证据链包失败：' + m);
      return;
    }
    renderPkgResult(r);
    if (r.path) pkgVerifyPathInp.value = String(r.path);
    cpSetStatus(pkgStatusEl, '证据链包已导出（' + cpNowText() + '）' + (r.path ? ' · 校验路径已自动填入' : ''), 'ok');
    if (typeof toast === 'function') toast('证据链包已导出');
  }
  function renderPkgVerify(r) {
    if (disposed) return;
    pkgVerifyResultEl.innerHTML = '';
    const valid = r.valid === true || String(r.valid).toLowerCase() === 'true';
    const head = xcapEl('div', 'cp-res-head');
    head.appendChild(xcapEl('span', 'badge ' + (valid ? 'ok' : 'danger'), valid ? '校验通过' : '校验失败'));
    if (r.checked !== undefined && r.checked !== null) {
      head.appendChild(xcapEl('span', 'cp-meta', '已校验 ' + cpStr(r.checked) + ' 项'));
    }
    pkgVerifyResultEl.appendChild(head);
    const errs = cpParseArr(r.errors);
    if (errs.length) {
      appendListBlock(pkgVerifyResultEl, 'errors（' + errs.length + '）', errs, 'missing');
    } else if (!valid) {
      pkgVerifyResultEl.appendChild(xcapEl('div', 'cp-empty cp-err', '校验失败，但后端未返回 errors 详情'));
    } else {
      pkgVerifyResultEl.appendChild(xcapEl('div', 'cp-empty', '无错误项（errors 为空）'));
    }
    pkgVerifyResultEl.hidden = false;
  }
  async function verifyPackage() {
    if (disposed || pkgVerifyBusy) return;
    const path = pkgVerifyPathInp.value.trim();
    if (!path) {
      cpSetStatus(pkgVerifyStatusEl, '请填写证据链包路径，或先点击「导出证据链包」', 'err');
      pkgVerifyResultEl.hidden = true;
      return;
    }
    pkgVerifyBusy = true;
    pkgVerifyBtn.disabled = true;
    cpSetStatus(pkgVerifyStatusEl, '正在校验证据链包（capture.package.verify）…');
    const my = ++seq.pkgVerify;
    let r;
    try { r = await xcomplianceAction('capture.package.verify', { path: path }); }
    catch (e) { r = { ok: false, message: String(e && e.message ? e.message : e) }; }
    if (disposed || my !== seq.pkgVerify) { pkgVerifyBusy = false; pkgVerifyBtn.disabled = false; return; }
    pkgVerifyBusy = false;
    pkgVerifyBtn.disabled = false;
    if (!r || r.ok === false) {
      const m = cpErr(r);
      cpSetStatus(pkgVerifyStatusEl, '校验证据包失败：' + m, 'err');
      pkgVerifyResultEl.hidden = true;
      pkgVerifyResultEl.innerHTML = '';
      if (typeof toast === 'function') toast('校验证据包失败：' + m);
      return;
    }
    renderPkgVerify(r);
    const valid = r.valid === true || String(r.valid).toLowerCase() === 'true';
    cpSetStatus(pkgVerifyStatusEl, valid ? '校验通过' : '校验失败', valid ? 'ok' : 'err');
    if (typeof toast === 'function') toast(valid ? '证据链包校验通过' : '证据链包校验失败');
  }
  dossierGenBtn.onclick = () => generateDossier();
  pkgExportBtn.onclick = () => exportPackage();
  pkgVerifyBtn.onclick = () => verifyPackage();

  // ================= 标签切换与生命周期 =================
  let activeTab = 'session';
  const paneLoaded = { session: false, template: false, review: false, seal: false, dossier: false };
  function switchTab(tab) {
    if (disposed) return;
    activeTab = tab;
    tabs.forEach(b => b.classList.toggle('active', b.dataset.tab === tab));
    panes.forEach(p => { p.hidden = p.dataset.pane !== tab; });
    if (!paneLoaded[tab]) {
      paneLoaded[tab] = true;
      if (tab === 'session') { loadSessions(false); loadTimeline(false); }
      else if (tab === 'template') loadTemplates(false);
      else if (tab === 'review') loadReview(false);
      else if (tab === 'seal') loadChecks(false);
    }
  }
  tabs.forEach(b => { b.onclick = () => switchTab(b.dataset.tab); });

  // 初始加载默认子标签
  paneLoaded.session = true;
  loadSessions(false);
  loadTimeline(false);

  // 每 5s 自动刷新时间线：仅当详情打开、页面可见、面板可见且停留在会话标签
  pollTimer = setInterval(() => {
    if (!panelActive()) return;
    if (activeTab !== 'session') return;
    if (timelineLoading) return;
    loadTimeline(true);
  }, 5000);
}

/* ---------- 闻简实时状态与主动推送（真实接口 presence.list / push.list / push.send / push.ack） ---------- */
const XPRES_PAGE_LABEL = {
  meeting: '会议', minutes: '纪要', scan: '现场采集', recon: '现场重建',
  knowledge: '知识库', settings: '设置', agent: '闻简助手', more: '更多'
};
const XPRES_ACTIVITY_LABEL = {
  viewing_evidence: '查看证据', scanning_3d: '三维扫描', meeting: '会议中',
  capturing: '采集拍照', idle: '空闲', viewing_knowledge: '浏览知识库',
  viewing_case: '查看案件', viewing_minutes: '查看纪要', viewing_meeting: '查看会议',
  recording: '录音中', transcribing: '转写中', uploading: '上传中', scanning: '扫描中',
  reconstructing: '三维重建', listening: '监听中', editing: '编辑中', sending: '发送中',
  syncing: '同步中', online: '在线', offline: '离线'
};
const XPUSH_KIND_ORDER = ['info', 'hint', 'action', 'file', 'record'];
const XPUSH_KIND_LABEL = { info: '信息', hint: '提示', action: '功能动作', file: '文件提醒', record: '记录提醒' };
const XPUSH_KIND_TONE = { info: '', hint: 'violet', action: 'warn', file: 'ok', record: '' };
const XPUSH_STATUS_LABEL = { pending: '待投递', delivered: '已送达', read: '已读', dismissed: '已忽略' };
const XPUSH_STATUS_TONE = { pending: 'warn', delivered: 'violet', read: 'ok', dismissed: 'danger' };
const XPUSH_PRIORITY_LABEL = { 1: '普通', 2: '重要', 3: '紧急', 4: '特急', 5: '特急' };

let xpresTimer = null;
let xpresPushTimer = null;
let xpresRunning = false;
let xpresPresenceSeq = 0, xpresPresenceBusy = false, xpresPresenceRetry = false, xpresPresenceRetryManual = false;
let xpresPushSeq = 0, xpresPushBusy = false, xpresPushRetry = false, xpresPushRetryManual = false;
let xpresDevices = [];
let xpresDevicesSig = '';
let xpresPushCache = [];
let xpresPushSig = '';
let xpresPushError = '';
let xpresPushLoadedAt = 0;
let xpresLastRefreshAt = 0;
const xpresExpandedDevices = new Set();
const xpresFormOpen = new Set();
const xpresDrafts = new Map();
const xpresSending = new Set();
const xpresSendStatus = new Map();
const xpresExpandedPushes = new Set();
const xpresPushMsgs = new Map();
const xpresAckBusy = new Set();

function xpresEl(tag, cls, text) { return xel(tag, cls, text); }
function xpresIdAbbr(v) {
  const s = String(v == null ? '' : v);
  if (!s) return '—';
  return s.length > 10 ? s.slice(0, 8) + '…' : s;
}
function xpresParseTime(v) {
  if (v === null || v === undefined || v === '') return null;
  if (typeof v === 'number') {
    const ms = v < 1e12 ? v * 1000 : v;
    return Number.isFinite(ms) ? ms : null;
  }
  let s = String(v).trim();
  if (!s) return null;
  if (/^\d{10,13}$/.test(s)) {
    const n = Number(s);
    return n < 1e12 ? n * 1000 : n;
  }
  let ms = Date.parse(s);
  if (!Number.isFinite(ms) && /^\d{4}-\d{2}-\d{2} \d{2}:\d{2}/.test(s)) {
    ms = Date.parse(s.replace(' ', 'T'));
  }
  return Number.isFinite(ms) ? ms : null;
}
function xpresAgoText(ts) {
  const ms = xpresParseTime(ts);
  if (ms === null) return '—';
  const sec = Math.max(0, Math.round((Date.now() - ms) / 1000));
  if (sec < 60) return '距今 ' + sec + ' 秒';
  const min = Math.floor(sec / 60);
  if (min < 60) return '距今 ' + sec + ' 秒（' + min + ' 分钟前）';
  const hr = Math.floor(min / 60);
  if (hr < 24) return '距今 ' + sec + ' 秒（' + hr + ' 小时前）';
  return '距今 ' + sec + ' 秒（' + Math.floor(hr / 24) + ' 天前）';
}
function xpresPageLabel(v) {
  const s = String(v == null ? '' : v).trim();
  if (!s) return '—';
  return XPRES_PAGE_LABEL[s] || XPRES_PAGE_LABEL[s.toLowerCase()] || s;
}
function xpresActivityLabel(v) {
  const s = String(v == null ? '' : v).trim();
  if (!s) return '—';
  return XPRES_ACTIVITY_LABEL[s] || XPRES_ACTIVITY_LABEL[s.toLowerCase()] || s;
}
function xpresIsOnline(d) {
  if (!d || typeof d !== 'object') return false;
  const v = d.online;
  return v === true || v === 1 || v === '1' || v === 'true' || v === 'online';
}
function xpresHasDetail(v) {
  if (v === null || v === undefined || v === '') return false;
  if (typeof v === 'string') return v.trim().length > 0;
  if (typeof v === 'object') {
    try { return Object.keys(v).length > 0; } catch (e) { return false; }
  }
  return true;
}
function xpresDraftOf(key) {
  let d = xpresDrafts.get(key);
  if (!d) {
    d = { title: '', body: '', kind: 'hint', priority: '1', caseId: '', caseEdited: false };
    xpresDrafts.set(key, d);
  }
  return d;
}
function xpresCopyChip(label, value) {
  const chip = xpresEl('span', 'wp-chip', label + ' ' + xpresIdAbbr(value));
  chip.title = label + '：' + value + '（点击复制）';
  chip.onclick = async (e) => {
    if (e && e.stopPropagation) e.stopPropagation();
    const ok = await xscanCopyText(String(value));
    if (typeof toast === 'function') toast(ok ? ('已复制' + label + '：' + value) : '复制失败，请手动选择复制');
  };
  return chip;
}
function xpresenceCaptureFocus() {
  const panel = document.getElementById('wenjianPresencePanel');
  const ae = document.activeElement;
  if (!panel || !ae || !panel.contains(ae)) return null;
  const key = ae.getAttribute ? ae.getAttribute('data-pres-focus') : '';
  if (!key) return null;
  const st = { key: key };
  try {
    if (typeof ae.selectionStart === 'number') { st.start = ae.selectionStart; st.end = ae.selectionEnd; }
  } catch (e) {}
  return st;
}
function xpresenceRestoreFocus(st) {
  if (!st) return;
  const panel = document.getElementById('wenjianPresencePanel');
  if (!panel) return;
  const els = panel.querySelectorAll('[data-pres-focus]');
  for (let i = 0; i < els.length; i++) {
    if (els[i].getAttribute('data-pres-focus') === st.key) {
      try {
        els[i].focus({ preventScroll: true });
      } catch (e) {
        try { els[i].focus(); } catch (e2) {}
      }
      try {
        if (st.start !== undefined && typeof els[i].setSelectionRange === 'function') {
          els[i].setSelectionRange(st.start, st.end);
        }
      } catch (e) {}
      break;
    }
  }
}
function xpresenceIsActive() {
  if (!xIsLoggedIn()) return false;
  if (currentKey !== 'agents') return false;
  const ws = document.getElementById('workspace');
  if (!ws || ws.hidden) return false;
  const panel = document.getElementById('wenjianPresencePanel');
  if (!panel || panel.hidden) return false;
  if (document.visibilityState && document.visibilityState !== 'visible') return false;
  return true;
}
function xpresenceStart() {
  if (xpresRunning) return;
  xpresRunning = true;
  xpresTimer = setInterval(() => {
    if (!xpresenceIsActive()) { xpresenceLeave(); return; }
    xpresenceLoadPresence(false);
  }, 5000);
  xpresPushTimer = setInterval(() => {
    if (!xpresenceIsActive()) { xpresenceLeave(); return; }
    xpresenceLoadPushes(false);
  }, 15000);
}
function xpresenceLeave() {
  if (xpresTimer) { clearInterval(xpresTimer); xpresTimer = null; }
  if (xpresPushTimer) { clearInterval(xpresPushTimer); xpresPushTimer = null; }
  xpresRunning = false;
  xpresPresenceSeq++;
  xpresPushSeq++;
  xpresPresenceBusy = false;
  xpresPushBusy = false;
  xpresPresenceRetry = false;
  xpresPresenceRetryManual = false;
  xpresPushRetry = false;
  xpresPushRetryManual = false;
}
function xpresenceEnter() {
  if (!xpresenceIsActive()) { xpresenceLeave(); return; }
  xpresenceStart();
  xpresenceLoadPresence(false);
  xpresenceLoadPushes(false);
}
function xpresenceUpdateClockSkew(serverTime) {
  const el = document.getElementById('presenceClockSkew');
  if (!el) return;
  const ms = xpresParseTime(serverTime);
  if (ms === null) { el.hidden = true; el.textContent = ''; el.title = ''; return; }
  const diff = Date.now() - ms; // >0: 本地比服务器快
  const abs = Math.abs(diff);
  el.title = '服务器时间 server_time：' + String(serverTime);
  if (abs > 5000) {
    const sec = Math.round(abs / 1000);
    el.hidden = false;
    el.textContent = '时钟偏差提示：本地时间比服务器' + (diff > 0 ? '快 ' : '慢 ') + sec + ' 秒（server_time=' + String(serverTime) + '）';
  } else {
    el.hidden = true;
    el.textContent = '';
  }
}
function xpresenceUpdateAgoLabels() {
  const panel = document.getElementById('wenjianPresencePanel');
  if (!panel) return;
  const els = panel.querySelectorAll('[data-pres-ts]');
  for (let i = 0; i < els.length; i++) {
    els[i].textContent = xpresAgoText(els[i].getAttribute('data-pres-ts'));
  }
}
function xpresenceSetSendStatus(key, text, tone) {
  xpresSendStatus.set(key, { text: text || '', tone: tone || '' });
  const panel = document.getElementById('wenjianPresencePanel');
  if (!panel) return;
  const els = panel.querySelectorAll('[data-pres-send-status]');
  for (let i = 0; i < els.length; i++) {
    if (els[i].getAttribute('data-pres-send-status') === key) {
      els[i].textContent = text || '';
      els[i].className = 'mm-status wp-send-status' + (tone ? ' ' + tone : '');
    }
  }
}
function xpresenceBuildSendForm(d, key, draft) {
  const did = String(d && d.device_id || '');
  const form = xpresEl('div', 'wp-send-form');
  const row1 = xpresEl('div', 'cmp-row');
  const titleInp = xpresEl('input', 'wp-inp');
  titleInp.type = 'text';
  titleInp.placeholder = '标题（必填，如：请补拍现场方位照）';
  titleInp.spellcheck = false;
  titleInp.value = draft.title || '';
  titleInp.setAttribute('data-pres-field', 'title');
  titleInp.setAttribute('data-pres-focus', key + '|title');
  titleInp.oninput = () => { draft.title = titleInp.value; };
  row1.appendChild(titleInp);
  form.appendChild(row1);

  const bodyTa = xpresEl('textarea', 'wp-ta');
  bodyTa.placeholder = '正文（必填）';
  bodyTa.spellcheck = false;
  bodyTa.value = draft.body || '';
  bodyTa.setAttribute('data-pres-field', 'body');
  bodyTa.setAttribute('data-pres-focus', key + '|body');
  bodyTa.oninput = () => { draft.body = bodyTa.value; };
  form.appendChild(bodyTa);

  const row2 = xpresEl('div', 'cmp-row');
  const kindSel = xpresEl('select', 'wp-sel');
  kindSel.title = '推送类型 kind';
  XPUSH_KIND_ORDER.forEach(k => {
    const op = document.createElement('option');
    op.value = k;
    op.textContent = XPUSH_KIND_LABEL[k] + '（' + k + '）';
    kindSel.appendChild(op);
  });
  kindSel.value = XPUSH_KIND_ORDER.indexOf(draft.kind) >= 0 ? draft.kind : 'hint';
  kindSel.setAttribute('data-pres-field', 'kind');
  kindSel.setAttribute('data-pres-focus', key + '|kind');
  kindSel.onchange = () => { draft.kind = kindSel.value; };
  row2.appendChild(kindSel);

  const prioSel = xpresEl('select', 'wp-sel');
  prioSel.title = '优先级 priority';
  [['1', '普通（1）'], ['2', '重要（2）'], ['3', '紧急（3）']].forEach(pair => {
    const op = document.createElement('option');
    op.value = pair[0];
    op.textContent = pair[1];
    prioSel.appendChild(op);
  });
  prioSel.value = ['1', '2', '3'].indexOf(String(draft.priority || '1')) >= 0 ? String(draft.priority || '1') : '1';
  prioSel.setAttribute('data-pres-field', 'priority');
  prioSel.setAttribute('data-pres-focus', key + '|priority');
  prioSel.onchange = () => { draft.priority = prioSel.value; };
  row2.appendChild(prioSel);

  const caseInp = xpresEl('input', 'wp-inp');
  caseInp.type = 'text';
  caseInp.placeholder = '关联案件 ID（默认取设备 case_id，可改/清空）';
  caseInp.spellcheck = false;
  caseInp.value = draft.caseEdited ? String(draft.caseId || '') : String(d.case_id || '');
  caseInp.setAttribute('data-pres-field', 'case_id');
  caseInp.setAttribute('data-pres-focus', key + '|case');
  caseInp.oninput = () => { draft.caseId = caseInp.value; draft.caseEdited = true; };
  row2.appendChild(caseInp);
  form.appendChild(row2);

  const row3 = xpresEl('div', 'cmp-row');
  const sendBtn = xpresEl('button', 'act', '发送推送');
  sendBtn.type = 'button';
  sendBtn.disabled = !did || xpresSending.has(key);
  if (xpresSending.has(key)) sendBtn.textContent = '发送中…';
  const st = xpresEl('span', 'mm-status wp-send-status');
  st.setAttribute('data-pres-send-status', key);
  const cur = xpresSendStatus.get(key);
  if (cur) {
    st.textContent = cur.text || '';
    if (cur.tone) st.classList.add(cur.tone);
  } else if (!did) {
    st.textContent = '缺少 device_id，无法发送';
    st.classList.add('err');
  }
  sendBtn.onclick = () => { if (sendBtn.disabled) return; xpresenceSendPush(d, key, form, sendBtn); };
  row3.appendChild(sendBtn);
  row3.appendChild(st);
  form.appendChild(row3);
  return form;
}
async function xpresenceSendPush(d, key, formEl, btn) {
  if (xpresSending.has(key)) return;
  const did = String(d && d.device_id || '');
  if (!did) { xpresenceSetSendStatus(key, '缺少 device_id，无法发送', 'err'); return; }
  const q = (f) => {
    const el = formEl && formEl.querySelector ? formEl.querySelector('[data-pres-field="' + f + '"]') : null;
    return el ? String(el.value || '') : '';
  };
  const title = q('title').trim();
  const body = q('body').trim();
  const kind = q('kind') || 'hint';
  const priority = Math.max(1, Math.min(5, Number(q('priority')) || 1));
  const caseId = q('case_id').trim();
  if (!title) { xpresenceSetSendStatus(key, '请填写标题', 'err'); return; }
  if (!body) { xpresenceSetSendStatus(key, '请填写正文', 'err'); return; }
  xpresSending.add(key);
  if (btn) { btn.disabled = true; btn.textContent = '发送中…'; }
  xpresenceSetSendStatus(key, '正在调用 push.send…', '');
  const args = { device_id: did, title: title, body: body, kind: kind, priority: priority };
  if (caseId) args.case_id = caseId;
  const res = await xcomplianceAction('push.send', args);
  xpresSending.delete(key);
  if (btn && btn.isConnected) { btn.disabled = false; btn.textContent = '发送推送'; }
  if (res && res.ok) {
    const draft = xpresDraftOf(key);
    draft.title = '';
    draft.body = '';
    const ti = formEl && formEl.querySelector ? formEl.querySelector('[data-pres-field="title"]') : null;
    const bi = formEl && formEl.querySelector ? formEl.querySelector('[data-pres-field="body"]') : null;
    if (ti) ti.value = '';
    if (bi) bi.value = '';
    const okMsg = '发送成功' + (res.id ? ' · 推送 ID：' + res.id : '') + (res.message ? ' · ' + res.message : '');
    xpresenceSetSendStatus(key, okMsg, 'ok');
    if (typeof toast === 'function') toast('推送已发送' + (res.id ? '：' + res.id : ''));
    xpresenceLoadPushes(false);
  } else {
    const msg = (res && (res.message || res.error)) || '后端未返回有效响应';
    xpresenceSetSendStatus(key, '发送失败：' + msg, 'err');
    if (typeof toast === 'function') toast('推送发送失败：' + msg);
  }
}
function xpresenceBuildDeviceCard(d, idx) {
  const key = String(d.device_id || d.id || ('idx' + idx));
  const online = xpresIsOnline(d);
  const draft = xpresDraftOf(key);
  const card = xpresEl('div', 'wp-card');
  card.setAttribute('data-dev', String(d.device_id || ''));
  const head = xpresEl('div', 'wp-card-head');
  head.appendChild(xpresEl('span', 'badge ' + (online ? 'ok' : 'wp-off'), online ? '在线' : '离线'));
  const name = xpresEl('b', 'wp-dev-name', d.device_name || '未命名设备');
  head.appendChild(name);
  const ago = xpresEl('span', 'wp-ago', xpresAgoText(d.last_seen_at));
  ago.setAttribute('data-pres-ts', String(d.last_seen_at || ''));
  head.appendChild(ago);
  card.appendChild(head);

  const meta = xpresEl('div', 'wp-meta');
  const addMeta = (k, v) => {
    meta.appendChild(xpresEl('span', 'k', k));
    meta.appendChild(xpresEl('span', 'v', (v === undefined || v === null || v === '') ? '—' : String(v)));
  };
  const xAppMap = { wenjian: '闻简', meetingmaster: '闻简', xizhao: '犀照' };
  const appRaw = String(d.app || '');
  addMeta('应用', appRaw ? (xAppMap[appRaw] || (/^[a-z0-9_.-]+$/i.test(appRaw) ? '闻简' : appRaw)) : '—');
  addMeta('页面', xpresPageLabel(d.page));
  addMeta('活动', xpresActivityLabel(d.activity));
  addMeta('最后心跳', d.last_seen_at || '—');
  card.appendChild(meta);

  if (d.case_title) {
    const crow = xpresEl('div', 'wp-case-row');
    crow.appendChild(xpresEl('span', 'wp-muted', '关联案件'));
    crow.appendChild(xpresEl('span', 'wp-case-title', String(d.case_title)));
    card.appendChild(crow);
  }

  const actRow = xpresEl('div', 'wp-act-row');
  const formOpen = xpresFormOpen.has(key);
  const formEl = xpresenceBuildSendForm(d, key, draft);
  formEl.hidden = !formOpen;
  const formBtn = xpresEl('button', 'act', formOpen ? '收起发送表单' : '发送提示/文件提醒');
  formBtn.type = 'button';
  formBtn.onclick = () => {
    if (xpresFormOpen.has(key)) xpresFormOpen.delete(key); else xpresFormOpen.add(key);
    const open = xpresFormOpen.has(key);
    formEl.hidden = !open;
    formBtn.textContent = open ? '收起发送表单' : '发送提示/文件提醒';
  };
  actRow.appendChild(formBtn);
  card.appendChild(actRow);
  card.appendChild(formEl);
  return card;
}
function xpresenceRenderDevices(force) {
  const box = document.getElementById('presenceDevices');
  if (!box) return;
  const sig = JSON.stringify(xpresDevices);
  if (!force && sig === xpresDevicesSig) { xpresenceUpdateAgoLabels(); return; }
  xpresDevicesSig = sig;
  const focusState = xpresenceCaptureFocus();
  const panel = document.getElementById('wenjianPresencePanel');
  const panelScroll = panel ? panel.scrollTop : 0;
  box.innerHTML = '';
  if (!xpresDevices.length) {
    box.appendChild(xpresEl('div', 'ap-empty wp-empty', '暂无设备心跳记录 · 闻简端登录并上报心跳后在此显示'));
  } else {
    xpresDevices.forEach((d, i) => {
      if (d && typeof d === 'object') box.appendChild(xpresenceBuildDeviceCard(d, i));
    });
  }
  if (panel) panel.scrollTop = panelScroll;
  xpresenceRestoreFocus(focusState);
  xpresenceUpdateAgoLabels();
}
async function xpresenceOpenCase(caseId) {
  const cid = String(caseId || '').trim();
  if (!cid) return;
  let rows = [];
  try {
    const d = JSON.parse(await bridge.call('list', 'cases'));
    rows = Array.isArray(d && d.rows) ? d.rows : [];
  } catch (e) { rows = []; }
  const hit = rows.find(r => r && (String(r.id) === cid || String(r.case_no || '') === cid || String(r.case_id || '') === cid));
  if (!hit) {
    const ok = await xscanCopyText(cid);
    if (typeof toast === 'function') toast(ok ? ('案件列表未找到该 case_id，已复制：' + cid) : ('案件列表未找到该 case_id：' + cid));
    return;
  }
  const dl = document.getElementById('detailLayer');
  if (dl) dl.classList.remove('show');
  xzClearDetailCtx();
  try { if (typeof window.__kgCleanup === 'function') window.__kgCleanup(); } catch (e) {}
  window.__kgCleanup = null;
  xrunDetailCleanups();
  document.querySelectorAll('.rail-btn').forEach(x => x.classList.toggle('active', x.dataset.mod === '案件'));
  const pt = document.getElementById('pageTitle');
  if (pt) pt.innerHTML = '案件 <span class="tag">LOCAL DATA</span>';
  try { await xloadModule('cases', '案件'); } catch (e) {}
  const search = document.getElementById('wsSearch');
  if (search) search.value = cid;
  try { xapplyFilters(); } catch (e) {}
  const tbl = document.querySelector('#wsTable tbody');
  const hits = tbl ? tbl.querySelectorAll('tr').length : 0;
  if (typeof toast === 'function') toast('已切换到案件模块并筛选 "' + cid + '"，命中 ' + hits + ' 条');
}
function xpresencePushFilterValues() {
  const devEl = document.getElementById('pushFilterDevice');
  const stEl = document.getElementById('pushFilterStatus');
  const kdEl = document.getElementById('pushFilterKind');
  return {
    dev: devEl ? String(devEl.value || '').trim() : '',
    status: stEl ? String(stEl.value || '') : '',
    kind: kdEl ? String(kdEl.value || '') : ''
  };
}
function xpresenceFilteredPushes() {
  const f = xpresencePushFilterValues();
  const dev = f.dev.toLowerCase();
  return xpresPushCache.filter(p => {
    if (!p || typeof p !== 'object') return false;
    if (dev && !String(p.device_id || '').toLowerCase().includes(dev)) return false;
    if (f.status && String(p.status || '') !== f.status) return false;
    if (f.kind && String(p.kind || '') !== f.kind) return false;
    return true;
  });
}
function xpresenceBuildPushItem(p, idx) {
  const id = (p && p.id !== undefined && p.id !== null && p.id !== '') ? String(p.id) : '';
  const key = id || ('__idx_' + idx);
  const item = xpresEl('div', 'wp-push-item');
  const head = xpresEl('div', 'wp-push-head');
  const kind = String(p.kind || '');
  head.appendChild(xpresEl('span', 'badge ' + (XPUSH_KIND_TONE[kind] || ''), XPUSH_KIND_LABEL[kind] || '提示'));
  head.appendChild(xpresEl('b', 'wp-push-title-text', p.title || '（无标题）'));
  if (p.priority !== undefined && p.priority !== null && p.priority !== '') {
    const pr = Number(p.priority);
    const prLabel = Number.isFinite(pr) ? (XPUSH_PRIORITY_LABEL[pr] || '通知') : '通知';
    head.appendChild(xpresEl('span', 'badge ' + (pr >= 3 ? 'danger' : pr === 2 ? 'warn' : ''), prLabel));
  }
  const st = String(p.status || '');
  head.appendChild(xpresEl('span', 'badge ' + (XPUSH_STATUS_TONE[st] || ''), XPUSH_STATUS_LABEL[st] || '已记录'));
  head.appendChild(xpresEl('span', 'wp-push-time', xfmtShortTime(p.created_at || '')));
  item.appendChild(head);

  const meta = xpresEl('div', 'wp-push-refs');
  if (p.delivered_at) meta.appendChild(xpresEl('span', 'wp-muted', '送达 ' + xfmtShortTime(p.delivered_at)));
  if (p.read_at) meta.appendChild(xpresEl('span', 'wp-muted', '已读 ' + xfmtShortTime(p.read_at)));
  if (meta.childNodes.length) item.appendChild(meta);

  const fullBody = xhumanizeText(String(p.body == null ? '' : p.body), 1200);
  if (fullBody) {
    const expanded = xpresExpandedPushes.has(key);
    const shown = (expanded || fullBody.length <= 200) ? fullBody : fullBody.slice(0, 200) + '…';
    item.appendChild(xpresEl('div', 'wp-push-body', shown));
    if (fullBody.length > 200) {
      const more = xpresEl('button', 'wp-push-more', expanded ? '收起正文' : '展开全文（共 ' + fullBody.length + ' 字）');
      more.type = 'button';
      more.onclick = () => {
        if (xpresExpandedPushes.has(key)) xpresExpandedPushes.delete(key); else xpresExpandedPushes.add(key);
        xpresenceRenderPushes(true);
      };
      item.appendChild(more);
    }
  }

  const msg = xpresPushMsgs.get(key);
  const canAck = !!id && (st === 'pending' || st === 'delivered');
  if (canAck || msg) {
    const acts = xpresEl('div', 'wp-push-acts');
    if (canAck) {
      const busy = xpresAckBusy.has(key);
      const btn = xpresEl('button', 'act', busy ? '处理中…' : '标记已读');
      btn.type = 'button';
      btn.disabled = busy;
      btn.onclick = () => { if (btn.disabled) return; xpresenceAckPush(p, key); };
      acts.appendChild(btn);
    }
    if (msg) acts.appendChild(xpresEl('span', 'wp-push-msg' + (msg.tone ? ' ' + msg.tone : ''), msg.text || ''));
    item.appendChild(acts);
  }
  return item;
}
async function xpresenceAckPush(p, key) {
  if (!p || p.id === undefined || p.id === null || p.id === '') return;
  if (xpresAckBusy.has(key)) return;
  xpresAckBusy.add(key);
  xpresPushMsgs.set(key, { text: '正在调用 push.ack…', tone: '' });
  xpresenceRenderPushes(true);
  const res = await xcomplianceAction('push.ack', { ids: [p.id], action: 'read' });
  xpresAckBusy.delete(key);
  if (res && res.ok) {
    const okText = '标记已读成功' + (res.message ? '：' + res.message : '');
    xpresPushMsgs.set(key, { text: okText, tone: 'ok' });
    if (typeof toast === 'function') toast(okText);
    xpresenceLoadPushes(false);
  } else {
    const msg = (res && (res.message || res.error)) || '后端未返回有效响应';
    xpresPushMsgs.set(key, { text: '标记失败：' + msg, tone: 'err' });
    if (typeof toast === 'function') toast('标记已读失败：' + msg);
  }
  xpresenceRenderPushes(true);
}
function xpresenceRenderPushes(force) {
  const list = document.getElementById('pushList');
  if (!list) return;
  const f = xpresencePushFilterValues();
  const filtered = xpresenceFilteredPushes();
  const sig = JSON.stringify({
    e: xpresPushError, v: filtered, x: Array.from(xpresExpandedPushes),
    m: Array.from(xpresPushMsgs.entries()), a: Array.from(xpresAckBusy), f: f
  });
  if (!force && sig === xpresPushSig) return;
  xpresPushSig = sig;
  const scroll = list.scrollTop;
  list.innerHTML = '';
  if (xpresPushError) {
    const errEl = xpresEl('div', 'mm-status cmp-status err', xpresPushError);
    errEl.style.marginTop = '0';
    list.appendChild(errEl);
  }
  if (!filtered.length) {
    if (!xpresPushError) {
      const hasFilter = !!(f.dev || f.status || f.kind);
      list.appendChild(xpresEl('div', 'ap-empty', hasFilter ? '暂无推送记录（当前筛选无匹配）' : '暂无推送记录'));
    }
  } else {
    filtered.forEach((p, i) => list.appendChild(xpresenceBuildPushItem(p, i)));
  }
  list.scrollTop = scroll;
  const sub = document.getElementById('pushListSub');
  if (sub) {
    if (xpresPushError) sub.textContent = xpresPushError;
    else sub.textContent = '显示 ' + filtered.length + ' / 共 ' + xpresPushCache.length + ' 条 · 更新于 ' +
      (xpresPushLoadedAt ? new Date(xpresPushLoadedAt).toLocaleTimeString('zh-CN', { hour12: false }) : '—');
  }
}
function xpresenceApplyPresence(res, manual) {
  const errEl = document.getElementById('presenceError');
  if (!res || res.ok === false) {
    const msg = (res && (res.message || res.error)) || '后端未返回有效响应';
    if (errEl) { errEl.hidden = false; errEl.textContent = '读取闻简在线状态失败：' + msg; }
    const upd = document.getElementById('presenceUpdated');
    if (upd) upd.textContent = '刷新失败于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
    if (!xpresDevices.length) {
      const box = document.getElementById('presenceDevices');
      if (box) {
        box.innerHTML = '';
        box.appendChild(xpresEl('div', 'ap-empty wp-empty', '读取闻简在线状态失败：' + msg));
      }
      xpresDevicesSig = '';
    }
    if (manual && typeof toast === 'function') toast('读取闻简在线状态失败：' + msg);
    return;
  }
  if (errEl) { errEl.hidden = true; errEl.textContent = ''; }
  xpresDevices = Array.isArray(res.devices) ? res.devices : [];
  xpresenceUpdateClockSkew(res.server_time);
  const online = xpresDevices.filter(d => xpresIsOnline(d)).length;
  const offline = xpresDevices.length - online;
  const ob = document.getElementById('presenceOnlineBadge');
  const fb = document.getElementById('presenceOfflineBadge');
  if (ob) { ob.textContent = '在线 ' + online; ob.className = 'badge ' + (online > 0 ? 'ok' : 'wp-off'); }
  if (fb) { fb.textContent = '离线 ' + offline; fb.className = 'badge wp-off'; }
  const sub = document.getElementById('presenceSub');
  if (sub) sub.textContent = '在线 ' + online + ' / 共 ' + xpresDevices.length + ' 台设备 · 30 秒无心跳视为离线';
  xpresLastRefreshAt = Date.now();
  xpresenceRenderDevices(false);
  const upd = document.getElementById('presenceUpdated');
  if (upd) upd.textContent = '更新于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
  if (manual && typeof toast === 'function') toast('闻简实时状态已刷新');
}
function xpresenceApplyPushes(res, manual) {
  const list = document.getElementById('pushList');
  if (!res || res.ok === false) {
    const msg = (res && (res.message || res.error)) || '后端未返回有效响应';
    xpresPushError = '读取推送记录失败：' + msg;
    if (!xpresPushCache.length && list) {
      // 保留错误提示渲染，由 render 输出
    }
    xpresenceRenderPushes(true);
    if (manual && typeof toast === 'function') toast(xpresPushError);
    return;
  }
  xpresPushError = '';
  xpresPushCache = Array.isArray(res.pushes) ? res.pushes : [];
  xpresPushLoadedAt = Date.now();
  xpresenceRenderPushes(true);
  if (manual && typeof toast === 'function') toast('推送记录已刷新');
}
async function xpresenceLoadPresence(manual) {
  if (!xpresenceIsActive()) return;
  if (xpresPresenceBusy) {
    xpresPresenceRetry = true;
    if (manual) xpresPresenceRetryManual = true;
    return;
  }
  xpresPresenceBusy = true;
  const my = ++xpresPresenceSeq;
  try {
    const res = await xcomplianceAction('presence.list', {});
    if (my !== xpresPresenceSeq || !xpresenceIsActive()) return;
    xpresenceApplyPresence(res, manual);
  } finally {
    if (my === xpresPresenceSeq) {
      xpresPresenceBusy = false;
      if (xpresPresenceRetry) {
        const m = !!xpresPresenceRetryManual;
        xpresPresenceRetry = false;
        xpresPresenceRetryManual = false;
        setTimeout(() => { xpresenceLoadPresence(m); }, 120);
      }
    }
  }
}
async function xpresenceLoadPushes(manual) {
  if (!xpresenceIsActive()) return;
  if (xpresPushBusy) {
    xpresPushRetry = true;
    if (manual) xpresPushRetryManual = true;
    return;
  }
  xpresPushBusy = true;
  const my = ++xpresPushSeq;
  try {
    const res = await xcomplianceAction('push.list', { limit: 100 });
    if (my !== xpresPushSeq || !xpresenceIsActive()) return;
    xpresenceApplyPushes(res, manual);
  } finally {
    if (my === xpresPushSeq) {
      xpresPushBusy = false;
      if (xpresPushRetry) {
        const m = !!xpresPushRetryManual;
        xpresPushRetry = false;
        xpresPushRetryManual = false;
        setTimeout(() => { xpresenceLoadPushes(m); }, 120);
      }
    }
  }
}
function xappendCasePushPanel(box, caseId) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media wp-case-push';
  const head = xpresEl('div', 'cmp-row wp-cpr-row');
  const title = xpresEl('div', 'mm-title', '闻简主动推送');
  title.style.marginBottom = '0';
  const sum = xpresEl('span', 'mm-status wp-cpr-sum', '正在读取该案推送…');
  sum.style.marginTop = '0';
  const toggle = xpresEl('button', 'act wp-cpr-toggle', '展开');
  toggle.type = 'button';
  toggle.hidden = true;
  const refresh = xpresEl('button', 'act', '刷新');
  refresh.type = 'button';
  head.appendChild(title);
  head.appendChild(sum);
  head.appendChild(toggle);
  head.appendChild(refresh);
  wrap.appendChild(head);
  const listEl = xpresEl('div', 'wp-cpr-list');
  listEl.hidden = true;
  wrap.appendChild(listEl);
  box.appendChild(wrap);

  let disposed = false, seq = 0, busy = false, expanded = false, items = [];
  xregisterDetailCleanup(() => { disposed = true; seq++; });
  function renderList() {
    listEl.innerHTML = '';
    items.forEach(p => {
      const row = xpresEl('div', 'wp-cpr-item');
      const kind = String(p.kind || '');
      row.appendChild(xpresEl('span', 'badge ' + (XPUSH_KIND_TONE[kind] || ''), XPUSH_KIND_LABEL[kind] || kind || '未知类型'));
      row.appendChild(xpresEl('span', 'wp-push-title-text', p.title || '（无标题）'));
      const st = String(p.status || '');
      row.appendChild(xpresEl('span', 'badge ' + (XPUSH_STATUS_TONE[st] || ''), XPUSH_STATUS_LABEL[st] || st || '—'));
      row.appendChild(xpresEl('span', 'wp-push-time', p.created_at || ''));
      const b = String(p.body == null ? '' : p.body);
      if (b) row.appendChild(xpresEl('div', 'wp-push-body', b.length > 200 ? b.slice(0, 200) + '…' : b));
      listEl.appendChild(row);
    });
  }
  async function load(manual) {
    if (disposed || busy) return;
    busy = true;
    const my = ++seq;
    if (manual) refresh.disabled = true;
    sum.textContent = '正在读取该案推送…';
    sum.className = 'mm-status wp-cpr-sum';
    sum.style.marginTop = '0';
    const res = await xcomplianceAction('push.list', { case_id: String(caseId || ''), limit: 50 });
    busy = false;
    if (disposed || my !== seq) return;
    if (manual) refresh.disabled = false;
    if (!res || res.ok === false) {
      const msg = (res && (res.message || res.error)) || '后端未返回有效响应';
      items = [];
      sum.textContent = '读取该案推送失败：' + msg;
      sum.className = 'mm-status wp-cpr-sum err';
      toggle.hidden = true;
      listEl.hidden = true;
      listEl.innerHTML = '';
      if (manual && typeof toast === 'function') toast('读取该案推送失败：' + msg);
      return;
    }
    const raw = Array.isArray(res.pushes) ? res.pushes : [];
    const hasField = raw.some(p => p && Object.prototype.hasOwnProperty.call(p, 'case_id'));
    items = hasField ? raw.filter(p => p && String(p.case_id || '') === String(caseId || '')) : raw;
    const pending = items.filter(p => p && String(p.status || '') === 'pending').length;
    sum.textContent = '闻简提示 ' + items.length + ' 条' + (items.length ? '（待投递 ' + pending + '）' : '');
    toggle.hidden = items.length === 0;
    toggle.textContent = expanded ? '收起' : '展开';
    if (!items.length) {
      listEl.hidden = true;
      listEl.innerHTML = '';
    } else {
      listEl.hidden = !expanded;
      if (expanded) renderList();
    }
    if (manual && typeof toast === 'function') toast('该案闻简推送已刷新（' + items.length + ' 条）');
  }
  toggle.onclick = () => {
    expanded = !expanded;
    toggle.textContent = expanded ? '收起' : '展开';
    listEl.hidden = !expanded;
    if (expanded) renderList();
  };
  refresh.onclick = () => { if (!refresh.disabled) load(true); };
  load(false);
}

/* ---------- 案件详情 · 闻简动态（真实接口 GET /wenjian/steps、GET /wenjian/summary、POST /wenjian/steps/link） ----------
 * 接口基础地址与鉴权方式与本文件 xevidenceDetailJson / scene3d.js 保持一致：
 * 本机 8766 后端；WebView2 宿主会自动对本机 8765-8768 注入 X-Sync-Token，
 * 这里同时按需通过 bridge.call('sync.token') 读取令牌并显式携带（不硬编码令牌）。 */
const XWJ_API_BASE = (window.__xzApiBase || 'http://127.0.0.1:8766');
const XWJ_STEP_LIMIT = 100;
const XWJ_UNASSIGNED_LIMIT = 50;
const XWJ_SUMMARY_LIMIT = 50;
const XWJ_POLL_MS = 4000;
let xwjTokenCache = { value: '', at: 0 };
async function xwjGetSyncToken(force) {
  if (!force && xwjTokenCache.value && Date.now() - xwjTokenCache.at < 30000) return xwjTokenCache.value;
  let token = '';
  if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') {
    try {
      const t = await bridge.call('sync.token');
      if (t && typeof t === 'string') {
        const s = t.trim();
        if (s && !/^ERR\b/i.test(s)) token = s;
      }
    } catch (e) {}
  }
  xwjTokenCache = { value: token, at: Date.now() };
  return token;
}
/* 统一请求封装：返回解析后的 JSON；HTTP 非 2xx、非 JSON、ok=false 均抛出真实错误 */
async function xwjApiJson(path, opts, timeoutMs) {
  if (typeof fetch !== 'function') throw new Error('当前环境不支持 fetch');
  const o = opts || {};
  const method = String(o.method || 'GET').toUpperCase();
  const headers = { 'Accept': 'application/json' };
  const token = await xwjGetSyncToken(false);
  if (token) headers['X-Sync-Token'] = token;
  const init = { method: method, cache: 'no-store', headers: headers };
  let bodyStr;
  if (o.body !== undefined) {
    headers['Content-Type'] = 'application/json';
    bodyStr = typeof o.body === 'string' ? o.body : JSON.stringify(o.body);
    init.body = bodyStr;
  }
  /* 启用 HMAC 后，桌面 WebView 自身 POST 通过宿主消息桥 sync.sign 计算签名头
   * （密钥仅在 C 后端内存/DPAPI，不暴露给 JS）；未启用时返回空对象不影响请求。 */
  if (method === 'POST' && typeof window.xzSignHeaders === 'function') {
    try {
      const sh = await window.xzSignHeaders('POST', path, bodyStr === undefined ? '' : bodyStr);
      Object.assign(headers, sh || {});
    } catch (e) {}
  }
  const ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null;
  const timer = setTimeout(() => { try { if (ctrl) ctrl.abort(); } catch (e) {} }, timeoutMs || 8000);
  if (ctrl) init.signal = ctrl.signal;
  let res = null;
  try {
    res = await fetch(XWJ_API_BASE + path, init);
  } catch (e) {
    clearTimeout(timer);
    if (e && e.name === 'AbortError') throw new Error('请求超时');
    throw new Error('后端不可达（' + (e && e.message ? e.message : e) + '）');
  }
  let text = '';
  try { text = await res.text(); } catch (e) { text = ''; }
  clearTimeout(timer);
  let data = null;
  try { data = text ? JSON.parse(text) : null; } catch (e) { data = null; }
  if (res.status === 401) xwjTokenCache = { value: '', at: 0 };
  if (!res.ok) {
    const msg = (data && (data.error || data.message || (data.code === 'E_RBAC_FORBIDDEN' ? '权限不足' : ''))) || ('HTTP ' + res.status);
    if (res.status === 403) { try { toast('请求被拒绝（403）：' + msg); } catch (e) {} }
    throw new Error(msg);
  }
  if (data === null || typeof data !== 'object') throw new Error('后端返回了无法解析的内容');
  if (data.ok === false) throw new Error(data.error || data.message || '后端返回失败');
  return data;
}
function xwjText(v) { return v === null || v === undefined ? '' : String(v); }
function xwjAbbr(v, n) {
  const s = xwjText(v);
  const max = n || 12;
  return s.length > max ? s.slice(0, max) + '…' : s;
}
function xwjParseTimeMs(v) {
  if (v === null || v === undefined || v === '') return null;
  if (typeof v === 'number') {
    const ms = v < 1e12 ? v * 1000 : v;
    return Number.isFinite(ms) ? ms : null;
  }
  const s = String(v).trim();
  if (!s) return null;
  if (/^\d{10,13}$/.test(s)) {
    const n = Number(s);
    return n < 1e12 ? n * 1000 : n;
  }
  let ms = Date.parse(s);
  if (!Number.isFinite(ms) && /^\d{4}-\d{2}-\d{2} \d{2}:\d{2}/.test(s)) ms = Date.parse(s.replace(' ', 'T'));
  return Number.isFinite(ms) ? ms : null;
}
function xwjFmtTime(v) {
  const raw = xwjText(v).trim();
  if (!raw) return '—';
  const ms = xwjParseTimeMs(v);
  if (ms === null) return raw;
  const d = new Date(ms);
  const p = n => String(n).padStart(2, '0');
  return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' ' +
    p(d.getHours()) + ':' + p(d.getMinutes()) + ':' + p(d.getSeconds());
}
function xwjStepTime(s) {
  if (!s || typeof s !== 'object') return '';
  if (s.created_at !== undefined && s.created_at !== null && s.created_at !== '') return s.created_at;
  return s.received_at !== undefined && s.received_at !== null ? s.received_at : '';
}
/* detail 字段后端可能返回对象（解析后的 JSON）或字符串 */
function xwjDetailText(v) {
  if (v === null || v === undefined) return '';
  if (typeof v === 'string') return v.trim();
  if (typeof v === 'object') {
    try {
      const c = JSON.stringify(v);
      if (!c || c === '{}' || c === '[]') return '';
      return JSON.stringify(v, null, 2) || c;
    } catch (e) { return String(v); }
  }
  return String(v);
}
function xwjSortSteps(list) {
  const arr = Array.isArray(list) ? list : [];
  return arr.map((s, i) => {
    const a = xwjParseTimeMs(s && s.created_at);
    const b = xwjParseTimeMs(s && s.received_at);
    const ms = Math.max(a === null ? -Infinity : a, b === null ? -Infinity : b);
    return { s: s, ms: Number.isFinite(ms) ? ms : -Infinity, i: i };
  }).sort((x, y) => {
    if (x.ms !== y.ms) return y.ms - x.ms; // 最新步骤在前；无时间时保持后端原顺序
    return x.i - y.i;
  }).map(x => x.s);
}
function xwjIsLinked(s) {
  if (!s || typeof s !== 'object') return false;
  if (Object.prototype.hasOwnProperty.call(s, 'linked')) {
    const v = s.linked;
    return v === true || v === 1 || v === '1' || v === 'true';
  }
  return xwjText(s.linked_case_id).trim() !== '';
}
function xwjStatusTone(status) {
  const s = xwjText(status).toLowerCase();
  if (!s) return '';
  if (/fail|error|err|失败|异常|拒绝/.test(s)) return 'danger';
  if (/success|succeed|done|complete|finish|ok$|^ok|成功|完成/.test(s)) return 'ok';
  if (/pending|waiting|queued|待|排队/.test(s)) return 'warn';
  if (/run|start|doing|progress|进行|开始|执行中/.test(s)) return 'violet';
  return '';
}
/* refs 字段兼容对象/JSON 字符串/数组；抽取 captureId / taskId / meetingId / evidenceRef 等关联对象 */
function xwjNormalizeRefs(raw) {
  let obj = raw;
  if (typeof raw === 'string') {
    const s = raw.trim();
    if (!s) return [];
    try { obj = JSON.parse(s); } catch (e) { return [{ key: 'refs', value: s }]; }
  }
  if (obj === null || obj === undefined) return [];
  if (typeof obj !== 'object') return [{ key: 'refs', value: String(obj) }];
  const alias = {
    captureid: 'captureId', capture_id: 'captureId', capture: 'captureId',
    taskid: 'taskId', task_id: 'taskId', task: 'taskId',
    meetingid: 'meetingId', meeting_id: 'meetingId', meeting: 'meetingId',
    evidenceref: 'evidenceRef', evidence_ref: 'evidenceRef', evidence: 'evidenceRef'
  };
  const out = [];
  const push = (key, value) => {
    if (value === null || value === undefined || value === '') return;
    let v = value;
    if (typeof v === 'object') { try { v = JSON.stringify(v); } catch (e) { v = String(v); } }
    v = String(v).trim();
    if (!v) return;
    out.push({ key: String(key || 'ref'), value: v });
  };
  const pickId = (o, canon) => {
    let keys = ['id', 'capture_id', 'captureId', 'task_id', 'taskId', 'meeting_id', 'meetingId', 'evidence_ref', 'evidenceRef', 'ref', 'value', 'code'];
    if (canon === 'evidenceRef') keys = ['evidenceRef', 'evidence_ref', 'evidenceCode', 'evidence_code', 'code', 'id', 'value', 'ref'];
    for (let i = 0; i < keys.length; i++) {
      const v = o[keys[i]];
      if (v !== undefined && v !== null && v !== '' && typeof v !== 'object') return v;
    }
    return undefined;
  };
  function walk(o, depth, prefix) {
    if (!o || typeof o !== 'object' || depth > 2) return;
    if (Array.isArray(o)) {
      o.forEach(it => {
        if (it && typeof it === 'object') walk(it, depth + 1, prefix);
        else push(prefix || 'refs', it);
      });
      return;
    }
    /* 兼容 [{type:'capture', id:'...'}] / {kind:'meeting', ref:'...'} 这类带类型标记的引用对象 */
    const typeVal = o.type !== undefined ? o.type : (o.kind !== undefined ? o.kind : (o.ref_type !== undefined ? o.ref_type : o.refType));
    if (typeVal !== undefined && typeVal !== null && typeof typeVal !== 'object') {
      const tl = String(typeVal).toLowerCase().replace(/[\s-]/g, '_');
      const tcanon = alias[tl] || alias[tl.replace(/_/g, '')] || null;
      if (tcanon) {
        const idv = pickId(o, tcanon);
        if (idv !== undefined) { push(tcanon, idv); return; }
      }
    }
    Object.keys(o).forEach(k => {
      const v = o[k];
      const lk = String(k).toLowerCase().replace(/[\s-]/g, '_');
      const canon = alias[lk] || alias[lk.replace(/_/g, '')] || null;
      if (v && typeof v === 'object' && !Array.isArray(v)) {
        if (canon) {
          const idv = pickId(v, canon);
          if (idv !== undefined) push(canon, idv);
          else walk(v, depth + 1, canon);
        } else walk(v, depth + 1, prefix ? prefix + '.' + String(k) : String(k));
      } else if (Array.isArray(v)) {
        v.forEach(it => {
          if (it && typeof it === 'object') walk(it, depth + 1, canon || k);
          else push(canon || k, it);
        });
      } else if (v !== null && v !== undefined && v !== '') {
        push(canon || String(k), v);
      }
    });
  }
  walk(obj, 0, '');
  const seen = {};
  const res = [];
  out.forEach(p => {
    const sig = p.key + '|' + p.value;
    if (!seen[sig]) { seen[sig] = 1; res.push(p); }
  });
  return res.slice(0, 24);
}
function xappendWenjianStepsPanel(box, caseId) {
  const cid = String(caseId == null ? '' : caseId).trim();
  const wrap = document.createElement('div');
  wrap.className = 'meeting-media wjs-panel';
  wrap.setAttribute('data-wjs-panel', '1');

  const head = xel('div', 'wjs-head');
  const titleWrap = xel('div', 'wjs-title-wrap');
  titleWrap.appendChild(xel('div', 'mm-title', '闻简动态'));
  const sub = xel('span', 'wjs-sub', cid ? ('当前案件 ' + cid) : '未选择案件：请先在案件列表打开案件');
  titleWrap.appendChild(sub);
  head.appendChild(titleWrap);

  const tools = xel('div', 'wjs-tools');
  const featSel = document.createElement('select');
  featSel.className = 'wjs-sel';
  featSel.title = '按功能（feature）过滤';
  const optAll = document.createElement('option');
  optAll.value = '';
  optAll.textContent = '全部功能';
  featSel.appendChild(optAll);
  tools.appendChild(featSel);
  const updated = xel('span', 'wjs-updated', '');
  tools.appendChild(updated);
  const linkAllBtn = xel('button', 'act wjs-link-all', '关联全部未关联步骤');
  linkAllBtn.type = 'button';
  linkAllBtn.hidden = true;
  tools.appendChild(linkAllBtn);
  const refreshBtn = xel('button', 'act', '刷新');
  refreshBtn.type = 'button';
  tools.appendChild(refreshBtn);
  head.appendChild(tools);
  wrap.appendChild(head);

  const errEl = xel('div', 'wjs-err', '');
  errEl.hidden = true;
  wrap.appendChild(errEl);
  const msgEl = xel('div', 'wjs-msg', '');
  msgEl.hidden = true;
  wrap.appendChild(msgEl);
  const hintEl = xel('div', 'wjs-hint', '橙色标识为未关联步骤，可单条或全部关联到当前案件');
  hintEl.hidden = true;
  wrap.appendChild(hintEl);

  /* 摘要区：后端文本一律走 textContent 渲染，防止 XSS */
  const sumBox = xel('div', 'wjs-summary');
  const sumHead = xel('div', 'wjs-sum-head');
  const sumBadge = xel('span', 'badge', '摘要');
  sumHead.appendChild(sumBadge);
  const sumMeta = xel('span', 'wjs-sum-meta', '正在读取摘要…');
  sumHead.appendChild(sumMeta);
  sumBox.appendChild(sumHead);
  const featRow = xel('div', 'wjs-feats');
  sumBox.appendChild(featRow);
  const sumTextEl = xel('div', 'wjs-sum-text', '');
  sumBox.appendChild(sumTextEl);
  wrap.appendChild(sumBox);

  /* 整理动态：合并时间线（GET /case/wenjian-timeline）中的整理摘要（digest） */
  const tlBox = xel('div', 'wjs-summary');
  const tlHead = xel('div', 'wjs-sum-head');
  tlHead.appendChild(xel('span', 'badge', '整理动态'));
  const tlMeta = xel('span', 'wjs-sum-meta', '正在读取整理动态…');
  tlHead.appendChild(tlMeta);
  tlBox.appendChild(tlHead);
  const tlListEl = xel('div', 'wjs-tl-list');
  tlBox.appendChild(tlListEl);
  wrap.appendChild(tlBox);

  /* 步骤时间线 */
  const listEl = xel('div', 'wjs-list');
  wrap.appendChild(listEl);
  box.appendChild(wrap);

  let disposed = false;
  let pollTimer = null;
  let stepsSeq = 0, summarySeq = 0, timelineSeq = 0;
  let stepsBusy = false, summaryBusy = false;
  let steps = [];
  let summary = null;
  let timeline = null;
  let stepsError = '', summaryError = '', timelineError = '';
  let lastStepsAt = 0, lastSummaryAt = 0, lastTimelineAt = 0;
  const timelineExpanded = new Set();
  let selectedFeature = '';
  let featureOptionsSig = '';
  let listSig = '';
  let loadedOnce = false;
  const expandedIds = new Set();
  const linkBusy = new Set();
  let linkAllBusy = false;

  function cleanup() {
    if (disposed) return;
    disposed = true;
    stepsSeq++;
    summarySeq++;
    timelineSeq++;
    stepsBusy = false;
    summaryBusy = false;
    if (pollTimer) { clearInterval(pollTimer); pollTimer = null; }
    document.removeEventListener('visibilitychange', onVisibility);
    window.removeEventListener('pagehide', cleanup);
    window.removeEventListener('beforeunload', cleanup);
  }
  xregisterDetailCleanup(cleanup);
  window.addEventListener('pagehide', cleanup);
  window.addEventListener('beforeunload', cleanup);
  document.addEventListener('visibilitychange', onVisibility);

  function setMsg(text, tone) {
    if (disposed) return;
    msgEl.textContent = text || '';
    msgEl.className = 'wjs-msg' + (tone ? ' ' + tone : '');
    msgEl.hidden = !text;
  }
  function collectFeatures() {
    const arr = [];
    const seen = {};
    const add = f => {
      const s = xwjText(f).trim();
      if (!s || seen[s]) return;
      seen[s] = 1;
      arr.push(s);
    };
    steps.forEach(s => { if (s) add(s.feature); });
    if (summary && Array.isArray(summary.features)) {
      summary.features.forEach(f => {
        if (f && typeof f === 'object') add(f.feature !== undefined ? f.feature : f.name);
        else add(f);
      });
    }
    return arr;
  }
  function renderFeatureOptions(force) {
    if (disposed) return;
    const feats = collectFeatures();
    if (selectedFeature && feats.indexOf(selectedFeature) < 0) selectedFeature = '';
    const sig = JSON.stringify(feats);
    if (!force && sig === featureOptionsSig) {
      if (featSel.value !== selectedFeature) featSel.value = selectedFeature;
      return;
    }
    featureOptionsSig = sig;
    featSel.innerHTML = '';
    const o0 = document.createElement('option');
    o0.value = '';
    o0.textContent = '全部功能';
    featSel.appendChild(o0);
    feats.forEach(f => {
      const o = document.createElement('option');
      o.value = f;
      o.textContent = f;
      featSel.appendChild(o);
    });
    featSel.value = selectedFeature;
  }
  function renderSummary() {
    if (disposed) return;
    sumBadge.className = 'badge';
    sumMeta.className = 'wjs-sum-meta';
    featRow.innerHTML = '';
    if (summaryError) {
      sumMeta.className = 'wjs-sum-meta err';
      sumMeta.textContent = summaryError;
      sumTextEl.textContent = summary && summary.summary_text ? xwjText(summary.summary_text) : '';
      return;
    }
    if (!summary) {
      sumMeta.textContent = summaryBusy ? '正在读取摘要…' : '尚未读取摘要';
      sumTextEl.textContent = '';
      return;
    }
    const llmRaw = summary.llm;
    const llmOn = llmRaw === true || llmRaw === 1 || llmRaw === '1' || llmRaw === 'true';
    const llmOff = llmRaw === false || llmRaw === 0 || llmRaw === '0' || llmRaw === 'false';
    sumBadge.textContent = llmOn ? 'LLM 摘要' : (llmOff ? '规则摘要' : '摘要');
    sumBadge.className = 'badge' + (llmOn ? ' violet' : '');
    const metaBits = [];
    if (summary.total !== undefined && summary.total !== null) metaBits.push('共 ' + summary.total + ' 条步骤');
    if (summary.generated_at) metaBits.push('生成于 ' + xwjFmtTime(summary.generated_at));
    sumMeta.textContent = metaBits.join(' · ') || '摘要';
    const feats = Array.isArray(summary.features) ? summary.features : [];
    feats.forEach(f => {
      if (!f) return;
      let name = '', count = '';
      if (typeof f === 'object') {
        name = xwjText(f.feature !== undefined ? f.feature : f.name);
        count = (f.count !== undefined && f.count !== null) ? String(f.count) : '';
      } else {
        name = xwjText(f);
      }
      if (!name && count === '') return;
      featRow.appendChild(xel('span', 'wjs-feat-chip', name + (count !== '' ? ' ' + count : '')));
    });
    const txt = xwjText(summary.summary_text).trim();
    sumTextEl.textContent = txt || '暂无摘要';
  }
  /* 整理动态渲染：只展示 type=digest 的整理摘要/事实，步骤事件由下方主时间线展示 */
  function renderTimeline() {
    if (disposed) return;
    tlListEl.innerHTML = '';
    if (timelineError) {
      tlMeta.className = 'wjs-sum-meta err';
      tlMeta.textContent = timelineError;
      return;
    }
    tlMeta.className = 'wjs-sum-meta';
    if (!cid) {
      tlMeta.textContent = '未选择案件：请先在案件列表打开案件';
      return;
    }
    if (!timeline) {
      tlMeta.textContent = '正在读取整理动态…';
      return;
    }
    const arr = Array.isArray(timeline.timeline) ? timeline.timeline.filter(x => x && typeof x === 'object') : [];
    const digests = arr.filter(x => xwjText(x.type) === 'digest');
    const stepN = arr.filter(x => xwjText(x.type) === 'step').length;
    tlMeta.textContent = '整理摘要 ' + digests.length + ' 条 · 事件共 ' + arr.length + ' 条';
    if (!digests.length) {
      tlListEl.appendChild(xel('div', 'wjs-empty',
        stepN ? ('暂无整理摘要（时间线含 ' + stepN + ' 条步骤事件）') : '暂无整理摘要'));
      return;
    }
    digests.forEach((d, i) => {
      const key = 'tl:' + (d.id !== undefined && d.id !== null && d.id !== '' ? String(d.id) : ('ix' + i));
      const item = xel('div', 'wjs-digest');
      const h = xel('div', 'wjs-item-head');
      h.appendChild(xel('span', 'wjs-time', xwjFmtTime(d.at || d.updated_at || d.created_at)));
      h.appendChild(xel('span', 'badge ok', '整理摘要'));
      const imp = Number(d.importance);
      if (Number.isFinite(imp) && imp > 0) h.appendChild(xel('span', 'wjs-feature', '重要度 ' + imp.toFixed(2)));
      item.appendChild(h);
      const title = xwjText(d.title).trim();
      item.appendChild(xel('div', 'wjs-step', title || '（无标题摘要）'));
      const tagsRaw = xwjText(d.tags).trim();
      if (tagsRaw) {
        const tagsEl = xel('div', 'wjs-feats');
        tagsRaw.split(/[,，]/).forEach(t => {
          const s = t.trim();
          if (s) tagsEl.appendChild(xel('span', 'wjs-feat-chip', s));
        });
        if (tagsEl.childNodes.length) item.appendChild(tagsEl);
      }
      const content = xwjText(d.content).trim();
      if (content) {
        const expanded = timelineExpanded.has(key);
        const short = content.length > 160 ? content.slice(0, 160) + '…' : content;
        item.appendChild(xel('div', 'wjs-detail', expanded ? content : short));
        if (content.length > 160) {
          const more = xel('button', 'wjs-more', expanded ? '收起' : ('展开（共 ' + content.length + ' 字）'));
          more.type = 'button';
          more.onclick = () => {
            if (timelineExpanded.has(key)) timelineExpanded.delete(key); else timelineExpanded.add(key);
            renderTimeline();
          };
          item.appendChild(more);
        }
      }
      tlListEl.appendChild(item);
    });
  }
  function visibleSteps() {
    if (!selectedFeature) return steps;
    return steps.filter(s => s && xwjText(s.feature).trim() === selectedFeature);
  }
  function unlinkedSteps() {
    return steps.filter(s => s && !xwjIsLinked(s) && s.step_id !== undefined && s.step_id !== null && s.step_id !== '');
  }
  function stepItemKey(s, idx) {
    if (s && s.step_id !== undefined && s.step_id !== null && s.step_id !== '') return 'id:' + String(s.step_id);
    return 'ix:' + idx + ':' + xwjText(s && s.session_id) + ':' + xwjText(s && s.created_at);
  }
  function updateLinkAll() {
    if (disposed) return;
    const n = unlinkedSteps().length;
    hintEl.hidden = n === 0;
    if (!n) {
      linkAllBtn.hidden = true;
      linkAllBtn.disabled = true;
      linkAllBtn.textContent = '关联全部未关联步骤';
      linkAllBtn.title = '';
      return;
    }
    linkAllBtn.hidden = false;
    linkAllBtn.textContent = linkAllBusy ? '关联中…' : ('关联全部未关联步骤（' + n + '）');
    linkAllBtn.disabled = !cid || linkAllBusy || linkBusy.size > 0;
    linkAllBtn.title = cid ? ('将 ' + n + ' 条未关联步骤关联到当前案件 ' + cid) : '请先选择案件后再关联';
  }
  function buildRefChip(r) {
    const key = r.key, val = r.value;
    const isEvidence = key === 'evidenceRef' && typeof xcapOpenEvidence === 'function';
    const chip = xel('span', 'wjs-chip' + (key === 'captureId' ? ' capture' : '') + (isEvidence ? ' clickable' : ''));
    chip.textContent = key + '：' + xwjAbbr(val, 16);
    chip.title = key + '：' + val + (isEvidence ? '（点击在证据模块查看）' : '（点击复制）');
    const onAct = async () => {
      if (isEvidence) {
        try { await xcapOpenEvidence(val, ''); } catch (e) {
          if (typeof toast === 'function') toast('打开证据查看失败：' + (e && e.message ? e.message : e));
        }
        return;
      }
      if (typeof xscanCopyText === 'function') {
        const ok = await xscanCopyText(val);
        if (typeof toast === 'function') toast(ok ? ('已复制 ' + key + '：' + val) : '复制失败，请手动选择复制');
      }
    };
    chip.onclick = onAct;
    if (isEvidence) {
      chip.setAttribute('role', 'button');
      chip.setAttribute('tabindex', '0');
      chip.onkeydown = (e) => {
        if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); onAct(); }
      };
    }
    return chip;
  }
  function buildStepItem(s, key) {
    const linked = xwjIsLinked(s);
    const item = xel('div', 'wjs-item' + (linked ? '' : ' unlinked'));
    const headEl = xel('div', 'wjs-item-head');
    headEl.appendChild(xel('span', 'wjs-time', xwjFmtTime(xwjStepTime(s))));
    const devName = xwjText(s.device_name).trim() || xwjText(s.device_id).trim() || '未知设备';
    const devEl = xel('span', 'wjs-dev', devName);
    if (s.device_id !== undefined && s.device_id !== null && s.device_id !== '') devEl.title = 'device_id：' + xwjText(s.device_id);
    headEl.appendChild(devEl);
    const feature = xwjText(s.feature).trim();
    if (feature) headEl.appendChild(xel('span', 'wjs-feature', feature));
    const st = xwjText(s.status).trim();
    if (st) headEl.appendChild(xel('span', 'badge ' + xwjStatusTone(st), st));
    headEl.appendChild(xel('span', 'badge ' + (linked ? 'ok' : 'warn'), linked ? '已关联' : '未关联'));
    item.appendChild(headEl);

    const stepName = xwjText(s.step).trim();
    if (stepName) item.appendChild(xel('div', 'wjs-step', stepName));
    const detail = xwjDetailText(s.detail);
    if (detail) {
      const expanded = expandedIds.has(key);
      const short = detail.length > 180 ? detail.slice(0, 180) + '…' : detail;
      item.appendChild(xel('div', 'wjs-detail', expanded ? detail : short));
      if (detail.length > 180) {
        const more = xel('button', 'wjs-more', expanded ? '收起详情' : ('展开详情（共 ' + detail.length + ' 字）'));
        more.type = 'button';
        more.onclick = () => {
          if (expandedIds.has(key)) expandedIds.delete(key); else expandedIds.add(key);
          renderSteps(true);
        };
        item.appendChild(more);
      }
    }
    const refs = xwjNormalizeRefs(s.refs);
    if (refs.length) {
      const refsEl = xel('div', 'wjs-refs');
      refsEl.appendChild(xel('span', 'wjs-refs-label', '关联对象'));
      refs.forEach(r => refsEl.appendChild(buildRefChip(r)));
      item.appendChild(refsEl);
    }
    const linkedCid = xwjText(s.linked_case_id).trim();
    if (linked && linkedCid) item.appendChild(xel('div', 'wjs-linked-case', '已关联案件：' + linkedCid));

    if (!linked && s.step_id !== undefined && s.step_id !== null && s.step_id !== '') {
      const sid = String(s.step_id);
      const acts = xel('div', 'wjs-item-acts');
      const busy = linkBusy.has(sid);
      const btn = xel('button', 'act', busy ? '关联中…' : '关联到当前案件');
      btn.type = 'button';
      btn.disabled = !cid || busy || linkAllBusy;
      if (!cid) btn.title = '请先选择案件后再关联';
      else if (!busy) btn.title = '将步骤 ' + sid + ' 关联到当前案件 ' + cid;
      btn.onclick = () => { linkSteps([sid]); };
      acts.appendChild(btn);
      item.appendChild(acts);
    }
    return item;
  }
  function renderSteps(force) {
    if (disposed) return;
    const vis = visibleSteps();
    const sig = JSON.stringify({
      f: selectedFeature, e: stepsError, lo: loadedOnce, c: cid,
      s: steps, x: Array.from(expandedIds), lb: Array.from(linkBusy), ab: linkAllBusy
    });
    if (!force && sig === listSig) return;
    listSig = sig;
    const scrollTop = listEl.scrollTop;
    const frag = document.createDocumentFragment();
    if (!loadedOnce && !steps.length && !stepsError) {
      frag.appendChild(xel('div', 'wjs-empty', '正在读取闻简步骤…'));
    } else if (!vis.length) {
      frag.appendChild(xel('div', 'wjs-empty', selectedFeature ? '暂无闻简步骤（当前功能筛选无匹配）' : '暂无闻简步骤'));
    } else {
      const tl = xel('div', 'wjs-tl');
      vis.forEach((s, i) => {
        const idx = steps.indexOf(s);
        tl.appendChild(buildStepItem(s, stepItemKey(s, idx < 0 ? i : idx)));
      });
      frag.appendChild(tl);
    }
    listEl.innerHTML = '';
    listEl.appendChild(frag);
    listEl.scrollTop = scrollTop;
  }
  function updateErrorBanner() {
    if (disposed) return;
    const parts = [];
    if (stepsError) parts.push(stepsError);
    if (summaryError) parts.push(summaryError);
    if (timelineError) parts.push(timelineError);
    errEl.textContent = parts.join('\n');
    errEl.hidden = parts.length === 0;
  }
  function updateUpdatedText() {
    if (disposed) return;
    const bits = [];
    if (lastStepsAt) bits.push('步骤更新于 ' + new Date(lastStepsAt).toLocaleTimeString('zh-CN', { hour12: false }));
    if (stepsError) bits.push('刷新失败');
    updated.textContent = bits.join(' · ');
    updated.title = stepsError || '';
  }
  function panelActive() {
    if (disposed) return false;
    if (!wrap.isConnected) return false;
    const dl = document.getElementById('detailLayer');
    if (!dl || !dl.classList.contains('show')) return false;
    if (document.visibilityState && document.visibilityState !== 'visible') return false;
    if (typeof xIsLoggedIn === 'function' && !xIsLoggedIn()) return false;
    return true;
  }
  function onVisibility() {
    if (disposed) return;
    if (document.visibilityState && document.visibilityState !== 'visible') return;
    if (!panelActive()) return;
    loadSteps({ force: false });
    if (!summary || summaryError || (Date.now() - lastSummaryAt > 60000)) loadSummary({ force: false });
    if (!timeline || timelineError || (Date.now() - lastTimelineAt > 60000)) loadTimeline({ force: false });
  }
  async function loadSteps(opts) {
    if (disposed) return;
    const force = !!(opts && opts.force);
    if (stepsBusy && !force) return;
    stepsBusy = true;
    const my = ++stepsSeq;
    let errMsg = '', mergedSteps = null;
    try {
      const qs = '?limit=' + XWJ_STEP_LIMIT + (cid ? ('&case_id=' + encodeURIComponent(cid)) : '');
      const pCase = xwjApiJson('/wenjian/steps' + qs, { method: 'GET' }, 8000).then(
        d => ({ ok: true, d: d }), e => ({ ok: false, e: e }));
      /* 后端支持 unassigned=1 过滤未关联步骤；客户端再做一次 linked=0 过滤兜底，避免旧版后端忽略参数时混入已关联步骤 */
      const pUn = cid ? xwjApiJson('/wenjian/steps?limit=' + XWJ_UNASSIGNED_LIMIT + '&unassigned=1', { method: 'GET' }, 8000).then(
        d => ({ ok: true, d: d }), e => ({ ok: false, e: e })) : Promise.resolve(null);
      const rs = await Promise.all([pCase, pUn]);
      const rCase = rs[0], rUn = rs[1];
      if (!rCase || !rCase.ok) {
        const e = rCase && rCase.e;
        errMsg = e && e.message ? e.message : String(e);
      } else {
        const list = Array.isArray(rCase.d.steps) ? rCase.d.steps.filter(s => s && typeof s === 'object') : [];
        if (rUn && rUn.ok && rUn.d && Array.isArray(rUn.d.steps)) {
          const seen = {};
          list.forEach(s => { if (s.step_id !== undefined && s.step_id !== null && s.step_id !== '') seen[String(s.step_id)] = 1; });
          rUn.d.steps.forEach(s => {
            if (!s || typeof s !== 'object') return;
            if (xwjIsLinked(s)) return;
            const k = (s.step_id !== undefined && s.step_id !== null && s.step_id !== '') ? String(s.step_id) : '';
            if (k && seen[k]) return;
            if (k) seen[k] = 1;
            list.push(s);
          });
        }
        mergedSteps = xwjSortSteps(list);
      }
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed || my !== stepsSeq) return;
    stepsBusy = false;
    loadedOnce = true;
    if (errMsg) {
      stepsError = '读取闻简步骤失败：' + errMsg;
    } else {
      stepsError = '';
      steps = mergedSteps || [];
      lastStepsAt = Date.now();
    }
    updateErrorBanner();
    renderFeatureOptions(false);
    updateLinkAll();
    renderSteps(false);
    updateUpdatedText();
  }
  async function loadSummary(opts) {
    if (disposed) return;
    const force = !!(opts && opts.force);
    if (summaryBusy && !force) return;
    summaryBusy = true;
    const my = ++summarySeq;
    if (!summary && !summaryError) renderSummary();
    let data = null, errMsg = '';
    try {
      const qs = '?limit=' + XWJ_SUMMARY_LIMIT + (cid ? ('&case_id=' + encodeURIComponent(cid)) : '');
      data = await xwjApiJson('/wenjian/summary' + qs, { method: 'GET' }, 10000);
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed || my !== summarySeq) return;
    summaryBusy = false;
    if (errMsg) {
      summaryError = '读取闻简摘要失败：' + errMsg;
    } else {
      summaryError = '';
      summary = data;
      lastSummaryAt = Date.now();
    }
    updateErrorBanner();
    renderFeatureOptions(false);
    renderSummary();
    renderSteps(false);
    updateUpdatedText();
  }
  async function loadTimeline() {
    if (disposed) return;
    const my = ++timelineSeq;
    if (!cid) {
      timeline = { timeline: [] };
      timelineError = '';
      renderTimeline();
      return;
    }
    let data = null, errMsg = '';
    try {
      data = await xwjApiJson('/case/wenjian-timeline?case_id=' + encodeURIComponent(cid) + '&limit=30', { method: 'GET' }, 8000);
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed || my !== timelineSeq) return;
    if (errMsg) {
      timelineError = '读取整理动态失败：' + errMsg;
    } else {
      timelineError = '';
      timeline = data;
      lastTimelineAt = Date.now();
    }
    updateErrorBanner();
    renderTimeline();
  }
  async function linkSteps(ids) {
    const list = (Array.isArray(ids) ? ids : []).map(v => String(v)).filter(v => v !== '');
    if (!list.length) { setMsg('没有可关联的步骤', 'err'); return; }
    if (!cid) {
      const t = '请先选择案件后再关联闻简步骤';
      setMsg(t, 'err');
      if (typeof toast === 'function') toast(t);
      return;
    }
    const all = list.length > 1;
    if (all) {
      if (linkAllBusy) return;
      linkAllBusy = true;
    } else {
      const sid = list[0];
      if (linkBusy.has(sid)) return;
      linkBusy.add(sid);
    }
    setMsg('正在关联 ' + list.length + ' 条步骤到案件 ' + cid + '…', '');
    updateLinkAll();
    renderSteps(true);
    let errMsg = '', linkedN = list.length;
    try {
      const res = await xwjApiJson('/wenjian/steps/link', { method: 'POST', body: { step_ids: list, case_id: cid } }, 10000);
      const rn = res && res.linked !== undefined && res.linked !== null ? Number(res.linked) : NaN;
      if (Number.isFinite(rn)) linkedN = rn;
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed) return;
    if (all) linkAllBusy = false; else linkBusy.delete(list[0]);
    updateLinkAll();
    renderSteps(true);
    if (errMsg) {
      const t = '关联到案件 ' + cid + ' 失败：' + errMsg;
      setMsg(t, 'err');
      if (typeof toast === 'function') toast(t);
      return;
    }
    const okText = '已关联 ' + linkedN + ' 条闻简步骤到案件 ' + cid;
    setMsg(okText, 'ok');
    if (typeof toast === 'function') toast(okText);
    await Promise.all([loadSteps({ force: true }), loadSummary({ force: true }), loadTimeline()]);
  }
  function startPolling() {
    if (pollTimer) clearInterval(pollTimer);
    pollTimer = setInterval(() => {
      if (!panelActive()) return;
      loadSteps({ force: false });
    }, XWJ_POLL_MS);
  }
  featSel.onchange = () => {
    selectedFeature = String(featSel.value || '');
    renderSteps(true);
  };
  refreshBtn.onclick = async () => {
    if (refreshBtn.disabled) return;
    refreshBtn.disabled = true;
    refreshBtn.textContent = '刷新中…';
    await Promise.all([loadSteps({ force: true }), loadSummary({ force: true }), loadTimeline()]);
    if (disposed) return;
    refreshBtn.disabled = false;
    refreshBtn.textContent = '刷新';
    const err = [stepsError, summaryError, timelineError].filter(Boolean).join('；');
    if (typeof toast === 'function') toast(err || ('闻简动态已刷新（步骤 ' + steps.length + ' 条）'));
  };
  linkAllBtn.onclick = () => {
    if (linkAllBtn.disabled) return;
    const ids = unlinkedSteps().map(s => String(s.step_id));
    if (!ids.length) return;
    linkSteps(ids);
  };

  updateErrorBanner();
  renderFeatureOptions(true);
  updateLinkAll();
  renderSteps(true);
  renderSummary();
  renderTimeline();
  updateUpdatedText();
  loadSteps({ force: false });
  loadSummary({ force: false });
  loadTimeline();
  startPolling();
}

/* ---------- 案件详情 · Agent 任务清单（真实接口 GET/POST /agent/todos） ----------
 * 请求/响应结构对齐 harness.c：
 *   GET  /agent/todos?case_id=&limit=  -> { ok, case_id, count, todos:[{id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta}] }
 *   POST /agent/todos { action:'save'|'update'|'delete', ... }
 * 所有后端文本一律经 textContent 渲染，防 XSS；关闭详情时由 cleanup 回收监听与在途请求。 */
const XAGT_STATUS_LABEL = { pending: '待办', doing: '进行中', done: '已完成', blocked: '阻塞' };
const XAGT_TRANSITIONS = {
  pending: ['doing', 'blocked'],
  doing: ['done', 'blocked', 'pending'],
  blocked: ['pending', 'doing'],
  done: ['pending']
};
const XAGT_PRI_LABEL = { 0: '最高', 1: '高', 2: '普通', 3: '低' };
function xagtPriText(p) {
  const n = Number(p);
  if (!Number.isFinite(n)) return '普通';
  return XAGT_PRI_LABEL[n] || String(n);
}
function xagtPriTone(p) {
  const n = Number(p);
  if (!Number.isFinite(n)) return 2;
  if (n <= 1) return 1;
  if (n === 2) return 2;
  return 3;
}
function xagtFmtNum(v) {
  const n = Number(v);
  if (!Number.isFinite(n)) return '0';
  return n.toLocaleString('zh-CN');
}
function xappendAgentTodosPanel(box, caseId) {
  const cid = String(caseId == null ? '' : caseId).trim();
  const wrap = xel('div', 'agt-panel');
  wrap.setAttribute('data-agt-panel', 'todos');

  const head = xel('div', 'agt-head');
  const titleWrap = xel('div', 'agt-title-wrap');
  titleWrap.appendChild(xel('div', 'agt-title', 'Agent 任务清单'));
  titleWrap.appendChild(xel('span', 'agt-sub', cid ? ('当前案件 ' + cid) : '未选择案件：请先在案件列表打开案件'));
  head.appendChild(titleWrap);
  const tools = xel('div', 'agt-tools');
  const updated = xel('span', 'agt-sub', '');
  tools.appendChild(updated);
  const refreshBtn = xel('button', 'act', '刷新');
  refreshBtn.type = 'button';
  tools.appendChild(refreshBtn);
  head.appendChild(tools);
  wrap.appendChild(head);

  /* 新增任务表单 */
  const addRow = xel('div', 'agt-add');
  const titleInp = xel('input', 'agt-inp agt-inp-title');
  titleInp.type = 'text';
  titleInp.placeholder = '新增任务标题（必填）';
  titleInp.maxLength = 200;
  titleInp.setAttribute('aria-label', 'Agent 任务标题');
  const agentInp = xel('input', 'agt-inp agt-inp-agent');
  agentInp.type = 'text';
  agentInp.placeholder = 'agent（可选）';
  agentInp.maxLength = 40;
  agentInp.setAttribute('aria-label', 'Agent 名称');
  const priSel = document.createElement('select');
  priSel.className = 'agt-sel';
  priSel.title = '优先级（数字越小越优先）';
  [[1, '优先级 高'], [2, '优先级 普通'], [3, '优先级 低']].forEach(pair => {
    const o = document.createElement('option');
    o.value = String(pair[0]);
    o.textContent = pair[1];
    priSel.appendChild(o);
  });
  priSel.value = '2';
  const addBtn = xel('button', 'act', '新增任务');
  addBtn.type = 'button';
  addRow.appendChild(titleInp);
  addRow.appendChild(agentInp);
  addRow.appendChild(priSel);
  addRow.appendChild(addBtn);
  wrap.appendChild(addRow);

  const errEl = xel('div', 'agt-err', '');
  errEl.hidden = true;
  wrap.appendChild(errEl);
  const listEl = xel('div', 'agt-list');
  wrap.appendChild(listEl);
  box.appendChild(wrap);

  let disposed = false;
  let busy = false;
  let seq = 0;
  let todos = [];
  let error = '';

  function cleanup() {
    if (disposed) return;
    disposed = true;
    seq++;
    busy = false;
    document.removeEventListener('visibilitychange', onVisibility);
    window.removeEventListener('pagehide', cleanup);
    window.removeEventListener('beforeunload', cleanup);
  }
  function onVisibility() {
    if (disposed || !cid) return;
    if (document.visibilityState && document.visibilityState !== 'visible') return;
    const dl = document.getElementById('detailLayer');
    if (!dl || !dl.classList.contains('show')) return;
    if (typeof xIsLoggedIn === 'function' && !xIsLoggedIn()) return;
    load(false);
  }
  xregisterDetailCleanup(cleanup);
  window.addEventListener('pagehide', cleanup);
  window.addEventListener('beforeunload', cleanup);
  document.addEventListener('visibilitychange', onVisibility);

  function setBusy(v) {
    busy = !!v;
    addBtn.disabled = busy;
    refreshBtn.disabled = busy;
  }
  function renderItem(t) {
    const st = String(t.status || 'pending').toLowerCase();
    const label = XAGT_STATUS_LABEL[st] || st;
    const item = xel('div', 'agt-item' + (XAGT_STATUS_LABEL[st] ? ' st-' + st : ''));
    const itemHead = xel('div', 'agt-item-head');
    itemHead.appendChild(xel('span', 'agt-badge ' + (XAGT_STATUS_LABEL[st] ? st : ''), label));
    itemHead.appendChild(xel('div', 'agt-item-title', xwjText(t.title) || '（无标题）'));
    item.appendChild(itemHead);

    const meta = xel('div', 'agt-item-meta');
    meta.appendChild(xel('span', 'agt-badge pri' + xagtPriTone(t.priority), '优先级 ' + xagtPriText(t.priority)));
    meta.appendChild(xel('span', '', 'agent：' + (xwjText(t.agent).trim() || '未指定')));
    if (t.updated_at) meta.appendChild(xel('span', '', '更新于 ' + xwjFmtTime(t.updated_at)));
    item.appendChild(meta);

    const acts = xel('div', 'agt-item-acts');
    const trans = XAGT_TRANSITIONS[st] || [];
    trans.forEach(ns => {
      const b = xel('button', 'act', '→ ' + XAGT_STATUS_LABEL[ns]);
      b.type = 'button';
      b.disabled = busy;
      b.onclick = () => mutate({ action: 'update', id: t.id, status: ns }, '任务状态已更新为「' + XAGT_STATUS_LABEL[ns] + '」');
      acts.appendChild(b);
    });
    const del = xel('button', 'act danger', '删除');
    del.type = 'button';
    del.disabled = busy;
    del.onclick = () => {
      if (typeof confirm === 'function' && !confirm('确认删除任务「' + (xwjText(t.title) || '（无标题）') + '」？')) return;
      mutate({ action: 'delete', id: t.id }, '任务已删除');
    };
    acts.appendChild(del);
    item.appendChild(acts);
    return item;
  }
  function render() {
    if (disposed) return;
    errEl.textContent = error || '';
    errEl.hidden = !error;
    listEl.innerHTML = '';
    if (!cid) {
      listEl.appendChild(xel('div', 'agt-empty', '未选择案件：请先在案件列表打开案件后查看任务清单'));
      return;
    }
    if (!todos.length) {
      listEl.appendChild(xel('div', 'agt-empty', busy ? '正在读取任务清单…' : '当前案件暂无 Agent 任务，可在上方新增。'));
      return;
    }
    todos.forEach(t => listEl.appendChild(renderItem(t)));
  }
  async function load(showToast) {
    if (disposed) return;
    if (!cid) { todos = []; error = ''; updated.textContent = ''; render(); return; }
    if (busy) return;
    setBusy(true);
    const my = ++seq;
    render();
    let data = null, errMsg = '';
    try {
      data = await xwjApiJson('/agent/todos?case_id=' + encodeURIComponent(cid) + '&limit=100', { method: 'GET' }, 8000);
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed || my !== seq) return;
    setBusy(false);
    if (errMsg) {
      error = '读取任务清单失败：' + errMsg;
    } else {
      error = '';
      const arr = Array.isArray(data.todos) ? data.todos : [];
      todos = arr.filter(x => x && typeof x === 'object');
      updated.textContent = '更新于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
    }
    render();
    if (showToast && typeof toast === 'function') {
      toast(error || ('Agent 任务清单已刷新（' + todos.length + ' 条）'));
    }
  }
  async function mutate(payload, okText) {
    if (disposed || busy) return;
    const actLabel = payload.action === 'delete' ? '删除任务失败：' : (payload.action === 'update' ? '更新任务失败：' : '新增任务失败：');
    setBusy(true);
    render();
    let errMsg = '';
    try {
      await xwjApiJson('/agent/todos', { method: 'POST', body: payload }, 10000);
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed) return;
    setBusy(false);
    if (errMsg) {
      error = actLabel + errMsg;
      render();
      if (typeof toast === 'function') toast(error);
      return;
    }
    if (payload.action === 'save') titleInp.value = '';
    error = '';
    render();
    if (typeof toast === 'function') toast(okText);
    await load(false);
  }
  addBtn.onclick = () => {
    if (disposed || busy) return;
    if (!cid) {
      error = '请先选择案件后再新增任务';
      render();
      if (typeof toast === 'function') toast(error);
      return;
    }
    const title = String(titleInp.value || '').trim();
    if (!title) {
      error = '请输入任务标题';
      render();
      if (typeof toast === 'function') toast(error);
      return;
    }
    const pri = parseInt(priSel.value, 10);
    const payload = {
      action: 'save',
      case_id: cid,
      title: title,
      status: 'pending',
      priority: Number.isFinite(pri) ? pri : 2
    };
    const ag = String(agentInp.value || '').trim();
    if (ag) payload.agent = ag;
    mutate(payload, '任务已新增');
  };
  titleInp.onkeydown = ev => {
    if (ev && ev.key === 'Enter') { ev.preventDefault(); addBtn.click(); }
  };
  refreshBtn.onclick = () => { if (!refreshBtn.disabled) load(true); };

  render();
  load(false);
}

/* ---------- 案件详情 · Agent 用量（真实接口 GET /agent/usage、GET /agent/budgets） ----------
 * 响应结构对齐 harness.c：usage 返回 summary{calls,ok_calls,failed_calls,prompt_tokens,
 * completion_tokens,total_tokens,estimated_calls,...} 与最近明细 usage[]；
 * budgets 返回 budgets[{scope,role,period,max_calls,max_tokens,updated_at}] 与 settings_fallback。 */
function xappendAgentUsagePanel(box, caseId) {
  const cid = String(caseId == null ? '' : caseId).trim();
  const wrap = xel('div', 'agt-panel');
  wrap.setAttribute('data-agt-panel', 'usage');

  const head = xel('div', 'agt-head');
  const titleWrap = xel('div', 'agt-title-wrap');
  titleWrap.appendChild(xel('div', 'agt-title', 'Agent 用量'));
  titleWrap.appendChild(xel('span', 'agt-sub', cid ? ('当前案件 ' + cid) : '全部案件汇总'));
  head.appendChild(titleWrap);
  const tools = xel('div', 'agt-tools');
  const updated = xel('span', 'agt-sub', '');
  tools.appendChild(updated);
  const refreshBtn = xel('button', 'act', '刷新');
  refreshBtn.type = 'button';
  tools.appendChild(refreshBtn);
  head.appendChild(tools);
  wrap.appendChild(head);

  const errEl = xel('div', 'agt-err', '');
  errEl.hidden = true;
  wrap.appendChild(errEl);
  const statsEl = xel('div', 'agt-stats');
  wrap.appendChild(statsEl);
  const noteEl = xel('div', 'agt-note', '');
  noteEl.hidden = true;
  wrap.appendChild(noteEl);
  const recentTitle = xel('div', 'agt-sub', '最近调用（最多 5 条）');
  wrap.appendChild(recentTitle);
  const recentEl = xel('div', 'agt-budget-list');
  wrap.appendChild(recentEl);
  const budgetTitle = xel('div', 'agt-sub', '当前预算（/agent/budgets）');
  wrap.appendChild(budgetTitle);
  const budgetEl = xel('div', 'agt-budget-list');
  wrap.appendChild(budgetEl);
  box.appendChild(wrap);

  let disposed = false;
  let busy = false;
  let seq = 0;
  let usageData = null;
  let budgetData = null;
  let usageError = '';
  let budgetError = '';

  function cleanup() {
    if (disposed) return;
    disposed = true;
    seq++;
    busy = false;
    document.removeEventListener('visibilitychange', onVisibility);
    window.removeEventListener('pagehide', cleanup);
    window.removeEventListener('beforeunload', cleanup);
  }
  function onVisibility() {
    if (disposed) return;
    if (document.visibilityState && document.visibilityState !== 'visible') return;
    const dl = document.getElementById('detailLayer');
    if (!dl || !dl.classList.contains('show')) return;
    if (typeof xIsLoggedIn === 'function' && !xIsLoggedIn()) return;
    load(false);
  }
  xregisterDetailCleanup(cleanup);
  window.addEventListener('pagehide', cleanup);
  window.addEventListener('beforeunload', cleanup);
  document.addEventListener('visibilitychange', onVisibility);

  function statCard(label, value, title) {
    const c = xel('div', 'agt-stat');
    c.appendChild(xel('span', '', label));
    const b = xel('b', '', value);
    if (title) b.title = String(title);
    c.appendChild(b);
    return c;
  }
  function renderUsage() {
    statsEl.innerHTML = '';
    recentEl.innerHTML = '';
    if (usageError) {
      statsEl.appendChild(xel('div', 'agt-empty', '用量加载失败'));
      return;
    }
    const d = usageData || {};
    const s = (d.summary && typeof d.summary === 'object') ? d.summary : null;
    if (!s) {
      statsEl.appendChild(xel('div', 'agt-empty', busy ? '正在读取用量…' : '后端未返回用量汇总'));
      return;
    }
    const calls = Number(s.calls) || 0;
    const estimatedCalls = Number(s.estimated_calls) || 0;
    const totalTokens = Number(s.total_tokens) || 0;
    statsEl.appendChild(statCard('最近调用次数', xagtFmtNum(calls)));
    statsEl.appendChild(statCard('成功 / 失败', xagtFmtNum(s.ok_calls) + ' / ' + xagtFmtNum(s.failed_calls)));
    statsEl.appendChild(statCard(estimatedCalls > 0 ? '估算 tokens（含估算）' : 'tokens 合计', xagtFmtNum(totalTokens),
      'prompt ' + xagtFmtNum(s.prompt_tokens) + ' / completion ' + xagtFmtNum(s.completion_tokens)));
    statsEl.appendChild(statCard('prompt / completion', xagtFmtNum(s.prompt_tokens) + ' / ' + xagtFmtNum(s.completion_tokens)));
    if (calls === 0) {
      recentEl.appendChild(xel('div', 'agt-empty', cid ? '当前案件暂无 Agent 调用记录。' : '暂无 Agent 调用记录。'));
    }
    if (estimatedCalls > 0) {
      noteEl.textContent = 'Estimated 标注：其中 ' + estimatedCalls + ' / ' + calls +
        ' 次调用的服务商未返回 usage，tokens 按字符数估算（estimated=true，tokens≈chars*2/3），仅用于预算参考。';
      noteEl.hidden = false;
    } else {
      noteEl.textContent = '';
      noteEl.hidden = true;
    }
    const rows = Array.isArray(d.usage) ? d.usage.filter(x => x && typeof x === 'object').slice(0, 5) : [];
    rows.forEach(r => {
      const row = xel('div', 'agt-budget-row');
      const role = xwjText(r.role).trim() || '未知角色';
      const model = xwjText(r.model).trim() || '未知模型';
      row.appendChild(xel('b', '', role));
      row.appendChild(xel('span', '', model));
      row.appendChild(xel('span', '', 'tokens ' + xagtFmtNum(r.total_tokens)));
      if (r.estimated === true || r.estimated === 1 || r.estimated === '1' || r.estimated === 'true') {
        row.appendChild(xel('span', 'agt-badge pri1', '估算'));
      }
      const okv = r.ok === true || r.ok === 1 || r.ok === '1' || r.ok === 'true';
      row.appendChild(xel('span', 'agt-badge ' + (okv ? 'done' : 'blocked'), okv ? '成功' : '失败'));
      if (r.error) row.appendChild(xel('span', '', xwjText(r.error)));
      if (r.created_at) row.appendChild(xel('span', '', xwjFmtTime(r.created_at)));
      recentEl.appendChild(row);
    });
  }
  function renderBudgets() {
    budgetEl.innerHTML = '';
    if (budgetError) {
      budgetEl.appendChild(xel('div', 'agt-empty', '预算加载失败：' + budgetError));
      return;
    }
    const d = budgetData || {};
    const arr = Array.isArray(d.budgets) ? d.budgets.filter(x => x && typeof x === 'object') : [];
    const fb = (d.settings_fallback && typeof d.settings_fallback === 'object') ? d.settings_fallback : null;
    if (!arr.length) {
      budgetEl.appendChild(xel('div', 'agt-empty', busy ? '正在读取预算…' : '当前未设置 Agent 预算。'));
    } else {
      arr.forEach(b => {
        const row = xel('div', 'agt-budget-row');
        row.appendChild(xel('b', '', xwjText(b.scope) || 'global'));
        row.appendChild(xel('span', '', '角色 ' + (xwjText(b.role) || '*')));
        row.appendChild(xel('span', '', '周期 ' + (xwjText(b.period) || 'daily')));
        const mc = Number(b.max_calls) || 0;
        const mt = Number(b.max_tokens) || 0;
        row.appendChild(xel('span', '', '调用上限 ' + (mc > 0 ? xagtFmtNum(mc) : '不限')));
        row.appendChild(xel('span', '', 'tokens 上限 ' + (mt > 0 ? xagtFmtNum(mt) : '不限')));
        if (b.updated_at) row.appendChild(xel('span', '', xwjFmtTime(b.updated_at)));
        budgetEl.appendChild(row);
      });
    }
    if (fb) {
      const fc = Number(fb.settings_daily_calls) || 0;
      const ft = Number(fb.settings_daily_tokens) || 0;
      if (fc > 0 || ft > 0) {
        budgetEl.appendChild(xel('div', 'agt-empty',
          '回退设置：每日调用上限 ' + (fc > 0 ? xagtFmtNum(fc) : '不限') +
          '，每日 tokens 上限 ' + (ft > 0 ? xagtFmtNum(ft) : '不限')));
      }
    }
  }
  function render() {
    if (disposed) return;
    const err = [usageError ? ('读取用量失败：' + usageError) : '', budgetError ? ('读取预算失败：' + budgetError) : '']
      .filter(Boolean).join('\n');
    errEl.textContent = err;
    errEl.hidden = !err;
    renderUsage();
    renderBudgets();
  }
  async function load(showToast) {
    if (disposed || busy) return;
    busy = true;
    refreshBtn.disabled = true;
    const my = ++seq;
    render();
    const qs = '?limit=10' + (cid ? ('&case_id=' + encodeURIComponent(cid)) : '');
    const pU = xwjApiJson('/agent/usage' + qs, { method: 'GET' }, 8000).then(d => ({ ok: true, d: d }), e => ({ ok: false, e: e }));
    const pB = xwjApiJson('/agent/budgets', { method: 'GET' }, 8000).then(d => ({ ok: true, d: d }), e => ({ ok: false, e: e }));
    const rs = await Promise.all([pU, pB]);
    if (disposed || my !== seq) return;
    busy = false;
    refreshBtn.disabled = false;
    const rU = rs[0], rB = rs[1];
    if (rU.ok) { usageError = ''; usageData = rU.d; }
    else { usageError = rU.e && rU.e.message ? rU.e.message : String(rU.e); usageData = null; }
    if (rB.ok) { budgetError = ''; budgetData = rB.d; }
    else { budgetError = rB.e && rB.e.message ? rB.e.message : String(rB.e); budgetData = null; }
    updated.textContent = (usageError && budgetError) ? '' : ('更新于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false }));
    render();
    if (showToast && typeof toast === 'function') {
      const err = [usageError, budgetError].filter(Boolean).join('；');
      toast(err ? ('Agent 用量刷新失败：' + err) : 'Agent 用量与预算已刷新');
    }
  }
  refreshBtn.onclick = () => { if (!refreshBtn.disabled) load(true); };

  render();
  load(false);
}

/* ---------- 案件详情 · 案件记忆（真实接口 GET/POST /agent/memory） ----------
 * 请求/响应结构对齐 care_mem.c：
 *   GET  /agent/memory?case_id=&q=&kind=&limit= -> { ok, case_id, q, kind, search, fts5, count,
 *        memory:[{id,case_id,kind,title,content,source,ref_id,importance,tags,created_at,updated_at,access_count,meta,score?}] }
 *   POST /agent/memory { action:'save', case_id, title, content, source:'manual' }
 *        -> { ok, action, created, id, case_id, kind, title, source, ref_id, importance, updated_at, memory{...} }
 * 所有后端文本一律经 textContent 渲染，防 XSS；关闭详情时由 cleanup 回收监听与在途请求。 */
const XCM_KIND_LABEL = { fact: '事实', summary: '摘要', todo: '待办', preference: '偏好', rule: '规则', note: '笔记' };
const XCM_SOURCE_LABEL = { manual: '手动', meeting: '会议', reflect: '反思', wenjian: '闻简', agent: 'Agent' };
function xappendCaseMemoryPanel(box, caseId) {
  const cid = String(caseId == null ? '' : caseId).trim();
  const wrap = xel('div', 'care-panel');
  wrap.setAttribute('data-care-panel', 'memory');

  const head = xel('div', 'care-head');
  const titleWrap = xel('div', 'care-title-wrap');
  titleWrap.appendChild(xel('div', 'care-title', '案件记忆'));
  titleWrap.appendChild(xel('span', 'care-sub', cid ? ('当前案件 ' + cid) : '未选择案件：请先在案件列表打开案件'));
  head.appendChild(titleWrap);
  const tools = xel('div', 'care-tools');
  const qInp = xel('input', 'care-inp care-inp-q');
  qInp.type = 'text';
  qInp.placeholder = '搜索记忆关键词';
  qInp.maxLength = 100;
  qInp.setAttribute('aria-label', '搜索案件记忆');
  const searchBtn = xel('button', 'act', '搜索');
  searchBtn.type = 'button';
  const updated = xel('span', 'care-sub', '');
  tools.appendChild(qInp);
  tools.appendChild(searchBtn);
  tools.appendChild(updated);
  const refreshBtn = xel('button', 'act', '刷新');
  refreshBtn.type = 'button';
  tools.appendChild(refreshBtn);
  head.appendChild(tools);
  wrap.appendChild(head);

  /* 手动新增一条记忆（source=manual） */
  const addRow = xel('div', 'care-add');
  const titleInp = xel('input', 'care-inp care-inp-title');
  titleInp.type = 'text';
  titleInp.placeholder = '记忆标题（可选）';
  titleInp.maxLength = 200;
  titleInp.setAttribute('aria-label', '记忆标题');
  const contentInp = xel('input', 'care-inp care-inp-content');
  contentInp.type = 'text';
  contentInp.placeholder = '记忆内容（必填）';
  contentInp.maxLength = 1000;
  contentInp.setAttribute('aria-label', '记忆内容');
  const addBtn = xel('button', 'act', '新增记忆');
  addBtn.type = 'button';
  addRow.appendChild(titleInp);
  addRow.appendChild(contentInp);
  addRow.appendChild(addBtn);
  wrap.appendChild(addRow);

  const errEl = xel('div', 'care-err', '');
  errEl.hidden = true;
  wrap.appendChild(errEl);
  const listEl = xel('div', 'care-list');
  wrap.appendChild(listEl);
  box.appendChild(wrap);

  let disposed = false;
  let busy = false;
  let seq = 0;
  let memory = [];
  let error = '';
  let query = '';
  const expandedIds = new Set();

  function cleanup() {
    if (disposed) return;
    disposed = true;
    seq++;
    busy = false;
    document.removeEventListener('visibilitychange', onVisibility);
    window.removeEventListener('pagehide', cleanup);
    window.removeEventListener('beforeunload', cleanup);
  }
  function onVisibility() {
    if (disposed || !cid) return;
    if (document.visibilityState && document.visibilityState !== 'visible') return;
    const dl = document.getElementById('detailLayer');
    if (!dl || !dl.classList.contains('show')) return;
    if (typeof xIsLoggedIn === 'function' && !xIsLoggedIn()) return;
    load(false);
  }
  xregisterDetailCleanup(cleanup);
  window.addEventListener('pagehide', cleanup);
  window.addEventListener('beforeunload', cleanup);
  document.addEventListener('visibilitychange', onVisibility);

  function setBusy(v) {
    busy = !!v;
    addBtn.disabled = busy;
    refreshBtn.disabled = busy;
    searchBtn.disabled = busy;
  }
  function renderItem(m, idx) {
    const key = (m.id !== undefined && m.id !== null && m.id !== '') ? String(m.id) : ('ix' + idx);
    const kind = xwjText(m.kind).trim() || 'fact';
    const item = xel('div', 'care-item');
    const itemHead = xel('div', 'care-item-head');
    itemHead.appendChild(xel('span', 'care-badge kind', XCM_KIND_LABEL[kind] || kind));
    itemHead.appendChild(xel('div', 'care-item-title', xwjText(m.title).trim() || '（无标题记忆）'));
    item.appendChild(itemHead);

    const content = xwjText(m.content).trim();
    if (content) {
      const expanded = expandedIds.has(key);
      const short = content.length > 180 ? content.slice(0, 180) + '…' : content;
      item.appendChild(xel('div', 'care-body', expanded ? content : short));
      if (content.length > 180) {
        const more = xel('button', 'care-more', expanded ? '收起' : ('展开（共 ' + content.length + ' 字）'));
        more.type = 'button';
        more.onclick = () => {
          if (expandedIds.has(key)) expandedIds.delete(key); else expandedIds.add(key);
          render();
        };
        item.appendChild(more);
      }
    }
    const tagsRaw = xwjText(m.tags).trim();
    if (tagsRaw) {
      const tagsEl = xel('div', 'care-tags');
      tagsRaw.split(/[,，]/).forEach(t => {
        const s = t.trim();
        if (s) tagsEl.appendChild(xel('span', 'care-tag', s));
      });
      if (tagsEl.childNodes.length) item.appendChild(tagsEl);
    }
    const meta = xel('div', 'care-item-meta');
    const src = xwjText(m.source).trim() || 'manual';
    meta.appendChild(xel('span', 'care-badge src', '来源 ' + (XCM_SOURCE_LABEL[src] || src)));
    const imp = Number(m.importance);
    if (Number.isFinite(imp) && imp > 0) meta.appendChild(xel('span', '', '重要度 ' + imp.toFixed(2)));
    if (m.updated_at || m.created_at) meta.appendChild(xel('span', '', '更新于 ' + xwjFmtTime(m.updated_at || m.created_at)));
    if (m.ref_id) meta.appendChild(xel('span', '', 'ref ' + xwjAbbr(m.ref_id, 16)));
    item.appendChild(meta);
    return item;
  }
  function render() {
    if (disposed) return;
    errEl.textContent = error || '';
    errEl.hidden = !error;
    listEl.innerHTML = '';
    if (!cid) {
      listEl.appendChild(xel('div', 'care-empty', '未选择案件：请先在案件列表打开案件后查看案件记忆'));
      return;
    }
    if (!memory.length) {
      listEl.appendChild(xel('div', 'care-empty',
        busy ? '正在读取案件记忆…' : (query ? ('未找到与「' + query + '」匹配的案件记忆。') : '当前案件暂无记忆，可在上方新增。')));
      return;
    }
    memory.forEach((m, i) => listEl.appendChild(renderItem(m, i)));
  }
  async function load(showToast) {
    if (disposed) return;
    if (!cid) { memory = []; error = ''; updated.textContent = ''; render(); return; }
    if (busy) return;
    setBusy(true);
    const my = ++seq;
    render();
    let data = null, errMsg = '';
    try {
      const qs = '?case_id=' + encodeURIComponent(cid) + '&limit=50' + (query ? ('&q=' + encodeURIComponent(query)) : '');
      data = await xwjApiJson('/agent/memory' + qs, { method: 'GET' }, 8000);
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed || my !== seq) return;
    setBusy(false);
    if (errMsg) {
      error = '读取案件记忆失败：' + errMsg;
    } else {
      error = '';
      const arr = Array.isArray(data.memory) ? data.memory : [];
      memory = arr.filter(x => x && typeof x === 'object');
      updated.textContent = '更新于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
    }
    render();
    if (showToast && typeof toast === 'function') {
      toast(error || ('案件记忆已刷新（' + memory.length + ' 条）'));
    }
  }
  async function save() {
    if (disposed || busy) return;
    if (!cid) {
      error = '请先选择案件后再新增记忆';
      render();
      if (typeof toast === 'function') toast(error);
      return;
    }
    const title = String(titleInp.value || '').trim();
    const content = String(contentInp.value || '').trim();
    if (!content && !title) {
      error = '请输入记忆内容';
      render();
      if (typeof toast === 'function') toast(error);
      return;
    }
    const payload = { action: 'save', case_id: cid, title: title, content: content || title, source: 'manual' };
    setBusy(true);
    render();
    let errMsg = '';
    try {
      await xwjApiJson('/agent/memory', { method: 'POST', body: payload }, 10000);
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed) return;
    setBusy(false);
    if (errMsg) {
      error = '新增记忆失败：' + errMsg;
      render();
      if (typeof toast === 'function') toast(error);
      return;
    }
    titleInp.value = '';
    contentInp.value = '';
    error = '';
    render();
    if (typeof toast === 'function') toast('案件记忆已保存');
    await load(false);
  }
  addBtn.onclick = () => { if (!addBtn.disabled) save(); };
  contentInp.onkeydown = ev => {
    if (ev && ev.key === 'Enter') { ev.preventDefault(); addBtn.click(); }
  };
  searchBtn.onclick = () => {
    if (disposed || busy) return;
    query = String(qInp.value || '').trim();
    load(true);
  };
  qInp.onkeydown = ev => {
    if (ev && ev.key === 'Enter') { ev.preventDefault(); searchBtn.click(); }
  };
  refreshBtn.onclick = () => { if (!refreshBtn.disabled) load(true); };

  render();
  load(false);
}

/* ---------- 案件详情 · AI 复核记录（真实接口 GET /agent/reflections） ----------
 * 响应结构对齐 care_reflect.c：
 *   GET /agent/reflections?case_id=&limit= -> { ok, case_id, count,
 *       reflections:[{id, case_id, question, draft, iterations:[{iter, critique, revised, guard?}],
 *                     final, llm, created_at, updated_at}] }
 * llm 字段在库中为文本（'1'/'0'/''），需兼容布尔与字符串。 */
function xappendAgentReflectPanel(box, caseId) {
  const cid = String(caseId == null ? '' : caseId).trim();
  const wrap = xel('div', 'care-panel');
  wrap.setAttribute('data-care-panel', 'reflect');

  const head = xel('div', 'care-head');
  const titleWrap = xel('div', 'care-title-wrap');
  titleWrap.appendChild(xel('div', 'care-title', 'AI 复核记录'));
  titleWrap.appendChild(xel('span', 'care-sub', cid ? ('当前案件 ' + cid) : '未选择案件：请先在案件列表打开案件'));
  head.appendChild(titleWrap);
  const tools = xel('div', 'care-tools');
  const updated = xel('span', 'care-sub', '');
  tools.appendChild(updated);
  const refreshBtn = xel('button', 'act', '刷新');
  refreshBtn.type = 'button';
  tools.appendChild(refreshBtn);
  head.appendChild(tools);
  wrap.appendChild(head);

  const errEl = xel('div', 'care-err', '');
  errEl.hidden = true;
  wrap.appendChild(errEl);
  const listEl = xel('div', 'care-list');
  wrap.appendChild(listEl);
  box.appendChild(wrap);

  let disposed = false;
  let busy = false;
  let seq = 0;
  let items = [];
  let error = '';

  function cleanup() {
    if (disposed) return;
    disposed = true;
    seq++;
    busy = false;
    document.removeEventListener('visibilitychange', onVisibility);
    window.removeEventListener('pagehide', cleanup);
    window.removeEventListener('beforeunload', cleanup);
  }
  function onVisibility() {
    if (disposed || !cid) return;
    if (document.visibilityState && document.visibilityState !== 'visible') return;
    const dl = document.getElementById('detailLayer');
    if (!dl || !dl.classList.contains('show')) return;
    if (typeof xIsLoggedIn === 'function' && !xIsLoggedIn()) return;
    load(false);
  }
  xregisterDetailCleanup(cleanup);
  window.addEventListener('pagehide', cleanup);
  window.addEventListener('beforeunload', cleanup);
  document.addEventListener('visibilitychange', onVisibility);

  function setBusy(v) {
    busy = !!v;
    refreshBtn.disabled = busy;
  }
  function foldBlock(label, text) {
    const det = document.createElement('details');
    det.className = 'care-fold';
    const sum = document.createElement('summary');
    const s = xwjText(text).trim();
    sum.textContent = label + (s ? ('（共 ' + s.length + ' 字）') : '（空）');
    det.appendChild(sum);
    if (s) {
      const body = xel('div', 'care-fold-body', s);
      det.appendChild(body);
    }
    return det;
  }
  function renderItem(r, idx) {
    const item = xel('div', 'care-item');
    const itemHead = xel('div', 'care-item-head');
    const question = xwjText(r.question).trim();
    itemHead.appendChild(xel('span', 'care-badge kind', '复核 ' + (idx + 1)));
    itemHead.appendChild(xel('div', 'care-item-title', question || '（无复核问题）'));
    item.appendChild(itemHead);

    const iters = Array.isArray(r.iterations) ? r.iterations.filter(x => x && typeof x === 'object') : [];
    const meta = xel('div', 'care-item-meta');
    meta.appendChild(xel('span', 'care-badge', '轮次 ' + (Number.isFinite(Number(r.iterations_count)) && r.iterations_count !== undefined ? Number(r.iterations_count) : iters.length)));
    const llmRaw = r.llm;
    const llmKnown = !(llmRaw === undefined || llmRaw === null || llmRaw === '');
    const llmOn = llmRaw === true || llmRaw === 1 || llmRaw === '1' || llmRaw === 'true';
    meta.appendChild(xel('span', 'care-badge ' + (llmOn ? 'ok' : (llmKnown ? 'warn' : '')),
      llmKnown ? ('LLM ' + (llmOn ? '可用' : '不可用')) : 'LLM 状态未知'));
    if (r.updated_at || r.created_at) meta.appendChild(xel('span', '', '复核于 ' + xwjFmtTime(r.updated_at || r.created_at)));
    item.appendChild(meta);

    const finalTxt = xwjText(r.final).trim();
    if (finalTxt) {
      item.appendChild(foldBlock('最终修订文本', finalTxt));
    } else {
      item.appendChild(xel('div', 'care-empty', '（无最终修订文本）'));
    }
    if (iters.length) {
      const iterWrap = xel('div', 'care-iter');
      iters.forEach((it, j) => {
        const n = (it.iter !== undefined && it.iter !== null && it.iter !== '') ? it.iter : (j + 1);
        const crit = xwjText(it.critique).trim();
        const rev = xwjText(it.revised).trim();
        const det = document.createElement('details');
        det.className = 'care-fold';
        const sum = document.createElement('summary');
        sum.textContent = '第 ' + n + ' 轮复核（意见 ' + crit.length + ' 字 / 修订 ' + rev.length + ' 字）';
        det.appendChild(sum);
        const body = document.createElement('div');
        body.className = 'care-iter';
        if (crit) {
          body.appendChild(xel('div', 'care-iter-label', '复核意见'));
          body.appendChild(xel('div', 'care-fold-body', crit));
        }
        if (rev) {
          body.appendChild(xel('div', 'care-iter-label', '修订稿'));
          body.appendChild(xel('div', 'care-fold-body', rev));
        }
        if (!crit && !rev) body.appendChild(xel('div', 'care-empty', '本轮无内容'));
        det.appendChild(body);
        iterWrap.appendChild(det);
      });
      item.appendChild(iterWrap);
    }
    return item;
  }
  function render() {
    if (disposed) return;
    errEl.textContent = error || '';
    errEl.hidden = !error;
    listEl.innerHTML = '';
    if (!cid) {
      listEl.appendChild(xel('div', 'care-empty', '未选择案件：请先在案件列表打开案件后查看 AI 复核记录'));
      return;
    }
    if (!items.length) {
      listEl.appendChild(xel('div', 'care-empty', busy ? '正在读取 AI 复核记录…' : '当前案件暂无 AI 复核记录。'));
      return;
    }
    items.forEach((r, i) => listEl.appendChild(renderItem(r, i)));
  }
  async function load(showToast) {
    if (disposed) return;
    if (!cid) { items = []; error = ''; updated.textContent = ''; render(); return; }
    if (busy) return;
    setBusy(true);
    const my = ++seq;
    render();
    let data = null, errMsg = '';
    try {
      data = await xwjApiJson('/agent/reflections?case_id=' + encodeURIComponent(cid) + '&limit=20', { method: 'GET' }, 8000);
    } catch (e) { errMsg = e && e.message ? e.message : String(e); }
    if (disposed || my !== seq) return;
    setBusy(false);
    if (errMsg) {
      error = '读取 AI 复核记录失败：' + errMsg;
    } else {
      error = '';
      const arr = Array.isArray(data.reflections) ? data.reflections : [];
      items = arr.filter(x => x && typeof x === 'object');
      updated.textContent = '更新于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
    }
    render();
    if (showToast && typeof toast === 'function') {
      toast(error || ('AI 复核记录已刷新（' + items.length + ' 条）'));
    }
  }
  refreshBtn.onclick = () => { if (!refreshBtn.disabled) load(true); };

  render();
  load(false);
}

async function xopenDetail(id) {
  const my = ++xDetailSeq;
  try { if (typeof window.__kgCleanup === 'function') window.__kgCleanup(); } catch (e) {}
  window.__kgCleanup = null;
  xrunDetailCleanups();
  const key = currentKey;
  let d = {}, rawDetail = '';
  try { rawDetail = await bridge.call('detail', key, id); d = JSON.parse(rawDetail); } catch (e) {}
  if (my !== xDetailSeq) return;
  if (!d || typeof d !== 'object') {
    d = {};
    /* 解析失败时把后端 ERR 文本提示出来，避免弹出空白详情 */
    const msg = typeof rawDetail === 'string' ? rawDetail.replace(/^ERR[:\s]*/i, '').trim() : '';
    if (msg) { try { toast('详情加载失败：' + msg); } catch (e) {} }
  }
  xzSetDetailCtx(key, id);
  document.getElementById('detailTitle').textContent = d.title || '详情';
  const box = document.getElementById('detailFields'); box.innerHTML = '';
  /* 案件详情 2.0：分区 Tab + 摘要卡按需展开（见 case_detail_v2.js；模块缺失时回退旧版堆叠布局） */
  if (key === 'cases' && window.XZCaseDetailV2 && typeof window.XZCaseDetailV2.build === 'function') {
    const dmV2 = document.querySelector('#detailLayer .modal');
    const actsV2 = document.getElementById('detailActions');
    if (actsV2) actsV2.innerHTML = '';
    if (dmV2) { dmV2.classList.add('kg-wide'); dmV2.classList.add('cd2-modal'); }
    try { window.XZCaseDetailV2.build(box, id, d); }
    catch (e) { const em = document.createElement('div'); em.className = 'cd2-error'; em.textContent = '案件详情渲染失败：' + (e && e.message ? e.message : e); box.appendChild(em); }
    document.getElementById('detailLayer').classList.add('show');
    return;
  }
  const grid = document.createElement('div'); grid.className = 'detail-grid';
  (Array.isArray(d.fields) ? d.fields : []).forEach((pair) => {
    const k = Array.isArray(pair) ? pair[0] : '';
    const v = Array.isArray(pair) ? pair[1] : '';
    const kd = document.createElement('div'); kd.className = 'k'; kd.textContent = k;
    const vd = document.createElement('div'); vd.className = 'v'; vd.textContent = xfieldDisplay(key, k, v);
    grid.appendChild(kd); grid.appendChild(vd);
  });
  box.appendChild(grid);
  if (key === 'audit') xappendAuditDetail(box, id, d);
  const acts = document.getElementById('detailActions'); acts.innerHTML = '';
  if (XEDIT_CFG[key]) {
    const eb = document.createElement('button');
    eb.className = 'act';
    eb.textContent = '编辑';
    eb.title = '修改并保存该记录（写入审计链与时间线）';
    eb.onclick = () => xopenEditForm(key, id);
    acts.appendChild(eb);
  }
  (Array.isArray(d.actions) ? d.actions : []).forEach(a => {
    const b = document.createElement('button');
    b.className = 'act' + (/驳回|作废|不予/.test(a.label) ? ' danger' : '');
    b.textContent = a.label;
    b.onclick = () => xrunAction(a.k, a.args, a.label);
    acts.appendChild(b);
  });
  if (key === 'meetings') {
    const wrap = document.createElement('div');
    wrap.className = 'meeting-media';
    wrap.innerHTML = '<div class="mm-title">会议音轨提取（支持音频/视频）</div>' +
      '<button class="act" id="mmPick">选择音视频并提取转写</button>' +
      '<input type="file" id="mmFile" accept="audio/*,video/*" hidden>' +
      '<div class="mm-status" id="mmStatus"></div>';
    box.appendChild(wrap);
    const pick = wrap.querySelector('#mmPick');
    const inp = wrap.querySelector('#mmFile');
    const st = wrap.querySelector('#mmStatus');
    pick.onclick = () => inp.click();
    inp.onchange = () => { if (inp.files && inp.files[0]) xuploadMeetingAudio(inp.files[0], id, st, pick); };
    xappendMeetingMinutesPanel(box, id, d);
    xappendMeetingQcPanel(box, id, d);
  }
  if (key === 'persons') xappendPersonLinkPanel(box, id, d);
  if (key === 'cases') {
    const kgOverview = xappendCaseOverview(box, id, d);
    // 创新功能④：蜂群智能主动全路径案件分析推演（由 innov_swarm.js 注入案件详情）
    try { if (window.XzSwarm && window.XzSwarm.attachPanel) window.XzSwarm.attachPanel(box, id); } catch (e) {}
    // 新增：自主侦查大脑 / 案件健康度 / 跨案串并 / 假设沙盘（独立模块，双端同源）
    try { if (window.XzBrain && window.XzBrain.attachCaseDetail) window.XzBrain.attachCaseDetail(box, id); } catch (e) {}
    try { if (window.XzHealth && window.XzHealth.attachCaseDetail) window.XzHealth.attachCaseDetail(box, id); } catch (e) {}
    try { if (window.XzLink && window.XzLink.attachCaseDetail) window.XzLink.attachCaseDetail(box, id); } catch (e) {}
    try { if (window.XzSandbox && window.XzSandbox.attachCaseDetail) window.XzSandbox.attachCaseDetail(box, id); } catch (e) {}
    xappendKgPanel(box, id, kgOverview);
    xappendReconPanel(box, id);
    xappendScanPanel(box, id);
    xappendCasePushPanel(box, id);
    xappendWenjianStepsPanel(box, id);
    xappendAgentTodosPanel(box, id);
    xappendAgentUsagePanel(box, id);
    xappendCaseMemoryPanel(box, id);
    // 创新功能：长期记忆与全类型案件知识库（由 innov_memory.js 注入到案件详情）
    try { if (window.XzInnovMemory && window.XzInnovMemory.attachCaseDetail) window.XzInnovMemory.attachCaseDetail(box, id, d); } catch (e) {}
    xappendAgentReflectPanel(box, id);
    xappendCapturePanel(box, id);
    xappendCapturePlatformPanel(box, id);
    xappendCaseReviewPanel(box, id);
    // 监控视频智能关联案件分析（由 innov_surveil.js 注入到案件详情）
    try { if (window.XzInnovSurveil && window.XzInnovSurveil.attachCaseDetail) window.XzInnovSurveil.attachCaseDetail(box, id, d); } catch (e) {}
    xappendHypothesisPanel(box, id);
    xappendCiteVerifyPanel(box, id);
    xappendCompliancePanel(box, id, d);
  }
  const detailModal = document.querySelector('#detailLayer .modal');
  if (detailModal) { detailModal.classList.toggle('kg-wide', key === 'cases'); detailModal.classList.remove('cd2-modal'); }
  if (key === 'evidence') {
    xappendVisionPanel(box, id);
    xappendEvidenceCompliancePanel(box, id, d);
    xappendForensicsPanel(box, id, d);
    // 创新功能②：空间证据链入口（由 innov_anchor.js 注入到卷宗证据详情）
    try { if (window.XzInnovAnchor && window.XzInnovAnchor.attachEvidenceDetail) window.XzInnovAnchor.attachEvidenceDetail(box, id, d); } catch (e) {}
    // 监控视频智能关联案件分析（证据详情内同样提供入口）
    try { if (window.XzInnovSurveil && window.XzInnovSurveil.attachEvidenceDetail) window.XzInnovSurveil.attachEvidenceDetail(box, id, d); } catch (e) {}
  }
  document.getElementById('detailLayer').classList.add('show');
}
function xshowResult(title, text) {
  xDetailSeq++;
  xzClearDetailCtx();
  try { if (typeof window.__kgCleanup === 'function') window.__kgCleanup(); } catch (e) {}
  window.__kgCleanup = null;
  xrunDetailCleanups();
  const dm = document.querySelector('#detailLayer .modal');
  if (dm) { dm.classList.remove('kg-wide'); dm.classList.remove('cd2-modal'); }
  document.getElementById('detailTitle').textContent = title;
  const box = document.getElementById('detailFields'); box.innerHTML = '';
  const grid = document.createElement('div'); grid.className = 'detail-grid';
  const kd = document.createElement('div'); kd.className = 'k'; kd.textContent = '结果';
  const vd = document.createElement('div'); vd.className = 'v'; vd.textContent = text;
  vd.style.maxHeight = '60vh'; vd.style.whiteSpace = 'pre-wrap';
  grid.appendChild(kd); grid.appendChild(vd); box.appendChild(grid);
  document.getElementById('detailActions').innerHTML = '';
  document.getElementById('detailLayer').classList.add('show');
}
function xformatReport(rp) {
  let rr = rp || {};
  if (typeof rr.overview === 'string') {
    const s = rr.overview.trim();
    if (s.charAt(0) === '{') {
      try {
        const p = JSON.parse(s);
        if (p && p.overview) rr = Object.assign({}, rr, p);
      } catch (e) {}
    }
  }
  const lines = [];
  if (rr.overview) lines.push('【概要】' + rr.overview);
  const conj = Array.isArray(rr.contradictions) ? rr.contradictions : [];
  if (conj.length) {
    lines.push('\n【矛盾点】');
    conj.forEach((c, i) => lines.push((i + 1) + '. ' + (c.speakerA || '') + ' vs ' + (c.speakerB || '') + '：' + (c.point || '') + (c.why ? '（' + c.why + '）' : '')));
  }
  const qs = Array.isArray(rr.questions) ? rr.questions : [];
  if (qs.length) {
    lines.push('\n【追问提纲】');
    qs.forEach((q, i) => lines.push((i + 1) + '. 对象：' + (q.target || '') + '；目的：' + (q.purpose || '') + '\n   ' + (q.question || '')));
  }
  const tl = Array.isArray(rr.timeline) ? rr.timeline : [];
  if (tl.length) {
    lines.push('\n【时间线】');
    tl.forEach(t => lines.push('· ' + (t.event || '') + (t.source ? '（' + t.source + '）' : '')));
  }
  const gaps = Array.isArray(rr.evidence_gaps) ? rr.evidence_gaps : [];
  if (gaps.length) { lines.push('\n【证据缺口】'); gaps.forEach(g => lines.push('· ' + g)); }
  return lines.join('\n');
}
async function xrunAction(k, args, label) {
  if (k === 'meeting.addUtterance') { xopenUtteranceForm(args.id); return; }
  if (k === 'deadline.extend') {
    const d = prompt('延期天数（正数顺延，负数提前）', '3');
    if (d === null) return;
    const days = parseInt(d, 10);
    if (!days) { toast('请输入有效天数'); return; }
    const reason = prompt('延期理由', '') || '';
    args = { id: args.id, days: days, reason: reason };
  }
  /* 危险/不可逆状态流转：执行前二次确认 */
  const DANGER_TO = { NOT_FILED: 1, CLOSED: 1, ARCHIVED: 1, REJECTED: 1, CANCELLED: 1, DISPOSED: 1, RETURNED: 1 };
  if (/\.transition$/.test(String(k || '')) && args && DANGER_TO[args.to]) {
    const tip = '确认执行「' + (label || args.to) + '」吗？该操作会改变数据状态并写入审计日志。';
    let yes = false;
    try { yes = window.confirm(tip); } catch (e) { yes = false; }
    if (!yes) return;
  }
  if (xActionBusy) { toast('正在处理上一个操作，请稍候'); return; }
  xActionBusy = true;
  const actBox = document.getElementById('detailActions');
  const actBtns = actBox ? Array.from(actBox.querySelectorAll('button')) : [];
  actBtns.forEach(b => { b.disabled = true; });
  try {
  let res = {}, raw = '';
  try {
    raw = await bridge.call('action', k, JSON.stringify(args || {}));
    res = JSON.parse(raw);
  } catch (e) {
    res = { ok: false, message: '操作失败：' + (raw ? String(raw).replace(/^ERR[:\s]*/i, '') : (e && e.message ? e.message : '后端无响应')) };
  }
  if (!res || typeof res !== 'object') res = { ok: false, message: '操作失败：后端返回无效结果' };
  if (k === 'interrogation.analyze' && res.ok && res.report) {
    xshowResult('审讯智能分析 · ' + (res.report.meeting_id || ''), xformatReport(res.report));
    return;
  }
  toast(res.message || (res.ok ? '操作完成' : '操作失败'));
  if (res.ok) {
    document.getElementById('detailLayer').classList.remove('show');
    xzClearDetailCtx();
    try { if (typeof window.__kgCleanup === 'function') window.__kgCleanup(); } catch (e) {}
    window.__kgCleanup = null;
    xrunDetailCleanups();
    await xloadModule(currentKey, currentLabel);
    loadStats();
    if (window.XZAvatar) { XZAvatar.setState('happy'); XZAvatar.nod(); setTimeout(() => XZAvatar.setState('idle'), 1500); }
  }
  if (res.ok && res.message && res.message.length > 160) {
    document.getElementById('detailTitle').textContent = currentLabel + ' · 执行结果';
    const box = document.getElementById('detailFields'); box.innerHTML = '';
    const grid = document.createElement('div'); grid.className = 'detail-grid';
    const kd = document.createElement('div'); kd.className = 'k'; kd.textContent = '结果';
    const vd = document.createElement('div'); vd.className = 'v'; vd.textContent = res.message;
    grid.appendChild(kd); grid.appendChild(vd); box.appendChild(grid);
    document.getElementById('detailActions').innerHTML = '';
    document.getElementById('detailLayer').classList.add('show');
  }
  } finally {
    xActionBusy = false;
    actBtns.forEach(b => { b.disabled = false; });
  }
}
function xformStatus(text, cls) {
  const box = document.getElementById('formFields');
  if (!box) return;
  let el = box.querySelector('.form-status-line.xz-dyn');
  if (!el) {
    el = document.createElement('div');
    el.className = 'form-status-line xz-dyn';
    box.insertBefore(el, box.firstChild);
  }
  if (!text) { el.hidden = true; return; }
  el.hidden = false;
  el.className = 'form-status-line xz-dyn' + (cls ? ' ' + cls : '');
  el.textContent = text;
}
function xformDirtyHint(on) {
  try {
    const t = document.getElementById('formTitle');
    if (!t) return;
    let tag = t.querySelector('.form-dirty-tag');
    if (on) {
      if (!tag) { tag = document.createElement('span'); tag.className = 'form-dirty-tag'; tag.textContent = '· 未保存'; t.appendChild(tag); }
    } else if (tag) tag.remove();
  } catch (e) {}
}
function xcloseForm(force) {
  if (xFormBusy) { toast('正在提交，请稍候…'); return; }
  if (!force && xFormDirty) {
    let yes = false;
    try { yes = window.confirm('表单有未保存的修改，确认关闭并放弃？'); } catch (e) { yes = false; }
    if (!yes) return;
  }
  xFormDirty = false;
  xFormMode = 'create';
  xFormEditKey = ''; xFormEditId = '';
  formExtraId = null;
  formDef = null;
  xformDirtyHint(false);
  document.getElementById('formLayer').classList.remove('show');
}
function xbuildField(f) {
  const wrap = document.createElement('div'); wrap.className = 'field';
  const lab = document.createElement('label'); lab.textContent = f.t + (f.req ? ' *' : '');
  let input;
  if (f.type === 'textarea') {
    input = document.createElement('textarea');
    if (f.rows) input.rows = f.rows;
    if (f.cls) input.className = f.cls;
  } else if (f.type === 'select' || f.type === 'case') input = document.createElement('select');
  else { input = document.createElement('input'); input.type = 'text'; }
  input.dataset.k = f.k;
  if (f.ph) input.placeholder = f.ph;
  if (f.type === 'select') {
    (f.opts || []).forEach(o => {
      const val = Array.isArray(o) ? o[0] : o;
      const lab2 = Array.isArray(o) ? o[1] : o;
      const op = document.createElement('option'); op.value = val; op.textContent = lab2; input.appendChild(op);
    });
  } else if (f.type === 'case') {
    const op0 = document.createElement('option'); op0.value = ''; op0.textContent = '— 选择案件 —'; input.appendChild(op0);
    lastCases.forEach(c => { const op = document.createElement('option'); op.value = c.id; op.textContent = (c.case_no || '') + ' ' + (c.title || ''); input.appendChild(op); });
  }
  if (f.value !== undefined && f.value !== null) {
    const sv = String(f.value);
    if (input.tagName === 'SELECT' && !Array.from(input.options).some(o => o.value === sv)) {
      const op = document.createElement('option'); op.value = sv; op.textContent = sv; input.appendChild(op);
    }
    input.value = sv;
  }
  wrap.appendChild(lab); wrap.appendChild(input);
  return wrap;
}
/* 记录编辑配置：真实调用后端 *.get 取原值、*.update 保存（后端写审计链 + 案件时间线/版本记录） */
const XEDIT_CFG = {
  cases: { get: 'case.get', upd: 'case.update', title: '编辑案件',
    hint: '状态流转请使用详情页的状态按钮；保存后将写入审计链与案件时间线。',
    fields: [
      { k: 'title', t: '案件标题', req: 1 },
      { k: 'case_no', t: '案号' },
      { k: 'type', t: '案由类型', type: 'select', opts: [['THEFT', '盗窃'], ['FRAUD', '诈骗'], ['ROBBERY', '抢劫'], ['ASSAULT', '故意伤害'], ['HOMICIDE', '故意杀人'], ['DRUG', '毒品'], ['TRAFFIC', '交通肇事'], ['OTHER', '其他']] },
      { k: 'severity', t: '等级', type: 'select', opts: [['NORMAL', '一般'], ['HIGH', '重大'], ['CRITICAL', '特别重大']] },
      { k: 'owner', t: '承办人' },
      { k: 'summary', t: '摘要', type: 'textarea' },
      { k: 'occurred_at', t: '案发时间', ph: 'YYYY-MM-DD HH:MM:SS' }
    ] },
  persons: { get: 'person.get', upd: 'person.update', title: '编辑人员',
    fields: [
      { k: 'name', t: '姓名', req: 1 },
      { k: 'gender', t: '性别', type: 'select', opts: ['男', '女', '未知'] },
      { k: 'id_no', t: '证件号（加密存储）', ph: '留空保持不变；填写则重新加密保存' },
      { k: 'tags', t: '标签' }
    ] },
  evidence: { get: 'evidence.get', upd: 'evidence.update', title: '编辑证据',
    hint: '证据状态流转请使用详情页按钮；修改信息将记录审计与案件时间线。',
    fields: [
      { k: 'code', t: '证据编号', req: 1 },
      { k: 'type', t: '类型', type: 'select', opts: ['物证', '书证', '电子数据', '视听资料', '证人证言', '其他'] },
      { k: 'source', t: '来源' },
      { k: 'description', t: '描述', type: 'textarea' }
    ] },
  documents: { get: 'document.get', upd: 'document.update', title: '编辑文书',
    fields: [
      { k: 'title', t: '标题', req: 1 },
      { k: 'type', t: '类型' },
      { k: 'content', t: '正文', type: 'textarea', cls: 'xz-doc-editor', rows: 16, req: 1 }
    ] },
  deadlines: { get: 'deadline.get', upd: 'deadline.update', title: '编辑期限',
    fields: [
      { k: 'node_type', t: '节点', req: 1 },
      { k: 'due_at', t: '到期时间', req: 1, ph: 'YYYY-MM-DD HH:MM:SS' },
      { k: 'legal_basis', t: '法条依据' }
    ] },
  properties: { get: 'property.get', upd: 'property.update', title: '编辑财物',
    fields: [
      { k: 'code', t: '财物编号', req: 1 },
      { k: 'name', t: '名称' },
      { k: 'category', t: '类别', type: 'select', opts: ['现金', '车辆', '电子设备', '贵金属', '房产', '其他'] },
      { k: 'value', t: '价值（元）' }
    ] },
  meetings: { get: 'meeting.get', upd: 'meeting.update', title: '编辑会议',
    fields: [
      { k: 'title', t: '标题', req: 1 },
      { k: 'kind', t: '类型', type: 'select', opts: ['审讯', '会议', '会商'] }
    ] }
};
async function xappendDocumentVersions(box, docId) {
  const wrap = document.createElement('div');
  wrap.className = 'field';
  wrap.innerHTML = '<label>历史版本（修改正文保存时自动归档旧版本）</label><div class="xz-version-list"><div class="mm-min-empty">读取历史版本…</div></div>';
  box.appendChild(wrap);
  const list = wrap.querySelector('.xz-version-list');
  let d = null;
  try { d = JSON.parse(await bridge.call('action', 'document.versions', JSON.stringify({ id: docId }))); } catch (e) { d = null; }
  list.innerHTML = '';
  const versions = d && d.ok !== false && Array.isArray(d.versions) ? d.versions : null;
  if (!versions) {
    const em = document.createElement('div'); em.className = 'mm-min-empty'; em.textContent = '历史版本读取失败，可稍后重试';
    list.appendChild(em); return;
  }
  if (!versions.length) {
    const em = document.createElement('div'); em.className = 'mm-min-empty'; em.textContent = '暂无历史版本（首次修改正文并保存后会自动保留旧版本）';
    list.appendChild(em); return;
  }
  versions.forEach(v => {
    const item = document.createElement('div');
    item.className = 'xz-version-item';
    const b = document.createElement('b'); b.textContent = 'v' + (v.version != null ? v.version : '?');
    const meta = document.createElement('span');
    meta.textContent = (v.at || '—') + ' · ' + (v.actor || '—') + ' · ' + (v.length != null ? v.length + ' 字' : '') + (v.hash ? ' · ' + String(v.hash).slice(0, 10) : '');
    const btn = document.createElement('button'); btn.className = 'act'; btn.type = 'button'; btn.textContent = '恢复此版本';
    btn.onclick = async () => {
      if (btn.disabled) return;
      let yes = false;
      try { yes = window.confirm('确认将该文书的正文恢复为 v' + v.version + ' 吗？当前正文会先归档为历史版本。'); } catch (e) { yes = false; }
      if (!yes) return;
      btn.disabled = true; btn.textContent = '恢复中…';
      let raw = '', r = null;
      try { raw = await bridge.call('action', 'document.revert', JSON.stringify({ id: docId, version_id: v.id })); r = JSON.parse(raw); } catch (e) { r = null; }
      if (!r || r.ok === false) {
        toast((r && r.message) || ('恢复失败：' + String(raw || '后端无响应').replace(/^ERR[:\s]*/i, '').slice(0, 140)));
        btn.disabled = false; btn.textContent = '恢复此版本';
        return;
      }
      toast(r.message || '已恢复历史版本');
      xFormDirty = false;
      xcloseForm(true);
      await xloadModule(currentKey, currentLabel);
      if (currentKey === 'documents') await xopenDetail(docId);
    };
    item.appendChild(b); item.appendChild(meta); item.appendChild(btn);
    list.appendChild(item);
  });
}
async function xopenEditForm(key, id) {
  const cfg = XEDIT_CFG[key];
  if (!cfg) { toast('该记录暂不支持编辑'); return; }
  if (xFormBusy) return;
  xFormMode = 'edit'; xFormEditKey = key; xFormEditId = id; formExtraId = null;
  xFormDirty = false;
  xformDirtyHint(false);
  const box = document.getElementById('formFields');
  const sub = document.getElementById('formSubmit');
  if (sub) sub.onclick = xsubmitForm;
  box.innerHTML = '<div class="form-status-line">正在读取最新数据…</div>';
  document.getElementById('formTitle').textContent = cfg.title;
  if (sub) { sub.disabled = true; sub.textContent = '读取中…'; }
  document.getElementById('formLayer').classList.add('show');
  let d = null, raw = '';
  try { raw = await bridge.call('action', cfg.get, JSON.stringify({ id })); d = JSON.parse(raw); } catch (e) { d = null; }
  if (!d || typeof d !== 'object' || d.ok === false) {
    const msg = (d && d.message) ? d.message : String(raw || '后端无响应').replace(/^ERR[:\s]*/i, '');
    if (xFormMode !== 'edit' || xFormEditId !== id) return;
    box.innerHTML = '';
    const err = document.createElement('div'); err.className = 'form-status-line err';
    err.textContent = '读取失败：' + (msg || '未知错误');
    box.appendChild(err);
    formDef = null;
    if (sub) {
      sub.disabled = false; sub.textContent = '关闭';
      sub.onclick = () => { sub.onclick = xsubmitForm; xcloseForm(true); };
    }
    return;
  }
  if (xFormMode !== 'edit' || xFormEditId !== id) return;
  box.innerHTML = '';
  if (key === 'documents') {
    const st = xstatusText(d.status);
    const ver = d.version || '1';
    const editable = d.status === 'DRAFT' || d.status === 'RETURNED';
    const line = document.createElement('div');
    line.className = 'form-status-line' + (editable ? '' : ' warn');
    line.textContent = '当前版本 v' + ver + ' · 状态：' + st + (editable
      ? '；保存修改正文将自动归档旧版本并生成 v' + (Number(ver) + 1) + '，写入审计链与文书流转记录。'
      : '；已批准/签章文书不可直接修改正文（可修改标题/类型），请先在详情页退回或作废。');
    box.appendChild(line);
  } else if (cfg.hint) {
    const line = document.createElement('div');
    line.className = 'form-status-line';
    line.textContent = cfg.hint;
    box.appendChild(line);
  }
  const fields = cfg.fields.map(f => {
    const c = Object.assign({}, f);
    if (f.k === 'id_no' && key === 'persons') { c.value = ''; }
    else c.value = d[f.k] != null ? String(d[f.k]) : '';
    return c;
  });
  formDef = { action: cfg.upd, fields: fields, edit: true };
  fields.forEach(f => box.appendChild(xbuildField(f)));
  if (key === 'documents') xappendDocumentVersions(box, id);
  xFormDirty = false;
  if (sub) { sub.disabled = false; sub.textContent = '保存修改'; }
}
function xopenMinutesEditor(meetingId, m) {
  const data = m || {};
  xFormMode = 'minutes'; formExtraId = meetingId; xFormEditKey = 'meetings'; xFormEditId = meetingId;
  xFormDirty = false;
  xformDirtyHint(false);
  formDef = { action: 'minutes.save', fields: [
    { k: 'overview', t: '纪要概要', type: 'textarea', req: 1, rows: 4, value: xminutesText(data.overview) },
    { k: 'topics', t: '议题 / 要点（每行一条）', type: 'textarea', rows: 6, value: xminutesText(data.topics) },
    { k: 'decisions', t: '决定事项', type: 'textarea', rows: 4, value: xminutesText(data.decisions) },
    { k: 'actions', t: '待办事项', type: 'textarea', rows: 4, value: xminutesText(data.actions) }
  ] };
  document.getElementById('formTitle').textContent = '编辑会议纪要';
  const box = document.getElementById('formFields'); box.innerHTML = '';
  const tip = document.createElement('div'); tip.className = 'form-status-line';
  tip.textContent = '保存后立即生效并写入审计链与案件时间线。';
  box.appendChild(tip);
  formDef.fields.forEach(f => box.appendChild(xbuildField(f)));
  const sub = document.getElementById('formSubmit');
  if (sub) { sub.onclick = xsubmitForm; sub.disabled = false; sub.textContent = '保存纪要'; }
  document.getElementById('formLayer').classList.add('show');
}
async function xopenCreateForm() {
  const defs = {
    cases: { action: 'case.create', fields: [
      { k: 'title', t: '案件标题', ph: '某小区入室盗窃案', req: 1 },
      { k: 'type', t: '案由类型', type: 'select', opts: [['THEFT', '盗窃'], ['FRAUD', '诈骗'], ['ROBBERY', '抢劫'], ['ASSAULT', '故意伤害'], ['HOMICIDE', '故意杀人'], ['OTHER', '其他']] }] },
    persons: { action: 'person.create', fields: [
      { k: 'name', t: '姓名', req: 1 }, { k: 'gender', t: '性别', type: 'select', opts: ['男', '女', '未知'] },
      { k: 'id_no', t: '证件号（加密存储）' }, { k: 'tags', t: '标签', ph: '嫌疑人 / 证人 / 被害人' }] },
    evidence: { action: 'evidence.create', fields: [
      { k: 'case_id', t: '所属案件', type: 'case', req: 1 }, { k: 'code', t: '证据编号', ph: 'EV-0001', req: 1 },
      { k: 'type', t: '类型', type: 'select', opts: ['物证', '书证', '电子数据', '视听资料', '证人证言', '其他'] },
      { k: 'source', t: '来源' }, { k: 'description', t: '描述', type: 'textarea' }] },
    documents: { action: 'document.draft', fields: [
      { k: 'case_id', t: '所属案件', type: 'case', req: 1 },
      { k: 'type', t: '文书类型', type: 'select', opts: ['受案登记表', '立案决定书', '不予立案通知书', '传唤证', '拘传证', '拘留证', '询问笔录', '讯问笔录', '起诉意见书'] }] },
    deadlines: { action: 'measure.create', fields: [
      { k: 'case_id', t: '所属案件', type: 'case', req: 1 },
      { k: 'type', t: '措施类型', type: 'select', opts: ['传唤', '拘传', '刑事拘留', '逮捕', '取保候审', '监视居住', '行政拘留'] },
      { k: 'start_at', t: '开始时间', ph: 'YYYY-MM-DD HH:MM:SS（留空为当前）' }] },
    properties: { action: 'property.create', fields: [
      { k: 'case_id', t: '所属案件', type: 'case', req: 1 }, { k: 'code', t: '财物编号', req: 1 },
      { k: 'name', t: '名称' }, { k: 'category', t: '类别', type: 'select', opts: ['现金', '车辆', '电子设备', '贵金属', '房产', '其他'] },
      { k: 'value', t: '价值（元）' }] },
    meetings: { action: 'meeting.create', fields: [
      { k: 'title', t: '标题', req: 1 }, { k: 'kind', t: '类型', type: 'select', opts: ['审讯', '会议', '会商'] },
      { k: 'case_id', t: '关联案件', type: 'case' }] },
  };
  const def = defs[currentKey];
  if (!def) return;
  if (xFormBusy) return;
  xFormMode = 'create'; xFormEditKey = ''; xFormEditId = ''; xFormDirty = false;
  xformDirtyHint(false);
  formDef = def; formExtraId = null;
  document.getElementById('formTitle').textContent = CREATE_LABEL[currentKey] || '新建';
  const box = document.getElementById('formFields'); box.innerHTML = '';
  if (def.fields.some(f => f.type === 'case')) {
    box.innerHTML = '<div class="form-status-line">正在读取案件列表…</div>';
    try { const d = JSON.parse(await bridge.call('list', 'cases')); lastCases = d.rows || []; } catch (e) {}
    box.innerHTML = '';
  }
  def.fields.forEach(f => box.appendChild(xbuildField(f)));
  const sub = document.getElementById('formSubmit');
  if (sub) { sub.onclick = xsubmitForm; sub.disabled = false; sub.textContent = '提交'; }
  document.getElementById('formLayer').classList.add('show');
}
function xopenUtteranceForm(meetingId) {
  if (xFormBusy) return;
  xFormMode = 'utterance'; formExtraId = meetingId; xFormEditKey = ''; xFormEditId = ''; xFormDirty = false;
  formDef = { action: 'meeting.addUtterance', fields: [{ k: 'text', t: '转写内容', type: 'textarea', req: 1 }] };
  document.getElementById('formTitle').textContent = '添加转写';
  const box = document.getElementById('formFields'); box.innerHTML = '';
  formDef.fields.forEach(f => box.appendChild(xbuildField(f)));
  const sub = document.getElementById('formSubmit');
  if (sub) { sub.onclick = xsubmitForm; sub.disabled = false; sub.textContent = '提交'; }
  document.getElementById('formLayer').classList.add('show');
}
async function xsubmitForm() {
  if (!formDef || xFormBusy) return;
  const vals = {};
  document.querySelectorAll('#formFields [data-k]').forEach(inp => { vals[inp.dataset.k] = inp.value.trim(); });
  if (xFormMode === 'edit') {
    vals.id = xFormEditId;
    if (xFormEditKey === 'persons' && !vals.id_no) delete vals.id_no;
  }
  if (formExtraId) vals.id = formExtraId;
  const miss = formDef.fields.find(f => f.req && !vals[f.k]);
  if (miss) { toast('请填写：' + miss.t); xformStatus('请填写必填项：' + miss.t, 'err'); return; }
  xFormBusy = true;
  const sub = document.getElementById('formSubmit');
  const oldText = sub ? sub.textContent : '提交';
  if (sub) { sub.disabled = true; sub.textContent = xFormMode === 'edit' ? '保存中…' : (xFormMode === 'minutes' ? '保存中…' : '提交中…'); }
  xformStatus('正在提交到本机数据库…', '');
  let res = {}, raw = '';
  try { raw = await bridge.call('action', formDef.action, JSON.stringify(vals)); res = JSON.parse(raw); }
  catch (e) { res = { ok: false, message: '提交失败：' + (raw ? String(raw).replace(/^ERR[:\s]*/i, '') : (e && e.message ? e.message : '后端无响应')) }; }
  if (!res || typeof res !== 'object') res = { ok: false, message: '提交失败：后端返回无效结果' };
  if (!res.ok) {
    toast(res.message || '提交失败');
    xformStatus('保存失败：' + (res.message || '未知错误'), 'err');
    xFormBusy = false;
    if (sub) { sub.disabled = false; sub.textContent = oldText; }
    return;
  }
  toast(res.message || (res.ok ? '已提交' : '提交失败'));
  const wasMode = xFormMode, wasKey = xFormEditKey, wasId = xFormEditId || formExtraId;
  xFormDirty = false;
  xformDirtyHint(false);
  document.getElementById('formLayer').classList.remove('show');
  xFormMode = 'create'; xFormEditKey = ''; xFormEditId = ''; formExtraId = null; formDef = null;
  xFormBusy = false;
  if (sub) { sub.disabled = false; sub.textContent = oldText; }
  await xloadModule(currentKey, currentLabel);
  loadStats();
  if (wasMode === 'edit' && currentKey === wasKey && wasId) { try { await xopenDetail(wasId); } catch (e) {} }
  else if (wasMode === 'minutes' && currentKey === 'meetings' && wasId) { try { await xopenDetail(wasId); } catch (e) {} }
  if (window.XZAvatar) { XZAvatar.setState('happy'); XZAvatar.nod(); setTimeout(() => XZAvatar.setState('idle'), 1600); }
}
function xminutesText(v) {
  const s = String(v == null ? '' : v).trim();
  if (!s) return '';
  try {
    const j = JSON.parse(s);
    if (Array.isArray(j)) return j.map(x => (typeof x === 'string' ? x : (typeof x === 'object' && x !== null ? Object.values(x).join('：') : String(x)))).join('\n');
    if (j && typeof j === 'object') return Object.values(j).map(x => String(x)).join('\n');
  } catch (e) {}
  return s;
}
async function xappendMeetingMinutesPanel(box, meetingId, detail) {
  const panel = document.createElement('div');
  panel.className = 'meeting-min-panel';
  panel.innerHTML =
    '<div class="mm-min-head"><div><b>会议纪要</b> <span class="mm-min-meta"></span></div>' +
      '<div class="cmp-row" style="margin:0"><button class="act" data-min="edit" type="button">编辑纪要</button>' +
      '<button class="act" data-min="gen" type="button">生成 / 重新生成</button></div></div>' +
    '<div class="mm-min-body"><div class="mm-min-empty">加载纪要中…</div></div>' +
    '<div><button class="act mm-utt-toggle" type="button">查看转写全文</button>' +
      '<div class="mm-utt-list" hidden></div></div>';
  box.appendChild(panel);
  const meta = panel.querySelector('.mm-min-meta');
  const body = panel.querySelector('.mm-min-body');
  const editBtn = panel.querySelector('[data-min="edit"]');
  const genBtn = panel.querySelector('[data-min="gen"]');
  const uttBtn = panel.querySelector('.mm-utt-toggle');
  const uttList = panel.querySelector('.mm-utt-list');
  let mdata = null;
  let uttLoaded = false;
  function renderMinutes(d) {
    body.innerHTML = '';
    if (!d || d.ok === false) {
      meta.textContent = '';
      const em = document.createElement('div'); em.className = 'mm-min-empty';
      em.textContent = '尚未生成纪要。可点击「生成 / 重新生成」由 AI 结合转写生成，或添加转写后重试。';
      body.appendChild(em);
      editBtn.disabled = true;
      return;
    }
    meta.textContent = /^\d{4}-\d{2}-\d{2}/.test(String(d.created_at || '')) ? ('更新于 ' + d.created_at) : '';
    const secs = [
      ['概要', d.overview],
      ['议题 / 要点', d.topics],
      ['决定事项', d.decisions],
      ['待办事项', d.actions]
    ];
    let any = false;
    secs.forEach(([label, val]) => {
      const txt = xminutesText(val);
      if (!txt) return;
      any = true;
      const sec = document.createElement('div'); sec.className = 'mm-min-sec';
      const h = document.createElement('h5'); h.textContent = label;
      const dv = document.createElement('div'); dv.textContent = txt;
      sec.appendChild(h); sec.appendChild(dv);
      body.appendChild(sec);
    });
    if (!any) {
      const em = document.createElement('div'); em.className = 'mm-min-empty'; em.textContent = '纪要内容为空，可点击「编辑纪要」补充。';
      body.appendChild(em);
    }
    editBtn.disabled = false;
  }
  async function loadMinutes() {
    let d = null;
    try { d = JSON.parse(await bridge.call('action', 'minutes.get', JSON.stringify({ meeting_id: meetingId }))); } catch (e) { d = null; }
    mdata = (d && d.ok !== false) ? d : null;
    renderMinutes(mdata);
  }
  editBtn.disabled = true;
  editBtn.onclick = () => { if (!mdata) { toast('暂无纪要，请先生成或编辑'); return; } xopenMinutesEditor(meetingId, mdata); };
  genBtn.onclick = async () => {
    if (genBtn.disabled) return;
    genBtn.disabled = true;
    const old = genBtn.textContent;
    genBtn.textContent = '生成中…';
    let d = null, raw = '';
    try { raw = await bridge.call('action', 'meeting.minutes', JSON.stringify({ id: meetingId })); d = JSON.parse(raw); } catch (e) { d = null; }
    genBtn.disabled = false; genBtn.textContent = old;
    if (!d || d.ok === false) { toast('生成纪要失败：' + ((d && d.message) || String(raw || '后端无响应').slice(0, 120))); return; }
    toast(d.ai_generated ? '纪要已由 AI 生成' : (d.message || '已生成纪要草稿'));
    await xloadModule(currentKey, currentLabel);
    await xopenDetail(meetingId);
  };
  uttBtn.onclick = async () => {
    if (!uttList.hidden) { uttList.hidden = true; uttBtn.textContent = '查看转写全文'; return; }
    uttList.hidden = false; uttBtn.textContent = '收起转写';
    if (uttLoaded) return;
    uttList.innerHTML = '<div class="mm-min-empty">读取转写…</div>';
    let d = null;
    try { d = JSON.parse(await bridge.call('action', 'utterance.list', JSON.stringify({ meeting_id: meetingId }))); } catch (e) { d = null; }
    uttList.innerHTML = '';
    const arr = d && Array.isArray(d.utterances) ? d.utterances : [];
    if (!arr.length) {
      const em = document.createElement('div'); em.className = 'mm-min-empty'; em.textContent = '暂无转写记录';
      uttList.appendChild(em);
    } else {
      arr.forEach(u => {
        const it = document.createElement('div'); it.className = 'mm-utt-item';
        const b = document.createElement('b'); b.textContent = '发言人' + (u.speaker != null ? u.speaker : 0);
        it.appendChild(b);
        it.appendChild(document.createTextNode(u.text || ''));
        uttList.appendChild(it);
      });
    }
    uttLoaded = true;
  };
  loadMinutes();
}
async function xappendPersonLinkPanel(box, personId, detail) {
  const wrap = document.createElement('div');
  wrap.className = 'meeting-min-panel';
  wrap.innerHTML =
    '<div class="mm-min-head"><div><b>关联到案件</b> <span class="mm-min-meta">将人员以特定身份关联至案件，写入审计时间线</span></div></div>' +
    '<div class="cmp-row" style="margin:0"><select class="cmp-path" data-pl="case" style="max-width:280px"><option value="">— 选择案件 —</option></select>' +
    '<input class="cmp-path" data-pl="role" placeholder="身份（如 嫌疑人 / 证人 / 被害人）" style="max-width:220px">' +
    '<button class="act" data-pl="go" type="button">关联到案件</button></div>' +
    '<div class="mm-status" data-pl="status"></div>';
  box.appendChild(wrap);
  const sel = wrap.querySelector('[data-pl="case"]');
  const roleEl = wrap.querySelector('[data-pl="role"]');
  const goBtn = wrap.querySelector('[data-pl="go"]');
  const st = wrap.querySelector('[data-pl="status"]');
  let cases = [];
  try {
    const d = JSON.parse(await bridge.call('list', 'cases'));
    cases = d.rows || [];
    cases.forEach(c => {
      const op = document.createElement('option'); op.value = c.id;
      op.textContent = (c.case_no || '') + ' ' + (c.title || '');
      sel.appendChild(op);
    });
  } catch (e) {}
  goBtn.onclick = async () => {
    if (goBtn.disabled) return;
    if (!sel.value) { toast('请选择案件'); return; }
    if (!roleEl.value.trim()) { toast('请填写人员身份，如 嫌疑人 / 证人 / 被害人'); return; }
    goBtn.disabled = true; goBtn.textContent = '关联中…';
    let r = null, raw = '';
    try { raw = await bridge.call('action', 'person.link', JSON.stringify({ person_id: personId, case_id: sel.value, role: roleEl.value.trim() })); r = JSON.parse(raw); } catch (e) { r = null; }
    goBtn.disabled = false; goBtn.textContent = '关联到案件';
    if (!r || r.ok === false) {
      st.className = 'mm-status err'; st.textContent = '关联失败：' + ((r && r.message) || String(raw || '后端无响应').slice(0, 140));
      return;
    }
    toast(r.message || '已关联人员到案件');
    st.className = 'mm-status ok'; st.textContent = '已关联';
    try { await xopenDetail(personId); } catch (e) {}
  };
  xregisterDetailCleanup(() => { goBtn.onclick = null; });
}
async function xrestoreHistory() {
  if (!xIsLoggedIn()) return;
  try {
    const arr = JSON.parse(await bridge.call('history'));
    if (arr && arr.length) {
      const el = document.getElementById('chatScroll');
      el.innerHTML = '';
      arr.slice(-40).forEach(m => appendMsg(m.role === 'user' ? 'user' : 'ai', m.content));
      const sep = document.createElement('div');
      sep.style.cssText = 'text-align:center;font-size:10.5px;color:#a2adc0;margin:4px 0';
      sep.textContent = '以上为历史对话（文字与语音共享）';
      el.appendChild(sep);
      el.scrollTop = el.scrollHeight;
    }
  } catch (e) {}
}
let xProactiveBusy = false;
async function xpollProactive() {
  if (!xIsLoggedIn() || xProactiveBusy) return;
  xProactiveBusy = true;
  try {
    const r = JSON.parse(await bridge.call('proactive'));
    const alerts = r.alerts || [];
    alerts.forEach(a => appendMsg('ai', '【主动巡检】' + a.title + String.fromCharCode(10) + a.text));
    if (alerts.length) {
      toast('主动巡检：' + alerts.map(a => a.title).join('、'));
      if (window.XZAvatar) {
        XZAvatar.setState('serious');
        setTimeout(() => XZAvatar.setState('idle'), 2400);
      }
    }
  } catch (e) {}
  finally { xProactiveBusy = false; }
}

async function xrestoreHistory() {
  if (!xIsLoggedIn()) return;
  try {
    const arr = JSON.parse(await bridge.call('history'));
    if (arr && arr.length) {
      const el = document.getElementById('chatScroll');
      el.innerHTML = '';
      arr.slice(-40).forEach(m => appendMsg(m.role === 'user' ? 'user' : 'ai', m.content));
      const sep = document.createElement('div');
      sep.style.cssText = 'text-align:center;font-size:10.5px;color:#a2adc0;margin:4px 0';
      sep.textContent = '以上为历史对话（文字与语音共享）';
      el.appendChild(sep);
      el.scrollTop = el.scrollHeight;
    }
  } catch (e) {}
}
async function xpollProactive() {
  if (!xIsLoggedIn()) return;
  try {
    const r = JSON.parse(await bridge.call('proactive'));
    const alerts = r.alerts || [];
    alerts.forEach(a => appendMsg('ai', '【主动巡检】' + a.title + String.fromCharCode(10) + a.text));
    if (alerts.length && window.XZAvatar) {
      XZAvatar.setState('serious');
      setTimeout(() => XZAvatar.setState('idle'), 2400);
    }
  } catch (e) {}
}

/* ---------- 串并案·时空·资金分析（真实接口 linkage.analyze / linkage.summary） ---------- */
const XLINK_KEYTYPE_CN = { id_no: '身份证号', phone: '手机号', bank_account: '银行账号', wechat: '微信号', plate: '车牌号', vin: '车架号' };
const XLINK_FIN_CN = { high_frequency: '高频交易', cycle: '循环转账', structuring: '拆分转账', key_account: '关键账户关联' };
const XLINK_COMM_CN = { high_frequency: '高频联系', night_high_ratio: '深夜通信占比高', core_person_link: '涉及案件人员' };
let xlinkSeq = 0;
let xlinkBusy = false;
let xlinkResult = null;
let xlinkBrief = '';
let xlinkCases = [];
let xlinkCasesLoaded = false;
let xlinkSelected = new Set();
let xlinkCrossFilter = 'all';
let xlinkTrajIndex = 0;
let xlinkTimer = null;

function xlinkEl(tag, cls, text) { return xel(tag, cls, text); }
function xlinkCopyChip(label, displayValue, copyValue, cls) {
  const disp = String(displayValue == null ? '' : displayValue);
  const val = String(copyValue == null ? disp : copyValue);
  const chip = xlinkEl('span', 'lk-chip' + (cls ? ' ' + cls : ''), (label ? label + '：' : '') + disp);
  chip.title = '点击复制' + (label ? ' ' + label : '') + '：' + val;
  chip.onclick = async (e) => {
    if (e && e.stopPropagation) e.stopPropagation();
    const ok = await xscanCopyText(val);
    if (typeof toast === 'function') toast(ok ? ('已复制 ' + (label ? label + '：' : '') + val) : '复制失败，请手动复制');
  };
  return chip;
}
function xlinkCaseNo(id) {
  const cid = String(id || '');
  if (!cid) return '';
  const c = xlinkCases.find(x => x && String(x.id) === cid);
  return (c && c.case_no) ? String(c.case_no) : '';
}
function xlinkPct(v) {
  const n = Number(v);
  if (!Number.isFinite(n)) return null;
  const r = n > 1 ? n : n * 100;
  return Math.max(0, Math.min(100, r));
}
function xlinkConfEl(label, v) {
  const wrap = xlinkEl('span', 'lk-conf');
  const pct = xlinkPct(v);
  wrap.appendChild(xlinkEl('span', 'lk-conf-txt', label + (pct === null ? ' —' : ' ' + Math.round(pct) + '%')));
  if (pct !== null) {
    const bar = xlinkEl('span', 'lk-conf-bar');
    const fill = xlinkEl('i');
    fill.style.width = pct + '%';
    fill.style.background = pct >= 80 ? '#ff5da2' : (pct >= 60 ? '#ffb84d' : '#7c5cff');
    bar.appendChild(fill);
    wrap.appendChild(bar);
  }
  return wrap;
}
function xlinkFilteredCases() {
  const kw = String((document.getElementById('linkageCaseSearch') || {}).value || '').trim().toLowerCase();
  return xlinkCases.filter(c => {
    if (!kw) return true;
    const s = ((c && c.case_no || '') + ' ' + (c && c.title || '') + ' ' + (c && c.id || '')).toLowerCase();
    return s.indexOf(kw) >= 0;
  });
}
async function xlinkLoadCases(manual) {
  try {
    const raw = await bridge.call('list', 'cases');
    let d = {};
    try { d = JSON.parse(raw); } catch (e) { d = {}; }
    xlinkCases = Array.isArray(d && d.rows) ? d.rows : [];
    xlinkCasesLoaded = true;
  } catch (e) {
    xlinkCases = [];
    if (manual && typeof toast === 'function') toast('读取案件列表失败：' + (e && e.message ? e.message : e));
  }
  const ids = new Set(xlinkCases.map(c => String(c && c.id != null ? c.id : '')).filter(Boolean));
  Array.from(xlinkSelected).forEach(id => { if (!ids.has(id)) xlinkSelected.delete(id); });
  xlinkRenderCaseList();
  if (manual && typeof toast === 'function') toast('案件列表已刷新（' + xlinkCases.length + ' 件）');
}
function xlinkUpdateCaseSummary() {
  const sum = document.getElementById('linkageCaseSummary');
  if (sum) sum.textContent = xlinkSelected.size ? ('已选 ' + xlinkSelected.size + ' 个案件') : '未选择（分析全部案件）';
}
function xlinkRenderCaseList() {
  const box = document.getElementById('linkageCaseList');
  xlinkUpdateCaseSummary();
  if (!box) return;
  const rows = xlinkFilteredCases();
  box.innerHTML = '';
  if (!xlinkCases.length) { box.appendChild(xlinkEl('div', 'lk-empty', '案件列表为空或读取失败')); return; }
  if (!rows.length) { box.appendChild(xlinkEl('div', 'lk-empty', '无匹配案件')); return; }
  rows.forEach(c => {
    const id = String(c && c.id != null ? c.id : '');
    if (!id) return;
    const row = document.createElement('label');
    row.className = 'lk-case-row';
    const cb = document.createElement('input');
    cb.type = 'checkbox';
    cb.checked = xlinkSelected.has(id);
    cb.onchange = () => {
      if (cb.checked) xlinkSelected.add(id); else xlinkSelected.delete(id);
      xlinkUpdateCaseSummary();
    };
    row.appendChild(cb);
    row.appendChild(xlinkEl('span', 'lk-case-no', c.case_no || id));
    row.appendChild(xlinkEl('span', 'lk-case-title', c.title || ''));
    box.appendChild(row);
  });
}
function xlinkNumVal(id, def) {
  const el = document.getElementById(id);
  if (!el) return def;
  const n = Number(String(el.value).trim());
  return Number.isFinite(n) && n >= 0 ? n : def;
}
function xlinkParseNight() {
  const el = document.getElementById('lkNightHours');
  const s = el ? String(el.value || '').trim().replace(/，/g, ',').replace(/[～~—]/g, '-') : '';
  if (!s) return [23, 5];
  const m = s.match(/^(\d{1,2})\s*[-,]\s*(\d{1,2})$/);
  if (!m) return null;
  const a = Number(m[1]), b = Number(m[2]);
  if (a < 0 || a > 23 || b < 0 || b > 23) return null;
  return [a, b];
}
function xlinkReadConfig() {
  const cfg = {
    window_minutes: xlinkNumVal('lkWindowMinutes', 30),
    txn_count_threshold: xlinkNumVal('lkTxnCount', 5),
    txn_amount_threshold: xlinkNumVal('lkTxnAmount', 100000),
    comm_count_threshold: xlinkNumVal('lkCommCount', 5)
  };
  const nh = xlinkParseNight();
  if (nh) cfg.night_hours = nh;
  return cfg;
}
function xlinkRenderDisclaimers(res) {
  const box = document.getElementById('linkageDisclaimers');
  if (!box) return;
  box.innerHTML = '';
  const arr = Array.isArray(res && res.disclaimers) ? res.disclaimers.filter(s => s != null && String(s).trim()) : [];
  if (!arr.length) { box.hidden = true; return; }
  box.hidden = false;
  box.appendChild(xlinkEl('b', '', '免责声明（分析结果仅作侦查线索参考，不构成事实认定，须人工核实）'));
  arr.forEach(s => box.appendChild(xlinkEl('div', '', '· ' + String(s))));
}
function xlinkRenderStats(res) {
  const box = document.getElementById('linkageStats');
  if (!box) return;
  box.innerHTML = '';
  const stats = (res && res.stats && typeof res.stats === 'object') ? res.stats : {};
  const len = (k) => Array.isArray(res && res[k]) ? res[k].length : null;
  const pick = (keys, arrKey) => {
    for (let i = 0; i < keys.length; i++) {
      const v = stats[keys[i]];
      if (v !== undefined && v !== null) return v;
    }
    const l = len(arrKey);
    return l === null ? '—' : l;
  };
  let conflictTotal = pick(['conflicts'], null);
  if (conflictTotal === '—') {
    const arr = Array.isArray(res && res.time_location_conflicts) ? res.time_location_conflicts : [];
    conflictTotal = 0;
    arr.forEach(g => { if (g && Array.isArray(g.conflicts)) conflictTotal += g.conflicts.length; });
  }
  const items = [
    ['参与案件', res && res.case_count != null ? res.case_count : '—'],
    ['跨案串并', pick(['cross_case_links'], 'cross_case_links')],
    ['案件簇', pick(['clusters'], 'suspect_case_clusters')],
    ['时空轨迹', pick(['trajectories'], 'trajectories')],
    ['时空冲突', conflictTotal],
    ['资金异常', pick(['finance_signals'], 'finance_signals')],
    ['通信异常', pick(['comm_signals'], 'comm_signals')]
  ];
  items.forEach(p => {
    const d = xlinkEl('div', 'lk-stat');
    d.appendChild(xlinkEl('span', '', p[0]));
    d.appendChild(xlinkEl('b', '', p[1]));
    box.appendChild(d);
  });
  box.appendChild(xlinkEl('div', 'lk-stat-meta', '版本 ' + (res && res.version || '—') + ' · 生成时间 ' + (res && res.generated_at || '—')));
  box.hidden = false;
}
function xlinkRenderLinks(res) {
  const body = document.getElementById('lkLinksBody');
  const cnt = document.getElementById('lkLinkCount');
  const filterEl = document.getElementById('lkCrossFilter');
  if (!body) return;
  const all = Array.isArray(res && res.cross_case_links) ? res.cross_case_links : [];
  const f = xlinkCrossFilter;
  if (filterEl && filterEl.value !== f) filterEl.value = f;
  const rows = all.filter(l => {
    if (!l) return false;
    if (f === 'cross') return !!l.cross_case;
    if (f === 'same') return !l.cross_case;
    return true;
  });
  if (cnt) cnt.textContent = f === 'all' ? (all.length + ' 条') : (rows.length + ' / ' + all.length + ' 条');
  body.innerHTML = '';
  if (!all.length) { body.appendChild(xlinkEl('div', 'lk-empty', '未发现串并线索')); return; }
  if (!rows.length) { body.appendChild(xlinkEl('div', 'lk-empty', '当前筛选条件下无串并线索')); return; }
  rows.forEach(l => {
    if (!l || typeof l !== 'object') return;
    const item = xlinkEl('div', 'lk-item');
    const head = xlinkEl('div', 'lk-item-head');
    const isVeh = String(l.type || '') === 'vehicle';
    head.appendChild(xlinkEl('span', 'lk-badge ' + (isVeh ? 'veh' : 'person'), isVeh ? '车辆' : (l.type === 'person' ? '人员' : (l.type || '实体'))));
    head.appendChild(xlinkEl('span', 'lk-badge key', XLINK_KEYTYPE_CN[l.key_type] || l.key_type || '关键键'));
    head.appendChild(xlinkEl('b', 'lk-keyval', l.key || '—'));
    head.appendChild(xlinkEl('span', 'lk-badge ' + (l.cross_case ? 'cross' : 'same'), l.cross_case ? '跨案' : '同案'));
    head.appendChild(xlinkConfEl('置信度', l.confidence));
    item.appendChild(head);
    const nodes = Array.isArray(l.nodes) ? l.nodes : [];
    const cases = [];
    nodes.forEach(n => {
      if (!n) return;
      const label = String(n.case_no || n.case_id || '');
      if (label && cases.indexOf(label) < 0) cases.push(label);
    });
    if (cases.length) {
      const cs = xlinkEl('div', 'lk-line');
      cs.appendChild(xlinkEl('span', 'lk-muted', '涉及案件：'));
      cases.forEach(c => cs.appendChild(xlinkEl('span', 'lk-badge case', c)));
      item.appendChild(cs);
    }
    if (nodes.length) {
      const nl = xlinkEl('div', 'lk-nodes');
      nodes.forEach(n => {
        if (!n) return;
        const nd = xlinkEl('div', 'lk-node');
        if (n.case_id) nd.appendChild(xlinkCopyChip('案件', n.case_no || n.case_id, n.case_id, 'case'));
        else if (n.case_no) nd.appendChild(xlinkEl('span', 'lk-badge case', String(n.case_no)));
        nd.appendChild(xlinkEl('span', 'lk-node-label', n.label || '—'));
        nd.appendChild(xlinkEl('span', 'lk-muted', '· ' + (n.ref_type === 'vehicle' ? '车辆' : (n.ref_type === 'person' ? '人员' : (n.ref_type || '实体')))));
        if (n.ref_id) nd.appendChild(xlinkCopyChip('ID', n.ref_id, n.ref_id));
        nl.appendChild(nd);
      });
      item.appendChild(nl);
    }
    if (l.basis) {
      const det = document.createElement('details');
      det.className = 'lk-basis';
      const sm = document.createElement('summary'); sm.textContent = '依据 basis';
      det.appendChild(sm);
      det.appendChild(xlinkEl('div', 'lk-basis-text', l.basis));
      item.appendChild(det);
    }
    body.appendChild(item);
  });
}
function xlinkRenderClusters(res) {
  const body = document.getElementById('lkClustersBody');
  const cnt = document.getElementById('lkClusterCount');
  if (!body) return;
  const arr = Array.isArray(res && res.suspect_case_clusters) ? res.suspect_case_clusters : [];
  if (cnt) cnt.textContent = arr.length + ' 簇';
  body.innerHTML = '';
  if (!arr.length) { body.appendChild(xlinkEl('div', 'lk-empty', '未发现嫌疑案件簇')); return; }
  arr.forEach((cl, idx) => {
    if (!cl || typeof cl !== 'object') return;
    const item = xlinkEl('div', 'lk-item');
    const head = xlinkEl('div', 'lk-item-head');
    head.appendChild(xlinkEl('b', 'lk-keyval', '案件簇 #' + (idx + 1)));
    head.appendChild(xlinkEl('span', 'lk-muted', '关联线索 ' + (cl.link_count != null ? cl.link_count : '—') + ' 条'));
    head.appendChild(xlinkConfEl('强度', cl.strength));
    item.appendChild(head);
    const casesRaw = Array.isArray(cl.cases) ? cl.cases : [];
    const cs = xlinkEl('div', 'lk-line');
    cs.appendChild(xlinkEl('span', 'lk-muted', '案件：'));
    if (!casesRaw.length) cs.appendChild(xlinkEl('span', 'lk-muted', '—'));
    casesRaw.forEach(c => {
      let id = '', no = '';
      if (c && typeof c === 'object') { id = String(c.case_id || c.id || ''); no = String(c.case_no || ''); }
      else { id = String(c || ''); no = xlinkCaseNo(id); }
      if (!id && !no) return;
      cs.appendChild(xlinkCopyChip('案件', no || id, id || no, 'case'));
    });
    item.appendChild(cs);
    const keys = Array.isArray(cl.shared_keys) ? cl.shared_keys : [];
    if (keys.length) {
      const ks = xlinkEl('div', 'lk-line');
      ks.appendChild(xlinkEl('span', 'lk-muted', '共享 key：'));
      keys.forEach(k => ks.appendChild(xlinkEl('span', 'lk-badge key', String(k))));
      item.appendChild(ks);
    }
    body.appendChild(item);
  });
}
function xlinkRenderTrajectories(res) {
  const sel = document.getElementById('lkTrajSelect');
  const body = document.getElementById('lkTrajBody');
  const cnt = document.getElementById('lkTrajCount');
  if (!body) return;
  const arr = Array.isArray(res && res.trajectories) ? res.trajectories : [];
  if (cnt) cnt.textContent = arr.length + ' 条';
  if (sel) {
    sel.innerHTML = '';
    if (!arr.length) {
      const op = document.createElement('option'); op.value = ''; op.textContent = '— 无轨迹 —';
      sel.appendChild(op);
    } else {
      arr.forEach((t, i) => {
        const op = document.createElement('option');
        op.value = String(i);
        const etype = t && t.entity_type === 'vehicle' ? '车辆' : '人员';
        const pc = t && t.point_count != null ? t.point_count : (t && Array.isArray(t.points) ? t.points.length : 0);
        op.textContent = ((t && t.label) || (t && t.entity_id) || ('实体 ' + (i + 1))) + '（' + etype + ' · ' + pc + ' 点）';
        sel.appendChild(op);
      });
      if (xlinkTrajIndex >= arr.length) xlinkTrajIndex = 0;
      sel.value = String(xlinkTrajIndex);
    }
  }
  body.innerHTML = '';
  if (!arr.length) { body.appendChild(xlinkEl('div', 'lk-empty', '未发现时空轨迹')); return; }
  if (xlinkTrajIndex < 0 || xlinkTrajIndex >= arr.length) xlinkTrajIndex = 0;
  const t = arr[xlinkTrajIndex];
  if (!t) { body.appendChild(xlinkEl('div', 'lk-empty', '未发现时空轨迹')); return; }
  const head = xlinkEl('div', 'lk-item-head');
  head.appendChild(xlinkEl('span', 'lk-badge ' + (t.entity_type === 'vehicle' ? 'veh' : 'person'), t.entity_type === 'vehicle' ? '车辆' : '人员'));
  head.appendChild(xlinkEl('b', 'lk-keyval', t.label || t.entity_id || '—'));
  if (t.entity_id) head.appendChild(xlinkCopyChip('实体ID', t.entity_id, t.entity_id));
  if (t.span && typeof t.span === 'object') {
    head.appendChild(xlinkEl('span', 'lk-muted', '时间跨度 ' + (t.span.from || '—') + ' ~ ' + (t.span.to || '—') + (t.span.minutes != null ? '（' + t.span.minutes + ' 分钟）' : '')));
  }
  head.appendChild(xlinkEl('span', 'lk-muted', '案件 ' + (t.case_count != null ? t.case_count : '—') + ' · 节点 ' + (t.point_count != null ? t.point_count : (Array.isArray(t.points) ? t.points.length : 0))));
  body.appendChild(head);
  const pts = Array.isArray(t.points) ? t.points : [];
  if (!pts.length) { body.appendChild(xlinkEl('div', 'lk-empty', '该实体暂无轨迹点')); return; }
  pts.forEach((p, i) => {
    if (!p || typeof p !== 'object') return;
    const row = xlinkEl('div', 'lk-point');
    row.appendChild(xlinkEl('span', 'lk-point-at', (i + 1) + '. ' + (p.at || '时间未知')));
    const meta = xlinkEl('div', 'lk-point-meta');
    if (p.kind) meta.appendChild(xlinkEl('span', 'lk-badge', String(p.kind)));
    if (p.summary) meta.appendChild(xlinkEl('span', 'lk-point-sum', String(p.summary)));
    if (p.location) meta.appendChild(xlinkEl('span', 'lk-muted', '地点 ' + p.location));
    row.appendChild(meta);
    const ids = xlinkEl('div', 'lk-chips');
    if (p.source_id) ids.appendChild(xlinkCopyChip(p.source_type || '来源ID', p.source_id, p.source_id));
    else if (p.source_type) ids.appendChild(xlinkEl('span', 'lk-muted', String(p.source_type)));
    if (p.case_id) ids.appendChild(xlinkCopyChip('案件', xlinkCaseNo(p.case_id) || p.case_id, p.case_id, 'case'));
    if (ids.childNodes.length) row.appendChild(ids);
    body.appendChild(row);
  });
}
function xlinkRenderConflicts(res) {
  const body = document.getElementById('lkConflictsBody');
  const cnt = document.getElementById('lkConflictCount');
  if (!body) return;
  const arr = Array.isArray(res && res.time_location_conflicts) ? res.time_location_conflicts : [];
  let total = 0;
  arr.forEach(g => { if (g && Array.isArray(g.conflicts)) total += g.conflicts.length; });
  if (cnt) cnt.textContent = total + ' 处';
  body.innerHTML = '';
  if (!arr.length || !total) { body.appendChild(xlinkEl('div', 'lk-empty', '未发现时空冲突')); return; }
  arr.forEach(g => {
    if (!g || typeof g !== 'object') return;
    const list = Array.isArray(g.conflicts) ? g.conflicts : [];
    if (!list.length) return;
    const item = xlinkEl('div', 'lk-item');
    const head = xlinkEl('div', 'lk-item-head');
    head.appendChild(xlinkEl('span', 'lk-badge ' + (g.entity_type === 'vehicle' ? 'veh' : 'person'), g.entity_type === 'vehicle' ? '车辆' : '人员'));
    head.appendChild(xlinkEl('b', 'lk-keyval', g.label || g.entity_id || '—'));
    if (g.entity_id) head.appendChild(xlinkCopyChip('实体ID', g.entity_id, g.entity_id));
    head.appendChild(xlinkEl('span', 'lk-muted', list.length + ' 处冲突'));
    item.appendChild(head);
    list.forEach(cf => {
      if (!cf || typeof cf !== 'object') return;
      const pair = xlinkEl('div', 'lk-pair');
      const side = (tag, p) => {
        const d = xlinkEl('div', 'lk-pair-side');
        p = (p && typeof p === 'object') ? p : {};
        const top = xlinkEl('div', 'lk-pair-top');
        top.appendChild(xlinkEl('span', 'lk-badge ' + (tag === 'A' ? 'cross' : 'person'), tag));
        top.appendChild(xlinkEl('span', 'lk-keyval', (p.at || '时间未知') + ' · ' + (p.location || '地点未知')));
        d.appendChild(top);
        const ids = xlinkEl('div', 'lk-chips');
        if (p.kind) ids.appendChild(xlinkEl('span', 'lk-badge', String(p.kind)));
        if (p.source_id) ids.appendChild(xlinkCopyChip(p.source_type || '来源ID', p.source_id, p.source_id));
        else if (p.source_type) ids.appendChild(xlinkEl('span', 'lk-muted', String(p.source_type)));
        if (p.case_id) ids.appendChild(xlinkCopyChip('案件', xlinkCaseNo(p.case_id) || p.case_id, p.case_id, 'case'));
        if (ids.childNodes.length) d.appendChild(ids);
        return d;
      };
      pair.appendChild(side('A', cf.a));
      pair.appendChild(side('B', cf.b));
      const foot = xlinkEl('div', 'lk-pair-foot');
      foot.appendChild(xlinkEl('span', 'lk-badge cross', 'Δ ' + (cf.delta_minutes != null ? cf.delta_minutes : '—') + ' 分钟'));
      if (cf.reason) foot.appendChild(xlinkEl('span', 'lk-muted', String(cf.reason)));
      pair.appendChild(foot);
      item.appendChild(pair);
    });
    body.appendChild(item);
  });
}
function xlinkSignalCard(s, kind) {
  const item = xlinkEl('div', 'lk-item');
  const head = xlinkEl('div', 'lk-item-head');
  const map = kind === 'finance' ? XLINK_FIN_CN : XLINK_COMM_CN;
  const typeRaw = String(s.type || '');
  head.appendChild(xlinkEl('span', 'lk-badge ' + (kind === 'finance' ? 'fin' : 'comm'), map[typeRaw] || typeRaw || '异常'));
  if (typeRaw) head.appendChild(xlinkEl('span', 'lk-muted', typeRaw));
  if (s.amount_total != null) {
    const amt = Number(s.amount_total);
    head.appendChild(xlinkEl('b', 'lk-keyval', '金额合计 ¥' + (Number.isFinite(amt) ? amt.toLocaleString('zh-CN', { maximumFractionDigits: 2 }) : String(s.amount_total))));
  }
  if (s.count != null) head.appendChild(xlinkEl('span', 'lk-badge', '次数 ' + s.count));
  if (s.ratio != null) {
    const rv = Number(s.ratio);
    const rtxt = Number.isFinite(rv) ? (rv <= 1 ? (rv * 100).toFixed(1) + '%' : String(rv)) : String(s.ratio);
    head.appendChild(xlinkEl('span', 'lk-badge', '占比 ' + rtxt));
  }
  if (s.total_count != null) head.appendChild(xlinkEl('span', 'lk-muted', '总条数 ' + s.total_count));
  if (s.confidence != null) head.appendChild(xlinkConfEl('置信度', s.confidence));
  item.appendChild(head);
  const ents = Array.isArray(s.entities) ? s.entities : [];
  if (ents.length) {
    const es = xlinkEl('div', 'lk-line');
    es.appendChild(xlinkEl('span', 'lk-muted', '涉及主体：'));
    ents.forEach(e => es.appendChild(xlinkEl('span', 'lk-badge', String(e))));
    item.appendChild(es);
  }
  if (s.detail) item.appendChild(xlinkEl('div', 'lk-detail', String(s.detail)));
  const refs = Array.isArray(s.refs) ? s.refs : [];
  if (refs.length) {
    const rs = xlinkEl('div', 'lk-chips');
    rs.appendChild(xlinkEl('span', 'lk-muted', '记录 ID（点击复制）：'));
    refs.forEach(r => rs.appendChild(xlinkCopyChip('ID', r, r)));
    item.appendChild(rs);
  }
  return item;
}
function xlinkRenderFinance(res) {
  const body = document.getElementById('lkFinanceBody');
  const cnt = document.getElementById('lkFinanceCount');
  if (!body) return;
  const arr = Array.isArray(res && res.finance_signals) ? res.finance_signals : [];
  if (cnt) cnt.textContent = arr.length + ' 条';
  body.innerHTML = '';
  if (!arr.length) { body.appendChild(xlinkEl('div', 'lk-empty', '未发现资金异常线索')); return; }
  arr.forEach(s => { if (s && typeof s === 'object') body.appendChild(xlinkSignalCard(s, 'finance')); });
}
function xlinkRenderComm(res) {
  const body = document.getElementById('lkCommBody');
  // 与参数输入框 lkCommCount 区分，避免重复 id 导致计数节点取错
  const cnt = document.getElementById('lkCommCountText');
  if (!body) return;
  const arr = Array.isArray(res && res.comm_signals) ? res.comm_signals : [];
  if (cnt) cnt.textContent = arr.length + ' 条';
  body.innerHTML = '';
  if (!arr.length) { body.appendChild(xlinkEl('div', 'lk-empty', '未发现通信异常线索')); return; }
  arr.forEach(s => { if (s && typeof s === 'object') body.appendChild(xlinkSignalCard(s, 'comm')); });
}
function xlinkRenderResult(res) {
  xlinkRenderDisclaimers(res);
  xlinkRenderStats(res);
  xlinkRenderLinks(res);
  xlinkRenderClusters(res);
  xlinkRenderTrajectories(res);
  xlinkRenderConflicts(res);
  xlinkRenderFinance(res);
  xlinkRenderComm(res);
}
async function xlinkRunAnalyze() {
  if (xlinkBusy) return;
  if (!xIsLoggedIn()) { if (typeof toast === 'function') toast('请先登录'); return; }
  const btn = document.getElementById('linkageRunBtn');
  const loading = document.getElementById('linkageLoading');
  const errEl = document.getElementById('linkageError');
  const upd = document.getElementById('linkageUpdated');
  if (errEl) { errEl.hidden = true; errEl.textContent = ''; }
  const nh = xlinkParseNight();
  if (!nh && typeof toast === 'function') toast('深夜时段格式无效（应为 起-止，如 23-5），已忽略该参数');
  const args = { config: xlinkReadConfig() };
  const ids = Array.from(xlinkSelected);
  if (ids.length) args.case_ids = ids;
  xlinkBusy = true;
  const my = ++xlinkSeq;
  const t0 = performance.now();
  if (btn) { btn.disabled = true; btn.textContent = '分析中…'; }
  if (loading) { loading.hidden = false; loading.textContent = '分析中… 0.0s'; }
  if (xlinkTimer) { clearInterval(xlinkTimer); xlinkTimer = null; }
  xlinkTimer = setInterval(() => {
    const el = document.getElementById('linkageLoading');
    if (el && !el.hidden) el.textContent = '分析中… ' + ((performance.now() - t0) / 1000).toFixed(1) + 's';
  }, 100);
  const res = await xcomplianceAction('linkage.analyze', args);
  if (xlinkTimer) { clearInterval(xlinkTimer); xlinkTimer = null; }
  if (my !== xlinkSeq) return;
  xlinkBusy = false;
  const secs = ((performance.now() - t0) / 1000).toFixed(2);
  if (btn) { btn.disabled = false; btn.textContent = '开始分析'; }
  if (loading) loading.hidden = true;
  if (!res || !res.ok) {
    const msg = (res && (res.message || res.error)) || '后端未返回有效结果';
    if (errEl) { errEl.hidden = false; errEl.textContent = '分析失败：' + msg; }
    if (typeof toast === 'function') toast('分析失败：' + msg);
    return;
  }
  xlinkResult = res;
  xlinkBrief = '';
  xlinkTrajIndex = 0;
  const briefBox = document.getElementById('linkageBriefBox');
  if (briefBox) briefBox.hidden = true;
  const briefText = document.getElementById('linkageBriefText');
  if (briefText) briefText.textContent = '';
  const ej = document.getElementById('linkageExportJson');
  if (ej) ej.disabled = false;
  const eb = document.getElementById('linkageExportBrief');
  if (eb) eb.disabled = false;
  if (upd) upd.textContent = '耗时 ' + secs + ' 秒 · 生成于 ' + (res.generated_at || new Date().toLocaleString('zh-CN', { hour12: false }));
  xlinkRenderResult(res);
  if (typeof toast === 'function') toast('串并案分析完成（耗时 ' + secs + ' 秒）');
}
async function xlinkRunSummary(silent) {
  if (!xIsLoggedIn()) { if (typeof toast === 'function') toast('请先登录'); return null; }
  const btn = document.getElementById('linkageSummaryBtn');
  const errEl = document.getElementById('linkageError');
  const box = document.getElementById('linkageBriefBox');
  const pre = document.getElementById('linkageBriefText');
  if (btn) { btn.disabled = true; btn.textContent = '生成中…'; }
  const args = {};
  const ids = Array.from(xlinkSelected);
  if (ids.length) args.case_ids = ids;
  let raw = '';
  try { raw = await bridge.call('action', 'linkage.summary', JSON.stringify(args)); }
  catch (e) { raw = 'ERR: ' + (e && e.message ? e.message : e); }
  if (btn) { btn.disabled = false; btn.textContent = '生成简报'; }
  let text = '';
  let okFlag = false;
  if (raw && typeof raw === 'object') {
    if (raw.ok === false) { okFlag = false; text = String(raw.message || raw.error || '生成简报失败'); }
    else {
      okFlag = true;
      text = String(raw.summary != null ? raw.summary : (raw.text != null ? raw.text : (raw.message != null ? raw.message : JSON.stringify(raw))));
    }
  } else if (raw !== null && raw !== undefined) {
    const s = String(raw);
    const trimmed = s.trim();
    if (!trimmed) { okFlag = false; text = '后端未返回简报内容'; }
    else if (trimmed.charAt(0) === '{' || trimmed.charAt(0) === '[') {
      let parsed = null;
      try { parsed = JSON.parse(trimmed); } catch (e) { parsed = null; }
      if (parsed && typeof parsed === 'object') {
        if (parsed.ok === false) { okFlag = false; text = String(parsed.message || parsed.error || '生成简报失败'); }
        else {
          okFlag = true;
          text = String(parsed.summary != null ? parsed.summary : (parsed.text != null ? parsed.text : (parsed.message != null ? parsed.message : s)));
          if (!text) text = s;
        }
      } else {
        okFlag = !/^ERR[:：]/.test(trimmed);
        text = s;
      }
    } else if (/^ERR[:：]/.test(trimmed)) {
      okFlag = false; text = s;
    } else {
      okFlag = true; text = s;
    }
  } else {
    okFlag = false; text = '后端未返回简报内容';
  }
  if (!okFlag) {
    xlinkBrief = '';
    if (box) box.hidden = true;
    if (errEl) { errEl.hidden = false; errEl.textContent = '生成简报失败：' + text; }
    if (!silent && typeof toast === 'function') toast('生成简报失败：' + text);
    return null;
  }
  xlinkBrief = text;
  if (errEl) { errEl.hidden = true; errEl.textContent = ''; }
  if (box) box.hidden = false;
  if (pre) pre.textContent = text;
  const eb = document.getElementById('linkageExportBrief');
  if (eb) eb.disabled = false;
  if (!silent && typeof toast === 'function') toast('中文简报已生成');
  return text;
}
function xlinkStamp() {
  const d = new Date();
  const p = (n) => String(n).padStart(2, '0');
  return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + '_' + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
}
function xlinkDownload(filename, content, mime) {
  try {
    const blob = new Blob([content], { type: mime || 'text/plain;charset=utf-8' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = filename;
    a.style.display = 'none';
    document.body.appendChild(a);
    a.click();
    setTimeout(() => {
      try { document.body.removeChild(a); } catch (e) {}
      try { URL.revokeObjectURL(url); } catch (e) {}
    }, 200);
    return true;
  } catch (e) {
    if (typeof toast === 'function') toast('导出失败：' + (e && e.message ? e.message : e));
    return false;
  }
}
function xlinkEnter() {
  if (!xIsLoggedIn()) return;
  xlinkLoadCases(false);
}
function xlinkLeave() {
  xlinkSeq++;
  xlinkBusy = false;
  if (xlinkTimer) { clearInterval(xlinkTimer); xlinkTimer = null; }
  const loading = document.getElementById('linkageLoading');
  if (loading) loading.hidden = true;
  const btn = document.getElementById('linkageRunBtn');
  if (btn) { btn.disabled = false; btn.textContent = '开始分析'; }
  const sb = document.getElementById('linkageSummaryBtn');
  if (sb) { sb.disabled = false; sb.textContent = '生成简报'; }
}

/* ---------- 系统维护 · 备份恢复 · 自诊断（真实接口 system.* / agent.checkpoints / agent.rollback） ---------- */
const XSYS_PORT_LIST = (function () { var o = (typeof window.__xzPortOffset === 'number') ? window.__xzPortOffset : 0; return [8765 + o, 8766 + o, 8767 + o, 8768 + o]; })();
/* RBAC：系统备份/恢复/回滚仅管理员可执行（viewer/operator 按钮禁用并在点击时给出真实提示） */
function xsysCanAdmin() {
  if (typeof xzIsAdmin === 'function') return xzIsAdmin();
  return (window.__xzRole || 'admin') === 'admin';
}
function xsysDenyAdminTip() {
  const rl = (window.__xzRole === 'operator') ? '办案员' : (window.__xzRole === 'viewer' ? '只读员' : String(window.__xzRole || ''));
  if (typeof toast === 'function') toast('权限不足（403）：仅管理员可执行备份/恢复/回滚（当前角色：' + rl + '）');
}
let xsysTimer = null;
let xsysRunning = false;
let xsysInfoSeq = 0;
let xsysHealthSeq = 0;
let xsysBackupSeq = 0;
let xsysCkSeq = 0;
let xsysRestoreTarget = '';
let xsysRollbackTarget = '';
let xsysBackups = [];
let xsysCkList = [];
let xsysInfoBusy = false;
let xsysHealthBusy = false;

function xsysEl(tag, cls, text) { return xlinkEl(tag, cls, text); }
function xsysFmtBytes(n) {
  const v = Number(n);
  if (!Number.isFinite(v)) return n == null ? '—' : String(n);
  if (v < 1024) return v + ' B';
  if (v < 1024 * 1024) return (v / 1024).toFixed(1) + ' KB';
  if (v < 1024 * 1024 * 1024) return (v / 1024 / 1024).toFixed(2) + ' MB';
  return (v / 1024 / 1024 / 1024).toFixed(2) + ' GB';
}
function xsysFmtTimeVal(v) {
  if (v == null || v === '') return '—';
  if (typeof v === 'number' && Number.isFinite(v)) {
    const ms = v < 1e12 ? v * 1000 : v;
    try { return new Date(ms).toLocaleString('zh-CN', { hour12: false }); } catch (e) { return String(v); }
  }
  return String(v);
}
function xsysTone(st) {
  const s = String(st == null ? '' : st).toLowerCase().trim();
  if (!s) return 'unknown';
  if (s.indexOf('fail') >= 0 || s.indexOf('error') >= 0 || s.indexOf('err') >= 0 || s.indexOf('down') >= 0 || s === 'false' || s.indexOf('stop') >= 0 || s.indexOf('offline') >= 0 || s.indexOf('not ') >= 0 || s.indexOf('unhealthy') >= 0) return 'fail';
  if (s.indexOf('warn') >= 0 || s.indexOf('degrad') >= 0 || s.indexOf('slow') >= 0) return 'warn';
  if (s.indexOf('ok') >= 0 || s.indexOf('pass') >= 0 || s.indexOf('up') >= 0 || s === 'true' || s.indexOf('run') >= 0 || s.indexOf('listen') >= 0 || s.indexOf('active') >= 0 || s.indexOf('online') >= 0 || s.indexOf('healthy') >= 0) return 'ok';
  return 'unknown';
}
function xsysUndoSupported(cp) {
  if (!cp || typeof cp !== 'object') return false;
  if (cp.rollback_supported === false || cp.undo_supported === false || cp.supports_undo === false) return false;
  const u = cp.undo_spec;
  if (u === undefined || u === null) return false;
  if (typeof u === 'string') {
    const s = u.trim();
    return s !== '' && s !== '{}' && s !== '[]' && s !== 'null';
  }
  if (typeof u === 'object') return Array.isArray(u) ? u.length > 0 : Object.keys(u).length > 0;
  return false;
}
async function xsysRefreshInfo(manual) {
  if (!xIsLoggedIn()) return;
  if (xsysInfoBusy && !manual) return;
  const my = ++xsysInfoSeq;
  xsysInfoBusy = true;
  const res = await xcomplianceAction('system.info', {});
  if (my !== xsysInfoSeq) return;
  xsysInfoBusy = false;
  const box = document.getElementById('systemInfoBody');
  if (!box) return;
  if (!res || !res.ok) {
    box.innerHTML = '';
    box.appendChild(xsysEl('div', 'lk-empty', '读取系统信息失败：' + ((res && (res.message || res.error)) || '后端未返回有效响应')));
    return;
  }
  xsysRenderInfo(res);
  const upd = document.getElementById('systemUpdated');
  if (upd) upd.textContent = '更新于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
  if (manual && typeof toast === 'function') toast('系统信息已刷新');
}
function xsysRenderInfo(res) {
  const box = document.getElementById('systemInfoBody');
  if (!box) return;
  box.innerHTML = '';
  const rows = [];
  rows.push(['应用版本', res.app_version != null ? res.app_version : '—', '']);
  rows.push(['数据库路径', res.db_path != null ? res.db_path : '—', res.db_path ? 'copy' : '']);
  let sz = '—';
  if (res.db_size != null) sz = typeof res.db_size === 'number' ? xsysFmtBytes(res.db_size) : String(res.db_size);
  rows.push(['数据库大小', sz, '']);
  if (res.db_version != null) rows.push(['数据库版本/架构', String(res.db_version), '']);
  if (res.data_dir != null) rows.push(['数据目录', String(res.data_dir), 'copy']);
  if (res.disk_free_mb != null) {
    const mb = Number(res.disk_free_mb);
    let txt = String(res.disk_free_mb) + ' MB';
    if (Number.isFinite(mb)) txt = xsysFmtBytes(mb * 1024 * 1024) + '（' + mb + ' MB）';
    rows.push(['磁盘剩余', txt, '']);
  }
  rows.forEach(r => {
    const d = xsysEl('div', 'sm-kv');
    d.appendChild(xsysEl('span', 'k', r[0]));
    if (r[2] === 'copy') d.appendChild(xlinkCopyChip('', String(r[1]), String(r[1])));
    else d.appendChild(xsysEl('span', 'v', r[1]));
    box.appendChild(d);
  });
  const counts = (res.counts && typeof res.counts === 'object') ? res.counts : null;
  if (counts && Object.keys(counts).length) {
    const cw = xsysEl('div', 'sm-kv');
    cw.appendChild(xsysEl('span', 'k', '数据计数'));
    const chips = xsysEl('div', 'lk-chips');
    Object.keys(counts).forEach(k => {
      const v = counts[k];
      chips.appendChild(xsysEl('span', 'lk-badge', k + '：' + (v != null ? v : '—')));
    });
    cw.appendChild(chips);
    box.appendChild(cw);
  }
  const svcWrap = xsysEl('div', 'sm-kv');
  svcWrap.appendChild(xsysEl('span', 'k', '服务端口'));
  const badges = xsysEl('div', 'sm-badges');
  const services = res.services;
  if (!services || (typeof services === 'object' && !Array.isArray(services) && Object.keys(services).length === 0)) {
    badges.appendChild(xsysEl('span', 'sm-badge unknown', '未返回 services'));
  } else {
    const found = {};
    const collect = (name, entry) => {
      if (entry == null) return;
      let port = null, st = '', label = name || '';
      if (typeof entry === 'object') {
        if (entry.port != null) port = Number(entry.port);
        else if (entry.listen_port != null) port = Number(entry.listen_port);
        else if (entry.p != null) port = Number(entry.p);
        label = entry.name || entry.service || name || '';
        if (entry.status != null) st = entry.status;
        else if (entry.state != null) st = entry.state;
        else if (entry.ok != null) st = entry.ok ? 'ok' : 'fail';
        else if (entry.running != null) st = entry.running ? 'running' : 'stopped';
        else if (entry.listening != null) st = entry.listening ? 'listening' : 'stopped';
      } else {
        st = entry === true ? 'ok' : (entry === false ? 'fail' : String(entry));
      }
      if (port == null) port = Number(name);
      if (!Number.isFinite(port)) return;
      found[port] = { label: String(label || ''), st: String(st == null ? '' : st) };
    };
    if (Array.isArray(services)) services.forEach((s, i) => collect(s && (s.name || s.service || String(i)), s));
    else Object.keys(services).forEach(k => collect(k, services[k]));
    XSYS_PORT_LIST.forEach(port => {
      const hit = found[port];
      if (hit) {
        const tone = xsysTone(hit.st);
        const b = xsysEl('span', 'sm-badge ' + tone, port + ' ' + (hit.st || '—'));
        b.title = (hit.label || '服务') + ' · 端口 ' + port + ' · 状态 ' + (hit.st || '未知');
        badges.appendChild(b);
      } else {
        const b = xsysEl('span', 'sm-badge unknown', port + ' 未知');
        b.title = 'services 中未返回端口 ' + port;
        badges.appendChild(b);
      }
    });
  }
  svcWrap.appendChild(badges);
  box.appendChild(svcWrap);
}
async function xsysRunHealth(manual) {
  if (!xIsLoggedIn()) return;
  if (xsysHealthBusy && !manual) return;
  const my = ++xsysHealthSeq;
  xsysHealthBusy = true;
  const btn = document.getElementById('systemHealthBtn');
  if (manual && btn) { btn.disabled = true; btn.textContent = '诊断中…'; }
  const res = await xcomplianceAction('system.health', {});
  if (my !== xsysHealthSeq) return;
  xsysHealthBusy = false;
  if (manual && btn) { btn.disabled = false; btn.textContent = '运行自诊断'; }
  const listEl = document.getElementById('systemHealthList');
  const sumEl = document.getElementById('systemHealthSummary');
  const atEl = document.getElementById('systemHealthAt');
  if (!res || !res.ok) {
    if (sumEl) sumEl.textContent = '';
    if (listEl) {
      listEl.innerHTML = '';
      listEl.appendChild(xsysEl('div', 'lk-empty', '自诊断失败：' + ((res && (res.message || res.error)) || '后端未返回有效响应')));
    }
    if (manual && typeof toast === 'function') toast('自诊断失败');
    return;
  }
  const checks = Array.isArray(res.checks) ? res.checks : [];
  const summary = res.summary != null ? String(res.summary) : '';
  if (sumEl) sumEl.textContent = summary || ('检查项 ' + checks.length + ' 项');
  if (atEl) atEl.textContent = '上次检查：' + new Date().toLocaleString('zh-CN', { hour12: false });
  if (listEl) {
    listEl.innerHTML = '';
    if (!checks.length) listEl.appendChild(xsysEl('div', 'lk-empty', '后端未返回检查项'));
    checks.forEach(c => {
      if (!c || typeof c !== 'object') return;
      const st = String(c.status || '').toLowerCase();
      const tone = xsysTone(st);
      const cls = (st === 'ok' || st === 'pass') ? 'ok' : ((st === 'warn' || st === 'warning') ? 'warn' : ((st === 'fail' || st === 'error') ? 'fail' : tone));
      const row = xsysEl('div', 'sm-check-row');
      row.appendChild(xsysEl('span', 'sm-badge ' + cls, st || tone));
      row.appendChild(xsysEl('b', '', c.name || '检查项'));
      if (c.detail) row.appendChild(xsysEl('span', 'sm-check-detail', String(c.detail)));
      listEl.appendChild(row);
    });
  }
  if (manual && typeof toast === 'function') toast('自诊断完成：' + (summary || (checks.length + ' 项')));
}
async function xsysLoadBackups(manual) {
  if (!xIsLoggedIn()) return;
  const my = ++xsysBackupSeq;
  const res = await xcomplianceAction('system.backups', {});
  if (my !== xsysBackupSeq) return;
  const body = document.getElementById('systemBackupBody');
  if (!body) return;
  body.innerHTML = '';
  if (!res || !res.ok) {
    xsysBackups = [];
    const tr = document.createElement('tr');
    const td = document.createElement('td'); td.colSpan = 4; td.className = 'lk-empty';
    td.textContent = '读取备份列表失败：' + ((res && (res.message || res.error)) || '后端未返回有效响应');
    tr.appendChild(td); body.appendChild(tr);
    if (manual && typeof toast === 'function') toast('读取备份列表失败');
    return;
  }
  xsysBackups = Array.isArray(res.backups) ? res.backups.filter(b => b && typeof b === 'object') : [];
  if (!xsysBackups.length) {
    const tr = document.createElement('tr');
    const td = document.createElement('td'); td.colSpan = 4; td.className = 'lk-empty'; td.textContent = '暂无备份文件';
    tr.appendChild(td); body.appendChild(tr);
    if (manual && typeof toast === 'function') toast('暂无备份文件');
    return;
  }
  xsysBackups.forEach(b => {
    const tr = document.createElement('tr');
    const tdName = document.createElement('td');
    tdName.textContent = String(b.name || '—');
    if (b.path) tdName.title = String(b.path);
    const tdSize = document.createElement('td');
    tdSize.textContent = typeof b.size === 'number' ? xsysFmtBytes(b.size) : (b.size != null ? String(b.size) : '—');
    const tdTime = document.createElement('td');
    tdTime.textContent = xsysFmtTimeVal(b.created_at != null && b.created_at !== '' ? b.created_at : b.modified_at);
    const tdAct = document.createElement('td');
    const rb = document.createElement('button');
    rb.type = 'button'; rb.className = 'act danger'; rb.textContent = '恢复此备份';
    rb.disabled = !b.path || !xsysCanAdmin();
    if (!b.path) rb.title = '该备份缺少 path';
    else if (!xsysCanAdmin()) rb.title = '权限不足：仅管理员可恢复备份';
    rb.onclick = () => {
      if (!xsysCanAdmin()) { xsysDenyAdminTip(); return; }
      xsysShowRestoreConfirm(String(b.path || ''));
    };
    tdAct.appendChild(rb);
    tr.appendChild(tdName); tr.appendChild(tdSize); tr.appendChild(tdTime); tr.appendChild(tdAct);
    body.appendChild(tr);
  });
  if (manual && typeof toast === 'function') toast('备份列表已刷新（' + xsysBackups.length + ' 个）');
}
async function xsysCreateBackup() {
  if (!xIsLoggedIn()) return;
  if (!xsysCanAdmin()) { xsysDenyAdminTip(); return; }
  const btn = document.getElementById('systemBackupBtn');
  const inp = document.getElementById('systemBackupPath');
  const box = document.getElementById('systemBackupResult');
  if (btn && btn.disabled) return;
  const outPath = inp ? String(inp.value || '').trim() : '';
  const args = {};
  if (outPath) args.out_path = outPath;
  if (btn) { btn.disabled = true; btn.textContent = '备份中…'; }
  if (box) { box.hidden = true; box.textContent = ''; box.className = 'sm-result'; }
  const res = await xcomplianceAction('system.backup', args);
  if (btn) { btn.disabled = false; btn.textContent = '创建备份'; }
  if (!box) return;
  box.hidden = false;
  box.innerHTML = '';
  if (!res || !res.ok) {
    box.className = 'sm-result err';
    box.textContent = '创建备份失败：' + ((res && (res.message || res.error)) || '后端未返回有效响应');
    if (typeof toast === 'function') toast('创建备份失败');
    return;
  }
  box.className = 'sm-result ok';
  const lines = [];
  if (res.message) lines.push(String(res.message));
  lines.push('路径：' + (res.path || '—'));
  lines.push('大小：' + (typeof res.size === 'number' ? xsysFmtBytes(res.size) + '（' + res.size + ' 字节）' : (res.size != null ? String(res.size) : '—')));
  if (res.sha256) lines.push('SHA-256：' + res.sha256);
  if (res.integrity != null) lines.push('完整性校验：' + (typeof res.integrity === 'object' ? JSON.stringify(res.integrity) : String(res.integrity)));
  box.textContent = lines.join('\n');
  if (typeof toast === 'function') toast('备份创建成功');
  xsysLoadBackups(false);
  xsysRefreshInfo(false);
}
function xsysShowRestoreConfirm(path) {
  xsysRestoreTarget = String(path || '');
  const box = document.getElementById('systemRestoreConfirm');
  const pEl = document.getElementById('systemRestorePath');
  const chk = document.getElementById('systemRestoreCheck');
  const go = document.getElementById('systemRestoreGo');
  const stEl = document.getElementById('systemRestoreStatus');
  const resEl = document.getElementById('systemRestoreResult');
  if (pEl) pEl.textContent = xsysRestoreTarget || '（无）';
  if (chk) chk.checked = false;
  if (go) { go.disabled = true; go.textContent = '确认恢复'; }
  if (stEl) stEl.textContent = '';
  if (resEl) { resEl.hidden = true; resEl.textContent = ''; resEl.className = 'sm-result'; }
  if (box) {
    box.hidden = false;
    try { box.scrollIntoView({ block: 'nearest' }); } catch (e) {}
  }
}
async function xsysDoRestore() {
  if (!xsysCanAdmin()) { xsysDenyAdminTip(); return; }
  const chk = document.getElementById('systemRestoreCheck');
  const go = document.getElementById('systemRestoreGo');
  const stEl = document.getElementById('systemRestoreStatus');
  const resEl = document.getElementById('systemRestoreResult');
  if (!chk || !chk.checked) { if (typeof toast === 'function') toast('请先勾选确认恢复'); return; }
  if (!xsysRestoreTarget) { if (typeof toast === 'function') toast('未选择备份路径'); return; }
  if (go && go.disabled) return;
  if (go) { go.disabled = true; go.textContent = '恢复中…'; }
  if (stEl) stEl.textContent = '正在恢复，请稍候…';
  const res = await xcomplianceAction('system.restore', { path: xsysRestoreTarget, confirm: true });
  if (go) { go.textContent = '确认恢复'; go.disabled = !(chk && chk.checked); }
  if (stEl) stEl.textContent = '';
  if (resEl) {
    resEl.hidden = false;
    resEl.innerHTML = '';
    if (!res || !res.ok) {
      resEl.className = 'sm-result err';
      resEl.textContent = '恢复失败：' + ((res && (res.message || res.error)) || '后端未返回有效响应');
    } else {
      resEl.className = 'sm-result ok';
      const lines = [];
      if (res.message) lines.push(String(res.message));
      lines.push('恢复来源：' + (res.restored_from || xsysRestoreTarget || '—'));
      if (res.pre_backup) {
        if (typeof res.pre_backup === 'object') lines.push('恢复前自动备份：' + (res.pre_backup.path || JSON.stringify(res.pre_backup)));
        else lines.push('恢复前自动备份：' + String(res.pre_backup));
      }
      lines.push('提示：恢复成功，建议刷新页面或重新登录以加载恢复后的数据（系统不会自动刷新）。');
      resEl.textContent = lines.join('\n');
    }
  }
  if (typeof toast === 'function') toast(res && res.ok ? '数据库已恢复' : '数据库恢复失败');
  if (res && res.ok) { xsysLoadBackups(false); xsysRefreshInfo(false); }
}
async function xsysLoadCheckpoints(manual) {
  if (!xIsLoggedIn()) return;
  const my = ++xsysCkSeq;
  const runEl = document.getElementById('systemCkRunId');
  const resEl = document.getElementById('systemCkResult');
  const listEl = document.getElementById('systemCkList');
  const btn = document.getElementById('systemCkLoadBtn');
  if (btn && btn.disabled && manual) return;
  const runId = runEl ? String(runEl.value || '').trim() : '';
  const args = { limit: 50 };
  if (runId) args.run_id = runId;
  if (btn) { btn.disabled = true; btn.textContent = '加载中…'; }
  if (resEl) { resEl.hidden = true; resEl.textContent = ''; resEl.className = 'sm-result'; }
  const res = await xcomplianceAction('agent.checkpoints', args);
  if (btn) { btn.disabled = false; btn.textContent = '加载检查点'; }
  if (my !== xsysCkSeq) return;
  if (!listEl) return;
  listEl.innerHTML = '';
  if (!res || !res.ok) {
    const msg = (res && (res.message || res.error)) || '后端未返回有效响应（接口可能尚未实现）';
    if (resEl) { resEl.hidden = false; resEl.className = 'sm-result err'; resEl.textContent = '读取检查点失败：' + msg; }
    listEl.appendChild(xlinkEl('div', 'lk-empty', '检查点接口不可用：' + msg));
    if (manual && typeof toast === 'function') toast('读取检查点失败：' + msg);
    return;
  }
  xsysCkList = Array.isArray(res.checkpoints) ? res.checkpoints.filter(c => c && typeof c === 'object') : [];
  if (!xsysCkList.length) {
    listEl.appendChild(xlinkEl('div', 'lk-empty', '暂无检查点记录' + (runId ? '（run_id=' + runId + '）' : '')));
    if (manual && typeof toast === 'function') toast('暂无检查点记录');
    return;
  }
  xsysCkList.forEach(cp => {
    const item = xlinkEl('div', 'lk-item');
    const head = xlinkEl('div', 'lk-item-head');
    head.appendChild(xlinkEl('b', 'lk-keyval', cp.step_key || ('检查点 ' + (cp.id || ''))));
    if (cp.scope) head.appendChild(xlinkEl('span', 'lk-badge', 'scope ' + cp.scope));
    if (cp.target_table) head.appendChild(xlinkEl('span', 'lk-badge', String(cp.target_table) + (cp.target_id ? '#' + cp.target_id : '')));
    head.appendChild(xlinkEl('span', 'lk-muted', xsysFmtTimeVal(cp.created_at)));
    item.appendChild(head);
    const line = xlinkEl('div', 'lk-chips');
    if (cp.id) line.appendChild(xlinkCopyChip('检查点ID', cp.id, cp.id));
    if (cp.run_id) line.appendChild(xlinkCopyChip('run_id', cp.run_id, cp.run_id));
    if (cp.target_id) line.appendChild(xlinkCopyChip('target_id', cp.target_id, cp.target_id));
    item.appendChild(line);
    const undoSupported = xsysUndoSupported(cp);
    if (cp.undo_spec !== undefined && cp.undo_spec !== null) {
      const det = document.createElement('details');
      det.className = 'lk-basis';
      const sm = document.createElement('summary'); sm.textContent = 'undo_spec';
      let txt = '';
      try { txt = typeof cp.undo_spec === 'string' ? cp.undo_spec : JSON.stringify(cp.undo_spec, null, 2); } catch (e) { txt = String(cp.undo_spec); }
      if (txt.length > 2000) txt = txt.slice(0, 2000) + '\n…';
      det.appendChild(sm);
      det.appendChild(xlinkEl('div', 'lk-basis-text', txt));
      item.appendChild(det);
    }
    const actRow = xlinkEl('div', 'lk-item-acts');
    if (undoSupported) {
      const rb = document.createElement('button');
      rb.type = 'button'; rb.className = 'act danger'; rb.textContent = '回滚此检查点';
      rb.disabled = !xsysCanAdmin();
      if (!xsysCanAdmin()) rb.title = '权限不足：仅管理员可回滚';
      rb.onclick = () => {
        if (!xsysCanAdmin()) { xsysDenyAdminTip(); return; }
        xsysShowRollbackConfirm(cp);
      };
      actRow.appendChild(rb);
    } else {
      actRow.appendChild(xlinkEl('span', 'lk-muted', '无可用 undo_spec（不支持回滚）'));
    }
    item.appendChild(actRow);
    listEl.appendChild(item);
  });
  if (manual && typeof toast === 'function') toast('已加载 ' + xsysCkList.length + ' 个检查点');
}
function xsysShowRollbackConfirm(cp) {
  xsysRollbackTarget = String(cp && cp.id != null ? cp.id : '');
  const box = document.getElementById('systemRollbackConfirm');
  const tEl = document.getElementById('systemRollbackTarget');
  const chk = document.getElementById('systemRollbackCheck');
  const go = document.getElementById('systemRollbackGo');
  if (tEl) tEl.textContent = xsysRollbackTarget + (cp && cp.step_key ? ' · ' + cp.step_key : '');
  if (chk) chk.checked = false;
  if (go) { go.disabled = true; go.textContent = '确认回滚'; }
  if (box) {
    box.hidden = false;
    try { box.scrollIntoView({ block: 'nearest' }); } catch (e) {}
  }
}
async function xsysDoRollback() {
  if (!xsysCanAdmin()) { xsysDenyAdminTip(); return; }
  const chk = document.getElementById('systemRollbackCheck');
  const go = document.getElementById('systemRollbackGo');
  const resEl = document.getElementById('systemCkResult');
  if (!chk || !chk.checked) { if (typeof toast === 'function') toast('请先勾选确认回滚'); return; }
  if (!xsysRollbackTarget) { if (typeof toast === 'function') toast('未选择检查点'); return; }
  if (go && go.disabled) return;
  if (go) { go.disabled = true; go.textContent = '回滚中…'; }
  const res = await xcomplianceAction('agent.rollback', { checkpoint_id: xsysRollbackTarget, confirm: true });
  if (go) { go.textContent = '确认回滚'; go.disabled = !(chk && chk.checked); }
  if (resEl) {
    resEl.hidden = false;
    if (res && res.ok) {
      resEl.className = 'sm-result ok';
      const lines = [];
      if (res.message) lines.push(String(res.message));
      lines.push('检查点：' + xsysRollbackTarget);
      if (res.pre_backup) {
        if (typeof res.pre_backup === 'object') lines.push('回滚前备份：' + (res.pre_backup.path || JSON.stringify(res.pre_backup)));
        else lines.push('回滚前备份：' + String(res.pre_backup));
      }
      lines.push('提示：回滚完成，建议刷新页面或重新登录以加载最新数据（系统不会自动刷新）。');
      resEl.textContent = lines.join('\n');
    } else {
      resEl.className = 'sm-result err';
      resEl.textContent = '回滚失败：' + ((res && (res.message || res.error)) || '后端未返回有效响应');
    }
  }
  if (typeof toast === 'function') toast(res && res.ok ? '回滚完成' : '回滚失败');
  if (res && res.ok) { xsysLoadCheckpoints(false); xsysRefreshInfo(false); }
}
function xsysIsActive() {
  if (!xIsLoggedIn()) return false;
  if (currentKey !== 'agents') return false;
  const ws = document.getElementById('workspace');
  if (!ws || ws.hidden) return false;
  const panel = document.getElementById('systemPanel');
  if (!panel || panel.hidden) return false;
  if (document.visibilityState && document.visibilityState !== 'visible') return false;
  return true;
}
function xsysStart() {
  if (xsysRunning) return;
  xsysRunning = true;
  xsysTimer = setInterval(() => {
    if (!xsysIsActive()) { xsysLeave(); return; }
    xsysRefreshInfo(false);
    xsysRunHealth(false);
  }, 10000);
}
function xsysLeave() {
  if (xsysTimer) { clearInterval(xsysTimer); xsysTimer = null; }
  xsysRunning = false;
  xsysInfoSeq++; xsysHealthSeq++; xsysBackupSeq++; xsysCkSeq++;
  xsysInfoBusy = false; xsysHealthBusy = false;
  const hb = document.getElementById('systemHealthBtn');
  if (hb) { hb.disabled = false; hb.textContent = '运行自诊断'; }
  const bb = document.getElementById('systemBackupBtn');
  if (bb) { bb.disabled = !xsysCanAdmin(); bb.textContent = '创建备份'; bb.title = xsysCanAdmin() ? '' : '权限不足：仅管理员可创建备份'; }
  const cb = document.getElementById('systemCkLoadBtn');
  if (cb) { cb.disabled = false; cb.textContent = '加载检查点'; }
}
function xsysEnter() {
  if (!xsysIsActive()) { xsysLeave(); return; }
  {
    const bb = document.getElementById('systemBackupBtn');
    if (bb) { bb.disabled = !xsysCanAdmin(); bb.title = xsysCanAdmin() ? '' : '权限不足：仅管理员可创建备份'; }
  }
  xsysStart();
  xsysRefreshInfo(false);
  xsysRunHealth(false);
  xsysLoadBackups(false);
  xsysLoadCheckpoints(false);
}
function xinitLinkageSystemPanels() {
  const byId = (id) => document.getElementById(id);
  const rc = byId('linkageRefreshCases');
  if (rc) rc.onclick = () => xlinkLoadCases(true);
  const cs = byId('linkageCaseSearch');
  if (cs) cs.addEventListener('input', () => xlinkRenderCaseList());
  const ca = byId('linkageCaseAll');
  if (ca) ca.onclick = () => {
    xlinkFilteredCases().forEach(c => { const id = String(c && c.id != null ? c.id : ''); if (id) xlinkSelected.add(id); });
    xlinkRenderCaseList();
  };
  const cn = byId('linkageCaseNone');
  if (cn) cn.onclick = () => { xlinkSelected.clear(); xlinkRenderCaseList(); };
  const run = byId('linkageRunBtn');
  if (run) run.onclick = () => xlinkRunAnalyze();
  const sb = byId('linkageSummaryBtn');
  if (sb) sb.onclick = () => { if (sb.disabled) return; xlinkRunSummary(false); };
  const cf = byId('lkCrossFilter');
  if (cf) cf.onchange = () => {
    xlinkCrossFilter = cf.value || 'all';
    if (xlinkResult) xlinkRenderLinks(xlinkResult);
  };
  const ts = byId('lkTrajSelect');
  if (ts) ts.onchange = () => {
    const idx = Number(ts.value);
    xlinkTrajIndex = Number.isFinite(idx) && idx >= 0 ? idx : 0;
    if (xlinkResult) xlinkRenderTrajectories(xlinkResult);
  };
  const cb = byId('linkageCopyBrief');
  if (cb) cb.onclick = async () => {
    if (!xlinkBrief) { if (typeof toast === 'function') toast('请先生成简报'); return; }
    const ok = await xscanCopyText(xlinkBrief);
    if (typeof toast === 'function') toast(ok ? '简报已复制到剪贴板' : '复制失败，请手动选择文本复制');
  };
  const ej = byId('linkageExportJson');
  if (ej) ej.onclick = () => {
    if (!xlinkResult) { if (typeof toast === 'function') toast('请先运行分析'); return; }
    let txt = '';
    try { txt = JSON.stringify(xlinkResult, null, 2); } catch (e) { txt = String(xlinkResult); }
    if (xlinkDownload('linkage_result_' + xlinkStamp() + '.json', txt, 'application/json;charset=utf-8')) {
      if (typeof toast === 'function') toast('分析结果 JSON 已导出');
    }
  };
  const eb = byId('linkageExportBrief');
  if (eb) eb.onclick = async () => {
    if (eb.disabled) return;
    if (!xlinkBrief) {
      const t = await xlinkRunSummary(true);
      if (!t || !xlinkBrief) return;
    }
    if (xlinkDownload('linkage_brief_' + xlinkStamp() + '.txt', xlinkBrief, 'text/plain;charset=utf-8')) {
      if (typeof toast === 'function') toast('简报已下载');
    }
  };
  const sri = byId('systemRefreshInfo');
  if (sri) sri.onclick = () => xsysRefreshInfo(true);
  const shb = byId('systemHealthBtn');
  if (shb) shb.onclick = () => xsysRunHealth(true);
  const sbl = byId('systemBackupListBtn');
  if (sbl) sbl.onclick = () => xsysLoadBackups(true);
  const sbb = byId('systemBackupBtn');
  if (sbb) sbb.onclick = () => xsysCreateBackup();
  const restoreChk = byId('systemRestoreCheck');
  if (restoreChk) restoreChk.addEventListener('change', () => { const go = byId('systemRestoreGo'); if (go) go.disabled = !restoreChk.checked; });
  const restoreGo = byId('systemRestoreGo');
  if (restoreGo) restoreGo.onclick = () => xsysDoRestore();
  const restoreCancel = byId('systemRestoreCancel');
  if (restoreCancel) restoreCancel.onclick = () => { const box = byId('systemRestoreConfirm'); if (box) box.hidden = true; xsysRestoreTarget = ''; };
  const scl = byId('systemCkLoadBtn');
  if (scl) scl.onclick = () => xsysLoadCheckpoints(true);
  const ckRun = byId('systemCkRunId');
  if (ckRun) ckRun.addEventListener('keydown', (e) => { if (e.key === 'Enter') xsysLoadCheckpoints(true); });
  const rollbackChk = byId('systemRollbackCheck');
  if (rollbackChk) rollbackChk.addEventListener('change', () => { const go = byId('systemRollbackGo'); if (go) go.disabled = !rollbackChk.checked; });
  const rollbackGo = byId('systemRollbackGo');
  if (rollbackGo) rollbackGo.onclick = () => xsysDoRollback();
  const rollbackCancel = byId('systemRollbackCancel');
  if (rollbackCancel) rollbackCancel.onclick = () => { const box = byId('systemRollbackConfirm'); if (box) box.hidden = true; xsysRollbackTarget = ''; };
  window.addEventListener('xz-role', () => {
    const b2 = byId('systemBackupBtn');
    if (b2) { b2.disabled = !xsysCanAdmin(); b2.title = xsysCanAdmin() ? '' : '权限不足：仅管理员可创建备份'; }
    if (xsysRunning) { xsysLoadBackups(false); xsysLoadCheckpoints(false); }
  });
}

document.addEventListener('DOMContentLoaded', () => {
  const create = document.getElementById('wsCreate');
  if (create) create.onclick = xopenCreateForm;
  const submit = document.getElementById('formSubmit');
  if (submit) submit.onclick = xsubmitForm;
  const formClose = document.getElementById('formClose');
  if (formClose) formClose.onclick = () => xcloseForm();
  const detailClose = document.getElementById('detailClose');
  if (detailClose) detailClose.onclick = () => {
    document.getElementById('detailLayer').classList.remove('show');
    xzClearDetailCtx();
    try { if (typeof window.__kgCleanup === 'function') window.__kgCleanup(); } catch (e) {}
    window.__kgCleanup = null;
    xrunDetailCleanups();
  };
  const detailLayer = document.getElementById('detailLayer');
  if (detailLayer) detailLayer.addEventListener('mousedown', (e) => {
    if (e.target === detailLayer) {
      detailLayer.classList.remove('show');
      xzClearDetailCtx();
      try { if (typeof window.__kgCleanup === 'function') window.__kgCleanup(); } catch (err) {}
      window.__kgCleanup = null;
      xrunDetailCleanups();
    }
  });
  const formLayer = document.getElementById('formLayer');
  if (formLayer) formLayer.addEventListener('mousedown', (e) => { if (e.target === formLayer) xcloseForm(); });
  const formFieldsEl = document.getElementById('formFields');
  if (formFieldsEl) formFieldsEl.addEventListener('input', () => {
    if (xFormMode === 'edit' || xFormMode === 'minutes') { xFormDirty = true; xformDirtyHint(true); }
  });
  let xFilterTimer = null;
  const xscheduleFilters = () => {
    if (xFilterTimer) clearTimeout(xFilterTimer);
    xFilterTimer = setTimeout(() => { xFilterTimer = null; xapplyFilters(); }, 140);
  };
  const search = document.getElementById('wsSearch');
  if (search) search.addEventListener('input', () => { xscheduleFilters(); });
  // 审计模块：按动作 / 操作人过滤 + 校验哈希链 + 刷新
  const auditFilterAction = document.getElementById('auditFilterAction');
  if (auditFilterAction) auditFilterAction.addEventListener('input', () => { xscheduleFilters(); });
  const auditFilterActor = document.getElementById('auditFilterActor');
  if (auditFilterActor) auditFilterActor.addEventListener('input', () => { xscheduleFilters(); });
  const auditVerifyBtn = document.getElementById('auditVerifyBtn');
  if (auditVerifyBtn) auditVerifyBtn.onclick = async () => {
    if (auditVerifyBtn.disabled) return;
    if (typeof xzVerifyAudit !== 'function') { toast('审计校验函数不可用'); return; }
    auditVerifyBtn.disabled = true;
    const oldLabel = auditVerifyBtn.textContent;
    auditVerifyBtn.textContent = '校验中…';
    try { await xzVerifyAudit(); } catch (e) { toast('审计链校验异常：' + (e && e.message ? e.message : e)); }
    finally { auditVerifyBtn.disabled = false; auditVerifyBtn.textContent = oldLabel; }
  };
  const auditRefreshBtn = document.getElementById('auditRefreshBtn');
  if (auditRefreshBtn) auditRefreshBtn.onclick = () => {
    if (auditRefreshBtn.disabled) return;
    auditRefreshBtn.disabled = true;
    xrefreshAudit().finally(() => { auditRefreshBtn.disabled = false; });
  };
  /* 审计链断档修复入口（仅管理员可见；后端要求 confirm:true 且把修复记录写入 audit_repairs） */
  const auditRepairBtn = document.getElementById('auditRepairBtn');
  if (auditRepairBtn) {
    const syncRepairBtn = () => {
      const admin = !(typeof xzIsAdmin === 'function' && !xzIsAdmin());
      auditRepairBtn.hidden = !admin;
      auditRepairBtn.disabled = !admin;
    };
    syncRepairBtn();
    window.addEventListener('xz-role', syncRepairBtn);
    auditRepairBtn.onclick = async () => {
      if (auditRepairBtn.disabled) return;
      let yes = false;
      try {
        yes = window.confirm('确认修复审计链历史断档？\n\n将按现有审计记录顺序重新串联 prev_hash/hash（不删除任何日志）；修复前后的校验结果与缺口数量会写入审计修复记录（audit_repairs）。仅审计链校验失败时使用。');
      } catch (e) { yes = false; }
      if (!yes) return;
      auditRepairBtn.disabled = true;
      const oldLabel = auditRepairBtn.textContent;
      auditRepairBtn.textContent = '修复中…';
      try {
        const raw = await bridge.call('action', 'system.audit.repair', JSON.stringify({ confirm: true }));
        let d = null;
        try { d = JSON.parse(raw); } catch (e) { d = null; }
        if (d && d.ok) {
          toast('审计链已修复：更新 ' + (d.updated_rows != null ? d.updated_rows : '?') + ' 行，缺口 ' + (d.gaps != null ? d.gaps : '?') + ' 处');
          await xrefreshAudit();
          try { await xzVerifyAudit(); } catch (e) {}
        } else {
          toast('审计链修复失败：' + ((d && d.message) || String(raw || '后端无响应').replace(/^ERR[:\s]*/i, '').slice(0, 140)));
        }
      } catch (e) {
        toast('审计链修复异常：' + (e && e.message ? e.message : e));
      } finally {
        auditRepairBtn.textContent = oldLabel;
        syncRepairBtn();
      }
    };
  }
  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') {
      const fl = document.getElementById('formLayer');
      if (fl && fl.classList.contains('show')) { e.preventDefault(); xcloseForm(); return; }
      ['detailLayer', 'settingsLayer'].forEach(id => { const el = document.getElementById(id); if (el) el.classList.remove('show'); });
      xzClearDetailCtx();
      try { if (typeof window.__kgCleanup === 'function') window.__kgCleanup(); } catch (err) {}
      window.__kgCleanup = null;
      xrunDetailCleanups();
    }
    if ((e.ctrlKey || e.metaKey) && (e.key === 's' || e.key === 'S')) {
      const fl = document.getElementById('formLayer');
      if (fl && fl.classList.contains('show')) { e.preventDefault(); if (!xFormBusy) xsubmitForm(); }
    }
  });
  // 助手页快捷入口：模拟画像室（自动带入当前案件）
  try {
    const qr = document.getElementById('quickRow');
    if (qr && !document.getElementById('xzQuickPortrait')) {
      const qb = document.createElement('button');
      qb.className = 'quick'; qb.id = 'xzQuickPortrait'; qb.type = 'button';
      qb.textContent = '模拟画像室';
      qb.title = '打开模拟画像室（自动带入当前案件）';
      qb.onclick = function () {
        try {
          if (window.XzPortrait && typeof window.XzPortrait.open === 'function') {
            const c = (window.XZCaseDetailV2 && typeof window.XZCaseDetailV2.getController === 'function') ? window.XZCaseDetailV2.getController() : null;
            const cid = c && !c.disposed ? String(c.caseId || '') : '';
            window.XzPortrait.open(cid || undefined);
          } else if (typeof toast === 'function') toast('模拟画像模块未加载');
        } catch (e) {}
      };
      qr.appendChild(qb);
    }
  } catch (e) {}
  // 接管侧栏导航
  document.querySelectorAll('.rail-btn[data-mod]').forEach(b => {
    b.onclick = () => {
      document.querySelectorAll('.rail-btn').forEach(x => x.classList.remove('active'));
      b.classList.add('active');
      const mod = b.dataset.mod;
      const key = MODULES[mod];
      if (key) {
        document.getElementById('pageTitle').innerHTML = mod + ' <span class="tag">LOCAL DATA</span>';
        xloadModule(key, mod);
      } else {
        document.getElementById('pageTitle').innerHTML = '智能助手 <span class="tag">AGENT OS</span>';
        xsetView('assistant');
      }
    };
  });
  // 聊天操作后刷新当前模块
  const origSend = sendChat;
  sendChat = async function (...args) {
    await origSend.apply(this, args);
    if (!document.getElementById('workspace').hidden) setTimeout(() => xloadModule(currentKey, currentLabel), 2400);
    setTimeout(loadStats, 2400);
  };
  const propRefresh = document.getElementById('agentProposalRefresh');
  if (propRefresh) propRefresh.onclick = () => xpRefreshProposals(true);
  const evalRunBtn = document.getElementById('agentEvalRun');
  if (evalRunBtn) evalRunBtn.onclick = () => { xevalRun(); };
  const dashRefresh = document.getElementById('agentDashRefresh');
  if (dashRefresh) dashRefresh.onclick = () => xadRefreshDashboard(true);
  const dashCase = document.getElementById('agentDashCase');
  if (dashCase) dashCase.onchange = () => xadRefreshDashboard(false);
  // 串并案·时空·资金分析 & 系统维护（备份/恢复/自诊断/检查点）事件绑定
  xinitLinkageSystemPanels();
  // 闻简实时状态与主动推送面板：刷新 / 筛选 / 自动轮询生命周期
  const presenceRefreshBtn = document.getElementById('presenceRefresh');
  if (presenceRefreshBtn) presenceRefreshBtn.onclick = async () => {
    if (presenceRefreshBtn.disabled) return;
    presenceRefreshBtn.disabled = true;
    const oldLabel = presenceRefreshBtn.textContent;
    presenceRefreshBtn.textContent = '刷新中…';
    try {
      await Promise.all([xpresenceLoadPresence(true), xpresenceLoadPushes(true)]);
    } finally {
      presenceRefreshBtn.disabled = false;
      presenceRefreshBtn.textContent = oldLabel || '刷新';
    }
  };
  const pushListRefreshBtn = document.getElementById('pushListRefresh');
  if (pushListRefreshBtn) pushListRefreshBtn.onclick = () => xpresenceLoadPushes(true);
  const pushFilterDevice = document.getElementById('pushFilterDevice');
  if (pushFilterDevice) pushFilterDevice.addEventListener('input', () => xpresenceRenderPushes(false));
  const pushFilterStatus = document.getElementById('pushFilterStatus');
  if (pushFilterStatus) pushFilterStatus.addEventListener('change', () => xpresenceRenderPushes(false));
  const pushFilterKind = document.getElementById('pushFilterKind');
  if (pushFilterKind) pushFilterKind.addEventListener('change', () => xpresenceRenderPushes(false));
  window.addEventListener('pagehide', () => {
    try { xpresenceLeave(); } catch (e) {}
    try { xlinkLeave(); } catch (e) {}
    try { xsysLeave(); } catch (e) {}
  });
  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible' && xIsLoggedIn() && currentKey === 'agents') {
      const dp = document.getElementById('agentDashboardPanel');
      if (dp && !dp.hidden) xadRefreshDashboard(false);
      const wp = document.getElementById('wenjianPresencePanel');
      const ws = document.getElementById('workspace');
      if (wp && !wp.hidden && ws && !ws.hidden) xpresenceEnter();
      const sp = document.getElementById('systemPanel');
      if (sp && !sp.hidden && ws && !ws.hidden) xsysEnter();
    } else if (document.visibilityState && document.visibilityState !== 'visible') {
      try { xpresenceLeave(); } catch (e) {}
      try { xsysLeave(); } catch (e) {}
    }
  });
  // 登录后才允许的初始化（避免未登录时请求后端返回 ERR）
  let xLoginInitDone = false;
  function xapplyUrlParams() {
    const p = new URLSearchParams(location.search);
    const modParam = p.get('mod');
    if (modParam && MODULES && Object.values(MODULES).includes(modParam)) {
      const entry = Object.entries(MODULES).find(([label, key]) => key === modParam);
      if (entry) {
        document.querySelectorAll('.rail-btn').forEach(x => x.classList.toggle('active', x.dataset.mod === entry[0]));
        document.getElementById('pageTitle').innerHTML = entry[0] + ' <span class="tag">LOCAL DATA</span>';
        xloadModule(modParam, entry[0]);
      }
    }
    const detailParam = p.get('detail');
    if (detailParam) setTimeout(() => xopenDetail(detailParam), 1800);
  }
  function xOnLogin() {
    if (xLoginInitDone) return;
    xLoginInitDone = true;
    xapplyUrlParams();
    setTimeout(xrestoreHistory, 200);
    setTimeout(xrefreshProposalBadge, 600);
    /* 主动巡检：登录后只按当前状态检查一次（后端按态势摘要去重）；不再每分钟定时轮询播报，
     * 风险/进展变化改由主动研判大脑在实质态势变化时智能判断并推送。 */
    setTimeout(() => { try { xpollProactive(); } catch (e) {} }, 2500);
    setInterval(() => {
      if (!xIsLoggedIn()) return;
      if (document.visibilityState && document.visibilityState !== 'visible') return;
      xrefreshProposalBadge();
    }, 15000);
    setInterval(() => {
      if (!xIsLoggedIn()) return;
      const ws = document.getElementById('workspace');
      if (!ws || ws.hidden) return;
      if (currentKey === 'agents') xpRefreshProposals(false);
    }, 5000);
    setInterval(() => {
      if (!xIsLoggedIn()) return;
      if (document.visibilityState && document.visibilityState !== 'visible') return;
      const ws = document.getElementById('workspace');
      if (!ws || ws.hidden) return;
      if (currentKey !== 'agents') return;
      const dp = document.getElementById('agentDashboardPanel');
      if (!dp || dp.hidden) return;
      xadRefreshDashboard(false);
    }, 10000);
  }
  window.addEventListener('xz-login', xOnLogin);
  if (xIsLoggedIn()) xOnLogin();
});
