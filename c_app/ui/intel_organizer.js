/* intel_organizer.js — 案件详情「智能研判」卡片智能收纳（分组 / 搜索 / 常用直达 / 最近使用 / 可读性增强）
 * 不删减任何功能：所有卡片仍保留在 DOM 中，按分组折叠收纳，可搜索或以常用入口直达。
 * 由 case_detail_v2.js 在 createIntelTab 末尾调用 window.XZIntelOrganizer.organize(pane)。
 */
(function (root) {
  'use strict';

  var GROUPS = [
    { key: 'assistant', label: '智能助手与研判', ids: ['omni', 'brain', 'health', 'actionsuggest', 'casebrief', 'proactive', 'autopilot', 'portrait', 'portraitLink', 'sigloc', 'equip', 'voiceauto', 'voiceask', 'caseqa', 'qtree', 'smartsearch', 'graphreason', 'graphview', 'kg', 'swarm', 'swarmpanel', 'mocktrial', 'patternlink', 'memory', 'memkg', 'caremem', 'todos', 'usage', 'reflect', 'nlu', 'multimodal'] },
    { key: 'evidence', label: '证据、线索与现场', ids: ['clues', 'interview', 'transcript', 'contradict', 'eventingest', 'custody', 'reconreg', 'reconqa', 'fileroute', 'edata', 'crosscam', 'spacetime', 'testimony', 'surveil', 'sandbox', 'link', 'timeline', 'autoclue'] },
    { key: 'procedure', label: '办案流程与合规', ids: ['deadlinewatch', 'interroguard', 'docgen', 'doccheck', 'casefile', 'caseaudit', 'syncconflict', 'auditpilot', 'evidgaps'] },
    { key: 'access', label: '无障碍、手语与手势', ids: ['accessibility', 'gesture', 'face', 'avatar_guide', 'signdict'] }
  ];
  var QUICK = ['portrait', 'sigloc', 'equip', 'casebrief', 'actionsuggest', 'deadlinewatch', 'caseaudit', 'timeline', 'caseqa', 'voiceauto', 'autopilot', 'evidgaps', 'docgen'];
  var QUICK_LABELS = {
    portrait: '模拟画像室',
    portraitLink: '画像联动',
    sigloc: '应急信号定位',    equip: '警用装备中枢',    casebrief: '案件一页纸简报', actionsuggest: '今日行动建议', deadlinewatch: '法定期限督办',
    caseaudit: '案件终检', timeline: '案件时间线', caseqa: '案件全知问答',
    voiceauto: '全局语音助手', autopilot: 'Auto-Pilot 编排', evidgaps: '待补证据清单', docgen: '文书草稿生成'
  };
  var RECENT_KEY = 'xz_intel_recent_v1';
  /* 语义搜索补充词：让常见领域词都能搜到相关面板（不改变功能） */
  var EXTRA_SEARCH = {
    '期限 超期 逾期 时限 督办 届满': ['deadlinewatch', 'caseaudit', 'casefile', 'proactive', 'timeline'],
    '证据 物证 补证 取证 证据链 保管链 封存': ['evidgaps', 'custody', 'reconreg', 'reconqa', 'fileroute', 'caseaudit'],
    '手语 数字人 无障碍 听障 指语 词典': ['signdict', 'accessibility', 'gesture', 'avatar_guide', 'face', 'multimodal'],
    '语音 全双工 说话 语音助手 播报': ['voiceask', 'voiceauto', 'autopilot', 'accessibility', 'avatar_guide'],
    '矛盾 口供 笔录 陈述 询问 讯问 提纲': ['contradict', 'transcript', 'interview', 'clues', 'autoclue', 'interroguard'],
    '文书 检查 合规 草稿 组卷 卷宗': ['docgen', 'doccheck', 'casefile', 'auditpilot', 'fileroute'],
    '图谱 关系 资金 串并 碰撞 团伙': ['kg', 'graphview', 'graphreason', 'patternlink', 'link', 'crosscam'],
    '重建 质检 补拍 三维 扫描': ['reconqa', 'reconreg'],
    '画像 模拟画像 拼图 肖像 目击者 描述 外貌 五观 五官 嫌疑人 车辆 物证 还原图 现场还原 画像联动 言景核验 动态还原 推演沙盘': ['portrait', 'portraitLink', 'surveil', 'testimony', 'sandbox', 'reconreg'],
    '定位 信号 星闪 蓝牙 wifi 搜救 报警人 嫌疑人 雷达 生命探测 交叉 速度 矢量 arpa': ['sigloc', 'crosscam', 'spacetime', 'signlang'],
    '装备 警用设备 无人机 机器狗 布控球 执法记录仪 热成像 电子脚环 AR眼镜 PDT 对讲机 警车 指挥车 调度 联动': ['equip', 'sigloc', 'scan', 'surveil'],
    '记忆 知识库 检索 搜索': ['memkg', 'memory', 'caremem', 'smartsearch'],
    '终检 审查 巡检 质证 预演 模拟': ['caseaudit', 'auditpilot', 'mocktrial', 'swarmpanel', 'casefile'],
    '时空 轨迹 时间线 事件 归集 监控': ['spacetime', 'crosscam', 'timeline', 'eventingest', 'surveil'],
    '助手 编排 自动 计划 复盘 简报 建议': ['autopilot', 'voiceauto', 'actionsuggest', 'casebrief', 'proactive', 'omni'],
    '冲突 同步 合并 多端': ['syncconflict'],
    '健康 体检 评分 风险': ['health', 'brain', 'auditpilot', 'caseaudit'],
    '手语词典 导入 管理': ['signdict']
  };
  function extraFor(id) {
    var out = [];
    Object.keys(EXTRA_SEARCH).forEach(function (k) { if (EXTRA_SEARCH[k].indexOf(id) >= 0) out.push(k); });
    return out.join(' ');
  }

  function groupOf(cardId) {
    for (var i = 0; i < GROUPS.length; i++) {
      if (GROUPS[i].ids.indexOf(cardId) >= 0) return GROUPS[i].key;
    }
    return 'other';
  }

  function normQ(s) {
    return String(s == null ? '' : s).toLowerCase().replace(/\s+/g, '');
  }

  function cardMatches(cardEl, q) {
    if (!q) return true;
    var id = cardEl.getAttribute('data-cd2-card') || '';
    var text = normQ((id + ' ' + (cardEl.getAttribute('data-xz-search') || '') + ' ' + (cardEl.textContent || cardEl.innerText || '')).slice(0, 4000));
    return text.indexOf(q) >= 0;
  }

  function injectStyle(doc) {
    if (doc.getElementById('xz-intel-org-style')) return;
    var st = doc.createElement('style');
    st.id = 'xz-intel-org-style';
    st.textContent = [
      /* 收纳与工具条 */
      '.xz-org-bar{margin:2px 0 10px;padding:10px 12px;border:1px solid rgba(45,110,180,.28);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(244,249,255,.97));display:flex;flex-direction:column;gap:8px}',
      '.xz-org-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.xz-org-title{font-size:12.5px;font-weight:800;color:#17304f}',
      '.xz-org-note{font-size:11px;color:#475569}',
      '.xz-org-searchrow{display:flex;gap:8px;align-items:center;flex-wrap:wrap}',
      '.xz-org-search{flex:1 1 240px;min-width:160px;height:32px;border:1px solid rgba(23,38,74,.18);border-radius:9px;background:#fff;color:#0f172a;font-size:12.5px;padding:0 10px;outline:none}',
      '.xz-org-search:focus{border-color:rgba(37,99,235,.7);box-shadow:0 0 0 2px rgba(37,99,235,.14)}',
      '.xz-org-btn{height:28px;font-size:11.5px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.14);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.xz-org-btn:hover{border-color:rgba(37,99,235,.6);color:#1d4f86;background:rgba(37,99,235,.06)}',
      '.xz-org-chips{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.xz-org-chip{height:26px;font-size:11.5px;padding:0 10px;border-radius:999px;border:1px solid rgba(37,99,235,.28);background:rgba(37,99,235,.06);color:#1e3a8a;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.xz-org-chip:hover{background:rgba(37,99,235,.14)}',
      '.xz-org-chip.recent{border-color:rgba(13,148,136,.35);background:rgba(13,148,136,.07);color:#115e59}',
      '.xz-org-chip-lab{font-size:11px;color:#475569}',
      /* 分组 */
      '.xz-org-group{margin:2px 0 6px;border:1px solid rgba(23,38,74,.1);border-radius:12px;background:rgba(255,255,255,.6);overflow:hidden}',
      '.xz-org-ghead{display:flex;align-items:center;gap:8px;width:100%;padding:10px 12px;border:0;background:transparent;cursor:pointer;font-family:inherit;text-align:left}',
      '.xz-org-ghead:hover{background:rgba(37,99,235,.05)}',
      '.xz-org-gname{font-size:12.5px;font-weight:700;color:#17304f}',
      '.xz-org-gcount{font-size:11px;color:#475569}',
      '.xz-org-gchev{margin-left:auto;font-size:11px;color:#475569;transition:transform .15s}',
      '.xz-org-group.open > .xz-org-ghead .xz-org-gchev{transform:rotate(90deg)}',
      '.xz-org-gbody{padding:0 8px 8px;display:flex;flex-direction:column;gap:8px}',
      '.xz-org-gbody[hidden]{display:none}',
      '.xz-org-flash{outline:2px solid rgba(37,99,235,.55);outline-offset:2px;border-radius:14px}',
      '.xz-org-empty{font-size:12px;color:#475569;padding:6px 2px}',
      '.xz-org-legacy-hide{display:none !important}',
      /* 可读性增强：提高小字/说明文字对比度（白底浅灰 -> 深灰），不改变任何功能 */
      '#detailFields .cd2-card-sub,.cd2-card .cd2-card-sub{color:#3f4c63 !important;font-size:11.5px}',
      '#detailFields .cd2-meta,#detailFields .cd2-empty,#detailFields .cd2-group{color:#3f4c63 !important}',
      '.xz-org-bar .xz-org-note,.xz-org-bar .xz-org-gcount{color:#3f4c63 !important}',
      '.cr-rule,.qc-rule-id,.qc-meta,.s3-ann .n{color:#3f4c63 !important}',
      '#detailFields .cd2-card [class$="-hint"],#detailFields .cd2-card [class$="-tip"],#detailFields .cd2-card [class$="-muted"]{color:#3f4c63 !important}'
    ].join('\n');
    (doc.head || doc.documentElement).appendChild(st);
  }

  function readRecent() {
    try {
      var a = JSON.parse(root.localStorage.getItem(RECENT_KEY) || '[]');
      return Array.isArray(a) ? a.slice(0, 5) : [];
    } catch (e) { return []; }
  }
  function pushRecent(id) {
    if (QUICK.indexOf(id) >= 0) return; /* 常用直达不重复写入最近使用 */
    try {
      var a = readRecent().filter(function (x) { return x !== id && QUICK.indexOf(x) < 0; });
      a.unshift(id);
      root.localStorage.setItem(RECENT_KEY, JSON.stringify(a.slice(0, 5)));
    } catch (e) {}
  }

  function organize(pane) {
    if (!pane || pane.__xzOrgReady) return false;
    var doc = (root && root.document) || (typeof document !== 'undefined' ? document : null);
    if (!doc) return false;
    var cards = Array.prototype.slice.call(pane.children).filter(function (n) {
      return n.classList && n.classList.contains('cd2-card') && n.getAttribute('data-cd2-card');
    });
    if (!cards.length) return false;
    pane.__xzOrgReady = true;
    injectStyle(doc);

    /* 隐藏旧分组标题（内容已归入新分组） */
    Array.prototype.forEach.call(pane.children, function (n) {
      if (n.classList && n.classList.contains('cd2-group')) n.classList.add('xz-org-legacy-hide');
    });

    var byId = {};
    cards.forEach(function (c) {
      byId[c.getAttribute('data-cd2-card')] = c;
      var t = c.querySelector('.cd2-card-t b');
      var label = QUICK_LABELS[c.getAttribute('data-cd2-card')] || '';
      c.setAttribute('data-xz-search', ((t ? t.textContent : '') + ' ' + label + ' ' + extraFor(c.getAttribute('data-cd2-card')) + ' ' + (c.getAttribute('data-cd2-card') || '')));
    });

    /* 工具条 */
    var bar = doc.createElement('div');
    bar.className = 'xz-org-bar';
    var head = doc.createElement('div');
    head.className = 'xz-org-head';
    var title = doc.createElement('span');
    title.className = 'xz-org-title';
    title.textContent = '功能目录（' + cards.length + ' 项，分组收纳 · 搜索直达）';
    head.appendChild(title);
    var note = doc.createElement('span');
    note.className = 'xz-org-note';
    note.textContent = '全部功能保留；可点击分组展开，或用搜索/常用直接打开';
    head.appendChild(note);
    var btnExpand = doc.createElement('button');
    btnExpand.type = 'button'; btnExpand.className = 'xz-org-btn'; btnExpand.textContent = '全部展开';
    var btnCollapse = doc.createElement('button');
    btnCollapse.type = 'button'; btnCollapse.className = 'xz-org-btn'; btnCollapse.textContent = '全部收起';
    head.appendChild(btnExpand); head.appendChild(btnCollapse);
    bar.appendChild(head);

    var srow = doc.createElement('div');
    srow.className = 'xz-org-searchrow';
    var search = doc.createElement('input');
    search.className = 'xz-org-search';
    search.setAttribute('placeholder', '搜索功能：如 期限 / 证据 / 手语 / 语音 / 终检 / 审核…');
    search.setAttribute('aria-label', '搜索功能');
    srow.appendChild(search);
    bar.appendChild(srow);

    var chips = doc.createElement('div');
    chips.className = 'xz-org-chips';
    var cl = doc.createElement('span');
    cl.className = 'xz-org-chip-lab';
    cl.textContent = '常用：';
    chips.appendChild(cl);
    QUICK.forEach(function (id) {
      if (!byId[id]) return;
      var b = doc.createElement('button');
      b.type = 'button'; b.className = 'xz-org-chip';
      var qb = byId[id].querySelector('.cd2-card-t b');
      b.textContent = QUICK_LABELS[id] || (qb ? qb.textContent : '') || id;
      b.setAttribute('data-xz-quick', id);
      b.onclick = function (ev) { ev.stopPropagation(); openCard(id); };
      chips.appendChild(b);
    });
    var recents = readRecent().filter(function (id) { return byId[id] && QUICK.indexOf(id) < 0; });
    if (recents.length) {
      var rl = doc.createElement('span');
      rl.className = 'xz-org-chip-lab';
      rl.textContent = '最近：';
      chips.appendChild(rl);
      recents.forEach(function (id) {
        var b = doc.createElement('button');
        b.type = 'button'; b.className = 'xz-org-chip recent';
        var t = byId[id].querySelector('.cd2-card-t b');
        b.textContent = t ? t.textContent : id;
        b.onclick = function (ev) { ev.stopPropagation(); openCard(id); };
        chips.appendChild(b);
      });
    }
    bar.appendChild(chips);
    pane.insertBefore(bar, pane.firstChild);

    /* 分组建卡 */
    var groupEls = {};
    var used = {};
    function buildGroup(key, label) {
      var g = doc.createElement('section');
      g.className = 'xz-org-group';
      g.setAttribute('data-xz-group', key);
      var gh = doc.createElement('button');
      gh.type = 'button'; gh.className = 'xz-org-ghead';
      gh.setAttribute('aria-expanded', 'false');
      var gn = doc.createElement('span'); gn.className = 'xz-org-gname'; gn.textContent = label;
      var gc = doc.createElement('span'); gc.className = 'xz-org-gcount'; gc.textContent = '0 项';
      var chev = doc.createElement('span'); chev.className = 'xz-org-gchev'; chev.textContent = '▸';
      gh.appendChild(gn); gh.appendChild(gc); gh.appendChild(chev);
      var gb = doc.createElement('div'); gb.className = 'xz-org-gbody'; gb.hidden = true;
      gh.onclick = function () { toggleGroup(g, !g.classList.contains('open')); };
      g.appendChild(gh); g.appendChild(gb);
      pane.appendChild(g);
      groupEls[key] = { el: g, body: gb, head: gh, count: gc, label: label, cards: [] };
      return groupEls[key];
    }
    GROUPS.forEach(function (grp) {
      if (grp.ids.some(function (id) { return byId[id]; })) buildGroup(grp.key, grp.label);
    });
    cards.forEach(function (c) {
      var id = c.getAttribute('data-cd2-card');
      var key = groupOf(id);
      if (!groupEls[key]) buildGroup(key, key === 'other' ? '其他能力' : key);
      groupEls[key].body.appendChild(c);
      groupEls[key].cards.push(c);
      used[id] = true;
    });
    Object.keys(groupEls).forEach(function (k) {
      groupEls[k].count.textContent = groupEls[k].cards.length + ' 项';
    });

    function toggleGroup(g, open) {
      if (!g) return;
      if (open) g.classList.add('open'); else g.classList.remove('open');
      var body = g.querySelector('.xz-org-gbody');
      if (body) body.hidden = !open;
      var hd = g.querySelector('.xz-org-ghead');
      if (hd) hd.setAttribute('aria-expanded', open ? 'true' : 'false');
    }
    function openCard(id) {
      var c = byId[id];
      if (!c) return;
      search.value = '';
      applyFilter('');
      var g = c.closest ? c.closest('.xz-org-group') : null;
      if (g) toggleGroup(g, true);
      var t = c.querySelector('.cd2-card-toggle');
      if (t && /展开/.test(t.textContent)) { try { t.click(); } catch (e) {} }
      try { c.scrollIntoView({ block: 'start', behavior: 'smooth' }); } catch (e2) {}
      c.classList.add('xz-org-flash');
      setTimeout(function () { c.classList.remove('xz-org-flash'); }, 1800);
      pushRecent(id);
    }
    var emptyEl = null;
    function applyFilter(raw) {
      var q = normQ(raw);
      var any = 0;
      Object.keys(groupEls).forEach(function (k) {
        var g = groupEls[k];
        var n = 0;
        g.cards.forEach(function (c) {
          var m = cardMatches(c, q);
          c.hidden = !m;
          if (m) n++;
        });
        g.count.textContent = (q ? n + ' / ' : '') + g.cards.length + ' 项';
        g.el.hidden = (q && n === 0);
        toggleGroup(g.el, q ? n > 0 : false);
        any += n;
      });
      if (q && any === 0) {
        if (!emptyEl) {
          emptyEl = doc.createElement('div'); emptyEl.className = 'xz-org-empty';
          emptyEl.textContent = '没有匹配的功能，请换个关键词试试（如：期限 / 证据 / 手语 / 语音 / 终检）。';
        }
        if (!emptyEl.parentNode) pane.appendChild(emptyEl);
      } else if (emptyEl && emptyEl.parentNode) {
        emptyEl.parentNode.removeChild(emptyEl);
      }
    }
    search.addEventListener('input', function () { applyFilter(search.value); });
    btnExpand.onclick = function () { search.value = ''; applyFilter(''); Object.keys(groupEls).forEach(function (k) { toggleGroup(groupEls[k].el, true); }); };
    btnCollapse.onclick = function () { search.value = ''; applyFilter(''); Object.keys(groupEls).forEach(function (k) { toggleGroup(groupEls[k].el, false); }); };
    applyFilter('');
    /* 画像成果联动条：读取本案真实画像（缩略图/类型），一键继续编辑/言景核验/动态还原/推演沙盘；失败静默 */
    (function appendPortraitStrip() {
      var v2 = root.XZCaseDetailV2 || null;
      var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
      var cid = ctl ? String(ctl.caseId || '') : '';
      if (!cid || typeof root.fetch !== 'function') return;
      var base = String(root.__xzApiBase || 'http://127.0.0.1:8766').replace(/\/+$/, '');
      var strip = doc.createElement('div');
      strip.className = 'xz-org-pt';
      strip.style.cssText = 'margin:2px 0 10px;padding:8px 10px;border:1px solid rgba(124,92,255,.28);border-radius:12px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(248,246,255,.97));display:none;flex-direction:column;gap:6px';
      if (bar.parentNode) bar.parentNode.insertBefore(strip, bar.nextSibling);
      else pane.insertBefore(strip, pane.firstChild);
      function mkPBtn(label, fn) {
        var b = doc.createElement('button');
        b.type = 'button'; b.className = 'xz-org-btn'; b.textContent = label;
        b.onclick = function (ev) { ev.stopPropagation(); try { fn(); } catch (e) {} };
        return b;
      }
      root.fetch(base + '/portrait/list?case_id=' + encodeURIComponent(cid) + '&limit=6&with_png=1', { cache: 'no-store' })
        .then(function (r) { return r.json(); })
        .then(function (res) {
          var arr = (res && res.portraits) || [];
          if (!arr.length) return; /* 无画像不显示，不造假数据 */
          strip.innerHTML = '';
          var head = doc.createElement('div');
          head.style.cssText = 'display:flex;align-items:center;gap:8px;flex-wrap:wrap';
          var tt = doc.createElement('span'); tt.className = 'xz-org-title';
          tt.textContent = '模拟画像成果（' + arr.length + ' 张，真实数据）';
          head.appendChild(tt);
          head.appendChild(mkPBtn('继续编辑画像', function () {
            if (root.XzPortrait && typeof root.XzPortrait.open === 'function') root.XzPortrait.open(cid);
            else openCard('portrait');
          }));
          head.appendChild(mkPBtn('言景核验', function () { openCard('testimony'); }));
          head.appendChild(mkPBtn('动态还原', function () {
            if (ctl && typeof ctl.openScene3D === 'function') ctl.openScene3D();
            setTimeout(function () { try { var b = doc.getElementById('s3DynBtn'); if (b) b.click(); } catch (e) {} }, 900);
          }));
          head.appendChild(mkPBtn('推演沙盘', function () { openCard('sandbox'); }));
          strip.appendChild(head);
          var row = doc.createElement('div');
          row.style.cssText = 'display:flex;gap:8px;flex-wrap:wrap';
          var TC = { suspect: '嫌疑人', vehicle: '车辆', evidence: '物证', object: '物证', scene: '现场还原' };
          arr.forEach(function (it) {
            if (!it || typeof it !== 'object') return;
            var cardEl = doc.createElement('div');
            cardEl.style.cssText = 'flex:0 1 160px;display:flex;gap:6px;align-items:center;border:1px solid rgba(23,38,74,.12);border-radius:10px;background:#fff;padding:5px;cursor:pointer';
            cardEl.title = (it.note || it.name || '') + '（点击继续编辑画像）';
            if (it.png_b64) {
              var img = doc.createElement('img');
              img.alt = it.name || '画像';
              img.src = 'data:image/png;base64,' + it.png_b64;
              img.style.cssText = 'width:40px;height:40px;object-fit:cover;border-radius:7px;background:#f1f5f9;flex:none';
              cardEl.appendChild(img);
            }
            var info = doc.createElement('div');
            info.style.cssText = 'min-width:0;display:flex;flex-direction:column;gap:1px';
            var nm = doc.createElement('span');
            nm.style.cssText = 'font-size:11.5px;font-weight:700;color:#16203a;white-space:nowrap;overflow:hidden;text-overflow:ellipsis';
            nm.textContent = it.name || '未命名';
            info.appendChild(nm);
            var mt = doc.createElement('span');
            mt.style.cssText = 'font-size:10.5px;color:#475569';
            mt.textContent = (TC[it.target_type] || it.target_type || '画像') + (it.ai_generated ? ' · AI 辅助' : '');
            info.appendChild(mt);
            cardEl.appendChild(info);
            cardEl.onclick = function (ev) {
              ev.stopPropagation();
              if (root.XzPortrait && typeof root.XzPortrait.open === 'function') root.XzPortrait.open(cid);
              else openCard('portrait');
            };
            row.appendChild(cardEl);
          });
          strip.appendChild(row);
          strip.style.display = 'flex';
        })
        .catch(function () { /* 失败静默 */ });
    })();
    return true;
  }

  var api = {
    organize: organize,
    _core: { GROUPS: GROUPS, QUICK: QUICK, QUICK_LABELS: QUICK_LABELS, groupOf: groupOf, normQ: normQ, cardMatches: cardMatches }
  };
  if (root) root.XZIntelOrganizer = api;
  if (typeof module === 'object' && module.exports) module.exports = api;
}(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this)));
