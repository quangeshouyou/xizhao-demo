/* 犀照 Web UI · 与 C 后端通过 WebView2 消息桥通信 */
/* 统一后端 API 基址：桌面 WebView2 由宿主注入 window.__xzApiBase（支持 XZ_PORT_OFFSET 隔离端口）；鸿蒙/浏览器回退 8766 */
window.__xzApiBase = window.__xzApiBase || (function () {
  try { var u = new URL(location.href); if (u.port) { var p = parseInt(u.port, 10); if (p >= 8765 && p <= 8785) return 'http://127.0.0.1:' + (p + 1); } } catch (e) {}
  return 'http://127.0.0.1:8766';
})();
const hasBridge = !!(window.chrome && window.chrome.webview);
const bridge = {
  seq: 0,
  pending: new Map(),
  call(cmd, ...args) {
    if (!hasBridge) return Promise.resolve(mockCall(cmd, args));
    return new Promise((resolve) => {
      const id = ++this.seq;
      this.pending.set(id, resolve);
      window.chrome.webview.postMessage([id, cmd, ...args].join('\t'));
    });
  },
};
window.__xzResolve = (id, payload) => {
  const fn = bridge.pending.get(Number(id));
  if (fn) { bridge.pending.delete(Number(id)); fn(payload); }
};

/* ---------- 当前会话角色（RBAC） ---------- */
window.__xzRole = 'admin';
window.__xzDisplayName = '';
function xzRoleLabel(role) {
  if (role === 'admin') return '管理员';
  if (role === 'operator') return '办案员';
  if (role === 'viewer') return '只读员';
  return String(role || '');
}
function xzIsAdmin() { return (window.__xzRole || 'admin') === 'admin'; }
function xzIsViewer() { return window.__xzRole === 'viewer'; }
window.xzRoleLabel = xzRoleLabel;
window.xzIsAdmin = xzIsAdmin;
window.xzIsViewer = xzIsViewer;
function xzUpdateUserBadge() {
  const el = document.getElementById('curUserState');
  if (!el) return;
  const acct = window.__xzUser || '';
  if (!acct) { el.textContent = '未登录'; return; }
  el.textContent = (window.__xzDisplayName && window.__xzDisplayName !== acct ? window.__xzDisplayName + '（' + acct + '）' : acct)
    + ' · ' + xzRoleLabel(window.__xzRole);
}
function xzApplyRoleUI() {
  xzUpdateUserBadge();
  const admin = xzIsAdmin();
  const save = document.getElementById('setSave');
  if (save && save.tagName === 'BUTTON') {
    save.disabled = !admin;
    save.style.opacity = admin ? '' : '.5';
    save.title = admin ? '' : '权限不足：仅管理员可修改系统设置';
    save.textContent = admin ? '保存并生效' : '仅管理员可保存设置';
  }
  /* 非管理员禁用设置面板中的写入型控件（同步令牌读取本就仅 admin 可读） */
  try {
    document.querySelectorAll('#settingsLayer input, #settingsLayer .act').forEach((el) => {
      if (!admin) {
        if (!el.dataset.xzRoleLock) { el.dataset.xzRoleLock = '1'; el.dataset.xzPrevDisabled = el.disabled ? '1' : '0'; }
        el.disabled = true;
        el.title = '权限不足：仅管理员可修改系统设置';
      } else if (el.dataset.xzRoleLock) {
        el.disabled = el.dataset.xzPrevDisabled === '1';
        el.title = '';
      }
    });
  } catch (e) {}
  /* 通知工作区刷新系统管理入口可用状态 */
  try { window.dispatchEvent(new Event('xz-role')); } catch (e) {}
}
window.xzApplyRoleUI = xzApplyRoleUI;

/* 通过宿主消息桥为本机 8766 POST 请求计算 HMAC 签名头（密钥仅在 C 后端内存/DPAPI，不暴露给 JS）。
 * 返回 { 'X-Xz-Timestamp', 'X-Xz-Signature' }；未启用 HMAC 或签名失败时返回空对象。 */
window.xzSignHeaders = async function (method, pathQuery, bodyStr) {
  const out = {};
  if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') return out;
  try {
    const payload = JSON.stringify({
      method: method || 'POST',
      path: pathQuery || '',
      body: bodyStr == null ? '' : String(bodyStr)
    });
    const raw = await bridge.call('sync.sign', payload);
    if (!raw || typeof raw !== 'string') return out;
    let d = null;
    try { d = JSON.parse(raw); } catch (e) { return out; }
    if (d && d.ok !== false && d.enabled && d.timestamp && d.signature) {
      out['X-Xz-Timestamp'] = String(d.timestamp);
      out['X-Xz-Signature'] = String(d.signature);
    }
  } catch (e) {}
  return out;
};

/* 无 WebView2 消息桥时的安全降级：不伪造登录、不伪造业务数字或回复 */
function mockCall(cmd, args) {
  if (cmd === 'login') return 'fail';
  if (cmd === 'auth.login') return JSON.stringify({ ok: false, message: '未连接本机后端' });
  if (cmd === 'auth.me') return JSON.stringify({ ok: false, message: '未连接本机后端' });
  if (cmd === 'sync.sign') return '{}';
  if (cmd === 'stats') return JSON.stringify({cases: 0, open: 0, overdue: 0, property: 0, agents: 0, audit: ''});
  if (cmd === 'settings') return JSON.stringify({});
  if (cmd === 'sync.token') return 'ERR: 未连接本机后端';
  if (cmd === 'list') return JSON.stringify({columns: [], rows: [], count: 0});
  if (cmd === 'detail') return JSON.stringify({title: '', fields: [], actions: []});
  if (cmd === 'history') return '[]';
  if (cmd === 'proactive') return JSON.stringify({alerts: []});
  if (cmd === 'action') return JSON.stringify({ok: false, message: '未连接本机后端（WebView2 消息桥不可用）'});
  if (cmd === 'audit') return 'ERR: 未连接本机后端';
  if (cmd === 'asr.rt.start') return 'fail';
  if (cmd === 'asr.rt.poll') return JSON.stringify({});
  if (cmd === 'call.start') return '实时通话不可用：未连接本机后端';
  if (cmd === 'call.poll') return JSON.stringify({});
  if (cmd === 'chat' || cmd === 'voice_text' || cmd === 'voice') return '未连接本机后端：请通过犀照桌面端运行。';
  return '';
}

const $ = (s, el = document) => el.querySelector(s);
const $$ = (s, el = document) => [...el.querySelectorAll(s)];
let loggedIn = false;

/* ---------- 工具 ---------- */
function toast(text) {
  const t = $('#toast');
  t.textContent = text;
  /* 清除全局 error 处理器可能残留的错误配色 */
  t.style.background = '';
  t.style.color = '';
  t.classList.add('show');
  clearTimeout(t._timer);
  t._timer = setTimeout(() => t.classList.remove('show'), 2600);
}
function fmt(n) {
  n = Number(n) || 0;
  if (n >= 100000000) return (n / 100000000).toFixed(1) + ' 亿';
  if (n >= 10000) return (n / 10000).toFixed(1) + ' 万';
  return String(n);
}
function animateCount(el, target, isMoney) {
  const start = performance.now(), from = 0, dur = 900;
  function step(t) {
    const p = Math.min(1, (t - start) / dur);
    const v = Math.round(from + (target - from) * (1 - Math.pow(1 - p, 3)));
    el.textContent = isMoney ? fmt(v) : String(v);
    if (p < 1) requestAnimationFrame(step);
  }
  requestAnimationFrame(step);
}

/* ---------- 登录 ---------- */
async function doLogin() {
  const user = $('#loginUser').value.trim();
  const pass = $('#loginPass').value;
  if (!user || !pass) { $('#loginErr').textContent = '请输入账号与密码'; return; }
  const btn = $('#loginBtn');
  if (btn.disabled) return;
  btn.disabled = true; btn.style.opacity = .7;
  let lg = null;
  try {
    const raw = await bridge.call('auth.login', user, pass);
    if (raw && typeof raw === 'string') {
      try { const j = JSON.parse(raw); if (j && typeof j === 'object') lg = j; } catch (e) {}
      if (!lg && raw === 'ok') lg = { ok: true, account: user, role: 'admin', display_name: user };
    }
  } catch (e) { lg = null; }
  const ok = !!(lg && lg.ok);
  btn.disabled = false; btn.style.opacity = 1;
  if (!ok) {
    loggedIn = false;
    $('#loginErr').textContent = (lg && lg.message) || '账号或密码错误，请输入账号密码';
    const card = $('.login-card');
    card.classList.remove('shake'); void card.offsetWidth; card.classList.add('shake');
    return;
  }
  loggedIn = true;
  window.__xzUser = lg.account || lg.username || user;
  window.__xzRole = lg.role || 'admin';
  window.__xzDisplayName = lg.display_name || window.__xzUser;
  $('#loginErr').textContent = '';
  $('#loginLayer').classList.add('hide');
  document.body.classList.remove('locked');
  try { xzApplyRoleUI(); } catch (e) {}
  setTimeout(loadStats, 350);
  toast('欢迎回来，' + (window.__xzDisplayName || window.__xzUser) + '（' + xzRoleLabel(window.__xzRole) + '）');
  /* 登录成功后不再自动抢占麦克风：语音由用户点击话筒/通话按钮开启，
   * 避免未配置豆包 Key 时登录即弹错误提示、以及鸿蒙端登录即弹系统麦克风授权框。 */
  try { sessionStorage.setItem('xz_session_user', window.__xzUser || ''); } catch (e) {}
  /* 通知工作区执行登录后才允许的初始化（历史恢复 / 主动巡检 / URL 参数） */
  try { window.dispatchEvent(new Event('xz-login')); } catch (e) {}
  if (new URLSearchParams(location.search).get('auto') === '1') setTimeout(() => sendChat('查看超期期限'), 1600);
}

/* 页面被 WebView 内核重载（如渲染进程恢复）时恢复本会话，避免已登录界面被重置回登录页。
 * 仅当后端进程仍保持登录态时生效；应用重启后 auth.me 失败会回到正常登录流程。 */
async function xzRestoreSession() {
  if (loggedIn) return;
  let u = '';
  try { u = sessionStorage.getItem('xz_session_user') || ''; } catch (e) {}
  if (!u) return;
  let lg = null;
  try {
    const raw = await bridge.call('auth.me');
    if (raw && typeof raw === 'string' && raw.charAt(0) === '{') lg = JSON.parse(raw);
  } catch (e) { lg = null; }
  if (!lg || !lg.ok) {
    try { sessionStorage.removeItem('xz_session_user'); } catch (e) {}
    return;
  }
  loggedIn = true;
  window.__xzUser = lg.account || u;
  window.__xzRole = lg.role || 'admin';
  window.__xzDisplayName = lg.display_name || window.__xzUser;
  $('#loginErr').textContent = '';
  $('#loginLayer').classList.add('hide');
  document.body.classList.remove('locked');
  try { xzApplyRoleUI(); } catch (e) {}
  setTimeout(loadStats, 120);
  try { window.dispatchEvent(new Event('xz-login')); } catch (e) {}
}

/* ---------- 导航辅助 ---------- */
function xzNavMod(label) {
  const btns = Array.from(document.querySelectorAll('.rail-btn'));
  const b = btns.find((x) => x.getAttribute('data-mod') === label);
  if (b) { b.click(); return true; }
  return false;
}
/* 兼容旧接口：语音/文字功能指令已统一收敛到 window.XZCmd（见 command_bus.js），
 * 优先走 resolve（后端语义解析 + 本地兜底），这里只做委托，不再保留重复匹配逻辑。 */
function xzVoiceIntent(text) {
  if (!window.XZCmd) return false;
  const fn = (typeof window.XZCmd.resolve === 'function') ? window.XZCmd.resolve
    : ((typeof window.XZCmd.route === 'function') ? window.XZCmd.route : null);
  if (!fn) return false;
  const t = String(text == null ? '' : text).trim();
  const pendingWords = /^(确认|确定|是的|是|好|好的|执行|可以|同意|取消|不用了|算了|不|否|不要|放弃|confirm|yes|no|ok|cancel)$/i.test(t);
  if (typeof window.XZCmd.match === 'function' && !pendingWords && !window.XZCmd.match(text)) return false;
  Promise.resolve(fn.call(window.XZCmd, text, 'voice')).then((r) => {
    if (r && r.handled && r.reply) { try { appendMsg('ai', r.reply); } catch (e) {} }
  }).catch(() => {});
  return true;
}
function xzVoiceMod(text) { return xzVoiceIntent(text); }

/* ---------- 数据 ---------- */
async function loadStats() {
  let raw = '';
  try { raw = await bridge.call('stats'); } catch (e) {}
  const d = (() => { try { return JSON.parse(raw); } catch (e) { return {cases: 0, open: 0, overdue: 0, property: 0}; } })();
  animateCount($('[data-stat="cases"]'), d.cases || 0);
  animateCount($('[data-stat="open"]'), d.open || 0);
  animateCount($('[data-stat="overdue"]'), d.overdue || 0);
  animateCount($('[data-stat="property"]'), d.property || 0, true);
  const cap = $('#capSummary');
  if (cap) cap.textContent = '案件 ' + (d.cases || 0) + ' · 未结期限 ' + (d.open || 0) + ' · 超期 ' + (d.overdue || 0) + ' · ' + (d.agents || 0) + ' 个 Agent 就绪';
  const st = $('#auditState');
  if (st) st.textContent = (d.audit && String(d.audit).startsWith('OK')) || d.audit === 'OK' ? '完整 · SHA-256 校验通过' : '待验证';
  loadAiStatus();
}

/* ---------- 聊天 ---------- */
function appendMsg(role, text) {
  text = String(text == null ? '' : text);
  const scroll = $('#chatScroll');
  const msg = document.createElement('div');
  msg.className = 'msg ' + (role === 'user' ? 'user' : 'ai');
  const av = document.createElement('div');
  av.className = 'm-avatar';
  av.textContent = role === 'user' ? '管' : '犀';
  const b = document.createElement('div');
  b.className = 'bubble';
  text.split(/\n{2,}/).forEach((para) => {
    const p = document.createElement('p');
    p.textContent = para;
    b.appendChild(p);
  });
  msg.appendChild(av); msg.appendChild(b);
  scroll.appendChild(msg);
  scroll.scrollTop = scroll.scrollHeight;
}
function av(s){ try { if (window.XZAvatar) window.XZAvatar.setState(s); } catch(e){} }
function setSpeaking(on) {
  const st = $('#humanStatus');
  st.classList.toggle('busy', on);
  st.querySelector('span').textContent = on ? '正在回答…' : '在线 · 随时待命';
  $('#voiceBars').classList.toggle('on', on);
  if (!on) av('idle');
}
function setStatus(text, busy) {
  const st = $('#humanStatus');
  st.classList.toggle('busy', !!busy);
  st.querySelector('span').textContent = text;
  $('#voiceBars').classList.toggle('on', !!busy);
}
let sending = false;
async function sendChat(textOverride) {
  const input = $('#chatInput');
  const text = (textOverride ?? input.value).trim();
  if (!text || sending) return;
  input.value = '';
  appendMsg('user', text);
  sending = true;
  /* 能力按钮/明确指令“运行X Agent”：直接调用后端真实 Agent（agent.run），不依赖模型自由选工具 */
  const capMatch = /^运行\s*(接处警|受立案|画像|勘查|重建|情报|视频|电子数据|审讯|证据|资金|财物|期限|文书|组卷|监督|指挥|培训)\s*Agent$/.exec(text);
  if (capMatch) {
    const capName = capMatch[1];
    let capReply = '';
    try {
      const CAP_CODE = { '接处警': 'intake', '受立案': 'filing', '画像': 'portrait', '勘查': 'scene', '重建': 'reconstruction', '情报': 'intelligence', '视频': 'video', '电子数据': 'cyber', '审讯': 'interrogation', '证据': 'evidence', '资金': 'finance', '财物': 'property', '期限': 'deadline', '文书': 'document', '组卷': 'dossier', '监督': 'supervision', '指挥': 'command', '培训': 'training' };
      const rawAct = await bridge.call('action', 'agent.run', JSON.stringify({ agent: CAP_CODE[capName] || capName, input: text }));
      let r = null;
      try { r = JSON.parse(rawAct); } catch (eP) { r = null; }
      if (r && r.ok) capReply = r.message || (capName + ' Agent 运行完成');
      else capReply = (r && (r.message || r.error)) ? String(r.message || r.error) : '执行失败：后端未返回可解析的结果';
    } catch (eA) { capReply = '执行失败：' + (eA && eA.message ? eA.message : eA); }
    appendMsg('ai', capReply || '（无回复）');
    sending = false;
    setStatus('在线 · 随时待命', false);
    av('idle');
    return;
  }
  /* 语音/文字统一语义入口（与豆包全双工语音、现场3D输入框完全同源）：
   * XZCmd.resolve 结构化指令总线 → 未命中则 DeepSeek 全部工具对话（含实时界面上下文） */
  const t0 = performance.now();
  let ask = null;
  if (typeof window.xzSemanticAsk === 'function') {
    try { ask = await window.xzSemanticAsk(text, 'text'); } catch (e) { ask = null; }
  } else {
    let routed = null;
    if (window.XZCmd && typeof window.XZCmd.resolve === 'function') {
      try { routed = await window.XZCmd.resolve(text, 'text'); } catch (e2) { routed = null; }
    } else if (window.XZCmd && typeof window.XZCmd.route === 'function') {
      try { routed = await window.XZCmd.route(text, 'text'); } catch (e3) { routed = null; }
    }
    if (routed && routed.handled) ask = { handled: true, reply: routed.reply || '已执行。' };
    else {
      let reply = '';
      try { reply = await bridge.call('chat', text, (window.__xzUiContext ? window.__xzUiContext() : '')); }
      catch (e4) { reply = '后端连接异常，请稍后重试。'; }
      ask = { handled: false, reply: reply };
    }
  }
  const reply = (ask && ask.reply) ? String(ask.reply) : '';
  if (ask && ask.handled) {
    appendMsg('ai', reply || '已执行。');
    sending = false;
    setStatus('在线 · 随时待命', false);
    av('idle');
    if (reply) speakReply(reply);
    return;
  }
  const elapsed = performance.now() - t0;
  $('#typing').classList.add('show');
  setStatus('正在思考…', true);
  av('thinking');
  setTimeout(async () => {
    $('#typing').classList.remove('show');
    appendMsg('ai', reply || '（无回复）');
    sending = false;
    speakReply(reply || '');
  }, Math.max(0, 380 - elapsed));
}
function avatarEmotion(text) {
  if (/超期|风险|异常|失败|警告|违法|错误|取消/.test(text || '')) return 'serious';
  if (/成功|完成|已生成|欢迎|谢谢|很好|可以了/.test(text || '')) return 'happy';
  if (/建议|请问|需要|注意/.test(text || '')) return 'relaxed';
  return 'neutral';
}
let speakNodTimer = null;
function startSpeakReaction(text) {
  if (!window.XZAvatar) return;
  const e = avatarEmotion(text);
  try { XZAvatar.setEmotion(e); } catch (err) {}
  clearInterval(speakNodTimer);
  speakNodTimer = setInterval(() => { try { XZAvatar.nod(); } catch (e2) {} }, 3000);
}
function stopSpeakReaction() {
  clearInterval(speakNodTimer); speakNodTimer = null;
  try { if (window.XZAvatar) XZAvatar.setEmotion('neutral'); } catch (e) {}
}
function speakReply(text, forcedAudio) {
  setStatus('正在回答…', true);
  av('speaking');
  startSpeakReaction(text);
  if (forcedAudio) {
    const isWavF = forcedAudio.indexOf('WAV:') === 0;
    const b64F = isWavF ? forcedAudio.slice(4) : forcedAudio;
    const srcF = 'data:audio/' + (isWavF ? 'wav' : 'mp3') + ';base64,' + b64F;
    window.XZAvatar && XZAvatar.speakAudio(srcF)
      .then(() => { setStatus('在线 · 随时待命', false); stopSpeakReaction(); });
    return;
  }
  /* 文字模式完全静音；语音只允许通过全双工“通话”按钮产生 */
  const sec = Math.min(9, Math.max(1.6, (text || '').length / 6));
  if (window.XZAvatar) XZAvatar.speakSynthetic(sec);
  setTimeout(() => { setStatus('在线 · 随时待命', false); stopSpeakReaction(); }, sec * 1000);
}

/* ---------- 音频编码工具（供 voice.js / workspace.js 共用；持续监听与通话逻辑见 voice.js） ---------- */
function encodeWav(chunks, rate) {
  let len = chunks.reduce((a, c) => a + c.length, 0);
  const buf = new ArrayBuffer(44 + len * 2), v = new DataView(buf);
  const ws = (o, s) => { for (let i = 0; i < s.length; i++) v.setUint8(o + i, s.charCodeAt(i)); };
  ws(0, 'RIFF'); v.setUint32(4, 36 + len * 2, true); ws(8, 'WAVEfmt ');
  v.setUint32(16, 16, true); v.setUint16(20, 1, true); v.setUint16(22, 1, true);
  v.setUint32(24, rate, true); v.setUint32(28, rate * 2, true); v.setUint16(32, 2, true);
  v.setUint16(34, 16, true); ws(36, 'data'); v.setUint32(40, len * 2, true);
  let o = 44;
  for (const ch of chunks) for (let i = 0; i < ch.length; i++) {
    let s = Math.max(-1, Math.min(1, ch[i]));
    v.setInt16(o, s < 0 ? s * 0x8000 : s * 0x7fff, true); o += 2;
  }
  return buf;
}
function arrayBufferToBase64(buf) {
  let bin = ''; const bytes = new Uint8Array(buf);
  for (let i = 0; i < bytes.length; i += 8192)
    bin += String.fromCharCode.apply(null, bytes.subarray(i, i + 8192));
  return btoa(bin);
}

/* ---------- 能力 ---------- */
const CAPS = [
  ['接处警', 'i-chat', '#38e1ff'], ['受立案', 'i-folder', '#8b5cf6'], ['画像', 'i-users', '#ff5da2'],
  ['勘查', 'i-search', '#4ade80'], ['重建', 'i-grid', '#ffc466'], ['情报', 'i-activity', '#38e1ff'],
  ['视频', 'i-activity', '#ff5da2'], ['电子数据', 'i-db', '#8b5cf6'], ['审讯', 'i-chat', '#4ade80'],
  ['证据', 'i-shield', '#38e1ff'], ['资金', 'i-package', '#ffc466'], ['财物', 'i-package', '#8b5cf6'],
  ['期限', 'i-clock', '#ff5da2'], ['文书', 'i-file', '#38e1ff'], ['组卷', 'i-file', '#4ade80'],
  ['监督', 'i-shield', '#ffc466'], ['指挥', 'i-branch', '#8b5cf6'], ['培训', 'i-users', '#38e1ff'],
];
function buildCaps() {
  const g = $('#capGrid');
  if (!g) return;
  g.innerHTML = '';
  CAPS.forEach(([name, icon, color]) => {
    const b = document.createElement('button');
    b.className = 'cap'; b.style.setProperty('--cc', color);
    /* 用 DOM 构造代替 innerHTML 拼接（图标/名称虽为常量，仍统一走安全写法） */
    const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
    svg.setAttribute('class', 'ic');
    const use = document.createElementNS('http://www.w3.org/2000/svg', 'use');
    use.setAttribute('href', '#' + icon);
    svg.appendChild(use);
    const sp = document.createElement('span');
    sp.textContent = name;
    b.appendChild(svg); b.appendChild(sp);
    b.onclick = () => sendChat('运行' + name + ' Agent');
    b.onmousemove = (e) => {
      const r = b.getBoundingClientRect();
      b.style.setProperty('--mx', ((e.clientX - r.left) / r.width * 100) + '%');
      b.style.setProperty('--my', ((e.clientY - r.top) / r.height * 100) + '%');
    };
    g.appendChild(b);
  });
}

/* ---------- 窗口 ---------- */
function initWindowControls() {
  $$('.win-actions button').forEach((b) => {
    b.onclick = () => bridge.call('window', b.dataset.win);
  });
  const bar = $('#titlebar');
  bar.addEventListener('mousedown', (e) => {
    if (e.button !== 0) return;
    /* 排除所有按钮/输入框/搜索框及标题栏内的可点击芯片（含 #xzDevFab 警用装备 div、.chip），避免被当作拖动窗口吞掉点击 */
    if (e.target.closest('button,input,.cmd-search,#xzDevFab,.chip')) return;
    bridge.call('window', 'drag');
  });
  bar.addEventListener('dblclick', (e) => {
    if (e.target.closest('button,input,.cmd-search,#xzDevFab,.chip')) return;
    bridge.call('window', 'toggle');
  });
}

/* ---------- 审计链校验（首页系统状态 + 审计模块工具栏共用） ---------- */
async function xzVerifyAudit() {
  let raw = '';
  try { raw = await bridge.call('audit'); } catch (e) { raw = 'ERR: ' + (e && e.message ? e.message : e); }
  raw = raw == null ? '' : String(raw);
  const ok = /^OK\b/i.test(raw);
  const st = $('#auditState');
  if (st) st.textContent = ok ? '完整 · SHA-256 校验通过' : (raw || '校验失败');
  const res = document.getElementById('auditVerifyResult');
  if (res) {
    res.textContent = raw || '后端未返回校验结果';
    res.className = 'aud-verify-result ' + (ok ? 'ok' : 'err');
  }
  const at = document.getElementById('auditVerifiedAt');
  if (at) at.textContent = '校验于 ' + new Date().toLocaleTimeString('zh-CN', { hour12: false });
  toast(raw || '审计链校验完成');
  return { ok: ok, raw: raw };
}

/* ---------- 事件绑定 ---------- */
function initEvents() {
  $('#btnSend').onclick = () => sendChat();
  $('#chatInput').addEventListener('keydown', (e) => { if (e.key === 'Enter' && !e.isComposing && e.keyCode !== 229) sendChat(); });
  const micBtn = $('#btnMic');
  if (micBtn) micBtn.onclick = () => {
    if (typeof vActive !== 'undefined' && vActive) vStop(); else vStart();
  };
  $$('.quick').forEach((q) => q.onclick = () => sendChat(q.dataset.q));
  $('#btnVerify').onclick = () => { xzVerifyAudit(); };
  $('#loginBtn').onclick = doLogin;
  $('#loginPass').addEventListener('keydown', (e) => { if (e.key === 'Enter') doLogin(); });
  $('#cmdSearch').onclick = () => {
    if (window.XZCmd && typeof window.XZCmd.openPalette === 'function') window.XZCmd.openPalette();
    else toast('命令面板未就绪');
  };
  /* 侧栏导航由 workspace.js 统一接管（避免重复绑定 onclick 互相覆盖） */
  // 人像卡片微光跟随
  const card = $('#humanCard');
  card.addEventListener('mousemove', (e) => {
    const r = card.getBoundingClientRect();
    const nx = (e.clientX - r.left) / r.width - .5;
    const ny = (e.clientY - r.top) / r.height - .5;
    card.style.setProperty('--mx', ((e.clientX - r.left) / r.width * 100) + '%');
    card.style.setProperty('--my', ((e.clientY - r.top) / r.height * 100) + '%');
    if (window.XZAvatar) XZAvatar.glance(nx * 1.6, ny * 1.6);
  });
  card.addEventListener('mouseleave', () => { if (window.XZAvatar) XZAvatar.glance(0, 0); });
}

/* ---------- AI 设置 ---------- */
let cfgCache = null;
async function loadAiStatus() {
  let d = {has_ds_key: false, has_doubao_token: false, doubao_appid: '', ds_model: 'deepseek-flash', tts_voice: ''};
  try { d = JSON.parse(await bridge.call('settings')); } catch (e) {}
  cfgCache = d;
  const t = $('#aiTextState'), v = $('#aiVoiceState');
  if (t) t.textContent = d.has_ds_key ? 'DeepSeek · ' + (d.ds_model || 'deepseek-chat') : 'DeepSeek 未配置';
  if (v) {
    if (d.key_conflict) v.textContent = '豆包 Key 与 DeepSeek 相同，请更换';
    else if (d.has_api_key && d.api_key_len && d.api_key_len < 24) v.textContent = 'API Key 长度异常（' + d.api_key_len + ' 位）：请从豆包语音 API Key 管理复制完整 Key';
    else if (d.has_api_key) v.textContent = '豆包全双工实时语音 · ' + (d.tts3_voice || '') + ' · Key ' + (d.api_key_len || 0) + ' 位';
    else if (d.doubao_appid && d.has_doubao_token) v.textContent = '豆包 v1 · Token ' + (d.token_len || 0) + ' 位';
    else v.textContent = '豆包未配置';
  }
  return d;
}
/* 用后端 settings 返回填充表单（打开面板与语音“保存设置”共用，避免两套填充逻辑不同步） */
function fillSettingsForm(cfg) {
  const d = cfg || {};
  $('#setDsBase').value = d.ds_base || 'https://api.deepseek.com';
  $('#setDsModel').value = d.ds_model || 'deepseek-flash';
  $('#setAppId').value = d.doubao_appid || '';
  /* 音色统一读写后端实际使用的 tts3_voice；旧字段 tts_voice 仅在读取时兼容回退 */
  $('#setVoice').value = d.tts3_voice || d.tts_voice || 'zh_female_vv_jupiter_bigtts';
  $('#setRes').value = d.asr_resource || 'volc.bigasr.auc_turbo';
  $('#setTtsOn').checked = d.tts_on !== false;
  $('#setDsKey').value = ''; $('#setToken').value = ''; $('#setApiKey').value = '';
  $('#setDsKey').placeholder = d.has_ds_key ? '已配置 · 留空保持不变' : 'sk-…';
  $('#setToken').placeholder = d.has_doubao_token ? '已配置 · 留空保持不变' : '旧版 Access Token';
  $('#setApiKey').placeholder = d.has_api_key ? '已配置 · 留空保持不变' : '新版 API Key';
  const opt = {
    setVisionBase: d.vision_base || '', setVisionModel: d.vision_model || '',
    setFaceBase: d.face_base || '', setReconBase: d.recon_base || '', setReconModel: d.recon_model || ''
  };
  Object.entries(opt).forEach(([id, val]) => { const el = document.getElementById(id); if (el) el.value = val; });
  [['setVisionKey', d.has_vision_key, '视觉 Key'], ['setFaceKey', d.has_face_key, '人脸 Key'], ['setReconKey', d.has_recon_key, '重建 Key'], ['setEmbedKey', d.has_embed_key, '嵌入 API Key']]
    .forEach(([id, has, label]) => { const el = document.getElementById(id); if (el) { el.value = ''; el.placeholder = has ? '已配置 · 留空保持不变' : label; } });
  { const eb = document.getElementById('setEmbedBase'); if (eb) eb.value = d.embed_base || '';
    const em = document.getElementById('setEmbedModel'); if (em) em.value = d.embed_model || ''; }
}
function openSettings() {
  /* 尚未读取后端配置时先加载，避免用默认值回填后被“保存”覆盖真实配置 */
  if (cfgCache) fillSettingsForm(cfgCache);
  else loadAiStatus().then(fillSettingsForm);
  $('#settingsLayer').classList.add('show');
  try { xzApplyRoleUI(); } catch (e) {}
  if (typeof xzIsAdmin === 'function' && !xzIsAdmin()) {
    toast('当前角色（' + xzRoleLabel(window.__xzRole) + '）不可修改系统设置，仅管理员可保存');
  }
  try { window.dispatchEvent(new Event('xz-settings-open')); } catch (e) {}
  loadSyncToken();
}
/* ---------- 同步令牌（鸿蒙回传鉴权，真实命令 sync.token，纯文本或 ERR:…） ---------- */
let syncTokenValue = '';
let syncTokenLoading = false;
async function loadSyncToken() {
  const inp = document.getElementById('setSyncToken');
  const state = document.getElementById('syncTokenState');
  if (!inp) return;
  if (syncTokenLoading) return;
  syncTokenLoading = true;
  syncTokenValue = '';
  inp.value = '';
  inp.type = 'password';
  inp.placeholder = '正在读取本机同步令牌…';
  const tg = document.getElementById('btnSyncTokenToggle');
  if (tg) tg.textContent = '显示';
  if (state) { state.className = 'set-hint sync-token-state'; state.textContent = '正在读取本机同步令牌…'; }
  let raw = '';
  try { raw = await bridge.call('sync.token'); }
  catch (e) { raw = 'ERR: ' + (e && e.message ? e.message : e); }
  syncTokenLoading = false;
  raw = raw == null ? '' : String(raw).trim();
  if (!raw || /^ERR\b/i.test(raw)) {
    inp.placeholder = '未读取到同步令牌';
    if (state) {
      state.className = 'set-hint sync-token-state err';
      state.textContent = raw ? ('读取同步令牌失败：' + raw.replace(/^ERR[:\s]*/i, '')) : '读取同步令牌失败：后端未返回令牌（可能尚未配置，或后端暂未支持 sync.token 命令）';
    }
    return;
  }
  syncTokenValue = raw;
  inp.value = raw;
  inp.placeholder = '';
  if (state) {
    state.className = 'set-hint sync-token-state ok';
    state.textContent = '已读取本机同步令牌（' + raw.length + ' 位）。非本机访问 8765–8768 需在闻简页填写该令牌。';
  }
}
function toggleSyncTokenVisible() {
  const inp = document.getElementById('setSyncToken');
  if (!inp) return;
  const show = inp.type === 'password';
  inp.type = show ? 'text' : 'password';
  const tg = document.getElementById('btnSyncTokenToggle');
  if (tg) tg.textContent = show ? '隐藏' : '显示';
}
async function xcopyText(text) {
  if (!text) return false;
  try {
    if (navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
      await navigator.clipboard.writeText(text);
      return true;
    }
  } catch (e) {}
  try {
    const ta = document.createElement('textarea');
    ta.value = text;
    ta.setAttribute('readonly', '');
    ta.style.cssText = 'position:fixed;left:-9999px;top:0;opacity:0';
    document.body.appendChild(ta);
    ta.focus();
    ta.select();
    try { ta.setSelectionRange(0, ta.value.length); } catch (e) {}
    const ok = typeof document.execCommand === 'function' && document.execCommand('copy');
    document.body.removeChild(ta);
    return !!ok;
  } catch (e) { return false; }
}
async function copySyncToken() {
  const inp = document.getElementById('setSyncToken');
  const val = syncTokenValue || (inp ? inp.value : '');
  if (!val) { toast('请先成功读取同步令牌'); return; }
  const ok = await xcopyText(val);
  toast(ok ? '同步令牌已复制到剪贴板' : '复制失败：请点击「显示」后手动选择复制');
}
let settingsSaving = false;
async function saveSettings() {
  if (settingsSaving) return false;
  if (typeof xzIsAdmin === 'function' && !xzIsAdmin()) {
    toast('权限不足：仅管理员可修改系统设置（当前角色：' + xzRoleLabel(window.__xzRole) + '）');
    return false;
  }
  const layer = $('#settingsLayer');
  /* 面板未打开（如语音/文字“保存设置”）时先从后端回填，避免把空表单写回覆盖现有配置 */
  if (!cfgCache || !layer || !layer.classList.contains('show')) {
    await loadAiStatus();
    fillSettingsForm(cfgCache);
  }
  const pairs = [
    ['ds_base', $('#setDsBase').value.trim()],
    ['ds_model', $('#setDsModel').value.trim()],
    ['doubao_appid', $('#setAppId').value.trim()],
    /* 只写后端实际使用的 tts3_voice；旧版 tts_voice/tts_resource/tts2_voice 不再写回 */
    ['tts3_voice', $('#setVoice').value.trim()],
    ['asr_resource', $('#setRes').value.trim()],
    ['tts_on', $('#setTtsOn').checked ? '1' : '0'],
    ['vision_base', ($('#setVisionBase') || {}).value ? $('#setVisionBase').value.trim() : ''],
    ['vision_model', ($('#setVisionModel') || {}).value ? $('#setVisionModel').value.trim() : ''],
    ['face_base', ($('#setFaceBase') || {}).value ? $('#setFaceBase').value.trim() : ''],
    ['recon_base', ($('#setReconBase') || {}).value ? $('#setReconBase').value.trim() : ''],
    ['recon_model', ($('#setReconModel') || {}).value ? $('#setReconModel').value.trim() : '3dgs'],
    ['memory_embed_base', ($('#setEmbedBase') || {}).value ? $('#setEmbedBase').value.trim() : ''],
    ['memory_embed_model', ($('#setEmbedModel') || {}).value ? $('#setEmbedModel').value.trim() : ''],
  ];
  const embk = ($('#setEmbedKey') || {}).value ? $('#setEmbedKey').value.trim() : '';
  if (embk) pairs.push(['memory_embed_key', embk]);
  const dsk = $('#setDsKey').value.trim();
  if (dsk) pairs.push(['ds_key', dsk]);
  const tok = $('#setToken').value.trim();
  if (tok) pairs.push(['doubao_token', tok]);
  const apik = $('#setApiKey').value.trim();
  if (apik) pairs.push(['doubao_api_key', apik]);
  const vk = ($('#setVisionKey') || {}).value ? $('#setVisionKey').value.trim() : '';
  if (vk) pairs.push(['vision_key', vk]);
  const fk = ($('#setFaceKey') || {}).value ? $('#setFaceKey').value.trim() : '';
  if (fk) pairs.push(['face_key', fk]);
  const rk = ($('#setReconKey') || {}).value ? $('#setReconKey').value.trim() : '';
  if (rk) pairs.push(['recon_key', rk]);
  settingsSaving = true;
  const saveBtn = document.getElementById('setSave');
  const oldBtnText = saveBtn ? saveBtn.textContent : '';
  if (saveBtn) { saveBtn.disabled = true; saveBtn.textContent = '保存中…'; }
  let failed = 0;
  let lastErr = '';
  try {
    for (const [k, v] of pairs) {
      try {
        const r = await bridge.call('setkey', k, v || '');
        if (r && r !== 'ok' && String(r).startsWith('ERR')) {
          failed++;
          lastErr = String(r).replace(/^ERR[:\s]*/i, '');
        }
      } catch (e) { failed++; lastErr = (e && e.message) ? e.message : '后端无响应'; }
    }
  } finally {
    settingsSaving = false;
    if (saveBtn) { saveBtn.disabled = false; saveBtn.textContent = oldBtnText || '保存并生效'; }
    try { if (typeof xzApplyRoleUI === 'function') xzApplyRoleUI(); } catch (e) {}
  }
  if (failed > 0) {
    toast('有 ' + failed + ' 项设置保存失败' + (lastErr ? '：' + lastErr : '，请检查本机后端连接'));
  } else {
    if (layer) layer.classList.remove('show');
    toast('设置已保存并生效');
  }
  loadAiStatus();
  return failed === 0;
}

/* ---------- 启动 ---------- */
document.addEventListener('DOMContentLoaded', () => {
  buildCaps();
  initWindowControls();
  initEvents();
  const fileBtn = document.getElementById('btnFile');
  const fileInput = document.getElementById('fileUpload');
  if (fileBtn && fileInput) {
    fileBtn.onclick = () => fileInput.click();
    fileInput.onchange = async () => {
      const f = (fileInput.files || [])[0];
      if (!f) return;
      fileInput.value = '';
      appendMsg('user', '上传文件：' + f.name);
      setStatus('正在上传并解析…', true);
      try {
        const begun = await bridge.call('file.up.begin', f.name);
        if (begun !== 'ok') { appendMsg('ai', '上传初始化失败：' + begun); }
        else {
          const CHUNK = 384 * 1024;
          let sent = 0;
          for (let off = 0; off < f.size; off += CHUNK) {
            const part = await f.slice(off, Math.min(f.size, off + CHUNK)).arrayBuffer();
            const bytes = new Uint8Array(part);
            let bin = '';
            for (let i = 0; i < bytes.length; i += 8192)
              bin += String.fromCharCode.apply(null, bytes.subarray(i, i + 8192));
            await bridge.call('file.up.chunk', btoa(bin));
            sent += part.byteLength;
            setStatus('正在上传并解析… ' + Math.round(sent / Math.max(1, f.size) * 100) + '%', true);
          }
          const raw = await bridge.call('file.up.end');
          let data = null;
          try { data = JSON.parse(raw); } catch (e) {}
          if (data && data.ok && data.file) {
            const x = data.file;
            appendMsg('ai', '文件已智能入库：' + (x.title || x.name) + '\n分类：' + (x.kind || '') + '\n摘要：' + (x.summary || '') + '\n关联：' + (x.linked_module || 'none') + ' / ' + (x.linked_id || ''));
            toast('文件已入库并关联');
          } else {
            appendMsg('ai', '文件入库失败：' + ((data && data.message) || raw || '未知错误'));
          }
        }
      } catch (e) { appendMsg('ai', '文件上传失败：' + e.message); }
      setStatus('在线 · 随时待命', false);
    };
  }
  $('#btnSettings').onclick = () => { loadAiStatus().then(openSettings); };
  $('#setClose').onclick = () => $('#settingsLayer').classList.remove('show');
  $('#setSave').onclick = saveSettings;
  const syncToggle = document.getElementById('btnSyncTokenToggle');
  if (syncToggle) syncToggle.onclick = toggleSyncTokenVisible;
  const syncCopy = document.getElementById('btnSyncTokenCopy');
  if (syncCopy) syncCopy.onclick = copySyncToken;
  const syncReload = document.getElementById('btnSyncTokenReload');
  if (syncReload) syncReload.onclick = loadSyncToken;
  const tt = document.getElementById('btnTestTts');
  const ok = document.getElementById('btnOpenKeys');
  if (ok) ok.onclick = () => bridge.call('openurl', 'https://console.volcengine.com/speech/new/setting/apikeys?projectName=default');
  if (tt) tt.onclick = async () => {
    if (typeof cActive !== 'undefined' && cActive) { toast('实时语音已开启，请直接说话'); return; }
    toast('正在开启豆包全双工实时语音…');
    try { if (typeof vStart === 'function') await vStart(); } catch (e) {}
    toast((typeof cActive !== 'undefined' && cActive) ? '全双工实时语音已开启，请直接说话' : '实时语音启动失败，请检查麦克风权限与豆包 API Key');
  };
  $('#settingsLayer').addEventListener('mousedown', (e) => {
    if (e.target === $('#settingsLayer')) $('#settingsLayer').classList.remove('show');
  });
  window.addEventListener('xz-avatar-ready', () => $('#humanCard').classList.add('avatar-ready'));
  window.addEventListener('xz-avatar-error', () => {
    $('#humanCard').classList.remove('avatar-ready');
    toast('3D 形象加载失败，已切换为静态形象');
  });
  $('#loginLayer').classList.remove('hide');
  $('#loginPass').focus();
  try { xzRestoreSession(); } catch (e) {}
});
