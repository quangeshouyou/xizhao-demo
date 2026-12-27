/* innov_sigloc.js - 犀照「应急无线信号定位（星闪·蓝牙·Wi-Fi·GNSS 多机交叉 · 生命探测融合 · ARPA 矢量预测）」
 * 挂载：案件详情 → window.XzSigLoc.attachCaseDetail(box, caseId)
 * 后端：/sigloc/ingest | /sigloc/scans | /sigloc/anchor(s) | /sigloc/fingerprint(s) | /sigloc/barrier(s) | /sigloc/solve | /sigloc/estimates | /sigloc/nl
 * 支持：两台及以上闻简交叉定位（同案多设备采集自动合入）、时域中值多采样与移动多点、RANSAC/Huber 稳健剔除、墙体/障碍衰减补偿、
 *       网格贝叶斯融合与连续跟踪轨迹、锚点自校准、指纹 kNN/GNSS/生命探测融合、硬件测距(RTT/UWB/星闪)、
 *       方位/水平距离/垂直高度/速度矢量/轨迹预测/ARPA CPA-TCPA 风险、雷达图（越近闪烁越快、越远越微弱）、
 *       自然语言/语音语义指令（/sigloc/nl）。所有文本用 textContent 渲染（防 XSS），ES5 / IIFE。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : {};
  if (G.XzSigLoc && G.XzSigLoc.attachCaseDetail) return;
  var STYLE_ID = 'xzSiglocStyle';
  var injected = false;
  var activePanel = null;

  function el(tag, cls, txt) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (txt != null) e.textContent = String(txt);
    return e;
  }
  function str(v) { return v == null ? '' : String(v); }
  function num(v, d) { var n = Number(v); return isNaN(n) ? (d == null ? 0 : d) : n; }
  function fix(v, n) { var x = num(v, 0); return x.toFixed(n == null ? 2 : n); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function postJson(path, payload) {
    return fetch(String(apiBase()).replace(/\/+$/, '') + path, {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(payload || {})
    }).then(function (r) {
      return r.text().then(function (t) {
        var o = null; try { o = JSON.parse(t); } catch (e) { o = null; }
        if (!r.ok) throw new Error('HTTP ' + r.status + '：' + ((o && (o.message || o.error)) || t.slice(0, 160)));
        if (!o || typeof o !== 'object') throw new Error('后端返回不是合法 JSON');
        return o;
      });
    });
  }
  function getJson(path) {
    return fetch(String(apiBase()).replace(/\/+$/, '') + path).then(function (r) {
      return r.text().then(function (t) {
        var o = null; try { o = JSON.parse(t); } catch (e) { o = null; }
        if (!r.ok) throw new Error('HTTP ' + r.status + '：' + ((o && (o.message || o.error)) || String(t || '').slice(0, 160)));
        if (!o || typeof o !== 'object') throw new Error('后端返回不是合法 JSON');
        return o;
      });
    });
  }
  function toastSafe(msg) {
    try { if (typeof toast === 'function') toast(msg); } catch (e) {}
  }

  function injectStyle() {
    if (injected && document.getElementById(STYLE_ID)) return;
    injected = true;
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.sl-panel{background:rgba(255,255,255,.86);border:1px solid rgba(23,38,74,.09);border-radius:14px;padding:12px;color:#1b2436;font-size:13px;box-shadow:0 12px 32px rgba(72,92,150,.10)}',
      '.sl-head{display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap;margin-bottom:8px}',
      '.sl-title b{font-size:15px;color:#16203a}.sl-sub{display:block;font-size:11px;color:#5c6884;margin-top:2px}',
      '.sl-actions{display:flex;gap:6px;flex-wrap:wrap}',
      '.sl-btn{background:rgba(124,92,255,.08);color:#4a53c0;border:1px solid rgba(124,92,255,.30);border-radius:8px;padding:5px 11px;cursor:pointer;font-size:12px;font-weight:600;transition:.18s}',
      '.sl-btn:hover{background:rgba(124,92,255,.16)}.sl-btn.primary{background:linear-gradient(135deg,#5b3fd6,#1f74c9 55%,#c42d6e);border-color:transparent;color:#fff;box-shadow:0 6px 16px rgba(91,63,214,.25)}.sl-btn.primary:hover{filter:brightness(1.06)}',
      '.sl-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center;margin:6px 0}',
      '.sl-inp{background:#fff;color:#1b2436;border:1px solid rgba(23,38,74,.16);border-radius:8px;padding:5px 8px;font-size:12px;min-width:0}',
      '.sl-inp:focus{outline:none;border-color:rgba(124,92,255,.55);box-shadow:0 0 0 3px rgba(124,92,255,.12)}',
      '.sl-inp.s{width:66px}.sl-inp.m{width:120px}.sl-inp.l{flex:1 1 240px}',
      '.sl-grid{display:grid;grid-template-columns:minmax(260px,1.1fr) minmax(300px,1fr);gap:10px}',
      '@media(max-width:880px){.sl-grid{grid-template-columns:1fr}}',
      '.sl-card{background:#f7f9fe;border:1px solid rgba(23,38,74,.08);border-radius:10px;padding:8px}',
      '.sl-radar{width:100%;height:auto;display:block;border-radius:8px;background:radial-gradient(circle at 50% 50%,#071a2e,#030711 72%)}',
      '.sl-kv{display:grid;grid-template-columns:92px 1fr;gap:3px 8px;font-size:12px;margin:4px 0}.sl-k{color:#5c6884}.sl-v{color:#1b2436;word-break:break-all}',
      '.sl-list{max-height:150px;overflow:auto;margin-top:6px;font-size:12px;color:#3a4660}',
      '.sl-item{border-bottom:1px dashed rgba(23,38,74,.12);padding:3px 0;display:flex;justify-content:space-between;gap:6px;align-items:center}',
      '.sl-tag{display:inline-block;border-radius:999px;padding:1px 7px;font-size:11px;margin-right:4px}',
      '.sl-tag.red{background:#fdecef;color:#b4233f;border:1px solid #e7a4b1}.sl-tag.gold{background:#fff4dd;color:#8a5a00;border:1px solid #e0bc72}',
      '.sl-tag.green{background:#e6f7ee;color:#0b6b3a;border:1px solid #8ad1ab}.sl-tag.blue{background:#e8f1ff;color:#1d4f9e;border:1px solid #93b6ea}',
      '.sl-msg{font-size:12px;color:#5c6884;margin-top:4px}.sl-err{color:#b4233f}.sl-ok{color:#0b6b3a}',
      '.sl-sec-h{font-weight:700;color:#39456b;font-size:12px;margin:6px 0 2px}',
      '.sl-fold{margin-top:6px}.sl-fold>summary{cursor:pointer;color:#4a53c0;font-size:12px}'
    ].join('\n');
    document.head.appendChild(s);
  }

  /* 目标选择 / 表单工具 */
  function guessTarget(scans) {
    var cnt = {}, best = null, bestScore = -1e9, i, j;
    for (i = 0; i < scans.length; i++) {
      var arrs = [['ble', scans[i].ble], ['nearlink', scans[i].nearlink], ['wifi', scans[i].wifi]];
      for (var a = 0; a < arrs.length; a++) {
        var kind = arrs[a][0], list = arrs[a][1] || [];
        for (j = 0; j < list.length; j++) {
          var id = list[j].bssid || list[j].address || '';
          if (!id) continue;
          var key = kind + '|' + id;
          if (!cnt[key]) cnt[key] = { kind: kind, id: id, n: 0, sum: 0, name: list[j].ssid || list[j].name || '' };
          cnt[key].n++; cnt[key].sum += num(list[j].rssi, -90);
        }
      }
    }
    Object.keys(cnt).forEach(function (k) {
      var c = cnt[k];
      var sc = c.n * 100 + c.sum / c.n + (c.kind !== 'wifi' ? 5 : 0);
      if (sc > bestScore) { bestScore = sc; best = c; }
    });
    return best;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return;
    injectStyle();
    var old = box.querySelector('.sl-panel[data-sl-case]');
    if (old && old.getAttribute('data-sl-case') === String(caseId)) return;
    if (old && old.parentNode) old.parentNode.removeChild(old);
    var st = { caseId: String(caseId), scans: [], anchors: [], fps: [], barriers: [], res: null, timer: null, radarWorld: null };
    activePanel = {
      caseId: st.caseId, st: st,
      doSolve: function () { return null; },
      doNLText: function (txt) { return null; }
    };
    var wrap = el('div', 'sl-panel');
    wrap.setAttribute('data-sl-case', String(caseId));
    var head = el('div', 'sl-head');
    var tt = el('div', 'sl-title');
    tt.appendChild(el('b', '', '应急信号定位（星闪 · 蓝牙 · Wi-Fi · GNSS · 多机交叉）'));
    tt.appendChild(el('span', 'sl-sub', '闻简扫描→两台交叉/锚点/指纹/生命探测/GNSS 融合→方位·距离·高度·速度矢量·ARPA 预测·雷达显示'));
    head.appendChild(tt);
    var act = el('div', 'sl-actions');
    var bScan = el('button', 'sl-btn', '刷新采集'); bScan.type = 'button';
    var bSolve = el('button', 'sl-btn primary', '定位求解'); bSolve.type = 'button';
    var bLatest = el('button', 'sl-btn', '历史估计'); bLatest.type = 'button';
    var bExport = el('button', 'sl-btn', '导出定位报告'); bExport.type = 'button';
    act.appendChild(bScan); act.appendChild(bSolve); act.appendChild(bLatest); act.appendChild(bExport);
    head.appendChild(act);
    wrap.appendChild(head);

    /* 语义指令行 */
    var nlRow = el('div', 'sl-row');
    var nlInp = el('input', 'sl-inp l'); nlInp.placeholder = '语音/文字语义指令，如：用两台闻简交叉定位这个蓝牙手表 / 找报警人位置 / 融合生命探测定位嫌疑人手机';
    var bNl = el('button', 'sl-btn primary', '语义定位'); bNl.type = 'button';
    nlRow.appendChild(nlInp); nlRow.appendChild(bNl);
    wrap.appendChild(nlRow);

    /* 目标与选项 */
    var optRow = el('div', 'sl-row');
    var tkSel = el('select', 'sl-inp m');
    [['', '目标：自动选择'], ['ble', '蓝牙 BLE'], ['nearlink', '星闪 NearLink'], ['wifi', 'Wi-Fi BSSID']].forEach(function (o) {
      var op = document.createElement('option'); op.value = o[0]; op.textContent = o[1]; tkSel.appendChild(op);
    });
    var tidInp = el('input', 'sl-inp l'); tidInp.placeholder = '目标地址（BLE/星闪地址或 Wi-Fi BSSID；留空自动选跨台站最强信号）';
    var llmCk = document.createElement('input'); llmCk.type = 'checkbox'; llmCk.checked = true;
    var llmLbl = el('label', '', '大模型诊断修整'); llmLbl.appendChild(llmCk);
    optRow.appendChild(tkSel); optRow.appendChild(tidInp); optRow.appendChild(llmLbl);
    wrap.appendChild(optRow);

    var msg = el('div', 'sl-msg', '正在加载…'); wrap.appendChild(msg);

    var grid = el('div', 'sl-grid');
    var left = el('div', 'sl-card');
    left.appendChild(el('div', 'sl-sec-h', '雷达显示（中心=最近台站；目标越近闪烁越快、越远越弱）'));
    var cv = document.createElement('canvas'); cv.className = 'sl-radar'; cv.width = 640; cv.height = 420;
    left.appendChild(cv);
    var legend = el('div', 'sl-msg', '图例：金色▲台站/队友 · 红色●目标（闪烁周期=距离） · 橙色×候选镜像 · 青色◆锚点 · 紫色◇指纹/生命探测 · 绿色○预测点');
    left.appendChild(legend);
    grid.appendChild(left);

    var right = el('div', 'sl-card');
    right.appendChild(el('div', 'sl-sec-h', '定位结果（确定性求解 + 大模型诊断建议）'));
    var resBox = el('div'); right.appendChild(resBox);
    var radarAnim = null;
    grid.appendChild(right);
    wrap.appendChild(grid);

    /* 折叠：采集 / 锚点 / 指纹 / 生命探测 / 历史 */
    var det = el('details', 'sl-fold'); var sum = el('summary', '', '采集数据 · 锚点 · 指纹 · 生命探测 · 墙体/障碍'); det.appendChild(sum);
    var scansBox = el('div'); var anchorsBox = el('div'); var fpsBox = el('div'); var barriersBox = el('div');
    det.appendChild(scansBox); det.appendChild(anchorsBox); det.appendChild(fpsBox); det.appendChild(barriersBox);
    wrap.appendChild(det);
    box.appendChild(wrap);

    function setMsg(t, cls) { msg.className = 'sl-msg' + (cls ? ' ' + cls : ''); msg.textContent = t || ''; }

    function fetchAll() {
      setMsg('正在刷新采集/锚点/指纹…');
      Promise.all([
        getJson('/sigloc/scans?case_id=' + encodeURIComponent(st.caseId) + '&limit=24').catch(function (e) { return { error: str(e) }; }),
        getJson('/sigloc/anchors?case_id=' + encodeURIComponent(st.caseId)).catch(function (e) { return { error: str(e) }; }),
        getJson('/sigloc/fingerprints?case_id=' + encodeURIComponent(st.caseId)).catch(function (e) { return { error: str(e) }; }),
        getJson('/sigloc/barriers?case_id=' + encodeURIComponent(st.caseId)).catch(function (e) { return { error: str(e) }; })
      ]).then(function (rs) {
        var e1 = rs[0] && rs[0].error, e2 = rs[1] && rs[1].error, e3 = rs[2] && rs[2].error, e4 = rs[3] && rs[3].error;
        st.scans = (rs[0] && rs[0].scans) || [];
        st.anchors = (rs[1] && rs[1].anchors) || [];
        st.fps = (rs[2] && rs[2].fingerprints) || [];
        st.barriers = (rs[3] && rs[3].barriers) || [];
        renderScans(); renderAnchors(); renderFps(); renderBarriers(); drawRadar();
        var errs = [e1, e2, e3, e4].filter(Boolean);
        if (errs.length) setMsg('部分加载失败：' + errs.join(' / '), 'sl-err');
        else if (!st.scans.length && !tidInp.value) setMsg('暂无采集：请在闻简「应急信号定位」扫描周边 Wi-Fi/蓝牙/星闪并上报；或两台闻简分别上报实现交叉定位。', '');
        else setMsg('采集 ' + st.scans.length + ' 台次（' + (function(){var d={};st.scans.forEach(function(s){if(s.device_id)d[s.device_id]=1;});return Object.keys(d).length;})() + ' 台设备） · 锚点 ' + st.anchors.length + ' · 指纹 ' + st.fps.length + ' · 墙体 ' + st.barriers.length, 'sl-ok');
      });
    }

    function renderScans() {
      scansBox.innerHTML = '';
      scansBox.appendChild(el('div', 'sl-sec-h', '最近采集（' + st.scans.length + '）'));
      var ul = el('div', 'sl-list');
      st.scans.slice(0, 20).forEach(function (s) {
        var it = el('div', 'sl-item');
        var l = el('div');
        var where = (s.station_x != null) ? ('台站(' + fix(s.station_x, 1) + ',' + fix(s.station_y, 1) + ')') : (s.lat != null ? ('GNSS ' + fix(s.lat, 5) + ',' + fix(s.lng, 5)) : '无台站坐标');
        l.textContent = (s.device_name || s.device_id || '设备') + ' · ' + where + ' · wifi ' + (s.wifi || []).length + ' / ble ' + (s.ble || []).length + ' / 星闪 ' + (s.nearlink || []).length + ' · ' + str(s.created_at).slice(5, 16);
        it.appendChild(l);
        ul.appendChild(it);
      });
      if (!st.scans.length) ul.appendChild(el('div', 'sl-msg', '暂无采集'));
      scansBox.appendChild(ul);
    }
    function renderAnchors() {
      anchorsBox.innerHTML = '';
      anchorsBox.appendChild(el('div', 'sl-sec-h', '锚点（已知位置 · 用于自校准与目标锚定）'));
      var row = el('div', 'sl-row');
      var kSel = el('select', 'sl-inp s'); ['wifi', 'ble', 'nearlink'].forEach(function (k) { var o = document.createElement('option'); o.value = k; o.textContent = k; kSel.appendChild(o); });
      var idI = el('input', 'sl-inp m'); idI.placeholder = 'BSSID/地址';
      var nmI = el('input', 'sl-inp m'); nmI.placeholder = '名称(可选)';
      var xI = el('input', 'sl-inp s'); xI.placeholder = 'x(m)';
      var yI = el('input', 'sl-inp s'); yI.placeholder = 'y(m)';
      var txI = el('input', 'sl-inp s'); txI.placeholder = 'tx(dBm)'; txI.value = '-59';
      var pnI = el('input', 'sl-inp s'); pnI.placeholder = 'n'; pnI.value = '2.2';
      var bAdd = el('button', 'sl-btn', '添加锚点'); bAdd.type = 'button';
      [kSel, idI, nmI, xI, yI, txI, pnI, bAdd].forEach(function (e) { row.appendChild(e); });
      anchorsBox.appendChild(row);
      bAdd.onclick = function () {
        if (!idI.value.trim() || xI.value === '' || yI.value === '') { toastSafe('请填写锚点地址与 x/y'); return; }
        postJson('/sigloc/anchor', { case_id: st.caseId, kind: kSel.value, bssid: idI.value.trim(), name: nmI.value.trim(), x: num(xI.value), y: num(yI.value), tx_power: num(txI.value, -59), path_n: num(pnI.value, 2.2) })
          .then(function (r) { toastSafe(r && r.ok ? '锚点已保存' : (r && r.message) || '保存失败'); idI.value = ''; fetchAll(); })
          .catch(function (e) { toastSafe('保存失败：' + str(e)); });
      };
      var ul = el('div', 'sl-list');
      st.anchors.forEach(function (a) {
        var it = el('div', 'sl-item'); var l = el('div'); l.textContent = '[' + a.kind + '] ' + a.bssid + ' (' + fix(a.x, 1) + ',' + fix(a.y, 1) + ') ' + (a.name || '') + ' tx=' + fix(a.tx_power, 1) + ' n=' + fix(a.path_n, 2);
        var bd = el('button', 'sl-btn', '删除'); bd.type = 'button';
        bd.onclick = function () { postJson('/sigloc/anchor', { case_id: st.caseId, kind: a.kind, bssid: a.bssid, delete: true }).then(function () { fetchAll(); }).catch(function (e) { toastSafe(str(e)); }); };
        it.appendChild(l); it.appendChild(bd); ul.appendChild(it);
      });
      anchorsBox.appendChild(ul);
    }
    function renderFps() {
      fpsBox.innerHTML = '';
      fpsBox.appendChild(el('div', 'sl-sec-h', '信号指纹 / 生命探测证据'));
      var row = el('div', 'sl-row');
      var xI = el('input', 'sl-inp s'); xI.placeholder = 'x(m)'; var yI = el('input', 'sl-inp s'); yI.placeholder = 'y(m)';
      var bFinger = el('button', 'sl-btn', '用最近采集添加指纹'); bFinger.type = 'button';
      var stI = el('input', 'sl-inp s'); stI.placeholder = '强度0-1'; stI.value = '0.8';
      var acI = el('input', 'sl-inp s'); acI.placeholder = '精度m'; acI.value = '4';
      var srcI = el('input', 'sl-inp m'); srcI.placeholder = '生命探测设备/来源'; srcI.value = 'life_radar';
      var bLife = el('button', 'sl-btn', '添加生命探测点'); bLife.type = 'button';
      [xI, yI, bFinger, stI, acI, srcI, bLife].forEach(function (e) { row.appendChild(e); });
      fpsBox.appendChild(row);
      bFinger.onclick = function () {
        if (xI.value === '' || yI.value === '' || !st.scans.length) { toastSafe('需要 x/y 且至少一条采集'); return; }
        var s = st.scans[0];
        postJson('/sigloc/fingerprint', { case_id: st.caseId, x: num(xI.value), y: num(yI.value), wifi: s.wifi || [], ble: s.ble || [], nearlink: s.nearlink || [] })
          .then(function (r) { toastSafe(r && r.ok ? '指纹已保存' : (r && r.message) || '保存失败'); fetchAll(); })
          .catch(function (e) { toastSafe('指纹失败：' + str(e)); });
      };
      bLife.onclick = function () {
        if (xI.value === '' || yI.value === '') { toastSafe('生命探测点需要 x/y'); return; }
        var scan = { case_id: st.caseId, device_id: 'life-sensor', device_name: srcI.value || '生命探测设备', role: 'sensor', life: [{ x: num(xI.value), y: num(yI.value), strength: num(stI.value, 0.8), accuracy: num(acI.value, 4), source: srcI.value || 'life_radar' }] };
        postJson('/sigloc/ingest', scan)
          .then(function (r) { toastSafe(r && r.ok ? '生命探测证据已入库（参与融合）' : (r && r.message) || '保存失败'); fetchAll(); })
          .catch(function (e) { toastSafe('保存失败：' + str(e)); });
      };
      var ul = el('div', 'sl-list');
      st.fps.forEach(function (f) {
        var it = el('div', 'sl-item'); var l = el('div'); l.textContent = '指纹 (' + fix(f.x, 1) + ',' + fix(f.y, 1) + ') · 信号 ' + ((f.signals || []).length);
        var bd = el('button', 'sl-btn', '删除'); bd.type = 'button';
        bd.onclick = function () { postJson('/sigloc/fingerprint', { case_id: st.caseId, id: f.id, delete: true }).then(function () { fetchAll(); }).catch(function (e) { toastSafe(str(e)); }); };
        it.appendChild(l); it.appendChild(bd); ul.appendChild(it);
      });
      fpsBox.appendChild(ul);
    }

    function renderBarriers() {
      barriersBox.innerHTML = '';
      barriersBox.appendChild(el('div', 'sl-sec-h', '墙体/障碍衰减（台站→目标连线穿墙时按 dB 扣减 RSSI 迭代重算）'));
      var row = el('div', 'sl-row');
      var x1I = el('input', 'sl-inp s'); x1I.placeholder = 'x1(m)';
      var y1I = el('input', 'sl-inp s'); y1I.placeholder = 'y1(m)';
      var x2I = el('input', 'sl-inp s'); x2I.placeholder = 'x2(m)';
      var y2I = el('input', 'sl-inp s'); y2I.placeholder = 'y2(m)';
      var lsI = el('input', 'sl-inp s'); lsI.placeholder = '衰减dB'; lsI.value = '6';
      var ntI = el('input', 'sl-inp m'); ntI.placeholder = '备注(如 承重墙)';
      var bAdd = el('button', 'sl-btn', '添加墙体'); bAdd.type = 'button';
      [x1I, y1I, x2I, y2I, lsI, ntI, bAdd].forEach(function (e) { row.appendChild(e); });
      barriersBox.appendChild(row);
      bAdd.onclick = function () {
        if (x1I.value === '' || y1I.value === '' || x2I.value === '' || y2I.value === '') { toastSafe('请填写墙体线段两端点 x1/y1/x2/y2（局部坐标米）'); return; }
        postJson('/sigloc/barrier', { case_id: st.caseId, x1: num(x1I.value), y1: num(y1I.value), x2: num(x2I.value), y2: num(y2I.value), loss_db: num(lsI.value, 6), note: ntI.value.trim() })
          .then(function (r) { toastSafe(r && r.ok ? '墙体已保存' : (r && r.message) || '保存失败'); fetchAll(); })
          .catch(function (e) { toastSafe('保存失败：' + str(e)); });
      };
      var ul = el('div', 'sl-list');
      st.barriers.forEach(function (b) {
        var it = el('div', 'sl-item'); var l = el('div');
        l.textContent = '(' + fix(b.x1, 1) + ',' + fix(b.y1, 1) + ')→(' + fix(b.x2, 1) + ',' + fix(b.y2, 1) + ') · ' + fix(b.loss_db, 1) + ' dB' + (b.note ? (' · ' + b.note) : '');
        var bd = el('button', 'sl-btn', '删除'); bd.type = 'button';
        bd.onclick = function () { postJson('/sigloc/barrier', { case_id: st.caseId, id: b.id, delete: true }).then(function () { fetchAll(); }).catch(function (e) { toastSafe(str(e)); }); };
        it.appendChild(l); it.appendChild(bd); ul.appendChild(it);
      });
      if (!st.barriers.length) ul.appendChild(el('div', 'sl-msg', '暂无墙体（可选：室内隔墙/楼板衰减）'));
      barriersBox.appendChild(ul);
    }

    function drawRadar() {
      var ctx = cv.getContext('2d'); if (!ctx) return;
      var W = cv.width, H = cv.height;
      ctx.clearRect(0, 0, W, H);
      var res = st.res || {};
      var est = res.estimate || null;
      var pts = [], i, s;
      for (i = 0; i < st.anchors.length; i++) pts.push([num(st.anchors[i].x), num(st.anchors[i].y)]);
      for (i = 0; i < st.scans.length; i++) if (st.scans[i].station_x != null) pts.push([num(st.scans[i].station_x), num(st.scans[i].station_y)]);
      (res.stations || []).forEach(function (x) { pts.push([num(x.x), num(x.y)]); });
      (res.candidates || []).forEach(function (c) { pts.push([num(c.x), num(c.y)]); });
      if (est) pts.push([num(est.x), num(est.y)]);
      if (pts.length === 0) {
        ctx.fillStyle = '#7fa3c9'; ctx.font = '15px sans-serif'; ctx.textAlign = 'center';
        ctx.fillText('等待采集/求解后在雷达上显示台站与目标', W / 2, H / 2);
        st.radarWorld = null; return;
      }
      var minx = 1e9, maxx = -1e9, miny = 1e9, maxy = -1e9;
      pts.forEach(function (p) { if (p[0] < minx) minx = p[0]; if (p[0] > maxx) maxx = p[0]; if (p[1] < miny) miny = p[1]; if (p[1] > maxy) maxy = p[1]; });
      if (est) { var r = Math.max(num(est.radius_m, 5), 3); minx = Math.min(minx, num(est.x) - r); maxx = Math.max(maxx, num(est.x) + r); miny = Math.min(miny, num(est.y) - r); maxy = Math.max(maxy, num(est.y) + r); }
      var pad = 28;
      var span = Math.max(maxx - minx, maxy - miny, 10) * 1.25;
      var cx = (minx + maxx) / 2, cy = (miny + maxy) / 2;
      var sc = Math.min((W - pad * 2) / span, (H - pad * 2) / span);
      function X(x) { return W / 2 + (x - cx) * sc; }
      function Y(y) { return H / 2 - (y - cy) * sc; }
      st.radarWorld = { cx: cx, cy: cy, sc: sc, W: W, H: H, X: X, Y: Y };
      /* 网格与距离环（以最近台站为雷达中心） */
      var centerSt = null, bestD = 1e18;
      (res.stations || []).forEach(function (o) { if (est) { var d = Math.hypot(num(est.x) - num(o.x), num(est.y) - num(o.y)); if (d < bestD) { bestD = d; centerSt = o; } } });
      var ccx = centerSt ? num(centerSt.x) : cx, ccy = centerSt ? num(centerSt.y) : cy;
      ctx.strokeStyle = 'rgba(70,140,220,.22)'; ctx.lineWidth = 1;
      for (var ring = 1; ring <= 5; ring++) {
        var rr = ring * span / 10;
        ctx.beginPath(); ctx.arc(X(ccx), Y(ccy), rr * sc, 0, Math.PI * 2); ctx.stroke();
        ctx.fillStyle = 'rgba(130,180,230,.55)'; ctx.font = '10px sans-serif'; ctx.textAlign = 'left';
        ctx.fillText(fix(rr, 0) + 'm', X(ccx) + rr * sc + 2, Y(ccy) - 2);
      }
      /* 方位轴 */
      ctx.strokeStyle = 'rgba(80,150,230,.25)';
      ctx.beginPath(); ctx.moveTo(pad, Y(cy)); ctx.lineTo(W - pad, Y(cy)); ctx.moveTo(X(cx), pad); ctx.lineTo(X(cx), H - pad); ctx.stroke();
      ctx.fillStyle = '#7fb2e6'; ctx.font = '11px sans-serif'; ctx.textAlign = 'left'; ctx.fillText('N ↑（y+） E →（x+）', 8, 14);
      /* 墙体/障碍（红色虚线） */
      (st.barriers || []).forEach(function (b) {
        var bx1 = X(num(b.x1)), by1 = Y(num(b.y1)), bx2 = X(num(b.x2)), by2 = Y(num(b.y2));
        ctx.strokeStyle = 'rgba(255,120,80,.85)'; ctx.lineWidth = 3; ctx.setLineDash([7, 4]);
        ctx.beginPath(); ctx.moveTo(bx1, by1); ctx.lineTo(bx2, by2); ctx.stroke(); ctx.setLineDash([]);
        ctx.fillStyle = 'rgba(255,170,130,.9)'; ctx.font = '10px sans-serif';
        ctx.fillText('墙体 ' + fix(b.loss_db, 0) + 'dB', (bx1 + bx2) / 2 + 4, (by1 + by2) / 2 - 4);
      });
      /* 锚点 */
      st.anchors.forEach(function (a) {
        var x = X(num(a.x)), y = Y(num(a.y));
        ctx.fillStyle = '#38d6e8'; ctx.beginPath(); ctx.moveTo(x, y - 6); ctx.lineTo(x + 5, y + 4); ctx.lineTo(x - 5, y + 4); ctx.closePath(); ctx.fill();
        ctx.fillStyle = '#9fe8f2'; ctx.font = '10px sans-serif'; ctx.fillText(a.kind + ':' + String(a.bssid).slice(0, 10), x + 7, y - 4);
      });
      /* 连续跟踪轨迹（历史估计折线） */
      var trk = res.track || [];
      if (trk.length > 1) {
        ctx.strokeStyle = 'rgba(90,220,255,.7)'; ctx.lineWidth = 1.5; ctx.setLineDash([4, 3]); ctx.beginPath();
        trk.forEach(function (t, ti) { var tx = X(num(t.x)), ty = Y(num(t.y)); if (ti === 0) ctx.moveTo(tx, ty); else ctx.lineTo(tx, ty); });
        ctx.stroke(); ctx.setLineDash([]);
        trk.forEach(function (t, ti) {
          if (t.current) return;
          ctx.fillStyle = 'rgba(120,230,255,.8)'; ctx.beginPath(); ctx.arc(X(num(t.x)), Y(num(t.y)), 2.5, 0, Math.PI * 2); ctx.fill();
        });
      }
      /* 台站/队友（被稳健剔除的台站灰色∪标记） */
      (res.stations || []).forEach(function (o) {
        var x = X(num(o.x)), y = Y(num(o.y));
        if (o.excluded) {
          ctx.strokeStyle = '#8a97ab'; ctx.lineWidth = 2; ctx.beginPath(); ctx.moveTo(x - 6, y + 6); ctx.lineTo(x + 6, y - 6); ctx.moveTo(x + 6, y + 6); ctx.lineTo(x - 6, y - 6); ctx.stroke();
          ctx.fillStyle = '#aab6c8'; ctx.font = '10px sans-serif'; ctx.fillText(String(o.device_id || '闻简') + '(剔除)', x + 9, y + 4);
          return;
        }
        ctx.fillStyle = o.source === 'ranging' ? '#7fe3ff' : '#ffd166'; ctx.beginPath(); ctx.moveTo(x, y - 8); ctx.lineTo(x + 7, y + 6); ctx.lineTo(x - 7, y + 6); ctx.closePath(); ctx.fill();
        ctx.fillStyle = '#ffe7b0'; ctx.font = '11px sans-serif'; ctx.fillText(String(o.device_id || '闻简') + (o.source === 'ranging' ? '·测距' : (o.samples > 1 ? '·×' + o.samples : '')), x + 9, y + 4);
      });
      /* 候选镜像 */
      (res.candidates || []).forEach(function (c, idx) {
        if (idx === 0 && est && Math.hypot(num(c.x) - num(est.x), num(c.y) - num(est.y)) < 0.8) return;
        var x = X(num(c.x)), y = Y(num(c.y));
        ctx.strokeStyle = '#ff9f43'; ctx.lineWidth = 2; ctx.beginPath(); ctx.moveTo(x - 5, y - 5); ctx.lineTo(x + 5, y + 5); ctx.moveTo(x + 5, y - 5); ctx.lineTo(x - 5, y + 5); ctx.stroke();
      });
      /* 生命探测点（来自扫描 life 数组） */
      st.scans.forEach(function (s) {
        (s.life || []).forEach(function (lp) {
          var x = X(num(lp.x)), y = Y(num(lp.y));
          ctx.strokeStyle = '#c78bff'; ctx.lineWidth = 2; ctx.beginPath(); ctx.moveTo(x, y - 5); ctx.lineTo(x + 5, y); ctx.lineTo(x, y + 5); ctx.lineTo(x - 5, y); ctx.closePath(); ctx.stroke();
        });
      });
      if (!est) return;
      var ex = X(num(est.x)), ey = Y(num(est.y));
      /* 置信圆 */
      var pr = Math.max(2, num(est.radius_m, 3) * sc);
      ctx.strokeStyle = 'rgba(255,110,130,.55)'; ctx.setLineDash([5, 5]); ctx.lineWidth = 1.5;
      ctx.beginPath(); ctx.arc(ex, ey, pr, 0, Math.PI * 2); ctx.stroke(); ctx.setLineDash([]);
      /* 台站→目标连线与方位/距离 */
      (res.stations || []).forEach(function (o) {
        var x = X(num(o.x)), y = Y(num(o.y));
        ctx.strokeStyle = 'rgba(255,210,120,.28)'; ctx.lineWidth = 1; ctx.beginPath(); ctx.moveTo(x, y); ctx.lineTo(ex, ey); ctx.stroke();
        var az = o.azimuth_deg != null ? fix(o.azimuth_deg, 0) + '°' : '';
        var hd = o.horiz_dist_m != null ? fix(o.horiz_dist_m, 1) + 'm' : '';
        if (az || hd) { ctx.fillStyle = 'rgba(255,230,180,.8)'; ctx.font = '10px sans-serif'; ctx.fillText((az + ' ' + hd).trim(), (x + ex) / 2 + 4, (y + ey) / 2 - 3); }
      });
      /* 速度矢量与预测点 */
      var vec = res.vector || {};
      if (vec.available) {
        var pMap = {};
        (vec.predictions || []).forEach(function (p) { pMap[num(p.t_s)] = p; });
        var last = pMap[30] || pMap[10] || pMap[5];
        if (last) {
          var lx = X(num(last.x)), ly = Y(num(last.y));
          ctx.strokeStyle = 'rgba(120,255,170,.8)'; ctx.lineWidth = 2; ctx.setLineDash([6, 4]);
          ctx.beginPath(); ctx.moveTo(ex, ey); ctx.lineTo(lx, ly); ctx.stroke(); ctx.setLineDash([]);
          var axx = lx - ex, ayy = ly - ey, al = Math.hypot(axx, ayy) || 1;
          ctx.fillStyle = 'rgba(120,255,170,.9)'; ctx.beginPath(); ctx.moveTo(lx, ly); ctx.lineTo(lx - axx / al * 10 - ayy / al * 5, ly - ayy / al * 10 + axx / al * 5); ctx.lineTo(lx - axx / al * 10 + ayy / al * 5, ly - ayy / al * 10 - axx / al * 5); ctx.closePath(); ctx.fill();
          (vec.predictions || []).forEach(function (p) {
            var px = X(num(p.x)), py = Y(num(p.y));
            ctx.strokeStyle = 'rgba(120,255,170,.75)'; ctx.beginPath(); ctx.arc(px, py, 3, 0, Math.PI * 2); ctx.stroke();
            ctx.fillStyle = 'rgba(160,255,200,.8)'; ctx.font = '9px sans-serif'; ctx.fillText('+' + p.t_s + 's', px + 4, py - 3);
          });
        }
      }
      /* 目标（闪烁：距离越近越快） */
      var blinkMs = (res.target_signal && res.target_signal.blink_ms) ? num(res.target_signal.blink_ms, 800) : 800;
      var strength = (res.target_signal && res.target_signal.strength) ? num(res.target_signal.strength, 0.5) : 0.5;
      ctx.globalAlpha = 1; ctx.fillStyle = '#ff4d6d'; ctx.beginPath(); ctx.arc(ex, ey, 6 + 3 * strength, 0, Math.PI * 2); ctx.fill();
      ctx.strokeStyle = '#ffd0d8'; ctx.lineWidth = 1.5; ctx.beginPath(); ctx.arc(ex, ey, 10 + 4 * strength, 0, Math.PI * 2); ctx.stroke();
      ctx.fillStyle = '#ffdfe4'; ctx.font = '11px sans-serif'; ctx.fillText('目标', ex + 12, ey - 8);
      st._blinkMs = blinkMs;
    }

    function startBlink() {
      if (radarAnim) clearInterval(radarAnim);
      radarAnim = setInterval(function () {
        if (!document.body.contains(wrap)) { clearInterval(radarAnim); radarAnim = null; return; }
        if (!st.res || !st.res.estimate) return;
        var ctx = cv.getContext('2d'); if (!ctx) return;
        /* 重绘并让目标闪烁：用 alpha 覆盖闪烁圆点 */
        drawRadar();
        var w = st.radarWorld; if (!w) return;
        var est = st.res.estimate;
        var ex = w.X(num(est.x)), ey = w.Y(num(est.y));
        var period = Math.max(250, Math.min(2600, num(st._blinkMs, 800)));
        var now = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
        var phase = (now % period) / period;
        var alpha = 0.25 + 0.75 * Math.abs(Math.sin(phase * Math.PI));
        ctx.save(); ctx.globalAlpha = alpha; ctx.fillStyle = '#ff3858';
        ctx.beginPath(); ctx.arc(ex, ey, 12, 0, Math.PI * 2); ctx.fill(); ctx.restore();
      }, 70);
    }

    function renderResult(r) {
      resBox.innerHTML = '';
      if (!r || r.ok === false) {
        var m = el('div', 'sl-msg sl-err', (r && r.message) || '求解失败');
        resBox.appendChild(m); return;
      }
      function kv(k, v) {
        var row = el('div', 'sl-kv'); row.appendChild(el('div', 'sl-k', k)); row.appendChild(el('div', 'sl-v', v)); resBox.appendChild(row);
      }
      var e = r.estimate || {};
      kv('位置估计', 'x=' + fix(e.x, 2) + ' m, y=' + fix(e.y, 2) + ' m' + (e.lat != null ? (' · GNSS ' + fix(e.lat, 6) + ',' + fix(e.lng, 6)) : ''));
      kv('不确定度', '半径 ' + fix(e.radius_m, 1) + ' m · 置信度 ' + Math.round(num(e.confidence, 0) * 100) + '% · 方法 ' + str(e.method) + (e.ambiguous ? ' · ⚠两站镜像未消歧' : ''));
      kv('目标', str(r.target && r.target.kind) + ' · ' + str(r.target && r.target.id) + (r.target && r.target.auto_selected ? ('（自动选择：' + str(r.target.reason || '') + '）') : ''));
      var fus = r.fusion || {};
      if (fus.used) kv('网格贝叶斯融合', '后验半径 ' + fix(fus.posterior_radius_m, 1) + 'm · 有效粒子 ' + fix(fus.effective_n, 1) + ' · σ ' + fix(fus.sigma_m, 2) + 'm · 步长 ' + fix(fus.grid_step_m, 2) + 'm · ' + (fus.prior_used ? '含运动先验(连续跟踪)' : '无先验') + (fus.multimodal ? ' · ⚠多峰分布' : '') + (fus.candidates && fus.candidates.length ? (' · 候选概率 ' + fus.candidates.map(function (c) { return '(' + fix(c.x, 1) + ',' + fix(c.y, 1) + ')=' + Math.round(num(c.prob, 0) * 100) + '%'; }).join(' ')) : ''));
      var rob = r.robust || {};
      if (rob.groups != null) kv('多采样/稳健', '观测组 ' + str(rob.groups) + ' · 采样 ' + str(rob.samples_total) + ' 次 · 稳健剔除 ' + str(rob.outlier_count || 0) + ' 个' + (rob.ranging_used ? (' · 硬件测距 ' + str(rob.ranging_used) + ' 站') : ''));
      var br = r.barriers || {};
      if (br.count) kv('墙体/障碍', br.applied ? ('已补偿：穿墙 ' + str(br.crossings) + ' 次 · 累计衰减 ' + fix(br.total_loss_db, 1) + 'dB（共 ' + str(br.count) + ' 段墙体）') : ('已设置 ' + str(br.count) + ' 段墙体，本次未穿过'));
      if (r.target_candidates && r.target_candidates.length > 1) kv('候选目标评分', r.target_candidates.map(function (c) { return str(c.kind) + ':' + str(c.id).slice(0, 16) + ' 分' + fix(c.score, 0) + (c.selected ? '★' : ''); }).join(' ; '));
      if (r.target_signal && r.target_signal.rssi_available) kv('目标信号', '最强 RSSI ' + fix(r.target_signal.rssi_best, 1) + ' dBm · 强度 ' + Math.round(num(r.target_signal.strength, 0) * 100) + '% · 闪烁周期 ' + str(r.target_signal.blink_ms) + ' ms');
      (r.stations || []).forEach(function (o) {
        var extra = (o.source === 'ranging') ? ('硬件测距 ' + fix(o.dist_m, 2) + 'm ± ' + fix(o.dist_sigma_m, 2) + 'm') : ('RSSI ' + fix(o.rssi, 1) + (o.samples > 1 ? (' ×' + o.samples + '中值 波动' + fix(o.rssi_std_db, 1) + 'dB') : '') + (o.wall_loss_db ? (' 穿墙+' + fix(o.wall_loss_db, 1) + 'dB') : ''));
        kv('台站 ' + str(o.device_id || o.scan_id).slice(0, 14), (o.excluded ? '【稳健剔除】' : '') + '距目标 ' + fix(o.horiz_dist_m, 1) + 'm · 方位 ' + fix(o.azimuth_deg, 0) + '° · ' + extra + ' · 强度 ' + Math.round(num(o.strength, 0) * 100) + '% · 闪烁 ' + str(o.blink_ms) + 'ms');
      });
      if ((r.track || []).length) kv('连续跟踪', '轨迹点 ' + str(r.track.length) + ' 个（最近 ' + str(r.track.length > 1 ? (r.track.length - 1) : 0) + ' 次历史 + 当前）');
      if (r.candidates && r.candidates.length > 1) {
        kv('候选点', r.candidates.map(function (c, i) { return '#' + (i + 1) + ' (' + fix(c.x, 1) + ',' + fix(c.y, 1) + ') 残差 ' + fix(c.residual_m, 1) + 'm'; }).join(' ; '));
      }
      var v = r.vector || {};
      if (v.available) {
        var pr = (v.predictions || []).map(function (p) { return '+' + p.t_s + 's(' + fix(p.x, 1) + ',' + fix(p.y, 1) + ')'; }).join(' ');
        kv('速度矢量', '速度 ' + fix(v.speed_mps, 2) + ' m/s（' + fix(v.speed_kmh, 1) + ' km/h）· 航向 ' + fix(v.course_deg, 1) + '° · Δt ' + fix(v.dt_s, 1) + 's · 预测 ' + pr);
      } else kv('速度矢量', '暂无（需要间隔≥2 秒两次定位；同一目标第二次求解自动计算）');
      (r.arpa || []).forEach(function (a) {
        kv('ARPA ' + str(a.observer_device).slice(0, 12), 'CPA ' + fix(a.cpa_m, 1) + 'm · TCPA ' + fix(a.tcpa_s, 1) + 's · 风险 ' + str(a.risk) + ' · 方位 ' + fix(a.bearing_deg, 0) + '°');
      });
      var vv = r.vertical || {};
      if (vv.available) kv('垂直高度', '目标 ' + fix(vv.target_alt_m, 1) + 'm · 台站 ' + fix(vv.station_alt_m, 1) + 'm · 高差 ' + fix(vv.vertical_m, 1) + 'm'); else kv('垂直高度', '未提供高度（可由 GNSS 高度/人工填写 target_alt 参与）');
      var ls = r.life_sensors || {};
      if (ls.used) kv('生命探测融合', '已融合 (' + fix(ls.x, 1) + ',' + fix(ls.y, 1) + ') 半径 ' + fix(ls.radius_m, 1) + 'm');
      var fp = r.fingerprint || {};
      if (fp.matched) kv('指纹 kNN', '(' + fix(fp.x, 1) + ',' + fix(fp.y, 1) + ') 半径 ' + fix(fp.radius_m, 1) + 'm');
      var cal = r.calibration || {};
      if (cal.used) kv('锚点自校准', 'n=' + fix(cal.path_n, 2) + ' · tx=' + fix(cal.tx_power, 1) + 'dBm' + (cal.anchor_pairs ? (' · 锚点对 ' + cal.anchor_pairs + ' · RMS ' + fix(cal.anchor_rms_db, 1) + 'dB') : '（目标锚点参数）'));
      var ai = r.ai || {};
      if (ai.used) kv('大模型诊断', (ai.applied ? '已应用修整：' : '仅建议(未应用)：') + str(ai.diagnosis || '').slice(0, 160) + (ai.reasoning ? (' ｜ ' + str(ai.reasoning).slice(0, 160)) : ''));
      else if (ai.error) kv('大模型诊断', '未增强：' + str(ai.error));
      else if (ai.skipped) kv('大模型诊断', '已跳过：' + str(ai.skipped));
      if (r.ai_error) kv('AI 提示', str(r.ai_error).slice(0, 160));
      var hint = el('div', 'sl-msg', '提示：结果由确定性求解器给出（可追溯 estimate_id=' + str(r.estimate_id) + '）；两站镜像未消歧时可增加第三台闻简/移动一步再扫，或补充指纹/生命探测点。');
      resBox.appendChild(hint);
    }

    function applyResult(r) {
      if (!r || !r.ok) return;
      st.res = r; renderResult(r); drawRadar(); startBlink();
    }
    function summarizeResult(r) {
      if (!r || !r.ok) return '';
      var e = r.estimate || {};
      var s1 = '位置 (' + fix(e.x, 2) + ', ' + fix(e.y, 2) + ') 半径 ' + fix(e.radius_m, 1) + 'm 置信度 ' + Math.round(num(e.confidence, 0) * 100) + '% 方法 ' + str(e.method);
      if (r.target && r.target.id) s1 = '目标 ' + str(r.target.kind) + ':' + str(r.target.id) + ' ' + s1;
      if (e.ambiguous) s1 += '（两站镜像未消歧）';
      var f = r.fusion || {};
      if (f.used) s1 += '；贝叶斯后验半径 ' + fix(f.posterior_radius_m, 1) + 'm';
      return s1;
    }
    function doSolve() {
      var payload = { case_id: st.caseId, use_llm: llmCk.checked, include_siblings: true };
      if (tkSel.value) { payload.target_kind = tkSel.value; }
      if (tidInp.value.trim()) { payload.target_id = tidInp.value.trim(); }
      setMsg('正在求解（多台闻简交叉/指纹/锚点/生命探测/GNSS 融合 + 可选大模型诊断）…');
      return postJson('/sigloc/solve', payload).then(function (r) {
        if (r && r.ok) {
          st.res = r;
          renderResult(r);
          drawRadar(); startBlink();
          setMsg('求解完成：' + str(r.estimate && r.estimate.method) + ' · 半径 ' + fix(r.estimate && r.estimate.radius_m, 1) + 'm', 'sl-ok');
          return { ok: true, reply: '定位完成：' + summarizeResult(r) };
        }
        /* 求解失败保留上一次有效结果，仅展示错误信息 */
        renderResult(r);
        setMsg((r && r.message) || '求解失败', 'sl-err');
        return { ok: false, reply: '求解失败：' + ((r && r.message) || '未知错误') };
      }).catch(function (e) { setMsg('求解失败：' + str(e), 'sl-err'); return { ok: false, reply: '求解失败：' + str(e) }; });
    }

    function doNLText(txt, useLlm) {
      txt = String(txt == null ? '' : txt).trim();
      if (!txt) return Promise.resolve({ ok: false, reply: '缺少语义指令文本' });
      setMsg('大模型正在理解语义指令…');
      return postJson('/sigloc/nl', { text: txt, case_id: st.caseId, use_llm: useLlm !== false }).then(function (r) {
        if (!r || r.ok === false) {
          var em = (r && r.message) || '语义定位失败';
          setMsg(em, 'sl-err');
          return { ok: false, reply: em, code: r && r.code };
        }
        var interp = r.interpreted || {};
        var res = r.result;
        if (interp.target_kind) tkSel.value = interp.target_kind;
        if (interp.target_id) tidInp.value = interp.target_id;
        if (res && res.estimate) { applyResult(res); }
        else if (res) { resBox.innerHTML = ''; resBox.appendChild(el('div', 'sl-msg', '语义动作：' + str(interp.action) + ' → ' + str(r.answer || ''))); if (res.count != null) resBox.appendChild(el('div', 'sl-msg', '返回 ' + res.count + ' 条（详见后端 JSON / 刷新列表）')); }
        setMsg('语义理解：' + str(interp.action) + (interp.target_id ? (' · 目标 ' + str(interp.target_kind) + ':' + str(interp.target_id)) : ' · 自动选择目标') + ' → ' + str(r.answer || ''), 'sl-ok');
        var reply = str(r.answer || '') + (res && res.estimate ? (' ' + summarizeResult(res)) : '');
        return { ok: true, reply: reply };
      }).catch(function (e) { setMsg('语义定位失败：' + str(e), 'sl-err'); return { ok: false, reply: '语义定位失败：' + str(e) }; });
    }
    function doNL() {
      var txt = nlInp.value.trim();
      if (!txt) { toastSafe('请输入自然语言指令'); return; }
      doNLText(txt, llmCk.checked);
    }
    activePanel = {
      caseId: st.caseId, st: st,
      doSolve: doSolve,
      doNLText: doNLText,
      applyResult: applyResult
    };

    function doLatest() {
      setMsg('加载历史估计…');
      getJson('/sigloc/estimates?case_id=' + encodeURIComponent(st.caseId) + '&limit=10').then(function (r) {
        resBox.innerHTML = '';
        resBox.appendChild(el('div', 'sl-sec-h', '历史定位估计（' + str(r.count || 0) + '）'));
        (r.estimates || []).forEach(function (e) {
          var d = el('div', 'sl-item');
          d.appendChild(el('div', '', str(e.created_at).slice(5, 16) + ' · ' + str(e.target_kind) + ':' + str(e.target_id).slice(0, 18) + ' · (' + fix(e.x, 1) + ',' + fix(e.y, 1) + ') r=' + fix(e.radius_m, 1) + 'm · 速度 ' + fix(e.speed_mps, 2) + 'm/s · ' + str(e.method)));
          resBox.appendChild(d);
        });
        if (!(r.estimates || []).length) resBox.appendChild(el('div', 'sl-msg', '暂无历史估计'));
        setMsg('已加载历史估计', 'sl-ok');
      }).catch(function (e) { setMsg('加载失败：' + str(e), 'sl-err'); });
    }

    function doExport() {
      setMsg('正在汇总定位轨迹报告…');
      getJson('/sigloc/estimates?case_id=' + encodeURIComponent(st.caseId) + '&limit=50').then(function (hist) {
        var report = {
          tool: 'sigloc_track_report', version: 2, exported_at: new Date().toISOString(),
          case_id: st.caseId, current_result: st.res || null,
          estimates: (hist && hist.estimates) || [],
          barriers: st.barriers || [], anchors: st.anchors || [],
          note: '定位结果为 RSSI/测距/指纹/生命探测/GNSS/贝叶斯融合估计与置信半径，不构成测量鉴定结论；须现场人工核实。'
        };
        var txt = JSON.stringify(report, null, 2);
        try {
          var blob = new Blob([txt], { type: 'application/json;charset=utf-8' });
          var url = URL.createObjectURL(blob);
          var a = document.createElement('a');
          var safeCase = String(st.caseId).replace(/[^A-Za-z0-9_\-]/g, '_');
          a.href = url; a.download = 'sigloc_track_' + safeCase + '_' + Date.now() + '.json';
          document.body.appendChild(a); a.click(); document.body.removeChild(a);
          setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e) {} }, 1500);
          setMsg('定位轨迹报告已导出（JSON，含当前结果、历史估计、墙体与锚点）', 'sl-ok');
        } catch (e) {
          setMsg('导出失败：' + str(e), 'sl-err');
        }
      }).catch(function (e) { setMsg('导出失败：' + str(e), 'sl-err'); });
    }
    bScan.onclick = fetchAll;
    bSolve.onclick = doSolve;
    bLatest.onclick = doLatest;
    bNl.onclick = doNL;
    bExport.onclick = doExport;
    nlInp.addEventListener('keydown', function (ev) { if (ev.key === 'Enter' && !ev.isComposing) { ev.preventDefault(); doNL(); } });
    fetchAll();
  }

  function solveCurrent() {
    if (!activePanel) return Promise.resolve({ ok: false, reply: '请先打开案件详情中的「应急信号定位」面板。' });
    return activePanel.doSolve();
  }
  /* 全双工语音/文字直达：优先大模型语义指令解析（/sigloc/nl），失败/模型不可用时回退确定性求解 */
  function voiceSolve(text) {
    if (!activePanel) return Promise.resolve({ ok: false, reply: '请先打开案件详情中的「应急信号定位」面板。' });
    var txt = String(text == null ? '' : text).trim() || '用当前采集定位目标信号位置';
    return activePanel.doNLText(txt, true).then(function (r) {
      if (r && r.ok) return r;
      return activePanel.doSolve().then(function (r2) {
        if (r2 && r2.ok) {
          return { ok: true, reply: '语义解析不可用（' + str(r && r.reply || '') + '），已用确定性求解：' + str(r2.reply || '') };
        }
        return r2 || r;
      });
    });
  }
  window.XzSigLoc = {
    attachCaseDetail: attachCaseDetail,
    solveCurrent: solveCurrent,
    voiceSolve: voiceSolve,
    askNL: function (text) {
      if (!activePanel) return Promise.resolve({ ok: false, reply: '请先打开案件详情中的「应急信号定位」面板。' });
      return activePanel.doNLText(text, true);
    }
  };
})();
