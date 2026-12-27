/* innov_equip.js - 犀照「警用装备智能中枢」：全类别装备登记/遥测/指令、语义调度、蜂群任务、健康巡检、装备联动
 * 挂载：案件详情 → window.XzEquip.attachCaseDetail(box, caseId)
 * 后端：/equip/catalog | /equip/register | /equip/list | /equip/status | /equip/command | /equip/health |
 *       /equip/mission | /equip/missions | /equip/nl | /equip/seed_demo | /equip/linkage | /equip/events
 * 真实设备通过 HTTP 直连(endpoint) 或离线指令队列(GET /equip/commands + POST /equip/ack) 接入；
 * 演示虚拟设备明确标注 sim/simulated，不代表真实硬件。所有用户/设备文本用 textContent 渲染。 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : {};
  if (G.XzEquip && G.XzEquip.attachCaseDetail) return;
  var STYLE_ID = 'xzEquipStyle';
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
  function fix(v, n) { var x = num(v, 0); return x.toFixed(n == null ? 1 : n); }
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
  function toastSafe(msg) { try { if (typeof toast === 'function') toast(msg); } catch (e) {} }

  function injectStyle() {
    if (injected && document.getElementById(STYLE_ID)) return;
    injected = true;
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.eq-panel{background:rgba(8,14,28,.72);border:1px solid rgba(80,160,255,.28);border-radius:12px;padding:12px;color:#e6eefb;font-size:13px}',
      '.eq-head{display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap;margin-bottom:8px}',
      '.eq-title b{font-size:15px;color:#fff}.eq-sub{display:block;font-size:11px;color:#9fb4d6;margin-top:2px}',
      '.eq-actions{display:flex;gap:6px;flex-wrap:wrap}',
      '.eq-btn{background:#12233f;color:#dbe9ff;border:1px solid rgba(90,160,240,.5);border-radius:7px;padding:5px 10px;cursor:pointer;font-size:12px}',
      '.eq-btn:hover{background:#1a3358}.eq-btn.primary{background:#1c5fd0;border-color:#4f9bff;color:#fff}.eq-btn.violet{background:#4b2a9c;border-color:#8f6cff;color:#fff}',
      '.eq-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center;margin:6px 0}',
      '.eq-inp{background:#0b1526;color:#eaf2ff;border:1px solid rgba(90,140,210,.45);border-radius:6px;padding:4px 7px;font-size:12px;min-width:0}',
      '.eq-inp.s{width:70px}.eq-inp.m{width:130px}.eq-inp.l{flex:1 1 280px}',
      '.eq-grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(270px,1fr));gap:8px;margin-top:8px}',
      '.eq-card{background:rgba(4,10,22,.72);border:1px solid rgba(70,120,190,.3);border-radius:9px;padding:8px}',
      '.eq-card .nm{font-weight:700;color:#eaf4ff;font-size:13px}.eq-card .kv{font-size:11px;color:#9fb4d6;margin-top:2px;word-break:break-all}',
      '.eq-dot{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:5px}.eq-dot.on{background:#39d98a}.eq-dot.off{background:#7d8899}',
      '.eq-tag{display:inline-block;border-radius:999px;padding:1px 7px;font-size:10px;margin-right:4px;background:#0e2440;color:#9fd0ff;border:1px solid #3572b8}',
      '.eq-tag.sim{background:#3a2a08;color:#ffd27f;border-color:#b98a35}.eq-tag.real{background:#0d2c1d;color:#9df0be;border-color:#2e9b62}',
      '.eq-acts{display:flex;gap:5px;flex-wrap:wrap;margin-top:6px}.eq-acts button{background:#102a4a;color:#cfe6ff;border:1px solid rgba(80,150,240,.4);border-radius:6px;padding:3px 7px;font-size:11px;cursor:pointer}',
      '.eq-acts button:hover{background:#183e6b}.eq-acts button.rm{background:#47101a;border-color:#c23b57;color:#ffb3c0}',
      '.eq-msg{font-size:12px;color:#9fb4d6;margin-top:4px}.eq-err{color:#ff9fb0}.eq-ok{color:#9df0be}',
      '.eq-plan{margin-top:6px;border-top:1px dashed rgba(90,140,210,.3);padding-top:6px}',
      '.eq-step{border-bottom:1px dashed rgba(90,130,180,.22);padding:4px 0;font-size:12px;color:#cfe0f5}',
      '.eq-fold{margin-top:6px}.eq-fold>summary{cursor:pointer;color:#a9c6ea;font-size:12px}',
      '.eq-cat{font-size:11px;color:#b9cbe5;line-height:17px;border-bottom:1px dashed rgba(90,130,180,.18);padding:3px 0}',
      '.eq-answer{margin-top:8px;padding:8px;border-radius:8px;background:rgba(28,95,208,.16);border:1px solid rgba(79,155,255,.35);color:#e8f2ff;font-size:12px;line-height:18px}'
    ].join('\n');
    document.head.appendChild(s);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return;
    injectStyle();
    var old = box.querySelector('.eq-panel[data-eq-case]');
    if (old && old.getAttribute('data-eq-case') === String(caseId)) return;
    if (old && old.parentNode) old.parentNode.removeChild(old);
    var st = { caseId: String(caseId), catalog: [], devices: [], lastResult: null, health: null, missions: [] };
    var wrap = el('div', 'eq-panel');
    wrap.setAttribute('data-eq-case', String(caseId));

    var head = el('div', 'eq-head');
    var tt = el('div', 'eq-title');
    tt.appendChild(el('b', '', '警用装备智能中枢（全类别装备 · 语义调度 · 蜂群任务 · 装备联动）'));
    tt.appendChild(el('span', 'eq-sub', '无人机/机器狗/无人船 · 执法记录仪 · 布控球 · 生命探测/热成像 · AR眼镜 · 电子脚环 · PDT对讲 · 警车/指挥车 · 检测/取证/基站/PDA/网关'));
    head.appendChild(tt);
    var act = el('div', 'eq-actions');
    var bRefresh = el('button', 'eq-btn', '刷新装备'); bRefresh.type = 'button';
    var bHealth = el('button', 'eq-btn', '健康巡检'); bHealth.type = 'button';
    var bSeed = el('button', 'eq-btn', '登记演示设备'); bSeed.type = 'button';
    var bCat = el('button', 'eq-btn', '装备目录'); bCat.type = 'button';
    [bRefresh, bHealth, bSeed, bCat].forEach(function (b) { act.appendChild(b); });
    head.appendChild(act);
    wrap.appendChild(head);

    /* 语义调度 */
    var nlRow = el('div', 'eq-row');
    var nlInp = el('input', 'eq-inp l');
    nlInp.placeholder = '一句话调度装备，如：无人机起飞去东侧热成像搜索，布控球抓拍，执法记录仪录像，发现生命点联动信号定位';
    var bNl = el('button', 'eq-btn violet', '语义调度'); bNl.type = 'button';
    nlRow.appendChild(nlInp); nlRow.appendChild(bNl);
    wrap.appendChild(nlRow);

    /* 规则蜂群任务 */
    var misRow = el('div', 'eq-row');
    misRow.appendChild(el('span', 'eq-msg', '蜂群任务：'));
    [['search_rescue', '搜救搜索'], ['search_suspect', '搜捕嫌疑人'], ['surveil', '监控布控'], ['patrol', '立体巡逻'], ['forensics', '现场取证'], ['case_full', '刑侦全流程装备协同']].forEach(function (g) {
      var b = el('button', 'eq-btn', g[1]); b.type = 'button';
      b.onclick = function () { runMission(g[0]); };
      misRow.appendChild(b);
    });
    wrap.appendChild(misRow);

    var msg = el('div', 'eq-msg', '正在加载装备…');
    wrap.appendChild(msg);
    var resultBox = el('div');
    wrap.appendChild(resultBox);

    /* 登记表单 */
    var regFold = el('details', 'eq-fold');
    regFold.appendChild(el('summary', '', '接入/登记装备（真实设备可用 HTTP 直连或队列网关；sim 为虚拟演示）'));
    var regRow = el('div', 'eq-row');
    var catSel = el('select', 'eq-inp m');
    var nameInp = el('input', 'eq-inp m'); nameInp.placeholder = '装备名称';
    var idInp = el('input', 'eq-inp m'); idInp.placeholder = '设备ID（可空）';
    var protoSel = el('select', 'eq-inp s');
    [['sim', 'sim虚拟'], ['http', 'http直连'], ['https', 'https直连'], ['tcp', 'tcp行协议'], ['queue', 'queue队列'], ['rtsp', 'rtsp'], ['gb28181', 'gb28181'], ['onvif', 'onvif'], ['sdk', 'sdk'], ['ble', 'ble'], ['usb', 'usb'], ['wifi', 'wifi']].forEach(function (p) {
      var o = document.createElement('option'); o.value = p[0]; o.textContent = p[1]; protoSel.appendChild(o);
    });
    var epInp = el('input', 'eq-inp l'); epInp.placeholder = 'HTTP endpoint（http/https 设备填，如 http://192.168.1.50:8080）';
    var batInp = el('input', 'eq-inp s'); batInp.placeholder = '电量%';
    var bReg = el('button', 'eq-btn primary', '登记装备'); bReg.type = 'button';
    [catSel, nameInp, idInp, protoSel, epInp, batInp, bReg].forEach(function (x) { regRow.appendChild(x); });
    regFold.appendChild(regRow);
    regFold.appendChild(el('div', 'eq-msg', '协议说明：http/https → POST {endpoint}/command 直连并同步遥测；sim → 内置虚拟仿真（结果标记 simulated）；queue/rtsp/gb28181/onvif/sdk/ble/usb 等 → 指令入队，由设备/网关 GET /equip/commands 拉取并 POST /equip/ack 回执。'));
    wrap.appendChild(regFold);

    /* 健康巡检结果 */
    var healthBox = el('div', 'eq-card');
    healthBox.style.display = 'none';
    wrap.appendChild(healthBox);

    /* 装备列表 */
    wrap.appendChild(el('div', 'eq-sub', '本案已接入装备'));
    var listBox = el('div', 'eq-grid');
    wrap.appendChild(listBox);

    /* 目录折叠 */
    var catFold = el('details', 'eq-fold');
    catFold.appendChild(el('summary', '', '装备类别与能力目录'));
    var catBox = el('div');
    catFold.appendChild(catBox);
    wrap.appendChild(catFold);

    box.appendChild(wrap);

    function setMsg(t, cls) { msg.className = 'eq-msg' + (cls ? ' ' + cls : ''); msg.textContent = t || ''; }

    function loadAll() {
      setMsg('正在刷新装备与目录…');
      Promise.all([
        getJson('/equip/catalog').catch(function (e) { return { error: str(e) }; }),
        getJson('/equip/list?case_id=' + encodeURIComponent(st.caseId)).catch(function (e) { return { error: str(e) }; }),
        getJson('/equip/health?case_id=' + encodeURIComponent(st.caseId)).catch(function (e) { return { error: str(e) }; })
      ]).then(function (rs) {
        st.catalog = (rs[0] && rs[0].categories) || [];
        st.devices = (rs[1] && rs[1].devices) || [];
        st.health = rs[2] || null;
        renderCatalog();
        renderDevices();
        renderHealth();
        if (rs[0] && rs[0].error) setMsg('目录加载失败：' + rs[0].error, 'eq-err');
        else if (rs[1] && rs[1].error) setMsg('装备加载失败：' + rs[1].error, 'eq-err');
        else setMsg('本案已登记装备 ' + st.devices.length + ' 台（在线 ' + st.devices.filter(function (d) { return d.online; }).length + ' 台）· 装备类别 ' + st.catalog.length + ' 类', 'eq-ok');
      });
    }

    function renderCatalog() {
      if (catSel.options.length === 0) {
        st.catalog.forEach(function (c) {
          var o = document.createElement('option'); o.value = c.id; o.textContent = c.label + '（' + c.id + '）';
          catSel.appendChild(o);
        });
        catSel.value = 'drone';
      }
      catBox.innerHTML = '';
      st.catalog.forEach(function (c) {
        var d = el('div', 'eq-cat');
        var acts = (c.actions || []).map(function (a) { return str(a.label || a.id); }).join('、');
        d.textContent = '[' + str(c.group) + '] ' + str(c.label) + '（' + str(c.id) + '）· 协议：' + (c.protocols || []).join('/') + ' · 可执行：' + acts;
        catBox.appendChild(d);
      });
    }

    function renderHealth() {
      var h = st.health;
      if (!h || h.ok === false) { healthBox.style.display = 'none'; return; }
      if (!h.problem_count) {
        healthBox.style.display = 'none'; return;
      }
      healthBox.style.display = 'block';
      healthBox.innerHTML = '';
      healthBox.appendChild(el('div', 'eq-title', '健康巡检：' + h.device_count + ' 台装备，在线 ' + h.online_count + '，离线 ' + h.offline_count + '，低电量 ' + h.low_battery_count + '，问题 ' + h.problem_count + ' 项'));
      (h.problems || []).forEach(function (p) {
        var line = el('div', 'eq-step');
        line.textContent = '[' + str(p.severity) + '] ' + str(p.device_name || p.device_id) + '：' + str(p.message) + ' → 建议：' + str(p.suggestion);
        healthBox.appendChild(line);
      });
    }

    function renderDevices() {
      listBox.innerHTML = '';
      if (!st.devices.length) {
        var empty = el('div', 'eq-msg', '暂无已接入装备。可点击「登记演示设备」体验虚拟装备（sim，明确标记虚拟），或在下方登记真实装备并通过 HTTP/队列网关接入。');
        listBox.appendChild(empty);
        return;
      }
      st.devices.forEach(function (d) {
        var card = el('div', 'eq-card');
        var top = el('div');
        var dot = el('span', 'eq-dot ' + (d.online ? 'on' : 'off'));
        top.appendChild(dot);
        top.appendChild(el('span', 'nm', d.name || d.id));
        card.appendChild(top);
        var tags = el('div', '', '');
        var t1 = el('span', 'eq-tag', str(d.category_label || d.category));
        var t2 = el('span', 'eq-tag ' + (d.protocol === 'sim' ? 'sim' : 'real'), (d.protocol === 'sim' ? '虚拟演示 ' : '') + str(d.protocol));
        var t3 = el('span', 'eq-tag', d.online ? '在线' : '离线');
        tags.appendChild(t1); tags.appendChild(t2); tags.appendChild(t3);
        card.appendChild(tags);
        var kv = el('div', 'eq-kv');
        kv.textContent = 'ID ' + str(d.id) + ' · 状态 ' + str(d.status || '-') + (d.battery != null ? (' · 电量 ' + fix(d.battery, 0) + '%') : '') +
          ((d.x != null || d.y != null) ? (' · 局部(' + fix(d.x, 1) + ',' + fix(d.y, 1) + ')') : '') +
          ((d.lat != null || d.lng != null) ? (' · GNSS(' + fix(d.lat, 5) + ',' + fix(d.lng, 5) + ')') : '');
        card.appendChild(kv);
        var acts = el('div', 'eq-acts');
        var list = d.actions || [];
        var maxShow = 8;
        list.slice(0, maxShow).forEach(function (a) {
          var b = el('button', '', a.label || a.id); b.type = 'button'; b.title = a.id;
          b.onclick = function () { runCommand(d.id, a.id, b); };
          acts.appendChild(b);
        });
        if (list.length > maxShow) {
          var more = el('span', 'eq-msg', '…共' + list.length + '个动作（可通过语义调度或 /equip/command 调用）');
          acts.appendChild(more);
        }
        var rm = el('button', 'rm', '移除'); rm.type = 'button';
        rm.onclick = function () {
          if (!window.confirm('确认移除装备「' + (d.name || d.id) + '」？')) return;
          postJson('/equip/remove', { id: d.id }).then(function () { toastSafe('装备已移除'); loadAll(); }).catch(function (e) { toastSafe('移除失败：' + str(e)); });
        };
        acts.appendChild(rm);
        card.appendChild(acts);
        listBox.appendChild(card);
      });
    }

    function runCommand(deviceId, action, btn) {
      if (btn) btn.disabled = true;
      setMsg('正在向 ' + deviceId + ' 下发动作 ' + action + '…');
      postJson('/equip/command', { device_id: deviceId, action: action, params: {}, case_id: st.caseId }).then(function (r) {
        if (btn) btn.disabled = false;
        toastSafe((r && r.ok) ? ((r.message || '已执行') + (r.command_id ? ' · ' + r.command_id : '')) : ('失败：' + ((r && r.message) || '未知错误')));
        setMsg((r && r.ok) ? ('动作 ' + action + ' → ' + str(r.status) + (r.command_id ? (' · 指令 ' + r.command_id) : '')) : ('动作失败：' + ((r && r.message) || '')), (r && r.ok) ? 'eq-ok' : 'eq-err');
        loadAll();
      }).catch(function (e) { if (btn) btn.disabled = false; setMsg('指令失败：' + str(e), 'eq-err'); });
    }

    function renderPlanResult(r, title) {
      resultBox.innerHTML = '';
      if (!r || r.ok === false) {
        resultBox.appendChild(el('div', 'eq-msg eq-err', (r && r.message) || '执行失败'));
        return;
      }
      st.lastResult = r;
      var head = el('div', 'eq-msg eq-ok');
      head.textContent = title + ' · 状态 ' + str(r.status) + ' · 任务ID ' + str(r.mission_id || '') + (r.counts ? (' · 完成 ' + str(r.counts.done || r.counts.execute || 0) + ' / 排队 ' + str(r.counts.pending || 0) + ' / 失败 ' + str(r.counts.failed || 0) + ' / 跳过 ' + str(r.counts.skipped || 0)) : '');
      resultBox.appendChild(head);
      if (r.answer) {
        var ans = el('div', 'eq-answer');
        ans.textContent = str(r.answer);
        resultBox.appendChild(ans);
      }
      if (r.summary && !r.answer) {
        var su = el('div', 'eq-answer'); su.textContent = str(r.summary); resultBox.appendChild(su);
      }
      var plan = r.plan || r.steps || [];
      if (plan.length) {
        var pl = el('div', 'eq-plan');
        plan.forEach(function (s) {
          var line = el('div', 'eq-step');
          var resTxt = '';
          if (s.result && typeof s.result === 'object') {
            if (s.result.count != null) resTxt += ' count=' + s.result.count;
            if (s.result.hotspots) resTxt += ' hotspots=' + s.result.hotspots.length;
            if (s.result.detections) resTxt += ' detections=' + s.result.detections.length;
            if (s.result.note) resTxt += ' ' + str(s.result.note).slice(0, 40);
          }
          line.textContent = '#' + str(s.step || '') + ' [' + str(s.status) + '] ' + str(s.label || s.action) +
            ' → ' + str(s.device_name || s.device_id || '-') + ' · ' + str(s.action) +
            (s.reason ? ' · 理由：' + str(s.reason).slice(0, 80) : '') +
            (s.command_id ? ' · 指令 ' + str(s.command_id) : '') +
            (s.simulated ? ' · 虚拟仿真' : '') +
            (s.reject_reason ? ' · ' + str(s.reject_reason) : '') + resTxt;
          pl.appendChild(line);
        });
        resultBox.appendChild(pl);
      }
      if (r.linkage && r.linkage.ok) {
        var lk = el('div', 'eq-msg eq-ok');
        var sig = r.linkage.sigloc || {};
        var extra = '';
        if (r.linkage.evidence_created != null) extra += ' · 生成证据 ' + str(r.linkage.evidence_created) + ' 份（含哈希/保管链）';
        if (r.linkage.clues_created != null) extra += ' · 生成线索 ' + str(r.linkage.clues_created) + ' 条';
        if (r.linkage.todo_ids && r.linkage.todo_ids.length) extra += ' · 生成待复核待办 ' + str(r.linkage.todo_ids.length) + ' 项';
        lk.textContent = '装备联动：' + str(r.linkage.life_points) + ' 个生命探测/热成像点 → 信号定位；' +
          (sig.ok ? ('融合估计 (' + fix(sig.estimate && sig.estimate.x, 2) + ', ' + fix(sig.estimate && sig.estimate.y, 2) + ') 半径 ' + fix(sig.estimate && sig.estimate.radius_m, 1) + 'm · ' + str(sig.estimate && sig.estimate.method)) : ('信号定位提示：' + str(sig.message || ''))) + extra;
        resultBox.appendChild(lk);
      }
      if (r.warnings && r.warnings.length) {
        resultBox.appendChild(el('div', 'eq-msg', '提示：' + r.warnings.join('；')));
      }
    }

    function doNL(text) {
      text = str(text || nlInp.value).trim();
      if (!text) { toastSafe('请输入装备调度指令'); return Promise.resolve({ ok: false, reply: '请输入装备调度指令' }); }
      setMsg('大模型正在理解装备调度意图并校验白名单…');
      return postJson('/equip/nl', { text: text, case_id: st.caseId, execute: true }).then(function (r) {
        renderPlanResult(r, '语义装备调度');
        if (r && r.ok) setMsg('语义调度完成：' + str(r.answer || '').slice(0, 160), 'eq-ok');
        else setMsg((r && r.message) || '语义调度失败', 'eq-err');
        loadAll();
        return { ok: !!(r && r.ok), reply: (r && (r.answer || r.message)) || '', result: r };
      }).catch(function (e) {
        setMsg('语义调度失败：' + str(e), 'eq-err');
        return { ok: false, reply: '语义调度失败：' + str(e) };
      });
    }

    function runMission(goal) {
      setMsg('正在编排并执行蜂群任务：' + goal + ' …');
      postJson('/equip/mission', { case_id: st.caseId, goal: goal, execute: true }).then(function (r) {
        renderPlanResult(r, '蜂群协同任务');
        setMsg((r && r.ok) ? ('任务状态 ' + str(r.status) + '：' + str(r.summary || '')) : ('任务失败：' + ((r && r.message) || '')), (r && r.ok) ? 'eq-ok' : 'eq-err');
        loadAll();
      }).catch(function (e) { setMsg('任务失败：' + str(e), 'eq-err'); });
    }

    bRefresh.onclick = loadAll;
    bHealth.onclick = function () {
      setMsg('正在巡检装备在线/电量/指令积压…');
      getJson('/equip/health?case_id=' + encodeURIComponent(st.caseId)).then(function (h) {
        st.health = h; renderHealth();
        setMsg(h && h.ok ? ('健康巡检完成：问题 ' + str(h.problem_count) + ' 项（在线 ' + str(h.online_count) + '/' + str(h.device_count) + '）') : ('巡检失败：' + str((h && h.message) || '')), h && h.ok ? (h.problem_count ? '' : 'eq-ok') : 'eq-err');
      }).catch(function (e) { setMsg('巡检失败：' + str(e), 'eq-err'); });
    };
    bSeed.onclick = function () {
      setMsg('正在登记虚拟演示设备（sim，明确标记虚拟）…');
      postJson('/equip/seed_demo', { case_id: st.caseId }).then(function (r) {
        toastSafe(r && r.ok ? ('已登记 ' + r.count + ' 台虚拟演示设备') : ((r && r.message) || '登记失败'));
        loadAll();
      }).catch(function (e) { setMsg('登记失败：' + str(e), 'eq-err'); });
    };
    bCat.onclick = function () { catFold.open = !catFold.open; };
    bReg.onclick = function () {
      var body = {
        category: catSel.value, name: nameInp.value.trim(), protocol: protoSel.value,
        endpoint: epInp.value.trim(), case_id: st.caseId
      };
      if (idInp.value.trim()) body.id = idInp.value.trim();
      if (batInp.value !== '') body.battery = num(batInp.value, 0);
      if (!body.name) { toastSafe('请填写装备名称'); return; }
      setMsg('正在登记装备…');
      postJson('/equip/register', body).then(function (r) {
        toastSafe(r && r.ok ? '装备已登记' : ((r && r.message) || '登记失败'));
        if (r && r.ok) { nameInp.value = ''; idInp.value = ''; epInp.value = ''; loadAll(); }
        else setMsg((r && r.message) || '登记失败', 'eq-err');
      }).catch(function (e) { setMsg('登记失败：' + str(e), 'eq-err'); });
    };
    bNl.onclick = function () { doNL(); };
    nlInp.addEventListener('keydown', function (ev) { if (ev.key === 'Enter' && !ev.isComposing) { ev.preventDefault(); doNL(); } });

    activePanel = { caseId: st.caseId, doNL: doNL, st: st };
    loadAll();
  }

  function voiceAsk(text) {
    if (!activePanel) return Promise.resolve({ ok: false, reply: '请先打开案件详情中的「警用装备智能中枢」面板。' });
    return activePanel.doNL(text);
  }

  window.XzEquip = {
    attachCaseDetail: attachCaseDetail,
    voiceAsk: voiceAsk,
    askNL: voiceAsk
  };
})();
