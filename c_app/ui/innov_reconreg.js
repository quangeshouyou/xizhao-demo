/* innov_reconreg.js - 犀照「重建结果登记为证据（自动 SHA-256 · 审计哈希链）」前端面板
 * （ES5 / IIFE / 无外部依赖，挂载于案件详情）
 * 挂载：案件详情 → window.XzReconReg.attachCaseDetail(box, caseId)
 * 建议后端接口：POST /recon/register（写操作，建议 operator/admin；基址 window.__xzApiBase || 'http://127.0.0.1:8766'）
 *
 * 说明：
 *   - 本面板只提交请求，不读取本地文件、不计算哈希：模型文件的 SHA-256 由本机 C 后端
 *     流式读取计算（仅登记、不修改文件）；也可直接填写已算好的 SHA-256（后端校验格式后使用）。
 *   - 后端将证据写入 evidence 表（同案件同哈希去重）并追加 audit_events 哈希链。
 *   - 结果卡展示：证据 id / 编码 / 类型 / 状态 / SHA-256（可复制）/ 大小 / 哈希来源 /
 *     是否去重 / 审计是否写入 / 消息；错误时真实显示后端 message。
 *   - 所有后端与用户文本一律 textContent 渲染，不拼接 HTML（防 XSS）。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : {};
  if (G.XzReconReg && G.XzReconReg.attachCaseDetail) return;

  var STYLE_ID = 'xzReconRegStyle';
  var injected = false;
  var lastCaseId = '';

  /* 重建类型：value 与后端 xz_reconevidence.c 约定一致 */
  var RECON_TYPES = [
    { value: '3dgs', label: '照片3DGS' },
    { value: 'video_recon', label: '视频重建' },
    { value: 'pointcloud', label: '点云' },
    { value: 'mesh', label: '网格' }
  ];
  var DEFAULT_SOURCE = '照片3DGS重建';

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.rr-root{margin:6px 0 4px;border:1px solid rgba(20,184,166,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,253,251,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.rr-root *{box-sizing:border-box}',
      '.rr-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.rr-title{font-size:14px;font-weight:700}',
      '.rr-sub{font-size:10.5px;color:#7a879f}',
      '.rr-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:7px}',
      '.rr-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.rr-sec-h b{font-size:12.5px}',
      '.rr-row{display:flex;gap:8px;flex-wrap:wrap}',
      '.rr-field{display:flex;flex-direction:column;gap:3px;min-width:0;flex:1}',
      '.rr-field.wide{flex-basis:100%}',
      '.rr-label{font-size:11px;font-weight:600;color:#44506a}',
      '.rr-input,.rr-select,.rr-textarea{width:100%;border:1px solid rgba(23,38,74,.14);border-radius:9px;padding:6px 9px;font-size:12px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.rr-input,.rr-select{min-height:30px}',
      '.rr-textarea{min-height:52px;resize:vertical;line-height:1.5}',
      '.rr-input:focus,.rr-select:focus,.rr-textarea:focus{border-color:rgba(20,184,166,.7);box-shadow:0 0 0 2px rgba(20,184,166,.12)}',
      '.rr-mono{font-family:Consolas,Menlo,monospace;font-size:11px}',
      '.rr-hint{font-size:10px;color:#7a879f;line-height:1.5;word-break:break-word}',
      '.rr-actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.rr-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.rr-btn:hover{border-color:rgba(20,184,166,.6);color:#0f766e;background:rgba(20,184,166,.06)}',
      '.rr-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.rr-btn.primary{background:linear-gradient(120deg,#0d9488,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.rr-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.rr-status{font-size:11px;color:#4a5670;white-space:pre-wrap}',
      '.rr-status.err{color:#a32857}.rr-status.ok{color:#1e7d4f}',
      '.rr-errbox{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:9px;padding:7px 10px;word-break:break-word;white-space:pre-wrap}',
      '.rr-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.rr-card{border:1px solid rgba(20,184,166,.3);border-radius:11px;background:#f8fefc;padding:9px 11px;display:flex;flex-direction:column;gap:5px}',
      '.rr-card.dedup{background:#fffbf3;border-color:rgba(245,158,11,.35)}',
      '.rr-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.rr-badge{font-size:10px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.14);background:#fff;color:#44506a}',
      '.rr-badge.ok{color:#0f766e;border-color:rgba(20,184,166,.45);background:rgba(20,184,166,.1)}',
      '.rr-badge.warn{color:#8a6415;border-color:rgba(245,158,11,.5);background:rgba(245,158,11,.12)}',
      '.rr-badge.err{color:#a32857;border-color:rgba(255,93,162,.45);background:rgba(255,93,162,.1)}',
      '.rr-kv{display:grid;grid-template-columns:88px minmax(0,1fr);gap:3px 8px;font-size:11.5px}',
      '.rr-k{color:#6b778f}',
      '.rr-v{word-break:break-all;min-width:0}',
      '.rr-hashrow{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.rr-hash{font-family:Consolas,Menlo,monospace;font-size:10.5px;word-break:break-all;background:#fff;border:1px solid rgba(23,38,74,.1);border-radius:7px;padding:3px 6px;flex:1;min-width:180px}',
      '.rr-last{font-size:10.5px;color:#5b6880;background:rgba(20,184,166,.06);border:1px dashed rgba(20,184,166,.35);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.rr-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:9px;padding:5px 9px;word-break:break-word}',
      '@media(max-width:760px){.rr-root{padding:10px}.rr-kv{grid-template-columns:74px minmax(0,1fr)}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function trimStr(s) { return String(s == null ? '' : s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return (typeof window !== 'undefined' && window.__xzApiBase) || 'http://127.0.0.1:8766'; }

  function isHex64(s) { return /^[0-9a-fA-F]{64}$/.test(String(s == null ? '' : s)); }

  function isKnownType(v) {
    for (var i = 0; i < RECON_TYPES.length; i++) {
      if (RECON_TYPES[i].value === v) return true;
    }
    return false;
  }

  function typeLabel(v) {
    for (var i = 0; i < RECON_TYPES.length; i++) {
      if (RECON_TYPES[i].value === v) return RECON_TYPES[i].label;
    }
    return v ? String(v) : '（未知类型）';
  }

  /* ================= 纯逻辑（可自测） ================= */

  /* 校验表单并组装请求体；返回 {error} 或 {payload} */
  function buildPayload(caseId, fields) {
    fields = fields || {};
    var cid = trimStr(fields.case_id != null && trimStr(fields.case_id) ? fields.case_id : caseId);
    if (!cid) return { error: '缺少 case_id：请先绑定案件（attachCaseDetail）或在 payload 中提供 case_id。' };

    var title = trimStr(fields.title);
    if (!title) return { error: '请填写证据标题。' };

    var type = trimStr(fields.type) || RECON_TYPES[0].value;
    if (!isKnownType(type)) {
      return { error: '重建类型非法：' + type + '（允许：3dgs / video_recon / pointcloud / mesh）。' };
    }

    var filePath = trimStr(fields.file_path);
    var sha = trimStr(fields.sha256);
    if (sha && !isHex64(sha)) {
      return { error: 'SHA-256 格式非法：需为 64 位十六进制（可留空，由后端读取本机文件计算）。' };
    }
    if (!filePath && !sha) {
      return { error: '请填写模型文件本机路径，或提供 SHA-256（至少其一）。' };
    }

    var source = trimStr(fields.source) || DEFAULT_SOURCE;
    var payload = {
      case_id: cid,
      title: title,
      type: type,
      source: source
    };
    if (filePath) payload.file_path = filePath;
    if (sha) payload.sha256 = sha;
    var desc = trimStr(fields.description);
    if (desc) payload.description = desc;
    var modelId = trimStr(fields.model_id);
    if (modelId) payload.model_id = modelId;
    var collectedAt = trimStr(fields.collected_at);
    if (collectedAt) payload.collected_at = collectedAt;
    return { payload: payload };
  }

  function formatSize(n) {
    if (n == null || typeof n !== 'number' || !isFinite(n) || n < 0) return '—';
    if (n < 1024) return String(Math.round(n)) + ' B';
    if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
    if (n < 1024 * 1024 * 1024) return (n / (1024 * 1024)).toFixed(2) + ' MB';
    return (n / (1024 * 1024 * 1024)).toFixed(2) + ' GB';
  }

  function hashSourceLabel(src) {
    if (src === 'file') return '文件流式计算（本机读取）';
    if (src === 'provided') return '请求提供（未读取文件）';
    return src ? String(src) : '—';
  }

  function explainError(res) {
    res = res || {};
    var msg = String(res.message || res.error || '未知错误');
    if (res.notFound) {
      return '接口 /recon/register 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未包含「重建证据登记」模块或未重启。';
    }
    var code = res.code || (res.data && res.data.code) || '';
    return code ? ('[' + code + '] ' + msg) : msg;
  }

  function buildCopyJson(res) {
    try { return JSON.stringify(res || {}, null, 2); } catch (e) { return '{}'; }
  }

  /* 结果卡纯文本摘要（供复制/测试） */
  function summarizeEvidence(res) {
    res = res || {};
    var ev = res.evidence || {};
    return {
      id: ev.id || '',
      code: ev.code || '',
      case_id: ev.case_id || '',
      type: ev.type || '',
      type_label: typeLabel(ev.type),
      status: ev.status || '',
      hash: ev.hash || '',
      size_text: formatSize(ev.size_bytes),
      source: ev.source || '',
      description: ev.description || '',
      collected_at: ev.collected_at || '',
      hash_source: res.hash_source || '',
      hash_source_label: hashSourceLabel(res.hash_source),
      dedup: res.dedup === true,
      audited: res.audited === true,
      message: res.message || '',
      warning: res.warning || ''
    };
  }

  /* ================= 网络呼叫 ================= */

  /* POST /recon/register；返回 Promise（解析为 {ok:true,data} 或 {ok:false,message,code,status,notFound,data}） */
  function callRegister(payload) {
    var resp;
    return fetch(apiBase() + '/recon/register', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(payload || {})
    }).then(function (r) {
      resp = r;
      return r.text();
    }).then(function (text) {
      var data = null;
      if (text) { try { data = JSON.parse(text); } catch (e) { data = null; } }
      if (!resp.ok) {
        var m1 = (data && (data.message || data.error || data.msg)) || '';
        return {
          ok: false, status: resp.status,
          notFound: resp.status === 404 || resp.status === 405,
          code: (data && data.code) ? String(data.code) : '',
          data: data || null,
          message: m1 || ('HTTP ' + resp.status)
        };
      }
      if (!data || typeof data !== 'object') {
        return { ok: false, status: resp.status, message: '后端返回内容不是有效 JSON：' + clip(text, 120) };
      }
      if (data.ok === false) {
        return {
          ok: false, status: resp.status, data: data,
          code: data.code ? String(data.code) : '',
          message: (data.message || data.error || data.msg || '后端返回 ok=false')
        };
      }
      return { ok: true, status: resp.status, data: data };
    }).catch(function (e) {
      return { ok: false, message: '网络请求失败：' + (e && e.message ? e.message : String(e)) };
    });
  }

  /* 对外：按 payload 直接登记（自动使用最近绑定的 case_id） */
  function register(payload) {
    var p = {};
    var k;
    if (payload && typeof payload === 'object') {
      for (k in payload) { if (Object.prototype.hasOwnProperty.call(payload, k)) p[k] = payload[k]; }
    }
    if (!trimStr(p.case_id) && lastCaseId) p.case_id = lastCaseId;
    return callRegister(p);
  }

  /* ================= 复制工具 ================= */

  function fallbackCopy(text) {
    try {
      var ta = document.createElement('textarea');
      ta.value = text;
      ta.style.position = 'fixed';
      ta.style.left = '-9999px';
      document.body.appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
      document.body.removeChild(ta);
      return ok;
    } catch (e2) { return false; }
  }

  function copyText(text, done) {
    if (typeof navigator !== 'undefined' && navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(function () { done(true); }, function () { done(fallbackCopy(text)); });
    } else {
      done(fallbackCopy(text));
    }
  }

  /* ================= 结果渲染 ================= */

  function kvRow(grid, key, valueNode) {
    grid.appendChild(el('div', 'rr-k', key));
    grid.appendChild(valueNode);
  }

  function renderResult(container, res, tipEl, copyJsonBtn) {
    clear(container);
    var sum = summarizeEvidence(res);
    var card = el('div', 'rr-card' + (sum.dedup ? ' dedup' : ''));

    var badges = el('div', 'rr-badges');
    badges.appendChild(el('span', 'rr-badge ok', 'ok'));
    if (sum.dedup) badges.appendChild(el('span', 'rr-badge warn', '去重命中 · 未重复写入'));
    else badges.appendChild(el('span', 'rr-badge ok', '新登记'));
    badges.appendChild(el('span', 'rr-badge ' + (sum.audited ? 'ok' : 'warn'),
      sum.audited ? '审计哈希链已写入' : '审计未写入'));
    badges.appendChild(el('span', 'rr-badge', sum.type_label));
    card.appendChild(badges);

    var grid = el('div', 'rr-kv');
    kvRow(grid, '证据 ID', el('div', 'rr-v rr-mono', sum.id || '—'));
    kvRow(grid, '证据编码', el('div', 'rr-v rr-mono', sum.code || '—'));
    kvRow(grid, '案件', el('div', 'rr-v rr-mono', sum.case_id || '—'));
    kvRow(grid, '类型', el('div', 'rr-v', sum.type_label + (sum.type ? '（' + sum.type + '）' : '')));
    kvRow(grid, '状态', el('div', 'rr-v', sum.status || '—'));
    kvRow(grid, '大小', el('div', 'rr-v', sum.size_text));
    kvRow(grid, '哈希来源', el('div', 'rr-v', sum.hash_source_label));
    kvRow(grid, '去重', el('div', 'rr-v', sum.dedup ? '是（返回已有证据）' : '否（本次新写入）'));
    kvRow(grid, '审计', el('div', 'rr-v', sum.audited ? '已写入 audit_events 哈希链' : '未写入审计（详见消息/警告）'));
    kvRow(grid, '来源', el('div', 'rr-v', sum.source || '—'));
    kvRow(grid, '采集时间', el('div', 'rr-v', sum.collected_at || '—'));
    kvRow(grid, '描述', el('div', 'rr-v', sum.description || '—'));
    card.appendChild(grid);

    /* SHA-256 单独一行，带复制 */
    var hashWrap = el('div', 'rr-hashrow');
    hashWrap.appendChild(el('div', 'rr-k', 'SHA-256'));
    hashWrap.appendChild(el('div', 'rr-hash', sum.hash || '（无）'));
    if (sum.hash) {
      var btnCopyHash = el('button', 'rr-btn mini', '复制 SHA-256');
      btnCopyHash.type = 'button';
      btnCopyHash.onclick = function () {
        copyText(sum.hash, function (ok) {
          if (tipEl) tipEl.textContent = ok ? '已复制 SHA-256 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
        });
      };
      hashWrap.appendChild(btnCopyHash);
    }
    card.appendChild(hashWrap);

    if (sum.message) card.appendChild(el('div', 'rr-hint', '后端消息：' + sum.message));
    if (sum.warning) card.appendChild(el('div', 'rr-errbox', '警告：' + sum.warning));
    card.appendChild(el('div', 'rr-review', '需人工复核（requires_human_review=true）：自动登记与哈希仅保证文件内容一致性，证据关联性与证明力仍须办案人员核实。'));

    container.appendChild(card);
    if (copyJsonBtn) copyJsonBtn.disabled = false;
  }

  /* ================= 面板挂载 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box) return null;
    injectStyle();
    var cid = caseId ? String(caseId) : '';
    lastCaseId = cid;

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.rr-root') : null;
    if (existing && existing.__xzReconReg) {
      var old = existing.__xzReconReg;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'rr-root');
    root.setAttribute('data-case', cid);
    var st = {
      disposed: false, caseId: cid, busy: false,
      lastResult: null, lastLabel: '',
      resetForCase: function () {
        st.lastResult = null; st.lastLabel = '';
        if (st.resultBox) { clear(st.resultBox); st.resultBox.appendChild(el('div', 'rr-empty', '尚未登记。填写上方表单后点击「登记为证据」。')); }
        if (st.lastTip) { st.lastTip.textContent = '最近登记：无'; st.lastTip.hidden = true; }
        if (st.copyJsonBtn) st.copyJsonBtn.disabled = true;
        if (st.statusEl) { st.statusEl.textContent = ''; st.statusEl.className = 'rr-status'; }
      }
    };

    /* 头部 */
    var head = el('div', 'rr-head');
    head.appendChild(el('b', 'rr-title', '重建结果登记为证据（自动 SHA-256 · 审计哈希链）'));
    head.appendChild(el('span', 'rr-sub', '照片/视频 3DGS 重建产物（PLY/模型文件）→ evidence 表 + audit_events 哈希链'));
    root.appendChild(head);

    /* 输入区 */
    var secIn = el('div', 'rr-sec');
    var hIn = el('div', 'rr-sec-h');
    hIn.appendChild(el('b', '', '登记信息'));
    secIn.appendChild(hIn);

    var row1 = el('div', 'rr-row');
    var fType = el('div', 'rr-field');
    fType.appendChild(el('div', 'rr-label', '重建类型'));
    var typeSel = document.createElement('select');
    typeSel.className = 'rr-select';
    for (var ti = 0; ti < RECON_TYPES.length; ti++) {
      var opt = document.createElement('option');
      opt.value = RECON_TYPES[ti].value;
      opt.textContent = RECON_TYPES[ti].label;
      typeSel.appendChild(opt);
    }
    fType.appendChild(typeSel);
    row1.appendChild(fType);

    var fTitle = el('div', 'rr-field');
    fTitle.appendChild(el('div', 'rr-label', '证据标题（必填）'));
    var titleInput = document.createElement('input');
    titleInput.className = 'rr-input';
    titleInput.type = 'text';
    titleInput.maxLength = 120;
    titleInput.placeholder = '例如：客厅照片3DGS重建模型';
    fTitle.appendChild(titleInput);
    row1.appendChild(fTitle);
    secIn.appendChild(row1);

    var fPath = el('div', 'rr-field wide');
    fPath.appendChild(el('div', 'rr-label', '模型文件本机路径（与下方 SHA-256 至少填其一）'));
    var pathInput = document.createElement('input');
    pathInput.className = 'rr-input rr-mono';
    pathInput.type = 'text';
    pathInput.maxLength = 900;
    pathInput.placeholder = '如 E:\\case\\photo3dgs\\scene.ply';
    fPath.appendChild(pathInput);
    fPath.appendChild(el('div', 'rr-hint', '由本机后端只读读取该文件并分块计算 SHA-256（上限 512MB，拒绝网络/UNC 路径与空文件）；仅登记，不修改文件。'));
    secIn.appendChild(fPath);

    var row2 = el('div', 'rr-row');
    var fSource = el('div', 'rr-field');
    fSource.appendChild(el('div', 'rr-label', '来源'));
    var sourceInput = document.createElement('input');
    sourceInput.className = 'rr-input';
    sourceInput.type = 'text';
    sourceInput.maxLength = 100;
    sourceInput.value = DEFAULT_SOURCE;
    fSource.appendChild(sourceInput);
    row2.appendChild(fSource);

    var fSha = el('div', 'rr-field');
    fSha.appendChild(el('div', 'rr-label', '可选 SHA-256（64 位十六进制）'));
    var shaInput = document.createElement('input');
    shaInput.className = 'rr-input rr-mono';
    shaInput.type = 'text';
    shaInput.maxLength = 64;
    shaInput.placeholder = '留空则由后端读取上面的文件计算';
    fSha.appendChild(shaInput);
    row2.appendChild(fSha);
    secIn.appendChild(row2);

    var fDesc = el('div', 'rr-field wide');
    fDesc.appendChild(el('div', 'rr-label', '描述（可选）'));
    var descArea = document.createElement('textarea');
    descArea.className = 'rr-textarea';
    descArea.maxLength = 800;
    descArea.placeholder = '如：现场三维重建高斯泼溅模型，点云/网格导出文件等';
    fDesc.appendChild(descArea);
    secIn.appendChild(fDesc);

    var actions = el('div', 'rr-actions');
    var btnRun = el('button', 'rr-btn primary', '登记为证据');
    btnRun.type = 'button';
    var btnClear = el('button', 'rr-btn', '清空');
    btnClear.type = 'button';
    var copyJsonBtn = el('button', 'rr-btn', '复制 JSON');
    copyJsonBtn.type = 'button';
    copyJsonBtn.disabled = true;
    var statusEl = el('div', 'rr-status', '');
    actions.appendChild(btnRun);
    actions.appendChild(btnClear);
    actions.appendChild(copyJsonBtn);
    secIn.appendChild(actions);
    secIn.appendChild(statusEl);
    root.appendChild(secIn);

    /* 结果区 */
    var secOut = el('div', 'rr-sec');
    var hOut = el('div', 'rr-sec-h');
    hOut.appendChild(el('b', '', '登记结果'));
    secOut.appendChild(hOut);
    var lastTip = el('div', 'rr-last', '最近登记：无');
    lastTip.hidden = true;
    secOut.appendChild(lastTip);
    var resultBox = el('div', '', '');
    resultBox.appendChild(el('div', 'rr-empty', '尚未登记。填写上方表单后点击「登记为证据」。'));
    secOut.appendChild(resultBox);
    root.appendChild(secOut);

    st.resultBox = resultBox;
    st.lastTip = lastTip;
    st.copyJsonBtn = copyJsonBtn;
    st.statusEl = statusEl;

    function setStatus(text, cls) {
      statusEl.textContent = text || '';
      statusEl.className = 'rr-status' + (cls ? ' ' + cls : '');
    }

    function doRegister() {
      if (st.busy) return;
      var fields = {
        type: typeSel.value,
        title: titleInput.value,
        file_path: pathInput.value,
        source: sourceInput.value,
        description: descArea.value,
        sha256: shaInput.value
      };
      var built = buildPayload(st.caseId, fields);
      if (built.error) {
        setStatus(built.error, 'err');
        return;
      }
      var p = built.payload;
      var confirmMsg = '确认将该重建结果登记为证据并写入审计哈希链？\n' +
        '案件：' + p.case_id + '\n' +
        '标题：' + p.title + '\n' +
        '类型：' + typeLabel(p.type) + '（' + p.type + '）\n' +
        (p.sha256 ? '哈希：使用提供的 SHA-256（不读取文件）' : '本机文件：' + p.file_path) + '\n' +
        '写入后不可删除，请确认信息无误。';
      var yes = false;
      try { if (typeof window.confirm === 'function') yes = window.confirm(confirmMsg); else yes = true; } catch (e) {}
      if (!yes) { setStatus('已取消登记。', ''); return; }

      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '登记中…';
      clear(resultBox);
      resultBox.appendChild(el('div', 'rr-empty', '正在请求后端计算/校验哈希并写入证据与审计链，请稍候…'));
      setStatus('正在登记：' + p.title + ' …', '');

      callRegister(p).then(function (res) {
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '登记为证据';
        if (st.disposed) return;
        if (String(st.caseId) !== String(p.case_id) && String(st.caseId) !== '') {
          /* 请求期间切换了案件：丢弃旧响应 */
          return;
        }
        if (!res || !res.ok) {
          st.lastResult = res && res.data ? res.data : { ok: false, code: res && res.code, message: res && res.message };
          clear(resultBox);
          var msg = explainError(res);
          resultBox.appendChild(el('div', 'rr-errbox', '登记失败：' + msg));
          copyJsonBtn.disabled = false;
          setStatus('登记失败：' + msg, 'err');
          lastTip.textContent = '最近登记失败：' + clip(msg, 120);
          lastTip.hidden = false;
          return;
        }
        var data = res.data || {};
        st.lastResult = data;
        renderResult(resultBox, data, statusEl, copyJsonBtn);
        var sum = summarizeEvidence(data);
        st.lastLabel = (sum.code || sum.id || '未知') + ' · ' + sum.type_label + (sum.dedup ? ' · 去重' : '') + (sum.audited ? ' · 已审计' : ' · 未审计');
        lastTip.textContent = '最近登记：' + st.lastLabel + ' · SHA-256 ' + clip(sum.hash, 16) + '…';
        lastTip.hidden = false;
        setStatus(sum.dedup ? '同哈希证据已登记，未重复写入（未新增审计）。' : '登记成功：证据已写入并追加审计哈希链。', 'ok');
      });
    }

    btnRun.onclick = doRegister;
    btnClear.onclick = function () {
      if (st.busy) return;
      typeSel.value = RECON_TYPES[0].value;
      titleInput.value = '';
      pathInput.value = '';
      sourceInput.value = DEFAULT_SOURCE;
      descArea.value = '';
      shaInput.value = '';
      st.lastResult = null;
      st.lastLabel = '';
      clear(resultBox);
      resultBox.appendChild(el('div', 'rr-empty', '已清空，请填写登记信息后重新登记。'));
      lastTip.textContent = '最近登记：无';
      lastTip.hidden = true;
      copyJsonBtn.disabled = true;
      setStatus('已清空输入。', '');
    };
    copyJsonBtn.onclick = function () {
      if (!st.lastResult) return;
      copyText(buildCopyJson(st.lastResult), function (ok) {
        setStatus(ok ? '已复制最近一次登记结果 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。', ok ? 'ok' : 'err');
      });
    };

    root.__xzReconReg = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    register: register,
    state: function () { return { stylesInjected: injected, lastCaseId: lastCaseId }; },
    /* 纯逻辑（供 Node 自测与其它脚本复用） */
    _core: {
      RECON_TYPES: RECON_TYPES,
      DEFAULT_SOURCE: DEFAULT_SOURCE,
      typeLabel: typeLabel,
      isHex64: isHex64,
      isKnownType: isKnownType,
      buildPayload: buildPayload,
      formatSize: formatSize,
      hashSourceLabel: hashSourceLabel,
      explainError: explainError,
      summarizeEvidence: summarizeEvidence,
      buildCopyJson: buildCopyJson
    }
  };
  if (typeof window !== 'undefined') window.XzReconReg = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
