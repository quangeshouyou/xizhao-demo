/* sign_avatar_mobile.js - 闻简「3D 数字人手语演示」页面桥接（ArkWeb 页面内）
 * 提供 window.XZSignAvatarMobile：
 *   ready() / playText(text, opts) / playWord(word, opts) / stop() / setSpeed(x) / state() / onEvent(cb) / info()
 * 说明：
 *   - 词级解析由 sign_avatar.js 完成：36 个内置/别名词动作模板优先；其余词典词按词典拼音逐字母播放
 *     sign_fingerspell_data.js 的 A–Z 示意手型（非官方法定手语标准动作，可替换扩充）；无拼音/未收录词跳过不伪造；
 *   - 字幕/状态同步到页面 DOM，同时 state() 返回 JSON 供 ArkTS 轮询；
 *   - 本页不使用 TTS / 任何语音播放。
 */
(function (root) {
  'use strict';
  root = root || window;

  var state = {
    status: 'loading',        /* loading | ready | playing | done | error */
    playing: false,
    currentWord: '',
    desc: '',
    index: 0,
    total: 0,
    text: '',
    speed: 1,
    skipped: [],
    unknown: [],
    played: [],
    error: '',
    vrmError: '',
    lastResult: null,
    updated: 0
  };
  var listeners = [];
  var playSeq = 0;
  var fullscreen = false;

  function $(id) { try { return document.getElementById(id); } catch (e) { return null; } }
  function setText(id, s) { var el = $(id); if (el) el.textContent = s == null ? '' : String(s); }

  function isAvatarReady() {
    try {
      var av = root.XZAvatar;
      return !!(av && typeof av.isReady === 'function' && av.isReady() && typeof av.setSignPose === 'function');
    } catch (e) { return false; }
  }
  function isPlaying() {
    try { return !!(root.XZSignAvatar && root.XZSignAvatar.isPlaying && root.XZSignAvatar.isPlaying()); } catch (e) { return false; }
  }
  function dictCount() {
    try { return (root.XZSignDictionary && root.XZSignDictionary.count) || 0; } catch (e) { return 0; }
  }
  function builtinCount() {
    try { return (root.XZ_SIGN_AVATAR_ACTIONS && root.XZ_SIGN_AVATAR_ACTIONS.words && root.XZ_SIGN_AVATAR_ACTIONS.words.length) || 0; } catch (e) { return 0; }
  }
  function letterCount() {
    try { return (root.XZ_SIGN_FINGERSPELL && root.XZ_SIGN_FINGERSPELL.list && root.XZ_SIGN_FINGERSPELL.list.length) || 0; } catch (e) { return 0; }
  }

  function emit(type, payload) {
    var evt = { type: type, data: payload || null, t: Date.now() };
    for (var i = 0; i < listeners.length; i++) {
      try { listeners[i](evt); } catch (e) {}
    }
  }

  function errorText(res) {
    if (!res) return '演示失败（未知错误）';
    var err = res.error || '';
    if (err === 'empty_text') return '请输入要演示的文字';
    if (err === 'no_playable_word') {
      var sk = (res.skipped || []).join('、');
      return '没有可演示的词（词典未收录或无拼音无动作）' + (sk ? '，已跳过：' + sk : '');
    }
    if (err === 'avatar_not_ready') return (res.message || '3D 数字人尚未就绪（模型加载中或 WebGL 不可用）');
    if (err === 'engine_missing') return '手语演示引擎未加载';
    if (err === 'no_action') return '未找到该词的动作模板（词典未收录或无拼音）';
    return res.message || ('演示失败：' + err);
  }

  function updateDom() {
    var avReady = isAvatarReady();
    var loading = $('loading');
    var errBox = $('errorBox');
    var playing = state.status === 'playing';
    if (loading) loading.className = (avReady && !state.vrmError) ? 'hidden' : '';
    if (!avReady && state.vrmError) {
      setText('loadingText', '3D 数字人加载失败：' + state.vrmError);
    } else if (!avReady) {
      setText('loadingText', '正在加载 3D 数字人模型（约 26MB），请稍候…');
    }
    if (!avReady && !root.XZAvatar) {
      if (errBox) { errBox.style.display = ''; errBox.textContent = '3D 渲染器未初始化：' + (root.XZ_AUTO_ERROR || 'WebGL 不可用或脚本加载失败'); }
    } else if (state.status === 'error' && state.error) {
      if (errBox) { errBox.style.display = ''; errBox.textContent = state.error; }
    } else if (errBox) {
      errBox.style.display = 'none';
    }
    var stopped = state.status === 'done' && state.desc === '已停止演示';
    var statusText = '';
    if (state.status === 'error') statusText = '出错';
    else if (playing) statusText = '演示中 ' + state.index + '/' + state.total;
    else if (stopped) statusText = '已停止';
    else if (state.status === 'done') statusText = '演示完成';
    else if (avReady) statusText = '数字人就绪';
    else statusText = '模型加载中…';
    setText('statusText', statusText);
    setText('subWord', state.currentWord || (state.status === 'done' ? (stopped ? '已停止演示' : '演示完成') : ''));
    setText('subDesc', state.desc || (avReady ? '输入文字后点击「数字人演示手语」' : ''));
    var full = state.text || '';
    var subText = $('subText');
    if (subText) {
      var sk = (state.skipped && state.skipped.length) ? '  ·  已跳过：' + state.skipped.join('、') : '';
      subText.textContent = full ? ('原文：' + full + sk) : '';
    }
    var hint = $('hintText');
    if (hint) {
      hint.textContent = '词动作模板 ' + builtinCount() + ' 词（+5 别名） · 词典 ' + dictCount() + ' 词 · 拼音字母指语 A–Z ' + letterCount() + ' 个（示意手型，可扩充）';
    }
  }

  function currentState() {
    var avReady = isAvatarReady();
    var st = {
      status: state.status,
      playing: !!state.playing || (isPlaying() && state.status === 'playing'),
      currentWord: state.currentWord || '',
      desc: state.desc || '',
      index: state.index || 0,
      total: state.total || 0,
      text: state.text || '',
      speed: state.speed || 1,
      skipped: (state.skipped || []).slice(),
      unknown: (state.unknown || []).slice(),
      played: (state.played || []).slice(),
      error: state.error || '',
      vrmError: state.vrmError || '',
      lastResult: state.lastResult || null,
      avatarReady: avReady,
      engineLoaded: !!root.XZSignAvatar,
      dictCount: dictCount(),
      builtinCount: builtinCount(),
      letterCount: letterCount(),
      updated: state.updated || 0
    };
    if (!avReady && !st.vrmError && root.XZAvatar && root.XZ_VRM_ERRORS && root.XZ_VRM_ERRORS.length > 0 && root.XZ_VRM_ERRORS.length >= 3) {
      st.vrmError = 'VRM 模型资源加载失败：' + root.XZ_VRM_ERRORS.join(' | ');
    }
    if (!avReady && !st.vrmError && !root.XZAvatar) {
      st.status = 'error';
      st.error = '3D 渲染器未初始化：' + (root.XZ_AUTO_ERROR || 'WebGL 不可用或脚本加载失败');
    } else if (!avReady && st.status !== 'playing' && st.status !== 'done' && st.status !== 'error') {
      st.status = 'loading';
    }
    return st;
  }

  function setSpeed(x) {
    var s = +x;
    if (!isFinite(s) || s <= 0) s = 1;
    s = Math.max(0.25, Math.min(3, s));
    state.speed = s;
    try { if (root.XZSignAvatar && root.XZSignAvatar.setSpeed) root.XZSignAvatar.setSpeed(s); } catch (e) {}
    state.updated = Date.now();
    updateDom();
    return s;
  }

  function playText(text, opts) {
    opts = opts || {};
    var seq = ++playSeq;
    var t = String(text == null ? '' : text).trim();
    state.text = t;
    state.skipped = [];
    state.unknown = [];
    state.played = [];
    state.lastResult = null;
    state.error = '';
    state.currentWord = '';
    state.desc = '';
    state.index = 0;
    state.total = 0;
    if (opts.speed != null) setSpeed(opts.speed);
    if (!root.XZSignAvatar) {
      var r0 = { ok: false, error: 'engine_missing', played: [], skipped: [], unknown: [], missing: true };
      state.status = 'error'; state.playing = false; state.error = errorText(r0); state.lastResult = r0; state.updated = Date.now();
      updateDom(); emit('result', r0);
      return Promise.resolve(r0);
    }
    if (!isAvatarReady()) {
      var r1 = { ok: false, error: 'avatar_not_ready', message: '数字人尚未就绪（模型仍在加载或 WebGL 不可用）', played: [], skipped: [], unknown: [], missing: false };
      state.status = 'error'; state.playing = false; state.error = errorText(r1); state.lastResult = r1; state.updated = Date.now();
      updateDom(); emit('result', r1);
      return Promise.resolve(r1);
    }
    if (!t) {
      var r2 = { ok: false, error: 'empty_text', played: [], skipped: [], unknown: [], missing: true };
      state.status = 'error'; state.playing = false; state.error = errorText(r2); state.lastResult = r2; state.updated = Date.now();
      updateDom(); emit('result', r2);
      return Promise.resolve(r2);
    }
    state.status = 'playing';
    state.playing = true;
    state.updated = Date.now();
    updateDom();
    var p = root.XZSignAvatar.playText(t, { speed: state.speed });
    p.then(function (res) {
      if (seq !== playSeq) return;
      state.lastResult = res || null;
      state.playing = false;
      state.played = (res && res.played) ? res.played.slice() : state.played;
      state.skipped = (res && res.skipped) ? res.skipped.slice() : state.skipped;
      state.unknown = (res && res.unknown) ? res.unknown.slice() : state.unknown;
      if (res && res.ok) {
        state.status = 'done';
        state.error = '';
        state.desc = res.stopped ? '已停止演示' : (state.skipped.length ? '演示完成（部分词已跳过）' : '演示完成');
        if (res.stopped) state.currentWord = '';
      } else {
        state.status = 'error';
        state.error = errorText(res);
        state.currentWord = '';
        state.desc = '';
      }
      state.updated = Date.now();
      updateDom();
      emit(res && res.ok ? 'done' : 'error', res);
    });
    return p;
  }

  function playWord(word, opts) {
    opts = opts || {};
    var seq = ++playSeq;
    var w = String(word == null ? '' : word).trim();
    state.text = w;
    state.skipped = []; state.unknown = []; state.played = [];
    state.lastResult = null; state.error = '';
    state.currentWord = ''; state.desc = ''; state.index = 0; state.total = 0;
    if (opts.speed != null) setSpeed(opts.speed);
    if (!root.XZSignAvatar) {
      var r0 = { ok: false, error: 'engine_missing', word: w, played: [], skipped: [w], unknown: [], missing: true };
      state.status = 'error'; state.playing = false; state.error = errorText(r0); state.lastResult = r0; state.updated = Date.now();
      updateDom(); emit('result', r0);
      return Promise.resolve(r0);
    }
    if (!isAvatarReady()) {
      var r1 = { ok: false, error: 'avatar_not_ready', message: '数字人尚未就绪（模型仍在加载或 WebGL 不可用）', word: w, played: [], skipped: [], unknown: [], missing: false };
      state.status = 'error'; state.playing = false; state.error = errorText(r1); state.lastResult = r1; state.updated = Date.now();
      updateDom(); emit('result', r1);
      return Promise.resolve(r1);
    }
    state.status = 'playing'; state.playing = true; state.updated = Date.now();
    updateDom();
    var p = root.XZSignAvatar.playWord(w, { speed: state.speed });
    p.then(function (res) {
      if (seq !== playSeq) return;
      state.lastResult = res || null;
      state.playing = false;
      state.played = (res && res.played) ? res.played.slice() : [];
      state.skipped = (res && res.skipped) ? res.skipped.slice() : [];
      if (res && res.ok) {
        state.status = 'done'; state.error = '';
        state.desc = res.stopped ? '已停止演示' : '演示完成';
        if (res.stopped) state.currentWord = '';
      } else {
        state.status = 'error'; state.error = errorText(res); state.currentWord = ''; state.desc = '';
      }
      state.updated = Date.now();
      updateDom();
      emit(res && res.ok ? 'done' : 'error', res);
    });
    return p;
  }

  function stop() {
    playSeq++;
    state.playing = false;
    try { if (root.XZSignAvatar && root.XZSignAvatar.stop) root.XZSignAvatar.stop(); } catch (e) {}
    try { if (root.XZAvatar && root.XZAvatar.clearSign) root.XZAvatar.clearSign(); } catch (e2) {}
    if (state.status === 'playing') {
      state.status = 'done';
      state.desc = '已停止演示';
      state.currentWord = '';
    }
    state.updated = Date.now();
    updateDom();
    emit('stopped', null);
    return true;
  }

  /* 全屏舞台切换：隐藏页面内状态条/字幕（由 ArkTS 悬浮层接管），并让 3D 相机按新画布尺寸重算 */
  function setFullscreen(on) {
    fullscreen = !!on;
    try {
      if (document.body) document.body.classList.toggle('xz-fullscreen', fullscreen);
    } catch (e) {}
    try {
      if (root.XZAvatar && typeof root.XZAvatar.resize === 'function') root.XZAvatar.resize();
    } catch (e2) {}
    state.updated = Date.now();
    updateDom();
    return fullscreen;
  }

  function info() {
    var out = {
      ready: isAvatarReady(),
      engineLoaded: !!root.XZSignAvatar,
      avatarObj: !!root.XZAvatar,
      dictCount: dictCount(),
      builtinCount: builtinCount(),
      letterCount: letterCount(),
      vrmError: state.vrmError || '',
      autoError: root.XZ_AUTO_ERROR || '',
      fetchLog: (root.XZ_FETCH_LOG || []).slice(-6),
      vrmErrors: (root.XZ_VRM_ERRORS || []).slice(-4),
      canvas: null,
      sample: {}
    };
    try {
      var cv = document.getElementById('avatarCanvas');
      if (cv) out.canvas = { w: cv.width, h: cv.height, cw: cv.clientWidth, ch: cv.clientHeight };
    } catch (e) {}
    try {
      var seg = root.XZSignAvatar && root.XZSignAvatar.segmentText ? root.XZSignAvatar.segmentText('谢谢 帮助 水 冰箱') : null;
      if (seg) {
        out.sample.tokens = seg.map(function (t) {
          return { word: t.word, kind: t.kind, hasAction: !!t.hasAction, source: t.source || '', inDict: !!t.inDict };
        });
      }
    } catch (e2) { out.sample.error = String(e2 && e2.message || e2); }
    try {
      var dbg = root.XZAvatar && root.XZAvatar._signDbg ? root.XZAvatar._signDbg() : null;
      if (dbg) out.signActive = !!dbg.active;
    } catch (e3) {}
    return out;
  }

  function onEvent(cb) {
    if (typeof cb !== 'function') return function () {};
    listeners.push(cb);
    return function () { var i = listeners.indexOf(cb); if (i >= 0) listeners.splice(i, 1); };
  }

  /* 监听引擎事件（word / tick / done）与数字人加载事件 */
  try {
    if (root.XZSignAvatar && root.XZSignAvatar.on) {
      root.XZSignAvatar.on('word', function (info2) {
        if (!info2) return;
        state.currentWord = info2.word || '';
        state.desc = info2.desc || '';
        state.index = info2.index || 0;
        state.total = info2.total || 0;
        state.playing = true;
        state.status = 'playing';
        state.updated = Date.now();
        updateDom();
        emit('word', info2);
      });
      root.XZSignAvatar.on('done', function (summary) {
        emit('engine-done', summary);
      });
    }
  } catch (e) {}

  window.addEventListener('xz-avatar-ready', function () {
    state.vrmError = '';
    if (state.status === 'loading' || !state.status) state.status = 'ready';
    state.updated = Date.now();
    updateDom();
    emit('avatar-ready', null);
  });
  window.addEventListener('xz-avatar-error', function (ev) {
    var d = ev && ev.detail ? ev.detail : '未知错误';
    if (String(d).indexOf('VRM') >= 0) state.vrmError = String(d);
    state.updated = Date.now();
    if (!isAvatarReady()) state.status = 'error';
    state.error = state.vrmError || String(d);
    updateDom();
    emit('avatar-error', String(d));
  });

  /* 全局错误（脚本加载失败 / WebGL 初始化异常） */
  window.addEventListener('error', function (ev) {
    try {
      var msg = ev && (ev.message || (ev.target && ev.target.src ? '脚本加载失败：' + ev.target.src : ''));
      if (msg && String(msg).indexOf('avatarCanvas') >= 0) msg = '数字人画布未找到';
      if (msg && !root.XZ_AUTO_ERROR) root.XZ_AUTO_ERROR = String(msg);
    } catch (e) {}
    state.updated = Date.now();
    updateDom();
  }, true);

  var api = {
    ready: function () { return isAvatarReady(); },
    playText: playText,
    playWord: playWord,
    stop: stop,
    setSpeed: setSpeed,
    state: function () { return JSON.stringify(currentState()); },
    info: function () { return JSON.stringify(info()); },
    setFullscreen: setFullscreen,
    onEvent: onEvent,
    _state: state,
    DISCLAIMER: (root.XZ_SIGN_FINGERSPELL && root.XZ_SIGN_FINGERSPELL.disclaimer) || '字母指语为示意手型，非官方法定手语标准动作。'
  };
  root.XZSignAvatarMobile = api;

  /* 初始化显示（DOM 可能已就绪，脚本位于 body 末尾） */
  try { updateDom(); } catch (e) {}
  emit('loaded', null);
})(window);
