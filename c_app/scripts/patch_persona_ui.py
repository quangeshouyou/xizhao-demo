# -*- coding: utf-8 -*-
import io, os
base = r"E:\yixiang\c_app"
p = os.path.join(base, "ui", "index.html")
s = io.open(p, encoding="utf-8").read()

def rep(a, b):
    global s
    if a not in s:
        raise SystemExit("MISS html: " + a[:80])
    s = s.replace(a, b, 1)

# 头部按钮
rep('        <button class="act" id="s3VoiceBtn" title="全程语音控制与交流：放大、旋转、选择证物、询问现场">语音控制</button>',
'''        <button class="act" id="s3VoiceBtn" title="全程语音控制与交流：放大、旋转、选择证物、询问现场">语音控制</button>
        <button class="act" id="s3PersonaBtn" title="把模拟嫌疑人（照片/摄像头）投射到现场3D，并按衣着/动作指引再现">嫌疑人再现</button>''')

# 面板（插在语音面板之后）
rep('''    <div class="s3-toolpanel right" id="s3VoicePanel">''',
'''    <div class="s3-toolpanel" id="s3PersonaPanel">
      <div class="g-head"><b>嫌疑人再现（投射到现场3D）</b><span id="s3PersonaState">未放置</span><button id="s3PersonaClose" title="关闭">×</button></div>
      <label><span>参考照</span><input id="s3PersonaRef" type="file" accept="image/*"></label>
      <div class="tp-actions"><button class="plan-btn" id="s3PersonaAnalyze">AI 分析衣着/动作</button></div>
      <div class="g-status" id="s3PersonaInfo">上传嫌疑人参考照片后可分析衣着、颜色与动作要点。</div>
      <label><span>模拟人</span><input id="s3PersonaImg" type="file" accept="image/*"></label>
      <div class="tp-actions">
        <button class="plan-btn" id="s3PersonaCam">摄像头拍摄</button>
        <button class="plan-btn primary" id="s3PersonaPlace">放入现场</button>
      </div>
      <video id="s3PersonaVideo" playsinline muted style="display:none;width:100%;border-radius:8px"></video>
      <label><span>位置X</span><input id="s3PersonaX" type="range" min="-40" max="40" value="0"></label>
      <label><span>位置Z</span><input id="s3PersonaZ" type="range" min="-40" max="40" value="0"></label>
      <label><span>大小</span><input id="s3PersonaScale" type="range" min="60" max="150" value="100"></label>
      <div class="tp-actions">
        <button class="plan-btn" id="s3PersonaSpeak">播报指引</button>
        <button class="plan-btn" id="s3PersonaRemove">移除人物</button>
      </div>
      <div class="g-status" id="s3PersonaSteps"></div>
      <div class="tp-actions"><button class="plan-btn" id="s3PersonaSave">保存到案件</button></div>
    </div>
    <div class="s3-toolpanel right" id="s3VoicePanel">''')
io.open(p, "w", encoding="utf-8", newline="").write(s)
print("persona ui ok")

p2 = os.path.join(base, "ui", "scene3d.js")
t = io.open(p2, encoding="utf-8").read()

def rep2(a, b):
    global t
    if a not in t:
        raise SystemExit("MISS js: " + a[:90])
    t = t.replace(a, b, 1)

# 全局状态
rep2("  var lastDrawMs = 0, drawFrames = 0;",
'''  var lastDrawMs = 0, drawFrames = 0;
  var persona = {
    tex: null, img: null, placed: false, x: 0, z: 0, scale: 1,
    analysis: null, steps: [], clothing: [], primary: '#7c5cff', secondary: '#2f6bff', posture: '',
    refUrl: '', personUrl: ''
  };
  var personaProg = null, personaBuf = null, personaTex = null;
  var pAttrCorner = -1, pAttrUV = -1, pUniMVP = null, pUniView = null, pUniCenter = null, pUniSize = null, pUniTex = null;''')

# initGL：创建程序/缓冲/纹理
rep2("    posBuf = gl.createBuffer();",
'''    // 嫌疑人再现：广告牌人物（相机朝向的贴图四边形）
    var pvs = [
      'attribute vec2 aCorner;',
      'uniform mat4 uMVP;',
      'uniform mat4 uView;',
      'uniform vec3 uCenter;',
      'uniform vec2 uSize;',
      'varying vec2 vUv;',
      'void main(){',
      '  vec3 right = vec3(uView[0][0], uView[1][0], uView[2][0]);',
      '  vec3 up = vec3(0.0, 1.0, 0.0);',
      '  vec3 pos = uCenter + right * (aCorner.x * uSize.x * 0.5) + up * (aCorner.y * uSize.y);',
      '  vUv = vec2(aCorner.x * 0.5 + 0.5, aCorner.y);',
      '  gl_Position = uMVP * vec4(pos, 1.0);',
      '}'
    ].join(chr(10));
    var pfs = [
      'precision mediump float;',
      'uniform sampler2D uTex;',
      'varying vec2 vUv;',
      'void main(){',
      '  vec4 c = texture2D(uTex, vUv);',
      '  if (c.a < 0.25) discard;',
      '  float edge = smoothstep(0.0, 0.04, vUv.x) * smoothstep(0.0, 0.04, 1.0 - vUv.x);',
      '  gl_FragColor = vec4(c.rgb, c.a * edge);',
      '}'
    ].join(chr(10));
    personaProg = createProgram(pvs, pfs);
    if (personaProg) {
      pAttrCorner = gl.getAttribLocation(personaProg, 'aCorner');
      pUniMVP = gl.getUniformLocation(personaProg, 'uMVP');
      pUniView = gl.getUniformLocation(personaProg, 'uView');
      pUniCenter = gl.getUniformLocation(personaProg, 'uCenter');
      pUniSize = gl.getUniformLocation(personaProg, 'uSize');
      pUniTex = gl.getUniformLocation(personaProg, 'uTex');
      personaBuf = gl.createBuffer();
      gl.bindBuffer(gl.ARRAY_BUFFER, personaBuf);
      gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, 0, 1, 0, -1, 1, 1, 1]), gl.STATIC_DRAW);
      personaTex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, personaTex);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([124, 92, 255, 180]));
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    }

    posBuf = gl.createBuffer();''')

# draw()：模型之后绘制人物
rep2('''    // 标注标记（关闭深度测试，确保始终可见）——始终用点云程序''',
'''    // 嫌疑人再现：把模拟人贴图投射为场景中的广告牌
    drawPersona(mvp, view);

    // 标注标记（关闭深度测试，确保始终可见）——始终用点云程序''')

io.open(p2, "w", encoding="utf-8", newline="").write(t)
print("persona gl ok")
