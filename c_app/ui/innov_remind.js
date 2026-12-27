/* 犀照首页 · 右上角主动提醒胶囊（对齐闻简「提示 N」交互）：
 * - 把 omni 建议条(#xzOmniSug) 与 assist 主动建议(#xzAssistSug) 收进聊天卡右上角弹出面板，
 *   不再平铺占用对话区（不遮挡交互记录）；
 * - 未展开时只显示小胶囊「主动提醒 N」+ 红点；点击展开轻面板列出全部提醒卡；可关闭/点外部收起；
 * - 原提醒条元素及其点击处理保持不变，仅做归位（re-parent），因此点开提醒仍走原有真实动作。 */
(function () {
  'use strict';
  if (window.__xzRemindInstalled) return;
  window.__xzRemindInstalled = true;

  function injectStyle() {
    if (document.getElementById('xzRemindStyle')) return;
    var st = document.createElement('style');
    st.id = 'xzRemindStyle';
    st.textContent = [
      '.chat-head .ch-right{display:flex;align-items:center;gap:7px}',
      'html body .xz-acb{gap:6px}',
      '#xzRemindBtn{display:inline-flex;align-items:center;gap:5px;height:26px;padding:0 10px;border-radius:999px;cursor:pointer;',
      '  font-family:inherit;font-size:11px;font-weight:600;color:#0b5f86;background:rgba(14,111,154,.08);',
      '  border:1px solid rgba(14,111,154,.30);white-space:nowrap;transition:.15s}',
      '#xzRemindBtn:hover{background:rgba(14,111,154,.15)}',
      '#xzRemindBtn[hidden]{display:none}',
      '#xzRemindBtn .xz-remind-dot{width:7px;height:7px;border-radius:50%;background:#e0397a;display:none;flex:none}',
      '#xzRemindBtn.has .xz-remind-dot{display:inline-block;box-shadow:0 0 0 3px rgba(224,57,122,.16)}',
      '#xzRemindBtn b{font-size:11px;font-weight:700;color:#a32857}',
      '#xzRemindPanel{position:absolute;top:42px;right:12px;width:min(430px,calc(100% - 24px));max-height:calc(100% - 54px);',
      '  overflow-y:auto;z-index:30;display:none;flex-direction:column;gap:6px;padding:8px;border-radius:14px;',
      '  background:rgba(255,255,255,.97);border:1px solid rgba(23,38,74,.12);box-shadow:0 18px 50px rgba(50,70,130,.24)}',
      '#xzRemindPanel.open{display:flex}',
      '#xzRemindPanel .xz-remind-head{display:flex;align-items:center;justify-content:space-between;padding:2px 4px 4px;',
      '  font-size:12px;font-weight:700;color:#16203a;border-bottom:1px solid rgba(23,38,74,.08)}',
      '#xzRemindPanel .xz-remind-close{border:0;background:transparent;color:#5c6884;font-size:15px;line-height:1;',
      '  cursor:pointer;padding:2px 6px;border-radius:6px}',
      '#xzRemindPanel .xz-remind-close:hover{background:rgba(23,38,74,.07);color:#1b2436}',
      '#xzRemindPanel .omni-sug,#xzRemindPanel .xz-asug{margin:0;display:flex;flex-direction:column;align-items:stretch;',
      '  gap:5px;white-space:normal;flex-wrap:wrap;overflow:visible}',
      '#xzRemindPanel .omni-sug[hidden],#xzRemindPanel .xz-asug[hidden]{display:none}',
      '#xzRemindPanel .omni-sug .omni-sug-lab,#xzRemindPanel .xz-asug .xz-sug-lab{display:none}',
      '#xzRemindPanel .omni-sug .omni-sug-item,#xzRemindPanel .xz-asug .xz-sug{display:flex;align-items:flex-start;',
      '  width:100%;box-sizing:border-box;white-space:normal;flex:none;border-radius:10px;padding:6px 6px 6px 10px;text-align:left}',
      '#xzRemindPanel .omni-sug .omni-sug-t,#xzRemindPanel .xz-asug .xz-sug-t{display:block;flex:1;min-width:0;max-width:none;',
      '  white-space:normal;overflow:visible;text-overflow:clip;-webkit-line-clamp:unset;line-height:1.45;font-size:12px}',
      '#xzRemindPanel .omni-sug .omni-sug-x,#xzRemindPanel .xz-asug .xz-sug-x{flex:none;font-size:15px;padding:0 5px}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(st);
  }

  function ensureUi() {
    var chat = document.querySelector('.chat');
    if (!chat) return false;
    var head = chat.querySelector('.chat-head .ch-right');
    if (head && !document.getElementById('xzRemindBtn')) {
      var btn = document.createElement('button');
      btn.id = 'xzRemindBtn';
      btn.type = 'button';
      btn.hidden = true;
      btn.title = '主动提醒：点击查看待办/期限/证据等主动建议';
      btn.innerHTML = '<span class="xz-remind-dot"></span><span>主动提醒</span><b id="xzRemindCount">0</b>';
      btn.onclick = function (ev) {
        ev.stopPropagation();
        var panel = document.getElementById('xzRemindPanel');
        if (!panel) return;
        var open = panel.classList.toggle('open');
        btn.setAttribute('aria-expanded', open ? 'true' : 'false');
      };
      head.insertBefore(btn, head.firstChild);
    }
    if (!document.getElementById('xzRemindPanel')) {
      var panel = document.createElement('div');
      panel.id = 'xzRemindPanel';
      panel.setAttribute('role', 'dialog');
      panel.setAttribute('aria-label', '主动提醒');
      var hd = document.createElement('div');
      hd.className = 'xz-remind-head';
      var t = document.createElement('span');
      t.textContent = '主动提醒';
      var x = document.createElement('button');
      x.className = 'xz-remind-close';
      x.type = 'button';
      x.title = '收起';
      x.textContent = '×';
      x.onclick = function (ev) {
        ev.stopPropagation();
        panel.classList.remove('open');
        var b0 = document.getElementById('xzRemindBtn');
        if (b0) b0.setAttribute('aria-expanded', 'false');
      };
      hd.appendChild(t);
      hd.appendChild(x);
      panel.appendChild(hd);
      chat.appendChild(panel);
    }
    var pnl = document.getElementById('xzRemindPanel');
    ['xzOmniSug', 'xzAssistSug'].forEach(function (id) {
      var el = document.getElementById(id);
      if (el && pnl && el.parentNode !== pnl) pnl.appendChild(el);
    });
    return true;
  }

  function countItems() {
    var n = 0;
    ['xzOmniSug', 'xzAssistSug'].forEach(function (id) {
      var el = document.getElementById(id);
      if (!el || el.hidden) return;
      n += el.querySelectorAll('.omni-sug-item, .xz-sug').length;
    });
    return n;
  }

  function refreshBadge() {
    var btn = document.getElementById('xzRemindBtn');
    var panel = document.getElementById('xzRemindPanel');
    var cnt = document.getElementById('xzRemindCount');
    var n = countItems();
    if (btn && cnt) {
      cnt.textContent = String(n);
      btn.hidden = n <= 0;
      if (n > 0) btn.classList.add('has'); else btn.classList.remove('has');
    }
    if (n <= 0 && panel) panel.classList.remove('open');
  }

  function watchBars() {
    ['xzOmniSug', 'xzAssistSug'].forEach(function (id) {
      var el = document.getElementById(id);
      if (!el || el.__xzRemindWatched) return;
      el.__xzRemindWatched = true;
      try {
        new MutationObserver(refreshBadge).observe(el, { childList: true, subtree: true, attributes: true, attributeFilter: ['hidden', 'style'] });
      } catch (e) {}
    });
  }

  /* 合并「案件上下文条」(#xzAssistCtx) 与「全能中枢条」(#xzOmniBar) 为一条：
   * 把全能中枢的品牌标记与全部按钮芯片移入案件条（节点搬移不丢事件），隐藏原全能中枢条（保留 DOM 供其更新案件名等引用）。 */
  function hideSessionSpan(acb) {
    if (!acb) return;
    var kids = acb.children;
    for (var i = 0; i < kids.length; i++) {
      var e = kids[i];
      if (e.tagName === 'SPAN' && !e.className && /^会话\s/.test(e.textContent || '')) e.style.display = 'none';
    }
  }
  function mergeTopBars() {
    var acb = document.getElementById('xzAssistCtx');
    var omni = document.getElementById('xzOmniBar');
    if (!acb || !omni) return;
    hideSessionSpan(acb);
    if (omni.getAttribute('data-xz-merged') === '1') {
      /* 已合并过：若合并区被案件条重绘移除，则重新挂回 */
      var existing = acb.querySelector('.xz-acb-omni');
      if (!existing) {
        var box0 = window.__xzAcbOmniBox;
        if (box0 && box0.parentNode !== acb) {
          var sp0 = acb.querySelector('.xz-acb-sp');
          if (sp0 && sp0.parentNode === acb) acb.insertBefore(box0, sp0);
          else acb.appendChild(box0);
        }
      }
      return;
    }
    var box = document.createElement('span');
    box.className = 'xz-acb-omni';
    var brand = omni.querySelector('.omni-brand');
    if (brand) box.appendChild(brand);
    var chips = omni.querySelectorAll('.omni-chip');
    for (var i = 0; i < chips.length; i++) box.appendChild(chips[i]);
    var sp = acb.querySelector('.xz-acb-sp');
    if (sp && sp.parentNode === acb) acb.insertBefore(box, sp);
    else acb.appendChild(box);
    window.__xzAcbOmniBox = box;
    omni.hidden = true;
    omni.setAttribute('data-xz-merged', '1');
    omni.setAttribute('aria-hidden', 'true');
  }

  function tick() {
    try {
      if (ensureUi()) {
        watchBars();
        mergeTopBars();
        refreshBadge();
      }
    } catch (e) {}
  }

  document.addEventListener('click', function (ev) {
    var panel = document.getElementById('xzRemindPanel');
    var btn = document.getElementById('xzRemindBtn');
    if (!panel || !panel.classList.contains('open')) return;
    if (panel.contains(ev.target) || (btn && btn.contains(ev.target))) return;
    panel.classList.remove('open');
    if (btn) btn.setAttribute('aria-expanded', 'false');
  });
  document.addEventListener('keydown', function (ev) {
    if (ev.key === 'Escape') {
      var panel = document.getElementById('xzRemindPanel');
      if (panel) panel.classList.remove('open');
    }
  });

  function boot() {
    injectStyle();
    tick();
    setInterval(tick, 1200);
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();
})();
