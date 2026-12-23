/* 犀照 · 桌面在场与环境感知 + 主动研判消息收件箱（presence_sense.js）
 * 1) 本地感知：最近用户交互空闲秒数、页面可见性、当前模块、是否在语音/三维/手势中；
 *    周期性短时开启摄像头（~320x240，抓一帧即关）用本地 MediaPipe FaceDetector 判断
 *    面前是否有人（不上传任何画面），并估算环境亮度与画面变化。
 * 2) 每 ~12s 通过宿主桥 action=proactive.report 上报给后端主动研判大脑。
 * 3) 每 ~15s 轮询 action=proactive.poll 获取大脑做出的主动提醒（notify_user）并展示。 */
(function () {
  'use strict';
  if (window.__xzPresenceSense) return;
  window.__xzPresenceSense = true;

  var lastUserAt = Date.now();
  var lastReportSig = '';
  var lastSeq = 0;
  var lastCam = { ts: 0, ok: 0, present: -1, faces: 0, face_ok: 0, ambient: 0, motion: 0 };
  var prevThumb = null;
  var faceDetector = null;
  var faceFailed = false;
  var faceLoading = false;
  var camRunning = false;
  var reportTimer = null;
  var pollTimer = null;
  var busyAvatarUntil = 0;

  function now() { return Date.now(); }
  function isLoggedIn() { try { return typeof loggedIn !== 'undefined' && !!loggedIn; } catch (e) { return false; } }
  function hasBridge() { try { return typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function'; } catch (e) { return false; } }

  ['mousemove', 'mousedown', 'keydown', 'wheel', 'touchstart', 'pointerdown'].forEach(function (ev) {
    try { window.addEventListener(ev, function () { lastUserAt = Date.now(); }, { passive: true }); } catch (e) {}
  });

  function pageBusy() {
    var busy = false;
    try { if (document.visibilityState && document.visibilityState !== 'visible') busy = true; } catch (e) {}
    try {
      var s3 = document.getElementById('scene3dLayer');
      if (s3 && s3.classList.contains('show')) busy = true;
      var pl = document.getElementById('planLayer');
      if (pl && pl.classList.contains('show')) busy = true;
    } catch (e) {}
    return busy;
  }
  function voiceState() {
    var active = 0, speaking = 0;
    try { if (typeof cActive !== 'undefined' && cActive) active = 1; } catch (e) {}
    try { if (typeof cAgentSpeaking !== 'undefined' && cAgentSpeaking) speaking = 1; } catch (e) {}
    return { active: active, speaking: speaking };
  }
  function cameraBusy() {
    if (camRunning) return true;
    try {
      if (typeof gesture !== 'undefined' && gesture && (gesture.on || gesture.starting)) return true;
    } catch (e) {}
    try {
      var s3 = document.getElementById('scene3dLayer');
      if (s3 && s3.classList.contains('show')) return true; /* 3D 全屏可能占用摄像头做手势 */
      var vids = document.querySelectorAll('video');
      for (var i = 0; i < vids.length; i++) {
        if (vids[i].srcObject && vids[i].readyState >= 2) return true;
      }
    } catch (e) {}
    return false;
  }

  async function ensureFaceDetector() {
    if (faceDetector) return faceDetector;
    if (faceFailed || faceLoading) return null;
    faceLoading = true;
    try {
      var mod = await import('https://app.local/assets/mp/vision_bundle.mjs');
      var fileset = await mod.FilesetResolver.forVisionTasks('https://app.local/assets/mp/wasm');
      var opts = {
        baseOptions: { modelAssetPath: 'https://app.local/assets/mp/blaze_face_short_range.tflite', delegate: 'CPU' },
        runningMode: 'IMAGE',
        minDetectionConfidence: 0.45
      };
      faceDetector = await mod.FaceDetector.createFromOptions(fileset, opts);
    } catch (e) {
      faceFailed = true;
      faceDetector = null;
    }
    faceLoading = false;
    return faceDetector;
  }

  function wait(ms) { return new Promise(function (r) { setTimeout(r, ms); }); }

  async function cameraBurst() {
    if (camRunning) return null;
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) return null;
    if (cameraBusy()) return null;
    camRunning = true;
    var stream = null;
    var video = null;
    try {
      stream = await navigator.mediaDevices.getUserMedia({ video: { width: 320, height: 240, facingMode: 'user' }, audio: false });
      video = document.createElement('video');
      video.muted = true;
      video.playsInline = true;
      video.srcObject = stream;
      await video.play();
      await wait(650);
      var w = 160, h = 120;
      var cv = document.createElement('canvas');
      cv.width = w; cv.height = h;
      var ctx = cv.getContext('2d', { willReadFrequently: true });
      ctx.drawImage(video, 0, 0, w, h);
      var img = ctx.getImageData(0, 0, w, h).data;
      var sum = 0, motion = 0, thumb = [];
      for (var y = 0; y < h; y += 4) {
        for (var x = 0; x < w; x += 4) {
          var i = (y * w + x) * 4;
          var g = (img[i] * 0.299 + img[i + 1] * 0.587 + img[i + 2] * 0.114);
          thumb.push(g);
        }
      }
      for (var k = 0; k < thumb.length; k++) sum += thumb[k];
      if (prevThumb && prevThumb.length === thumb.length) {
        for (var k2 = 0; k2 < thumb.length; k2++) motion += Math.abs(thumb[k2] - prevThumb[k2]);
        motion = motion / thumb.length / 255;
      }
      prevThumb = thumb;
      var ambient = sum / Math.max(1, thumb.length) / 255;
      var det = await ensureFaceDetector();
      var faces = 0, present = -1, faceOk = 0;
      if (det) {
        try {
          var res = det.detect(video);
          faceOk = 1;
          faces = res && res.detections ? res.detections.length : 0;
          present = faces > 0 ? 1 : 0;
        } catch (e2) { faceOk = 0; }
      }
      lastCam = {
        ts: now(), ok: 1, present: present, faces: faces, face_ok: faceOk,
        ambient: Math.round(ambient * 1000) / 1000, motion: Math.round(motion * 1000) / 1000
      };
    } catch (e) {
      /* 摄像头不可用/无权限：保持 unknown，不影响其余感知 */
      lastCam = { ts: now(), ok: 0, present: -1, faces: 0, face_ok: 0, ambient: 0, motion: 0 };
    } finally {
      try { if (video) { video.pause(); video.srcObject = null; } } catch (e3) {}
      try { if (stream) stream.getTracks().forEach(function (t) { t.stop(); }); } catch (e4) {}
      camRunning = false;
    }
    return lastCam;
  }

  function moduleName() {
    try { if (typeof currentLabel !== 'undefined' && currentLabel) return String(currentLabel); } catch (e) {}
    try { if (typeof currentKey !== 'undefined' && currentKey) return String(currentKey); } catch (e) {}
    return '';
  }

  async function sendReport(force) {
    if (!hasBridge() || !isLoggedIn()) return;
    var vs = voiceState();
    var idle = Math.max(0, Math.round((now() - lastUserAt) / 1000));
    var camAge = now() - lastCam.ts;
    var report = {
      person_present: camAge < 90000 ? lastCam.present : -1,
      face_count: camAge < 90000 ? lastCam.faces : 0,
      camera_ok: camAge < 90000 ? lastCam.ok : 0,
      ambient: camAge < 90000 ? lastCam.ambient : 0,
      motion: camAge < 90000 ? lastCam.motion : 0,
      idle_sec: idle,
      visible: (document.visibilityState === 'visible') ? 1 : 0,
      page: (location.pathname || '/').slice(0, 60),
      module: moduleName().slice(0, 60),
      voice_active: vs.active,
      speaking: vs.speaking,
      busy: pageBusy() ? 1 : 0,
      extra: { face_ok: camAge < 90000 ? lastCam.face_ok : 0 }
    };
    var sig = JSON.stringify([report.person_present, report.camera_ok, report.idle_sec, report.visible,
      report.module, report.voice_active, report.speaking, report.busy]);
    if (!force && sig === lastReportSig && idle % 12 !== 0) return;
    lastReportSig = sig;
    try { await bridge.call('action', 'proactive.report', JSON.stringify(report)); } catch (e) {}
  }

  function inboxActFor(it, title, msg) {
    var txt = String(title || '') + ' ' + String(msg || '');
    if (Number(it && it.priority || 2) >= 4) return 'alert';
    if (/期限|超期|逾期|临期|告急|预警|即将到期/.test(txt)) return 'alert';
    if (/证据|痕迹|检材|现场|提取|鉴定|线索|比对/.test(txt)) return 'inspect';
    if (/文书|提案|卷宗|报告|审批|签章|材料/.test(txt)) return 'write';
    if (/入库|扫描|检索|搜索|翻找|案件|排查/.test(txt)) return 'search';
    if (/完成|成功|通过|已保存|已归档|已结案/.test(txt)) return 'celebrate';
    return 'nod_ack';
  }
  function showInboxItem(it) {
    if (!it) return;
    var title = String(it.title || '犀照提醒');
    var msg = String(it.message || '');
    if (!msg) return;
    try {
      if (typeof appendMsg === 'function') appendMsg('ai', '【主动研判·' + title + '】\n' + msg);
    } catch (e) {}
    try {
      if (typeof toast === 'function') {
        var t = title + '：' + msg;
        if (t.length > 70) t = t.slice(0, 70) + '…';
        toast(t);
      }
    } catch (e2) {}
    try {
      if (window.XZAvatar) {
        XZAvatar.setState((it.priority || 2) >= 4 ? 'serious' : 'happy');
        busyAvatarUntil = now() + 4200;
        setTimeout(function () {
          try { if (window.XZAvatar && now() >= busyAvatarUntil - 100) XZAvatar.setState('idle'); } catch (e3) {}
        }, 4200);
      }
    } catch (e4) {}
  }

  async function pollInbox() {
    if (!hasBridge() || !isLoggedIn()) return;
    try {
      var raw = await bridge.call('action', 'proactive.poll', JSON.stringify({ since: lastSeq }));
      var r = typeof raw === 'string' ? JSON.parse(raw) : raw;
      if (!r || !r.ok) return;
      var items = r.items || [];
      for (var i = 0; i < items.length; i++) {
        showInboxItem(items[i]);
        try { bridge.call('action', 'proactive.ack', JSON.stringify({ seq: items[i].seq })); } catch (e) {}
      }
      if (r.max_seq && Number(r.max_seq) > lastSeq) lastSeq = Number(r.max_seq);
    } catch (e) {}
  }

  function tickReport() {
    if (!isLoggedIn()) return;
    sendReport(false);
  }
  function tickCamera() {
    if (!isLoggedIn()) return;
    try { if (document.visibilityState && document.visibilityState !== 'visible') return; } catch (e) {}
    cameraBurst().then(function () { sendReport(true); }).catch(function () {});
  }

  function start() {
    if (reportTimer) return;
    reportTimer = setInterval(tickReport, 12000);
    pollTimer = setInterval(pollInbox, 15000);
    setInterval(tickCamera, 24000);
    setTimeout(tickCamera, 4000);
    setTimeout(function () { sendReport(true); pollInbox(); }, 1500);
    try { window.addEventListener('xz-login', function () { setTimeout(function () { sendReport(true); pollInbox(); }, 800); }); } catch (e) {}
    document.addEventListener('visibilitychange', function () { sendReport(true); });
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', start);
  else start();
})();
