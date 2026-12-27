/* 犀照 · 豆包 Seeduplex 3.0 全双工实时语音（端到端实时对话，不走 TTS）
 * 与康护 agent 同款：wss openspeech.bytedance.com/api/v3/duplex/realtime/dialogue，
 * 麦克风 16k PCM 流式上行（call.append），服务端 24k PCM 流式下行（call.poll）即时播放。
 * 本地 600ms 静音判停（call.commitAudio）；助手播报期间发送静音，防止喇叭回声打断。 */
let cActive = false, cCtx = null, cStream = null, cNode = null;
let cQueue = [], cSending = false, cPoll = null, cPlayCtx = null, cPlayAt = 0;
let cUserBuf = '', cAsstBuf = '', cSources = [], cIdleTimer = null;
let cAgentSpeaking = false, cLastSpeechAt = 0, cAwaiting = false, cSpeechSinceCommit = false, cCommitAt = 0;
let cInterruptBase = 0, cInterruptMs = 0, cSuppressAudio = false;

/* 兼容旧接口：语音交互按钮 / 命令总线（vStart/vStop/vActive）与全双工通话共用同一通道 */
let vActive = false;

function vSetStatus(text, busy) {
  try { setStatus(text, !!busy); } catch (e) {}
}
function vAvatar(s) {
  try { if (window.XZAvatar) XZAvatar.setState(s); } catch (e) {}
}
function vBtn() { return document.getElementById('btnCall') || document.getElementById('btnMic'); }
async function vStart() { return cStart(); }
function vStop() { if (cActive) cTeardown(); }

function cSetButtons(on) {
  try {
    const b1 = document.getElementById('btnCall');
    const b2 = document.getElementById('btnMic');
    if (b1) b1.classList.toggle('rec', !!on);
    if (b2) {
      b2.classList.toggle('rec', !!on);
      b2.setAttribute('aria-pressed', on ? 'true' : 'false');
    }
  } catch (e) {}
}

function cFriendlyVoiceError(raw) {
  var s = String(raw == null ? '' : raw).replace(/^ERR[:：]\s*/i, '').trim();
  if (!s) return '实时语音启动失败，请稍后重试';
  if (/未配置豆包\s*API\s*Key/i.test(s)) return '实时语音未配置：请在「设置 → 豆包语音」填写 API Key 后再开启';
  if (/麦克风|microphone|Permission/i.test(s)) return '无法使用麦克风：' + s;
  return '实时语音启动失败：' + s;
}

async function cStart() {
  if (cActive) return;
  if (typeof loggedIn !== 'undefined' && !loggedIn) { toast('请先登录'); return; }
  /* 先确认后端语音通道可用（配置/网络），再申请麦克风：未配置 Key 时不触发系统录音授权与占用麦克风 */
  try {
    const r = await bridge.call('call.start');
    if (r !== 'ok') { toast(cFriendlyVoiceError(r)); cTeardown(true); return; }
  } catch (e) { toast('实时语音启动失败：' + (e && e.message ? e.message : e)); cTeardown(true); return; }
  try {
    cStream = await navigator.mediaDevices.getUserMedia({
      audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true }
    });
  } catch (e) {
    toast('无法开启麦克风：' + (e && e.message ? e.message : e));
    cTeardown(true);
    return;
  }
  try {
    cCtx = new (window.AudioContext || window.webkitAudioContext)();
    if (cCtx.state === 'suspended') await cCtx.resume().catch(() => {});
    const src = cCtx.createMediaStreamSource(cStream);
    cNode = cCtx.createScriptProcessor(4096, 1, 1);
    cNode.onaudioprocess = cOnAudio;
    src.connect(cNode);
    cNode.connect(cCtx.destination);
    cActive = true; vActive = true;
    cQueue = []; cSending = false; cUserBuf = ''; cAsstBuf = ''; cPlayAt = 0;
    cAgentSpeaking = false; cLastSpeechAt = 0; cAwaiting = false; cSpeechSinceCommit = false; cCommitAt = 0; cInterruptBase = 0; cInterruptMs = 0; cSuppressAudio = false;
    cSetButtons(true);
    vSetStatus('实时语音中 · 直接说话即可', false);
    vAvatar('listening');
    cPlayCtx = cPlayCtx || new (window.AudioContext || window.webkitAudioContext)();
    if (cPlayCtx.state === 'suspended') cPlayCtx.resume().catch(() => {});
    cPoll = setInterval(cPollTick, 120);
  } catch (e) {
    toast('实时语音初始化失败：' + (e && e.message ? e.message : e));
    cTeardown(true);
  }
}

function cTeardown(silent) {
  var wasActive = cActive;
  cActive = false; vActive = false;
  cAgentSpeaking = false; cAwaiting = false; cSpeechSinceCommit = false; cInterruptBase = 0; cInterruptMs = 0; cSuppressAudio = false;
  if (cPoll) { clearInterval(cPoll); cPoll = null; }
  if (cIdleTimer) { clearTimeout(cIdleTimer); cIdleTimer = null; }
  try { bridge.call('call.stop'); } catch (e) {}
  for (const s of cSources) { try { s.stop(); } catch (e) {} }
  cSources = [];
  cQueue = []; cSending = false;
  try { if (cNode) { cNode.disconnect(); cNode.onaudioprocess = null; } } catch (e) {}
  try { if (cCtx) cCtx.close(); } catch (e) {}
  try { if (cStream) cStream.getTracks().forEach(t => t.stop()); } catch (e) {}
  cCtx = null; cStream = null; cNode = null;
  cSetButtons(false);
  if (silent && !wasActive) { vSetStatus('在线 · 随时待命', false); }
  else { vSetStatus('语音已关闭', false); }
  vAvatar('idle');
}

function cOnAudio(ev) {
  if (!cActive) return;
  const data = ev.inputBuffer.getChannelData(0);
  if (cQueue.length > 80) return; /* 积压保护：丢弃新帧而非无限排队 */
  // 麦克风采样率（常见 48k/44.1k）→ 豆包要求的 16k 线性重采样（康护同款做法）
  const sr = cCtx ? cCtx.sampleRate : 48000;
  const ratio = sr / 16000;
  const n = Math.floor(data.length / ratio);
  const pcm = new Int16Array(n);
  let sum = 0, rawSum = 0;
  for (let i = 0; i < n; i++) {
    const pos = i * ratio;
    const i0 = Math.floor(pos), i1 = Math.min(data.length - 1, i0 + 1);
    const frac = pos - i0;
    const raw = data[i0] * (1 - frac) + data[i1] * frac;
    rawSum += raw * raw;
    let s = raw;
    if (cAgentSpeaking) s = 0;            // 助手说话时向上游发静音，防喇叭回声触发服务端判停
    else if (Math.abs(s) < 0.004) s = 0;   // 噪声门
    sum += s * s;
    pcm[i] = s < 0 ? s * 0x8000 : s * 0x7fff;
  }
  cQueue.push(new Uint8Array(pcm.buffer));
  cDrain();

  const rms = Math.sqrt(sum / Math.max(1, n));
  const rawRms = Math.sqrt(rawSum / Math.max(1, n));
  const now = performance.now();
  const frameMs = n / 16000 * 1000;

  /* 本地打断（barge-in，康护同款）：助手播报时检测到显著高于回声基线的持续人声 → 停播并取消当前回复 */
  if (cAgentSpeaking) {
    if (cInterruptBase <= 0) { cInterruptBase = rawRms; cInterruptMs = 0; }
    else if (rawRms > cInterruptBase * 4.0 && rawRms > 0.05) {
      cInterruptMs += frameMs;
      if (cInterruptMs >= 600) cInterruptLocal();
    } else {
      cInterruptMs = 0;
      cInterruptBase = cInterruptBase * 0.9 + rawRms * 0.1;
    }
    return;
  }
  cInterruptBase = 0; cInterruptMs = 0;

  if (rms > 0.010) {
    cLastSpeechAt = now;
    cSpeechSinceCommit = true;
    if (cAwaiting) cAwaiting = false;
  } else if (!cAwaiting && cSpeechSinceCommit &&
             cLastSpeechAt > 0 && now - cLastSpeechAt > 600) {
    // 本地判停：静音 600ms 后主动 commit（与康护一致），让豆包立即回复
    cAwaiting = true; cSpeechSinceCommit = false; cLastSpeechAt = 0; cCommitAt = now;
    cSuppressAudio = false;
    vSetStatus('正在回答…', true);
    try { bridge.call('call.commitAudio'); } catch (e) {}
  }
}
function cInterruptLocal() {
  for (const s of cSources) { try { s.stop(); } catch (e) {} }
  cSources = [];
  cPlayAt = 0; cAgentSpeaking = false; cAwaiting = false; cCommitAt = 0;
  cInterruptBase = 0; cInterruptMs = 0; cSuppressAudio = true;
  if (cIdleTimer) { clearTimeout(cIdleTimer); cIdleTimer = null; }
  vAvatar('listening');
  vSetStatus('已打断 · 请继续说话', false);
  try { bridge.call('call.cancel'); } catch (e) {}
}
async function cDrain() {
  if (cSending) return;
  cSending = true;
  while (cActive && cQueue.length) {
    const bytes = cQueue.shift();
    let bin = '';
    for (let i = 0; i < bytes.length; i += 8192)
      bin += String.fromCharCode.apply(null, bytes.subarray(i, i + 8192));
    try {
      const r = await bridge.call('call.append', btoa(bin));
      if (typeof r === 'string' && r.indexOf('ERR:') === 0) { toast(r.substring(4)); cTeardown(); break; }
    } catch (e) { toast('语音发送失败：' + e.message); cTeardown(); break; }
  }
  cSending = false;
}
function cPlayPcm(b64) {
  try {
    if (!cPlayCtx) return;
    if (cSuppressAudio) return; /* 已打断：丢弃被取消回复的残余音频 */
    const bin = atob(b64);
    const n = bin.length >> 1;
    if (n <= 0) return;
    const f = new Float32Array(n);
    for (let i = 0; i < n; i++) {
      let v = bin.charCodeAt(i * 2) | (bin.charCodeAt(i * 2 + 1) << 8);
      if (v & 0x8000) v -= 0x10000;
      f[i] = v / 32768;
    }
    const buf = cPlayCtx.createBuffer(1, n, 24000);
    buf.copyToChannel(f, 0);
    const src = cPlayCtx.createBufferSource();
    src.buffer = buf; src.connect(cPlayCtx.destination);
    const now = cPlayCtx.currentTime;
    if (cPlayAt < now + 0.02) cPlayAt = now + 0.03;
    src.start(cPlayAt);
    cPlayAt += buf.duration;
    cSources.push(src);
    src.onended = () => { const i = cSources.indexOf(src); if (i >= 0) cSources.splice(i, 1); };
    if (!cAgentSpeaking) { cInterruptBase = 0; cInterruptMs = 0; }
    cAgentSpeaking = true; cAwaiting = false;
    vAvatar('speaking');
    if (cIdleTimer) clearTimeout(cIdleTimer);
    cIdleTimer = setTimeout(() => {
      cAgentSpeaking = false; cLastSpeechAt = 0;
      if (cActive) vAvatar('listening');
    }, 900);
  } catch (e) {}
}
async function cPollTick() {
  if (!cActive) return;
  /* 判停后 30 秒未收到回复时重置，避免等待状态卡死（康护同款保护） */
  if (cAwaiting && cCommitAt > 0 && performance.now() - cCommitAt > 30000) {
    cAwaiting = false; cCommitAt = 0;
  }
  for (let k = 0; k < 10; k++) {
    let d = {};
    try { d = JSON.parse(await bridge.call('call.poll')); } catch (e) { return; }
    if (d.ended) { toast('实时语音已结束'); cTeardown(); return; }
    if (!d.type) return;
    const text = (d.text || '').trim();
    if (d.type === 1 && text) {
      vSetStatus('你说：' + text, false);
      if (d.final) { appendMsg('user', text); cUserBuf = ''; }
    } else if (d.type === 2 && text) {
      cAsstBuf += text;
      vSetStatus('犀照：' + cAsstBuf.slice(-42), true);
      if (d.final) {
        if (cAsstBuf.trim()) appendMsg('ai', cAsstBuf.trim());
        cAsstBuf = '';
      }
    } else if (d.type === 3 && d.audio) {
      cPlayPcm(d.audio);
    } else if (d.type === 4) {
      toast(text || '实时语音错误');
      cTeardown(); return;
    } else if (d.type === 5 && text) {
      cHandleToolCall(text);
    }
  }
}

/* 摄像头取帧：优先复用页面上正在运行的摄像头画面（如现场3D手势捕捉），否则临时打开摄像头抓一帧 */
function cGrabFromLiveVideo() {
  try {
    const vids = document.querySelectorAll('video');
    for (let i = 0; i < vids.length; i++) {
      const v = vids[i];
      if (v && v.srcObject && v.videoWidth > 0 && v.videoHeight > 0) {
        const cv = document.createElement('canvas');
        cv.width = v.videoWidth; cv.height = v.videoHeight;
        const ctx = cv.getContext('2d');
        ctx.drawImage(v, 0, 0, cv.width, cv.height);
        const url = cv.toDataURL('image/jpeg', 0.8);
        const c = url.indexOf(',');
        if (c >= 0) return { b64: url.substring(c + 1), mime: 'image/jpeg' };
      }
    }
  } catch (e) {}
  return null;
}
function cCaptureCameraFrame(timeoutMs) {
  return new Promise((resolve) => {
    let finished = false;
    let stream = null;
    let video = null;
    const safeStop = () => {
      try { if (stream) stream.getTracks().forEach(t => t.stop()); } catch (e) {}
      try { if (video) { video.pause(); video.srcObject = null; if (video.parentNode) video.parentNode.removeChild(video); } } catch (e) {}
    };
    const done = (res) => {
      if (finished) return;
      finished = true;
      safeStop();
      resolve(res);
    };
    const timer = setTimeout(() => done(null), timeoutMs || 6500);
    (async () => {
      try {
        if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) { clearTimeout(timer); done(null); return; }
        stream = await navigator.mediaDevices.getUserMedia({ video: { width: { ideal: 640 }, height: { ideal: 480 } }, audio: false });
        video = document.createElement('video');
        video.autoplay = true; video.muted = true; video.playsInline = true;
        video.style.cssText = 'position:fixed;left:-9999px;top:-9999px;width:640px;height:480px;opacity:0;';
        video.srcObject = stream;
        document.body.appendChild(video);
        try { await video.play(); } catch (e) {}
        await new Promise((res) => {
          if (video.readyState >= 2 && video.videoWidth > 0) { res(); return; }
          video.onloadeddata = () => res();
          setTimeout(res, 1600);
        });
        const w = video.videoWidth || 640, h = video.videoHeight || 480;
        const cv = document.createElement('canvas');
        cv.width = w; cv.height = h;
        cv.getContext('2d').drawImage(video, 0, 0, w, h);
        const url = cv.toDataURL('image/jpeg', 0.8);
        const c = url.indexOf(',');
        const b64 = c >= 0 ? url.substring(c + 1) : '';
        clearTimeout(timer);
        done(b64 ? { b64: b64, mime: 'image/jpeg' } : null);
      } catch (e) {
        clearTimeout(timer);
        done(null);
      }
    })();
  });
}

/* 模型 Function Calling：执行犀照语义指令总线（新建/保存/更新/设置/调度/查询/确认/取消等） */
async function cHandleToolCall(raw) {
  let items = [];
  try {
    const p = JSON.parse(raw);
    items = Array.isArray(p) ? p : (p && p.items ? p.items : [p]);
  } catch (e) { return; }
  for (const it of items) {
    if (!it) continue;
    const callId = String(it.call_id || '');
    const name = String(it.name || '');
    let args = {};
    try { args = typeof it.arguments === 'string' ? JSON.parse(it.arguments) : (it.arguments || {}); } catch (e) { args = {}; }
    let result = '';
    if (name === 'xizhao_command') {
      const text = String(args.text || '').trim();
      if (!text) {
        result = '没有收到指令文本，请直接自然回答用户。';
      } else {
        /* 与文字完全同源：统一语义入口（指令总线 resolve → DeepSeek 全部工具对话），不区分语音/文字能力 */
        let ask = null;
        if (typeof window.xzSemanticAsk === 'function') {
          try { ask = await window.xzSemanticAsk(text, 'voice'); } catch (e) { ask = null; }
        } else {
          let routed = null;
          if (window.XZCmd && typeof window.XZCmd.resolve === 'function') {
            try { routed = await window.XZCmd.resolve(text, 'voice'); } catch (e) { routed = null; }
          }
          let chatReply = '';
          if (!(routed && routed.handled)) {
            try {
              const cr = await bridge.call('chat', text, (window.__xzUiContext ? window.__xzUiContext() : ''));
              chatReply = typeof cr === 'string' ? cr.trim() : String(cr || '');
              if (chatReply.indexOf('ERR:') === 0) chatReply = '';
            } catch (e) { chatReply = ''; }
          }
          if (routed && routed.handled) ask = { handled: true, executed: !!routed.executed, reply: routed.reply || '' };
          else ask = { handled: false, reply: chatReply || ((routed && routed.reply) ? String(routed.reply).trim() : '') };
        }
        if (ask && ask.handled) {
          result = ask.reply || (ask.executed ? '已执行。' : '已处理。');
        } else if (ask && ask.reply && String(ask.reply).trim()) {
          result = String(ask.reply).trim() + '\n\n（以上为犀照系统后端 DeepSeek 与工具的查询/执行结果，请用自然口语向用户转述，不要编造额外内容。）';
        } else {
          result = '未能从系统中取得结果，请如实告知用户当前无法完成该请求。';
        }
      }
    } else if (name === 'xizhao_look') {
      const question = String(args.question || args.text || '').trim();
      let frame = cGrabFromLiveVideo();
      if (!frame || !frame.b64) {
        try { frame = await cCaptureCameraFrame(6500); } catch (e) { frame = null; }
      }
      if (!frame || !frame.b64) {
        result = '摄像头无法打开或没有画面（可能未授权或被占用）。请如实告知用户检查摄像头权限后重试。';
      } else {
        let vr = null;
        try {
          vr = JSON.parse(await bridge.call('action', 'vision.analyze', JSON.stringify({ image: frame.b64, mime: frame.mime, mode: 'scene' })));
        } catch (e) { vr = null; }
        if (vr && vr.ok) {
          const desc = String(vr.message || vr.result || '').trim();
          result = '摄像头画面已抓拍并由视觉模型分析，结果如下：\n' + desc + '\n\n请结合用户的问题「' + (question || '看看画面里有什么') + '」用自然口语回答；只描述结果中有的内容，看不清的如实说明。';
        } else {
          const em = (vr && (vr.message || vr.error)) ? String(vr.message || vr.error) : '视觉服务不可用';
          result = '已抓拍到摄像头画面，但视觉分析失败（' + em + '）。请如实告诉用户：摄像头可以取到画面，但当前视觉分析服务不可用；可在「设置 → 高级设置」配置 OpenAI 兼容多模态视觉服务（视觉地址/视觉模型/视觉 Key）后再试。';
        }
      }
    } else {
      result = '未知工具：' + name;
    }
    try { await bridge.call('call.toolResult', JSON.stringify({ call_id: callId, result: result })); } catch (e) {}
  }
}

document.addEventListener('DOMContentLoaded', () => {
  const callBtn = document.getElementById('btnCall');
  if (callBtn) callBtn.onclick = () => { if (cActive) cTeardown(); else cStart(); };
});
