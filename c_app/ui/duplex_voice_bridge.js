/* 犀照 · 桌面端统一「全双工实时语音桥」window.XZDuplexVoice
 * 目标：为各面板提供统一入口，全部走豆包 Seeduplex 3.0 全双工实时语音（端到端实时语音对话），
 *      不使用任何 TTS（不调用 speechSynthesis / 系统语音合成）。
 * 原理：复用 voice.js 的豆包全双工会话（bridge.call('call.start'/'call.append'/'call.poll'/
 *      'call.commit'/'call.commitAudio'/'call.stop') 与全局状态 cActive/cCtx/cQueue/cPollTick 等），
 *      麦克风 16k PCM 上行、模型 24k PCM 下行即时播放、本地 600ms 静音判停。
 * 约定：本文件须在 voice.js 之后加载（index.html 既有脚本顺序），直接共享 voice.js 的全局声明
 *      （经典脚本共享全局词法环境）；不修改 voice.js 等任何其它文件。
 *
 * 对外接口：
 *   XZDuplexVoice.isActive() -> boolean
 *   XZDuplexVoice.start() -> Promise<{ok:true}|{ok:false,error:string}>   启动全双工实时会话（麦克风+实时语音对话）
 *   XZDuplexVoice.speak(text, opts) -> Promise<{ok:true}|{ok:false,error:string}>
 *       若尚未启动先启动豆包全双工会话，再把文本送入模型（speech_text_buffer.commit）让其实时语音回答
 *   XZDuplexVoice.stop() -> void   结束会话并释放麦克风/播放/后端会话
 */
(function (global) {
  'use strict';

  /* ---------- 状态与错误文案 ---------- */

  /* voice.js 是否已加载（其顶层函数与 let 全局状态可跨脚本访问） */
  function _voiceLoaded() {
    try {
      return typeof cStart === 'function' && typeof cTeardown === 'function' && typeof cOnAudio === 'function';
    } catch (e) {
      return false;
    }
  }

  function _isActive() {
    try {
      return !!cActive;
    } catch (e) {
      return false;
    }
  }

  /* 把后端/浏览器错误转成中文可读提示（优先复用 voice.js 的 cFriendlyVoiceError） */
  function _friendly(raw) {
    try {
      if (typeof cFriendlyVoiceError === 'function') return cFriendlyVoiceError(raw);
    } catch (e) {}
    var s = String(raw == null ? '' : raw).replace(/^ERR[:：]\s*/i, '').trim();
    if (!s) return '全双工实时语音启动失败，请稍后重试';
    if (/未配置豆包\s*API\s*Key/i.test(s)) return '全双工实时语音未配置：请在「设置 → 豆包语音」填写 API Key 后再开启';
    if (/麦克风|microphone|Permission/i.test(s)) return '无法使用麦克风：' + s;
    return '全双工实时语音启动失败：' + s;
  }

  function _toast(text) {
    try {
      if (typeof toast === 'function') toast(text);
    } catch (e) {}
  }

  /* ---------- 启动核心（复用 voice.js 全局状态/采集/轮询/播放链路） ---------- */

  /* allowTextOnly=true 时：麦克风不可用也保留会话，仅做文本上行（仍由模型实时语音回答）
   * 返回 { ok, error, mic, warning } */
  async function _startCore(allowTextOnly) {
    if (_isActive()) return { ok: true, error: '', mic: true, warning: '' };
    if (!_voiceLoaded()) {
      return { ok: false, error: '全双工语音模块（voice.js）未加载，无法启动实时语音', mic: false, warning: '' };
    }
    if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') {
      return { ok: false, error: '桌面桥不可用，无法启动全双工实时语音', mic: false, warning: '' };
    }
    /* 与 voice.js 一致：未登录不启动 */
    var needLogin = false;
    try {
      if (typeof loggedIn !== 'undefined' && !loggedIn) needLogin = true;
    } catch (e) {}
    if (needLogin) {
      _toast('请先登录');
      return { ok: false, error: '请先登录后再开启全双工实时语音', mic: false, warning: '' };
    }

    /* 1) 先让 C 后端建立豆包全双工会话：未配置 Key 时不触发系统录音授权与占用麦克风 */
    var startRet = '';
    try {
      startRet = await bridge.call('call.start');
    } catch (e) {
      var em = (e && e.message) ? e.message : String(e);
      return { ok: false, error: '全双工实时语音启动失败：' + em, mic: false, warning: '' };
    }
    if (startRet !== 'ok') {
      var friendly = _friendly(startRet);
      _toast(friendly);
      try { if (typeof cTeardown === 'function') cTeardown(true); } catch (e1) {}
      return { ok: false, error: friendly, mic: false, warning: '' };
    }

    /* 2) 申请麦克风（双向实时对话需要；仅文字播报场景允许降级为无麦克风） */
    var stream = null;
    var micErr = '';
    try {
      if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
        micErr = '当前环境不支持麦克风采集';
      } else {
        stream = await navigator.mediaDevices.getUserMedia({
          audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true }
        });
      }
    } catch (e2) {
      micErr = '无法开启麦克风：' + ((e2 && e2.message) ? e2.message : e2);
    }
    if (!stream && !allowTextOnly) {
      try { await bridge.call('call.stop'); } catch (e3) {}
      try { if (typeof cTeardown === 'function') cTeardown(true); } catch (e4) {}
      return { ok: false, error: _friendly(micErr || '无法开启麦克风'), mic: false, warning: '' };
    }

    /* 3) 复用 voice.js 的共享状态：安装采集节点 + 启动 cPollTick 轮询播放 */
    try {
      if (stream) {
        cStream = stream;
        cCtx = new (window.AudioContext || window.webkitAudioContext)();
        if (cCtx.state === 'suspended') { try { await cCtx.resume(); } catch (e5) {} }
        var src = cCtx.createMediaStreamSource(cStream);
        cNode = cCtx.createScriptProcessor(4096, 1, 1);
        cNode.onaudioprocess = cOnAudio;
        src.connect(cNode);
        cNode.connect(cCtx.destination);
      } else {
        cStream = null;
        cCtx = null;
        cNode = null;
      }
      cActive = true;
      vActive = true;
      cQueue = [];
      cSending = false;
      cUserBuf = '';
      cAsstBuf = '';
      cPlayAt = 0;
      cAgentSpeaking = false;
      cLastSpeechAt = 0;
      cAwaiting = false;
      cSpeechSinceCommit = false;
      cCommitAt = 0;
      cInterruptBase = 0;
      cInterruptMs = 0;
      cSuppressAudio = false;
      try { if (typeof cSetButtons === 'function') cSetButtons(true); } catch (e6) {}
      try {
        if (typeof vSetStatus === 'function') {
          vSetStatus(stream ? '实时语音中 · 直接说话即可' : '实时语音中 · 文字播报', false);
        }
      } catch (e7) {}
      try { if (typeof vAvatar === 'function') vAvatar('listening'); } catch (e8) {}
      cPlayCtx = cPlayCtx || new (window.AudioContext || window.webkitAudioContext)();
      if (cPlayCtx.state === 'suspended') { try { cPlayCtx.resume(); } catch (e9) {} }
      cPoll = setInterval(cPollTick, 120);
    } catch (e10) {
      try { await bridge.call('call.stop'); } catch (e11) {}
      try { if (typeof cTeardown === 'function') cTeardown(true); } catch (e12) {}
      return {
        ok: false,
        error: '全双工实时语音初始化失败：' + ((e10 && e10.message) ? e10.message : e10),
        mic: false,
        warning: ''
      };
    }

    return { ok: true, error: '', mic: !!stream, warning: stream ? '' : (micErr || '麦克风不可用') };
  }

  /* ---------- 对外接口 ---------- */

  var XZ = {};

  /** 是否处于全双工实时会话中 */
  XZ.isActive = function () {
    return _isActive();
  };

  /** 启动全双工实时会话（麦克风 + 实时语音对话）；失败返回中文真实错误 */
  XZ.start = async function () {
    var r = await _startCore(false);
    if (r.ok) return { ok: true };
    return { ok: false, error: r.error || '全双工实时语音启动失败' };
  };

  /**
   * 全双工实时语音播报：若未启动先启动豆包全双工会话，再以 speech_text_buffer.commit
   * 把文本作为用户内容送入全双工实时模型，由模型即时语音回复（非 TTS）。
   * opts.requestResponse=true 时可额外发送 response.create（默认不需要，服务端自动回复）。
   */
  XZ.speak = async function (text, opts) {
    var clean = String(text == null ? '' : text).trim();
    if (!clean) return { ok: false, error: '没有可播报的文字' };
    var r = await _startCore(true);
    if (!r.ok) return { ok: false, error: r.error || '全双工实时语音启动失败' };
    var reply = '';
    try {
      reply = await bridge.call('call.commit', clean);
    } catch (e) {
      var em = (e && e.message) ? e.message : String(e);
      var sendErr = '全双工实时语音发送失败：' + em;
      _toast(sendErr);
      return { ok: false, error: sendErr };
    }
    if (reply !== 'ok') {
      var fm = _friendly(reply);
      _toast(fm);
      return { ok: false, error: fm };
    }
    if (opts && opts.requestResponse) {
      try { await bridge.call('call.response'); } catch (e2) {}
    }
    try {
      if (typeof vSetStatus === 'function') {
        var short = clean.length > 16 ? clean.slice(0, 16) + '…' : clean;
        vSetStatus('正在语音回答：' + short, true);
      }
      if (typeof vAvatar === 'function') vAvatar('speaking');
    } catch (e3) {}
    return { ok: true };
  };

  /** 结束全双工实时会话并释放资源（可重复调用） */
  XZ.stop = function () {
    try {
      if (typeof cActive !== 'undefined' && cActive && typeof cTeardown === 'function') {
        cTeardown();
      }
    } catch (e) {}
  };

  global.XZDuplexVoice = XZ;
})(window);
