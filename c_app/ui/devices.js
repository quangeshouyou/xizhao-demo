/* 犀照 · 警用无人机 / 机器狗 实时交互控制面板
 * 数据全部来自后端设备网关（device.list / device.command），不伪造遥测。
 * 设备通过 HTTP（同一令牌）接入：POST /device/register、/device/telemetry、
 * GET /device/commands?id=<id> 拉取指令、POST /device/ack 回执。 */
(function () {
  'use strict';

  function getBridge() {
    try { if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') return bridge; } catch (e) {}
    return null;
  }

  async function devAction(name, args) {
    var b = getBridge();
    if (!b) return { ok: false, message: '宿主桥不可用' };
    try {
      var raw = await b.call('action', 'device.' + name, JSON.stringify(args || {}));
      var o = typeof raw === 'string' ? JSON.parse(raw) : raw;
      return o || { ok: false, message: '设备返回为空' };
    } catch (e) { return { ok: false, message: String(e && e.message ? e.message : e) }; }
  }

  var DRONE_ACTIONS = [['takeoff', '起飞'], ['land', '降落'], ['rth', '返航'], ['hover', '悬停'], ['camera_photo', '拍照'], ['camera_video_start', '录像'], ['stop', '停止']];
  var DOG_ACTIONS = [['stand', '站立'], ['lie', '趴下'], ['forward', '前进'], ['back', '后退'], ['left', '左转'], ['right', '右转'], ['patrol', '巡逻'], ['camera_photo', '拍照'], ['stop', '停止']];
  var open = false;
  var timer = -1;
  var lastNotice = '';

  function esc(s) {
    return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) {
      return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c];
    });
  }

  function toastMsg(t) {
    try { if (typeof toast === 'function') { toast(t); return; } } catch (e) {}
    lastNotice = String(t || '');
    var el = document.getElementById('xzDevNotice');
    if (el) el.textContent = lastNotice;
  }

  function injectUi() {
    if (document.getElementById('xzDevFab')) return;
    var st = document.createElement('style');
    st.textContent = [
      '#xzDevFab{flex:none;height:30px;margin:0 6px 0 8px;padding:0 12px;display:flex;align-items:center;gap:6px;border-radius:9px;cursor:pointer;font-family:inherit;font-size:11.5px;color:#4a53c0;border:1px solid rgba(124,92,255,.35);background:rgba(124,92,255,.16);user-select:none;white-space:nowrap}',
      '#xzDevFab:hover{background:rgba(124,92,255,.24)}',
      '#xzDevPanel{position:fixed;right:16px;top:58px;z-index:9998;width:360px;max-height:72vh;overflow:auto;background:rgba(255,255,255,.96);border:1px solid rgba(37,99,235,.2);border-radius:16px;box-shadow:0 12px 36px rgba(15,23,42,.22);padding:12px;display:none;font-size:12px;color:#0f172a}',
      '#xzDevPanel.show{display:block}',
      '#xzDevPanel .xh{display:flex;align-items:center;justify-content:space-between;margin-bottom:8px;font-weight:600;font-size:13px}',
      '#xzDevPanel .xh .x{font-size:11px;color:#64748b;cursor:pointer;padding:2px 6px}',
      '#xzDevPanel .card{border:1px solid rgba(15,23,42,.1);border-radius:12px;padding:8px 10px;margin-bottom:8px;background:#f8fafc}',
      '#xzDevPanel .row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '#xzDevPanel .dot{width:8px;height:8px;border-radius:50%;display:inline-block}',
      '#xzDevPanel .nm{font-weight:600}',
      '#xzDevPanel .kv{color:#475569;font-size:11px;line-height:16px;margin-top:2px;word-break:break-all}',
      '#xzDevPanel .acts{display:flex;gap:6px;flex-wrap:wrap;margin-top:6px}',
      '#xzDevPanel .acts button{border:1px solid rgba(37,99,235,.25);background:#eff6ff;color:#1d4ed8;border-radius:8px;padding:4px 8px;font-size:11px;cursor:pointer}',
      '#xzDevPanel .acts button:hover{background:#dbeafe}',
      '#xzDevPanel .add{display:flex;gap:4px;margin-top:8px}',
      '#xzDevPanel .add input,#xzDevPanel .add select{flex:1;min-width:0;font-size:11px;padding:4px 6px;border:1px solid rgba(15,23,42,.15);border-radius:8px}',
      '#xzDevPanel .add button{font-size:11px;padding:4px 8px;border-radius:8px;border:0;background:#2563eb;color:#fff;cursor:pointer}',
      '#xzDevPanel .hint{font-size:10px;color:#64748b;margin-top:4px;line-height:14px}',
      'body.xz-3d-open #xzDevPanel{display:none!important}'
    ].join('');
    var fab = document.createElement('div');
    fab.id = 'xzDevFab';
    fab.textContent = '警用装备';
    fab.onclick = function () {
      /* 优先打开案件详情「警用装备智能中枢」（全类别+语义调度+蜂群任务）；无案件上下文时回退旧版快捷面板 */
      try {
        var v2 = window.XZCaseDetailV2;
        var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
        if (window.XzEquip && ctl && ctl.caseId) {
          if (typeof v2.showTab === 'function') v2.showTab('intel');
          if (typeof ctl.expandCard === 'function') ctl.expandCard('equip', true);
          var ec = document.querySelector('.cd2-card[data-cd2-card="equip"]');
          if (ec && ec.scrollIntoView) ec.scrollIntoView({ block: 'start', behavior: 'smooth' });
          return;
        }
      } catch (e) {}
      toggle();
    };
    var panel = document.createElement('div');
    panel.id = 'xzDevPanel';
    panel.innerHTML = '<div class="xh"><span>警用无人机 · 机器狗（旧版快捷入口，全部装备请打开案件详情「警用装备智能中枢」）</span><span class="x" id="xzDevClose">收起</span></div>' +
      '<div id="xzDevList">加载中…</div>' +
      '<div class="add">' +
      '<input id="xzDevId" placeholder="设备ID（如 drone-01）">' +
      '<select id="xzDevType"><option value="drone">无人机</option><option value="robot_dog">机器狗</option></select>' +
      '<input id="xzDevName" placeholder="名称（可空）">' +
      '<button id="xzDevReg">登记</button></div>' +
      '<div class="hint">设备通过 POST /device/telemetry 上报实时遥测，GET /device/commands?id= 拉取指令，POST /device/ack 回执（均需 X-Sync-Token）。</div>' +
      '<div class="hint" id="xzDevNotice"></div>';
    document.body.appendChild(st);
    var tb = document.querySelector('.titlebar');
    var wa = tb ? tb.querySelector('.win-actions') : null;
    if (tb && wa) { tb.insertBefore(fab, wa); } else { document.body.appendChild(fab); }
    document.body.appendChild(panel);
    panel.querySelector('#xzDevClose').onclick = function () { toggle(false); };
    panel.querySelector('#xzDevReg').onclick = async function () {
      var id = (panel.querySelector('#xzDevId').value || '').trim();
      var type = panel.querySelector('#xzDevType').value;
      var name = (panel.querySelector('#xzDevName').value || '').trim();
      if (!id) { toastMsg('请填写设备ID'); return; }
      var r = await devAction('register', { id: id, type: type, name: name || (type === 'drone' ? ('无人机 ' + id) : ('机器狗 ' + id)) });
      toastMsg(r && r.ok ? '设备已登记：' + id : ('登记失败：' + ((r && r.message) || '未知错误')));
      refresh();
    };
    panel.addEventListener('click', async function (ev) {
      var t = ev.target;
      if (!t || !t.getAttribute) return;
      var act = t.getAttribute('data-dev-act');
      var did = t.getAttribute('data-dev-id');
      if (!act || !did) return;
      t.disabled = true;
      var r = await devAction('command', { device_id: did, action: act });
      t.disabled = false;
      toastMsg(r && r.ok ? (r.message || ('已下发 ' + act)) : ('指令失败：' + ((r && r.message) || '未知错误')));
      refresh();
    });
  }

  function render(r) {
    var box = document.getElementById('xzDevList');
    if (!box) return;
    if (!r || !r.ok) { box.innerHTML = '<div class="hint">获取设备失败：' + esc((r && r.message) || '未知错误') + '</div>'; return; }
    var ds = r.devices || [];
    if (!ds.length) { box.innerHTML = '<div class="hint">暂无已接入设备。可在下方登记设备，或由无人机/机器狗终端向后端上报遥测数据。</div>'; return; }
    var html = '';
    for (var i = 0; i < ds.length; i++) {
      var d = ds[i] || {};
      var isDog = d.type === 'robot_dog';
      var acts = isDog ? DOG_ACTIONS : DRONE_ACTIONS;
      var on = Number(d.online) === 1;
      html += '<div class="card">';
      html += '<div class="row"><span class="dot" style="background:' + (on ? '#22c55e' : '#94a3b8') + '"></span>' +
        '<span class="nm">' + esc(d.name || d.id) + '</span>' +
        '<span class="kv">' + (isDog ? '机器狗' : '无人机') + ' · ' + esc(d.id) + ' · ' + (on ? '在线' : '离线') + '</span></div>';
      html += '<div class="kv">状态：' + esc(d.status || '-') + ' ｜ 电量：' + Math.round(Number(d.battery) || 0) + '%' +
        (d.lat || d.lng ? (' ｜ 位置：' + d.lat + ',' + d.lng) : '') +
        (d.alt ? (' ｜ 高度：' + d.alt + 'm') : '') +
        (d.speed ? (' ｜ 速度：' + d.speed + 'm/s') : '') + '</div>';
      html += '<div class="kv">更新时间：' + esc(d.updated_at || '-') + (d.camera ? (' ｜ 相机：' + esc(d.camera)) : '') + '</div>';
      html += '<div class="acts">';
      for (var j = 0; j < acts.length; j++) {
        html += '<button data-dev-act="' + acts[j][0] + '" data-dev-id="' + esc(d.id) + '">' + acts[j][1] + '</button>';
      }
      html += '</div></div>';
    }
    box.innerHTML = html;
  }

  async function refresh() {
    if (!open) return;
    var r = await devAction('list', {});
    render(r);
  }

  function toggle(force) {
    open = (typeof force === 'boolean') ? force : !open;
    var p = document.getElementById('xzDevPanel');
    if (p) p.classList.toggle('show', open);
    if (open) {
      refresh();
      if (timer < 0) timer = window.setInterval(refresh, 1200);
    } else if (timer >= 0) {
      clearInterval(timer);
      timer = -1;
    }
  }

  document.addEventListener('DOMContentLoaded', injectUi);
})();
