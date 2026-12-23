/* 创新功能① 卷宗 → 3D 现场 AI 自动还原（前端面板注入）
 * 在现有 #s3DynPanel 内动态插入：描述/指令输入框、三个动作按钮、摘要与分支信息条、
 * 事件时间轴。调用后端动作 scene.reenact.generate，并用 window.__XZScene3D.semantic.dyn
 * 播放返回脚本。所有 UI 元素与样式由本文件注入，不修改 index.html / scene3d.js。
 */
(function () {
  'use strict';

  var TYPE_CN = { strike: '击打', collision: '碰撞', blood: '血迹', drop: '掉落', trace: '痕迹' };
  var TYPE_COLOR = { strike: '#ffd23e', collision: '#ff7a3c', blood: '#ff4d6a', drop: '#42c6ff', trace: '#6ee7a8' };

  var busy = false;
  var lastSig = null;
  var lastError = '';
  var lastResult = null;
  var syncTimer = null;
  var bootTries = 0;

  var box = null;
  var promptEl = null;
  var btnGen = null;
  var btnRefine = null;
  var btnBranch = null;
  var statusEl = null;
  var infoEl = null;
  var tlEl = null;

  function $(id) { return document.getElementById(id); }

  function getX3() {
    try { return window.__XZScene3D || null; } catch (e) { return null; }
  }

  function readState() {
    var x = getX3();
    if (!x || !x.innov || typeof x.innov.state !== 'function') return null;
    try { return x.innov.state(); } catch (e) { return null; }
  }

  function currentScript() {
    var st = readState();
    if (st && st.dyn && st.dyn.script && typeof st.dyn.script === 'object') return st.dyn.script;
    return null;
  }

  function scriptFromTextarea() {
    var ta = $('s3DynScript');
    if (!ta || !ta.value || !String(ta.value).trim()) return null;
    try {
      var o = JSON.parse(ta.value);
      return (o && typeof o === 'object') ? o : null;
    } catch (e) { return null; }
  }

  function hasBridge() {
    try { return (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function'); }
    catch (e) { return false; }
  }

  function setStatus(text, kind) {
    if (!statusEl) return;
    statusEl.textContent = text ? String(text) : '';
    statusEl.className = 'ir-status' + (kind ? ' ' + kind : '');
  }

  function setBusy(on) {
    busy = !!on;
    if (btnGen) btnGen.disabled = busy;
    if (btnRefine) btnRefine.disabled = busy;
    if (btnBranch) btnBranch.disabled = busy;
    if (box) box.setAttribute('aria-busy', busy ? 'true' : 'false');
  }

  function typeLabel(t) {
    return TYPE_CN[t] || t || '事件';
  }

  function injectStyle() {
    if ($('innoReenactStyle')) return;
    var css = [
      '#innoRaBox{display:flex;flex-direction:column;gap:6px;padding:8px;border-radius:11px;border:1px solid rgba(124,92,255,.30);background:rgba(12,17,31,.46);font-size:11px;color:#dfe7f5}',
      '#innoRaBox .ir-row{display:flex;gap:7px;align-items:center}',
      '#innoRaBox input#innoRaPrompt{width:100%;box-sizing:border-box;height:28px;border-radius:7px;border:1px solid rgba(255,255,255,.18);background:rgba(255,255,255,.08);color:#e6ecf8;font-size:11px;padding:0 8px;font-family:inherit;outline:none}',
      '#innoRaBox input#innoRaPrompt::placeholder{color:#7d8aa3}',
      '#innoRaBox input#innoRaPrompt:focus{border-color:rgba(124,92,255,.62);box-shadow:0 0 0 2px rgba(124,92,255,.16)}',
      '#innoRaBox .ir-actions .plan-btn{font-size:10.5px;padding:0 4px;white-space:nowrap}',
      '#innoRaBox .ir-actions .plan-btn:disabled{opacity:.55;cursor:default;filter:none}',
      '#innoRaBox .ir-status{font-size:10.5px;line-height:1.55;color:#9fb0cc;min-height:14px;white-space:pre-wrap;word-break:break-word}',
      '#innoRaBox .ir-status.err{color:#ff8aa5}',
      '#innoRaBox .ir-status.ok{color:#8ee6b4}',
      '#innoRaSummary{display:none;flex-direction:column;gap:4px;padding:6px 7px;border-radius:8px;background:rgba(255,255,255,.06);border:1px solid rgba(255,255,255,.10);font-size:10.5px;color:#d7e1f2;line-height:1.5;word-break:break-word}',
      '#innoRaSummary.show{display:flex}',
      '#innoRaSummary .ir-suminfo{color:#f0f4ff}',
      '#innoRaSummary .ir-instinfo{color:#9fb0cc}',
      '#innoRaSummary .ir-branch{padding:4px 6px;border-radius:6px;background:rgba(255,210,62,.12);border:1px solid rgba(255,210,62,.35);color:#ffe28a}',
      '#innoRaSummary .ir-branch .ir-bname{font-weight:600;color:#ffd23e;display:block}',
      '#innoRaSummary .ir-branch .ir-compare{display:block;margin-top:2px;font-size:10px;color:#ffe9a8}',
      '#innoRaSummary .ir-prov{display:flex;flex-direction:column;gap:2px;max-height:92px;overflow:auto;color:#9fb0cc}',
      '#innoRaSummary .ir-prov .ir-prov-title{color:#b9c6dc}',
      '#innoRaTimeline{display:none;flex-direction:column;gap:3px;max-height:128px;overflow:auto}',
      '#innoRaTimeline.show{display:flex}',
      '#innoRaTimeline .ir-tl-title{font-size:10px;color:#9fb0cc;margin-bottom:1px}',
      '#innoRaTimeline .ir-ev{display:flex;align-items:center;gap:6px;font-size:10.5px;color:#e6ecf8;padding:3px 6px;border-radius:6px;background:rgba(255,255,255,.06);border:1px solid rgba(255,255,255,.08);cursor:pointer;line-height:1.4}',
      '#innoRaTimeline .ir-ev:hover{background:rgba(124,92,255,.20);border-color:rgba(124,92,255,.52)}',
      '#innoRaTimeline .ir-ev .ir-dot{width:7px;height:7px;border-radius:50%;flex:none}',
      '#innoRaTimeline .ir-ev .ir-t{color:#9fd8ff;white-space:nowrap;flex:none;font-variant-numeric:tabular-nums}',
      '#innoRaTimeline .ir-ev .ir-l{min-width:0;word-break:break-word}'
    ].join('\n');
    var st = document.createElement('style');
    st.id = 'innoReenactStyle';
    st.type = 'text/css';
    st.appendChild(document.createTextNode(css));
    (document.head || document.documentElement || document.body).appendChild(st);
  }

  function buildUI(panel) {
    box = document.createElement('div');
    box.id = 'innoRaBox';

    var row1 = document.createElement('div');
    row1.className = 'ir-row';
    promptEl = document.createElement('input');
    promptEl.id = 'innoRaPrompt';
    promptEl.type = 'text';
    promptEl.autocomplete = 'off';
    promptEl.placeholder = '描述案发经过 / 修改指令 / 假设分支（如：嫌疑人从后门进入后摔倒）……';
    promptEl.title = '输入案发经过描述、修改指令或假设分支；回车等同「AI 自动还原」';
    row1.appendChild(promptEl);

    var row2 = document.createElement('div');
    row2.className = 'tp-actions ir-actions';

    btnGen = document.createElement('button');
    btnGen.id = 'innoRaGen';
    btnGen.type = 'button';
    btnGen.className = 'plan-btn primary';
    btnGen.textContent = 'AI 自动还原';
    btnGen.title = '从卷宗与现场标注自动生成动态还原脚本并播放';

    btnRefine = document.createElement('button');
    btnRefine.id = 'innoRaRefine';
    btnRefine.type = 'button';
    btnRefine.className = 'plan-btn';
    btnRefine.textContent = '对话改脚本';
    btnRefine.title = '把输入当作修改指令，在现有脚本基础上修改';

    btnBranch = document.createElement('button');
    btnBranch.id = 'innoRaBranch';
    btnBranch.type = 'button';
    btnBranch.className = 'plan-btn';
    btnBranch.textContent = '假设分支';
    btnBranch.title = '把输入当作假设，生成与主干对比的假设推演分支';

    row2.appendChild(btnGen);
    row2.appendChild(btnRefine);
    row2.appendChild(btnBranch);

    statusEl = document.createElement('div');
    statusEl.id = 'innoRaStatus';
    statusEl.className = 'ir-status';

    infoEl = document.createElement('div');
    infoEl.id = 'innoRaSummary';
    infoEl.className = '';

    tlEl = document.createElement('div');
    tlEl.id = 'innoRaTimeline';
    tlEl.className = '';

    box.appendChild(row1);
    box.appendChild(row2);
    box.appendChild(statusEl);
    box.appendChild(infoEl);
    box.appendChild(tlEl);

    panel.appendChild(box);
  }

  function clearEl(node) {
    if (!node) return;
    while (node.firstChild) node.removeChild(node.firstChild);
  }

  function renderSummary() {
    if (!infoEl) return;
    clearEl(infoEl);
    var sc = currentScript();
    if (!sc) { infoEl.className = ''; return; }
    infoEl.className = 'show';

    var sum = sc.summary ? String(sc.summary) : '';
    if (sum) {
      var d = document.createElement('div');
      d.className = 'ir-suminfo';
      d.textContent = '摘要：' + sum;
      infoEl.appendChild(d);
    }
    if (sc.instruction) {
      var di = document.createElement('div');
      di.className = 'ir-instinfo';
      di.textContent = '指令：' + String(sc.instruction);
      infoEl.appendChild(di);
    }
    if (sc.branch && typeof sc.branch === 'object' && (sc.branch.name || sc.branch.hypothesis)) {
      var b = document.createElement('div');
      b.className = 'ir-branch';
      var bn = document.createElement('span');
      bn.className = 'ir-bname';
      var bname = sc.branch.name ? String(sc.branch.name) : '假设分支';
      var bhyp = sc.branch.hypothesis ? String(sc.branch.hypothesis) : '';
      bn.textContent = '假设分支：' + bname + (bhyp ? '（' + bhyp + '）' : '');
      b.appendChild(bn);
      var cmp = document.createElement('span');
      cmp.className = 'ir-compare';
      cmp.textContent = '与主干对比：当前为假设推演结果，可重新生成或载入主干脚本对照';
      b.appendChild(cmp);
      infoEl.appendChild(b);
    }
    var prov = sc.provenance;
    if (prov && prov.length) {
      var pd = document.createElement('div');
      pd.className = 'ir-prov';
      var title = document.createElement('div');
      title.className = 'ir-prov-title';
      title.textContent = '推演依据：';
      pd.appendChild(title);
      for (var i = 0; i < prov.length && i < 8; i++) {
        var li = document.createElement('div');
        li.textContent = '· ' + String(prov[i]);
        pd.appendChild(li);
      }
      infoEl.appendChild(pd);
    }
  }

  function seekTo(t) {
    var sl = $('s3DynTime');
    if (!sl) return;
    var max = parseFloat(sl.max);
    var v = Number(t);
    if (!isFinite(v)) v = 0;
    if (!isFinite(max) || max <= 0) max = v;
    v = Math.max(0, Math.min(max, v));
    sl.value = String(Math.round(v * 10) / 10);
    try {
      if (typeof Event === 'function') {
        sl.dispatchEvent(new Event('input', { bubbles: false }));
      } else if (typeof sl.oninput === 'function') {
        sl.oninput({ target: sl });
      }
    } catch (e) {
      try { if (typeof sl.oninput === 'function') sl.oninput({ target: sl }); } catch (e2) {}
    }
  }

  function renderTimeline() {
    if (!tlEl) return;
    clearEl(tlEl);
    var sc = currentScript();
    var evs = (sc && Array.isArray(sc.events)) ? sc.events.slice() : [];
    if (!evs.length) { tlEl.className = ''; return; }
    evs.sort(function (a, b) {
      return (Number(a && a.t) || 0) - (Number(b && b.t) || 0);
    });
    tlEl.className = 'show';
    var title = document.createElement('div');
    title.className = 'ir-tl-title';
    title.textContent = '事件时间轴（点击跳转到对应时刻）';
    tlEl.appendChild(title);
    evs.forEach(function (e) {
      e = e || {};
      var t = Number(e.t) || 0;
      var type = String(e.type || 'trace');
      var row = document.createElement('div');
      row.className = 'ir-ev';
      row.title = '点击将时间轴跳到 ' + t.toFixed(1) + ' 秒';
      var dot = document.createElement('span');
      dot.className = 'ir-dot';
      dot.style.background = TYPE_COLOR[type] || '#9fb0cc';
      var tt = document.createElement('span');
      tt.className = 'ir-t';
      tt.textContent = t.toFixed(1) + '秒';
      var label = document.createElement('span');
      label.className = 'ir-l';
      label.textContent = '· ' + typeLabel(type) + (e.label ? ' · ' + String(e.label) : '');
      row.appendChild(dot);
      row.appendChild(tt);
      row.appendChild(label);
      row.addEventListener('click', function () { seekTo(t); });
      tlEl.appendChild(row);
    });
  }

  function scriptSig(sc) {
    if (!sc) return '';
    try {
      return [String(sc.summary || ''), String(sc.duration || ''), String(sc.instruction || ''),
        sc.actors ? sc.actors.length : 0, JSON.stringify(sc.branch || null),
        JSON.stringify(sc.events || [])].join('|');
    } catch (e) { return ''; }
  }

  function syncFromState() {
    var sc = currentScript();
    var sig = scriptSig(sc);
    if (sig !== lastSig) {
      lastSig = sig;
      renderSummary();
      renderTimeline();
    }
  }

  async function runGenerate(mode, instruction) {
    if (busy) return { ok: false, message: '正在推演中，请稍候' };
    if (!hasBridge()) {
      lastError = '消息桥不可用';
      setStatus('消息桥不可用：无法调用后端生成脚本', 'err');
      return { ok: false, message: lastError };
    }
    var st = readState();
    var cid = (st && st.caseId) ? String(st.caseId) : '';
    if (!cid) {
      lastError = '请先选择案件';
      setStatus('请先在 3D 页面选择案件，再使用 AI 自动还原', 'err');
      return { ok: false, message: lastError };
    }
    if (instruction === undefined || instruction === null) {
      instruction = promptEl ? String(promptEl.value || '') : '';
    }
    instruction = String(instruction).trim();
    if (instruction.length > 2000) instruction = instruction.slice(0, 2000);

    if (mode === 'refine' && !instruction) {
      lastError = '请输入修改指令';
      setStatus('请先在输入框填写修改指令（例如：让嫌疑人走得更快 / 增加血迹事件）', 'err');
      return { ok: false, message: lastError };
    }
    var baseScript = currentScript() || scriptFromTextarea();
    if (mode === 'refine' && !baseScript) {
      lastError = '当前没有可修改的脚本';
      setStatus('当前没有可修改的脚本：请先点击「AI 自动还原」或载入脚本', 'err');
      return { ok: false, message: lastError };
    }
    if (mode === 'branch' && !instruction) {
      instruction = '嫌疑人沿另一条路线进入现场，实施行为后从相反方向离开';
    }

    var payload = { case_id: cid, mode: mode };
    if (instruction) payload.instruction = instruction;
    if ((mode === 'refine' || mode === 'branch') && baseScript) payload.base_script = baseScript;
    if (mode === 'branch') payload.branch = { name: '假设分支', hypothesis: instruction };

    setBusy(true);
    setStatus('AI 推演中…', '');

    try {
      var raw;
      try {
        raw = await bridge.call('action', 'scene.reenact.generate', JSON.stringify(payload));
      } catch (e) {
        var em = (e && e.message) ? e.message : String(e || '请求失败');
        lastError = em;
        setStatus('调用后端失败：' + em, 'err');
        return { ok: false, message: em };
      }
      var res = raw;
      if (typeof raw === 'string') {
        try { res = raw ? JSON.parse(raw) : null; } catch (e2) { res = null; }
      }
      if (!res || typeof res !== 'object') {
        lastError = '后端返回内容无法解析';
        setStatus('后端返回内容无法解析', 'err');
        return { ok: false, message: lastError };
      }
      if (!res.ok) {
        lastError = res.message ? String(res.message) : '生成失败';
        setStatus('生成失败：' + lastError, 'err');
        return res;
      }
      var script = res.script;
      if (!script || typeof script !== 'object') {
        lastError = '后端未返回有效脚本';
        setStatus('后端未返回有效脚本', 'err');
        return { ok: false, message: lastError };
      }
      if (instruction) {
        try { script.instruction = instruction; } catch (e3) {}
      }
      var x = getX3();
      if (!x || !x.semantic || !x.semantic.dyn || typeof x.semantic.dyn.set !== 'function') {
        lastError = '3D 场景模块未就绪';
        lastResult = res;
        setStatus('3D 场景模块未就绪，无法播放脚本', 'err');
        return res;
      }
      var layer = $('scene3dLayer');
      if (typeof x.open === 'function' && (!layer || !layer.classList.contains('show'))) {
        try { x.open(); } catch (e4) {}
      }
      var setOk = false;
      try { setOk = !!x.semantic.dyn.set(script, true); } catch (e5) { setOk = false; }
      if (!setOk) {
        lastError = '脚本格式无效';
        setStatus('脚本格式无效，无法载入 3D 动态还原', 'err');
        return { ok: false, message: lastError };
      }

      lastResult = res;
      lastError = '';
      lastSig = null;
      syncFromState();

      var lines = [];
      var line = res.message ? String(res.message) : '';
      if (!res.ai_used && line.indexOf('本地规则') < 0) {
        line = '未配置 DeepSeek，已用本地规则生成';
      }
      if (!line) line = res.ai_used ? 'AI 推演完成，已开始播放' : '未配置 DeepSeek，已用本地规则生成';
      lines.push(line);
      var st2 = readState();
      if (!(st2 && st2.hasModel)) {
        lines.push('该案件暂无3D模型，脚本已生成但需加载现场模型后可视化');
      }
      setStatus(lines.join('\n'), res.ai_used ? 'ok' : '');
      return res;
    } finally {
      setBusy(false);
    }
  }

  function generate(mode, instruction) {
    var m = String(mode || 'generate');
    if (m !== 'generate' && m !== 'refine' && m !== 'branch') m = 'generate';
    if (instruction !== undefined && instruction !== null && typeof instruction !== 'string') {
      instruction = String(instruction);
    }
    return runGenerate(m, instruction).catch(function (err) {
      var msg = (err && err.message) ? err.message : String(err || '未知错误');
      lastError = msg;
      setBusy(false);
      setStatus('推演失败：' + msg, 'err');
      return { ok: false, message: msg };
    });
  }

  function state() {
    var sc = currentScript();
    var st = readState();
    var evs = [];
    if (sc && Array.isArray(sc.events)) {
      evs = sc.events.map(function (e) {
        e = e || {};
        return {
          t: Number(e.t) || 0,
          type: String(e.type || 'trace'),
          label: String(e.label || ''),
          pos: (e.pos && e.pos.length >= 2) ? [Number(e.pos[0]) || 0, Number(e.pos[1]) || 0] : null
        };
      }).sort(function (a, b) { return a.t - b.t; });
    }
    return {
      installed: !!box,
      busy: busy,
      caseId: (st && st.caseId) ? String(st.caseId) : '',
      hasModel: !!(st && st.hasModel),
      hasScript: !!sc,
      scriptSummary: sc ? String(sc.summary || '') : '',
      scriptInstruction: sc ? String(sc.instruction || '') : '',
      branch: (sc && sc.branch && typeof sc.branch === 'object')
        ? { name: String(sc.branch.name || ''), hypothesis: String(sc.branch.hypothesis || '') }
        : null,
      provenance: (sc && Array.isArray(sc.provenance)) ? sc.provenance.slice(0, 8).map(String) : [],
      events: evs,
      promptValue: promptEl ? String(promptEl.value || '') : '',
      buttons: { generate: !!btnGen, refine: !!btnRefine, branch: !!btnBranch },
      lastStatus: statusEl ? String(statusEl.textContent || '') : '',
      lastError: lastError || '',
      lastResult: lastResult ? {
        ok: !!lastResult.ok,
        ai_used: !!lastResult.ai_used,
        summary: String(lastResult.summary || ''),
        message: String(lastResult.message || '')
      } : null
    };
  }

  function runSelfTest() {
    var panel = $('s3DynPanel');
    var hasPrompt = !!$('innoRaPrompt');
    var hasButtons = !!(btnGen && btnRefine && btnBranch && btnGen.disabled === false);
    return {
      ok: !!(panel && hasPrompt && btnGen && btnRefine && btnBranch),
      hasPanel: !!panel,
      hasPrompt: hasPrompt,
      hasButtons: !!(btnGen && btnRefine && btnBranch),
      buttonsEnabled: hasButtons,
      hasStyle: !!$('innoReenactStyle'),
      hasBridge: hasBridge(),
      hasScene3D: !!getX3(),
      state: state()
    };
  }

  function bindEvents() {
    btnGen.addEventListener('click', function () {
      if (busy) return;
      generate('generate', promptEl ? promptEl.value : '');
    });
    btnRefine.addEventListener('click', function () {
      if (busy) return;
      generate('refine', promptEl ? promptEl.value : '');
    });
    btnBranch.addEventListener('click', function () {
      if (busy) return;
      generate('branch', promptEl ? promptEl.value : '');
    });
    promptEl.addEventListener('keydown', function (ev) {
      if (!ev) return;
      if (ev.key === 'Enter' && !ev.shiftKey) {
        ev.preventDefault();
        if (busy) return;
        if (ev.ctrlKey || ev.metaKey) generate('refine', promptEl.value);
        else if (ev.altKey) generate('branch', promptEl.value);
        else generate('generate', promptEl.value);
      }
    });
  }

  function boot() {
    if (box && document.body && document.body.contains(box)) return true;
    var panel = $('s3DynPanel');
    if (!panel) return false;
    if ($('innoRaBox')) {
      // 已由其它实例注入：接管引用
      box = $('innoRaBox');
      promptEl = $('innoRaPrompt');
      btnGen = $('innoRaGen');
      btnRefine = $('innoRaRefine');
      btnBranch = $('innoRaBranch');
      statusEl = $('innoRaStatus');
      infoEl = $('innoRaSummary');
      tlEl = $('innoRaTimeline');
    } else {
      injectStyle();
      buildUI(panel);
      bindEvents();
    }
    if (syncTimer) clearInterval(syncTimer);
    syncTimer = setInterval(syncFromState, 800);
    syncFromState();
    return true;
  }

  function install() {
    window.XzInnovReenact = {
      __installed: true,
      generate: function (mode, instruction) { return generate(mode, instruction); },
      state: state,
      runSelfTest: runSelfTest,
      refresh: function () { lastSig = null; syncFromState(); return state(); },
      _seek: function (t) { seekTo(t); }
    };
  }

  function tryBoot() {
    if (boot()) {
      install();
      return;
    }
    if (bootTries < 40) {
      bootTries++;
      setTimeout(tryBoot, 150);
    } else if (!window.XzInnovReenact) {
      install();
    }
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', tryBoot);
  } else {
    tryBoot();
  }
})();
