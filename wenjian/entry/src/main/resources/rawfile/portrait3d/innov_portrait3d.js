/* innov_portrait3d.js - 犀照「模拟画像室」Three.js 写实 3D 模型参考（真实扫描人头 + ARKit 52 表情形变 + PBR 材质/物理光照）
 * 资产（已本地化）：assets/portrait3d/facecap.glb（真实扫描人头模型，含 52 个面部表情 morph target）、
 *   vendor/three/three.min.js(r137) + GLTFLoader + KTX2Loader + Meshopt + basis 解码器（开源 three.js MIT）。
 * 能力：根据特征实时驱动 3D 头部：表情（眉/眼/嘴/下颌 morph）、性别/脸型/体型比例、肤色 PBR 材质、
 *   发型/发色（实体几何+高光）、眼镜（镜框/镜片反光）、帽子、口罩、胡须/唇须、衣着（布料材质）、疤/痣。
 * 交互：拖拽旋转、滚轮缩放；对外 API：XzPortrait3D.create(host) / update(features) / snapshot() / dispose()。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : {};
  if (G.XzPortrait3D) return;
  var st = { host: null, renderer: null, scene: null, cam: null, model: null, dyn: null, alt: null, loaded: false, loading: false, pending: null, eyes: [], face: null, mats: {}, baseScale: 1, bounds: null, yaw: 0, pitch: 0, dist: 2.14, raf: 0, mode: 'suspect', altLoaded: false, tune: {}, sceneData: null, lights: {}, camCfg: { x: 0, y: -0.06, z: 3.0, ly: -0.16 }, altBuilt: false };

  function S(v) { return v == null ? '' : String(v); }
  function has(s, k) { return S(s).indexOf(k) >= 0; }
  function col(v, def) {
    var map = { '黑色': 0x17181c, '深蓝': 0x1f3a6e, '蓝色': 0x2f5d9e, '白色': 0xeef1f5, '银灰': 0xb9c0c9, '灰色': 0x7c828c, '红色': 0xb23a3a, '酒红': 0x6e1f26, '黄色': 0xd9a92b, '绿色': 0x3a7a55, '军绿': 0x4b5d3a, '棕色': 0x6e4a2f, '卡其': 0xb09a6a, '橙色': 0xd17a2f, '紫色': 0x6d4a9e, '粉色': 0xd98ca0, '米色': 0xd8cbb0, '藏青': 0x1c2c4a, '浅蓝': 0x6fa3d8, '深灰': 0x4a4f59 };
    var t = S(v);
    var keys = Object.keys(map);
    for (var i = 0; i < keys.length; i++) if (t.indexOf(keys[i]) >= 0) return map[keys[i]];
    return def;
  }
  function hairCol(v) {
    var map = { '黑色': 0x0b0b0e, '棕色': 0x2f1d15, '黄色': 0xb98c3f, '白色': 0xd7d7d7, '花白': 0x9a9a9e, '红色': 0x7a3026, '蓝色': 0x2d3f6e, '绿色': 0x2f5a44, '紫色': 0x4d3566, '灰色': 0x7a7a7e, '染发': 0x5c3550 };
    return map[S(v)] || 0x1b1c21;
  }
  function skinTint(v) {
    var map = { '白皙': 0xf3dcc8, '偏白': 0xe9cdb4, '正常': 0xd9b08d, '偏黄': 0xd6b08a, '偏黑': 0xbb8d69, '黝黑': 0x9e7352, '红润': 0xdcb29c };
    return map[S(v)] || 0xf0d4ba;
  }
  function rand(seed) { var s = (seed || 7) >>> 0; return function () { s = (s * 1664525 + 1013904223) >>> 0; return s / 4294967296; }; }

  function init(host) {
    if (st.renderer && st.host === host) return;
    dispose();
    st.host = host;
    if (!G.THREE) { host.appendChild(document.createTextNode('Three.js 未加载')); return; }
    var T = G.THREE;
    var r = new T.WebGLRenderer({ antialias: true, preserveDrawingBuffer: true, alpha: false });
    r.setPixelRatio(1); r.setSize(520, 520, false);
    r.domElement.style.width = '520px'; r.domElement.style.height = '520px'; r.domElement.style.borderRadius = '14px'; r.domElement.style.display = 'block';
    r.outputEncoding = T.sRGBEncoding;
    r.toneMapping = T.ACESFilmicToneMapping; r.toneMappingExposure = 0.94;
    r.shadowMap.enabled = true; r.shadowMap.type = T.PCFSoftShadowMap;
    host.innerHTML = ''; host.appendChild(r.domElement);
    var scene = new T.Scene(); scene.background = new T.Color(0x232830);
    var cam = new T.PerspectiveCamera(30, 1, 0.01, 60); cam.position.set(0, -0.06, 3.0); cam.lookAt(0, -0.16, 0);
    var hemi = new T.HemisphereLight(0xffffff, 0x2a2f3a, 0.34); scene.add(hemi);
    var key = new T.DirectionalLight(0xfff5ea, 0.86); key.position.set(0.9, 1.15, 2.0); key.castShadow = true;
    key.shadow.mapSize.set(1024, 1024); key.shadow.bias = -0.0005; scene.add(key);
    var fill = new T.DirectionalLight(0xdde6ff, 0.24); fill.position.set(-1.3, 0.35, 1.1); scene.add(fill);
    var rim = new T.DirectionalLight(0xffe2c4, 0.36); rim.position.set(-0.3, 0.7, -1.5); scene.add(rim);
    st.lights = { hemi: hemi, key: key, fill: fill, rim: rim };
    /* 程序化环境反射（物理材质镜面反射/眼镜镜片光泽） */
    try {
      var pm = new T.PMREMGenerator(r);
      var es = new T.Scene();
      es.add(new T.Mesh(new T.SphereGeometry(8, 16, 8), new T.MeshBasicMaterial({ color: 0x6d7686, side: T.BackSide })));
      var wp = new T.Mesh(new T.PlaneGeometry(6, 4), new T.MeshBasicMaterial({ color: 0xffffff }));
      wp.position.set(2.5, 2.5, 2.5); wp.lookAt(0, 0, 0); es.add(wp);
      var wp2 = new T.Mesh(new T.PlaneGeometry(4, 2), new T.MeshBasicMaterial({ color: 0x9fb8ff }));
      wp2.position.set(-3, 0.5, 1); wp2.lookAt(0, 0, 0); es.add(wp2);
      var rt = pm.fromScene(es, 0.04);
      scene.environment = rt.texture;
      pm.dispose();
    } catch (e0) {}
    st.renderer = r; st.scene = scene; st.cam = cam;
    var dyn = new T.Group(); scene.add(dyn); st.dyn = dyn;
    st.model = new T.Group(); scene.add(st.model);
    var alt = new T.Group(); alt.visible = false; scene.add(alt); st.alt = alt;
    bindPointer(r.domElement);
    loadModel();
    loop();
  }

  function setupSceneProto(root) {
    var T = G.THREE;
    root.traverse(function (o) {
      if (!o.isMesh) return;
      o.castShadow = false; o.receiveShadow = true; o.frustumCulled = false;
      var nm = o.name;
      if (nm === 'sp_body') o.material = new T.MeshPhysicalMaterial({ map: realTex('skin_y_male.jpg', true), normalMap: realTex('skin_y_male_n.jpg', false), normalScale: new T.Vector2(0.8, 0.8), roughness: 0.56, metalness: 0, clearcoat: 0.03, sheen: 0.1, sheenColor: new T.Color(0xffd8c8), envMapIntensity: 0.7 });
      else if (nm === 'sp_eyes') o.material = new T.MeshPhysicalMaterial({ map: realTex('eye_brown.jpg', true), roughness: 0.08, metalness: 0, clearcoat: 1.0, envMapIntensity: 1.4 });
      else if (nm === 'sp_hair') o.material = new T.MeshPhysicalMaterial({ map: realTex('hair_short02.png', true), color: 0x1a1512, alphaTest: 0.16, side: T.DoubleSide, roughness: 0.56, envMapIntensity: 0.5 });
      else if (nm === 'sp_brow') o.material = new T.MeshPhysicalMaterial({ map: realTex('brow_eyebrow004.png', true), color: 0x221914, alphaTest: 0.05, side: T.DoubleSide, roughness: 0.8 });
      else if (nm === 'sp_cloth') o.material = new T.MeshPhysicalMaterial({ map: realTex('cloth_male_casualsuit05.jpg', true), normalMap: realTex('cloth_male_casualsuit05_n.jpg', false), normalScale: new T.Vector2(0.7, 0.7), color: 0x2c3442, roughness: 0.87, envMapIntensity: 0.35 });
    });
    root.updateMatrixWorld(true);
    var bb = new T.Box3().setFromObject(root), sz = new T.Vector3(); bb.getSize(sz);
    var sc = 1.72 / Math.max(0.1, sz.y);
    var pivot = new T.Group(); pivot.add(root);
    root.scale.setScalar(sc);
    root.position.set(0, -bb.min.y * sc, -((bb.min.z + bb.max.z) / 2) * sc);
    st.sceneProto = pivot;
    if (st.mode === 'scene' && st.renderer) { try { update(st.curFeatures || {}, { type: 'scene', scene: st.sceneData, tune: st.tune }); } catch (eSp) {} }
  }

  function loadModel() {
    if (st.loaded || st.loading) return;
    st.loading = true;
    var T = G.THREE;
    if (!T.GLTFLoader) { st.err = 'missing loader'; st.loading = false; return; }
    var loader = new T.GLTFLoader();
    loader.load(REAL_BASE + 'real_human.glb?v=12', function (g) { try {
      var root = g.scene;
      st.realParts = {}; st.realMats = {}; st.realMeshes = [];
      root.traverse(function (o) {
        if (!o.isMesh) return;
        o.visible = false;
        o.castShadow = false; o.receiveShadow = true; o.frustumCulled = false;
        st.realParts[o.name] = o;
        if (o.morphTargetDictionary) st.realMeshes.push(o);
        var nm = o.name, mat;
        if (nm === 'body') {
          mat = new T.MeshPhysicalMaterial({ map: realTex('skin_y_male.jpg', true), normalMap: realTex('skin_y_male_n.jpg', false), normalScale: new T.Vector2(0.95, 0.95), roughness: 0.54, metalness: 0, clearcoat: 0.04, clearcoatRoughness: 0.55, sheen: 0.12, sheenColor: new T.Color(0xffd8c8), sheenRoughness: 0.7, envMapIntensity: 0.8 });
          st.face = o; st.mats.skin = mat;
        } else if (nm === 'eyes') {
          mat = new T.MeshPhysicalMaterial({ map: realTex('eye_brown.jpg', true), roughness: 0.05, metalness: 0, clearcoat: 1.0, clearcoatRoughness: 0.03, envMapIntensity: 1.6 });
          st.mats.eyes = mat;
          try {
            var pos = o.geometry.attributes.position, i, x, y, z;
            var a = { minx: 9, maxx: -9, miny: 9, maxy: -9, minz: 9, maxz: -9 }, b = { minx: 9, maxx: -9, miny: 9, maxy: -9, minz: 9, maxz: -9 };
            for (i = 0; i < pos.count; i++) {
              x = pos.getX(i); y = pos.getY(i); z = pos.getZ(i);
              var q = x < 0 ? a : b;
              if (x < q.minx) q.minx = x; if (x > q.maxx) q.maxx = x;
              if (y < q.miny) q.miny = y; if (y > q.maxy) q.maxy = y;
              if (z < q.minz) q.minz = z; if (z > q.maxz) q.maxz = z;
            }
            st.eyeL = new T.Vector3((a.minx + a.maxx) / 2, (a.miny + a.maxy) / 2, (a.minz + a.maxz) / 2);
            st.eyeR = new T.Vector3((b.minx + b.maxx) / 2, (b.miny + b.maxy) / 2, (b.minz + b.maxz) / 2);
          } catch (eEye) {}
        } else if (nm === 'teeth') {
          mat = new T.MeshPhysicalMaterial({ map: realTex('teeth.jpg', true), roughness: 0.25, clearcoat: 0.4, envMapIntensity: 0.6 });
        } else if (nm.indexOf('hair_') === 0) {
          mat = new T.MeshPhysicalMaterial({ map: realTex('hair_' + nm.slice(5) + '.png', true), color: 0x1a1512, alphaTest: 0.16, side: T.DoubleSide, roughness: 0.56, clearcoat: 0.12, clearcoatRoughness: 0.42, envMapIntensity: 0.55, transparent: false });
        } else if (nm.indexOf('brow_') === 0) {
          mat = new T.MeshPhysicalMaterial({ map: realTex('brow_' + nm.slice(5) + '.png', true), color: 0x221914, alphaTest: 0.05, side: T.DoubleSide, roughness: 0.82, envMapIntensity: 0.2 });
        } else if (nm.indexOf('lash_') === 0) {
          mat = new T.MeshPhysicalMaterial({ map: realTex('lash_' + nm.slice(5) + '.png', true), color: 0x0e0c0a, alphaTest: 0.05, side: T.DoubleSide, roughness: 0.82, envMapIntensity: 0.2 });
        } else if (nm.indexOf('cloth_') === 0) {
          var cn = nm.slice(6);
          mat = new T.MeshPhysicalMaterial({ map: realTex('cloth_' + cn + '.jpg', true), normalMap: realTex('cloth_' + cn + '_n.jpg', false), normalScale: new T.Vector2(0.7, 0.7), color: REAL_CLOTH_DEF[cn] || 0x2c3442, roughness: 0.87, sheen: 0.25, sheenRoughness: 0.8, envMapIntensity: 0.35 });
        } else {
          mat = new T.MeshPhysicalMaterial({ color: 0x888888, roughness: 0.7 });
        }
        o.material = mat; st.realMats[nm] = mat;
      });
      st.root = root; st.model.add(root);
      st.bounds = { top: 0.6, bottom: -1.05, w: 0.96, d: 1.09, front: 0.56, back: -0.53 };
      st.baseScale = 1; st.real = true; st.loaded = true; st.loading = false;
      if (st.realParts.body) st.realParts.body.visible = true;
      if (st.pending) { applyFeatures(st.pending); st.pending = null; } else applyFeatures({});
      try { new T.GLTFLoader().load(REAL_BASE + 'scene_person.glb?v=10', function (g2) { try { setupSceneProto(g2.scene); } catch (eSp0) {} }, undefined, function () {}); } catch (eSp1) {}
    } catch (eLoad) { console.error('XZ3D real load cb error', eLoad); st.loading = false; st.err = String(eLoad && (eLoad.stack || eLoad)); }
    }, undefined, function (e) { console.error('XZ3D real gltf error', e); st.loading = false; st.err = String(e && (e.message || e)); });
  }

  function bindPointer(dom) {
    var down = false, lx = 0, ly = 0;
    dom.addEventListener('pointerdown', function (e) { down = true; lx = e.clientX; ly = e.clientY; dom.setPointerCapture && dom.setPointerCapture(e.pointerId); });
    dom.addEventListener('pointermove', function (e) {
      if (!down) return;
      st.yaw = Math.max(-0.75, Math.min(0.75, st.yaw + (e.clientX - lx) * 0.006));
      st.pitch = Math.max(-0.28, Math.min(0.28, st.pitch + (e.clientY - ly) * 0.004));
      lx = e.clientX; ly = e.clientY;
    });
    dom.addEventListener('pointerup', function () { down = false; });
    dom.addEventListener('pointercancel', function () { down = false; });
    dom.addEventListener('wheel', function (e) { e.preventDefault(); var base = st.camCfg ? st.camCfg.z : 2.14; st.camCfg.z = Math.max(base * 0.55, Math.min(base * 1.7, base + e.deltaY * 0.0018 * (base / 2.0))); }, { passive: false });
  }

  function loop() {
    if (!st.renderer) return;
    st.raf = requestAnimationFrame(loop);
    if (!st.host || st.host.offsetParent === null) return;
    var tn = st.tune || {};
    var tx = Number(tn.x) || 0, ty = Number(tn.y) || 0, tsc = Number(tn.scale) || 1;
    var tryy = Number(tn.rotY) || 0, trx = Number(tn.rotX) || 0;
    function xf(g) {
      if (!g) return;
      g.position.set(tx, ty, 0);
      g.scale.setScalar(tsc);
      g.rotation.set(st.pitch + trx, st.yaw + tryy, 0);
    }
    xf(st.model); xf(st.dyn); xf(st.alt);
    var cc = st.camCfg || { x: 0, y: -0.06, z: 3.0, ly: -0.16 };
    if (st.real && st.mode === 'suspect' && st.eyeMidY != null) {
      var offY = (Number(tn.y) || 0);
      st.cam.position.set(cc.x || 0, st.eyeMidY + 0.13 + offY, cc.z || 3.0);
      st.cam.lookAt(0, st.eyeMidY + 0.03 + offY, 0);
    } else {
      st.cam.position.set(cc.x || 0, cc.y || -0.06, cc.z || st.dist);
      st.cam.lookAt(0, cc.ly == null ? -0.16 : cc.ly, 0);
    }
    st.renderer.render(st.scene, st.cam);
  }

  function clearDyn() {
    if (!st.dyn) return;
    while (st.dyn.children.length) {
      var c = st.dyn.children.pop();
      c.traverse && c.traverse(function (o) { if (o.geometry) o.geometry.dispose && o.geometry.dispose(); if (o.material) o.material.dispose && o.material.dispose(); });
    }
  }
  function mesh(geo, mat, x, y, z, rx, ry, rz) {
    var T = G.THREE; var m = new T.Mesh(geo, mat);
    m.position.set(x || 0, y || 0, z || 0); if (rx) m.rotation.x = rx; if (ry) m.rotation.y = ry; if (rz) m.rotation.z = rz;
    m.castShadow = true; st.dyn.add(m); return m;
  }

  var EXPR = {
    '自然': {}, '平静': {},
    '凶狠': { browDown: 0.85, mouthFrown: 0.55, eyeWide: 0.25, noseSneer: 0.35, jawOpen: 0.05 },
    '愤怒': { browDown: 1.0, mouthFrown: 0.7, eyeWide: 0.35, noseSneer: 0.6, jawOpen: 0.2 },
    '慌张': { browInnerUp: 0.85, browOuterUp: 0.6, eyeWide: 0.85, jawOpen: 0.22, mouthStretch: 0.3 },
    '阴沉': { browDown: 0.45, mouthFrown: 0.45, eyeSquint: 0.2 },
    '微笑': { mouthSmile: 0.75, browInnerUp: 0.2, cheekSquint: 0.25 },
    '痛苦': { browDown: 0.9, eyeSquint: 0.85, mouthFrown: 0.75, jawOpen: 0.3, noseSneer: 0.5 },
    '紧张': { browInnerUp: 0.45, mouthPress: 0.4, eyeWide: 0.3 },
    '惊恐': { browInnerUp: 1.0, browOuterUp: 0.8, eyeWide: 1.0, jawOpen: 0.4, mouthStretch: 0.4 },
    '冷漠': { mouthFrown: 0.12, browDown: 0.1 },
    '得意': { mouthSmile: 0.45, browOuterUp: 0.45, mouthDimple: 0.3 },
    '疲惫': { eyeBlink: 0.42, mouthFrown: 0.2, eyeSquint: 0.2 },
    '悲伤': { browInnerUp: 0.85, mouthFrown: 0.7, eyeSquint: 0.3 },
    '警惕': { browDown: 0.3, eyeSquint: 0.3, mouthPress: 0.25 }
  };

  function applyFeaturesLegacy(f) {
    if (!st.loaded) { st.pending = f; return; }
    f = f || {};
    var T = G.THREE, B = st.bounds || { top: 0.6, bottom: -0.6, w: 0.5, d: 0.5, front: 0.3, back: -0.3 };
    clearDyn();
    /* ---- 1) 头部基础比例（性别/脸型/体型） ---- */
    var tune = st.tune || {};
    var sx = (tune.faceW != null && isFinite(tune.faceW) ? Number(tune.faceW) : 1), sy = (tune.faceH != null && isFinite(tune.faceH) ? Number(tune.faceH) : 1), sz = 1;
    var fs = S(f.face_shape);
    if (has(fs, '方')) sx *= 1.045; else if (has(fs, '瓜子') || has(fs, '心')) sx *= 0.955; else if (has(fs, '长')) { sx *= 0.96; sy *= 1.04; } else if (has(fs, '圆')) { sx *= 1.03; sy *= 0.985; sz *= 1.02; }
    if (has(f.gender, '女')) { sx *= 0.955; sy *= 0.985; }
    if (has(f.build, '胖') || has(f.build, '壮') || has(f.build, '健壮')) { sx *= 1.025; sz *= 1.03; } else if (has(f.build, '瘦')) { sx *= 0.965; sz *= 0.97; }
    st.root.scale.set(st.baseScale * sx, st.baseScale * sy, st.baseScale * sz);
    st.root.updateMatrixWorld(true);
    /* 眼睛位置（随缩放） */
    var eyeL = null, eyeR = null;
    for (var ei = 0; ei < st.eyes.length; ei++) {
      var em = st.eyes[ei]; em.geometry.computeBoundingBox();
      var ec = new T.Vector3(); em.geometry.boundingBox.getCenter(ec); ec.applyMatrix4(em.matrixWorld);
      if (ec.x < 0) eyeL = ec; else eyeR = ec;
    }
    if (!eyeL || !eyeR) { eyeL = new T.Vector3(-0.13, 0.06, B.front * 0.86); eyeR = new T.Vector3(0.13, 0.06, B.front * 0.86); }
    var eyeMid = new T.Vector3().addVectors(eyeL, eyeR).multiplyScalar(0.5);
    var eyeSpan = Math.abs(eyeR.x - eyeL.x) || 0.26;
    /* ---- 2) 表情（ARKit 52 morph） ---- */
    var fm = st.face;
    if (fm && fm.morphTargetDictionary) {
      var d = fm.morphTargetDictionary, inf = fm.morphTargetInfluences;
      for (var k in inf) if (Object.prototype.hasOwnProperty.call(inf, k)) inf[k] = 0;
      var ex = S(f.expression);
      var map = null, keys = Object.keys(EXPR);
      for (var mi = 0; mi < keys.length; mi++) if (has(ex, keys[mi])) { map = EXPR[keys[mi]]; break; }
      map = map || {};
      function setM(name, v) {
        if (d[name + '_L'] !== undefined) inf[d[name + '_L']] = v;
        if (d[name + '_R'] !== undefined) inf[d[name + '_R']] = v;
        if (d[name] !== undefined) inf[d[name]] = v;
      }
      for (var mk in map) if (Object.prototype.hasOwnProperty.call(map, mk)) setM(mk, map[mk]);
      if (has(f.eyes, '小')) { setM('eyeWide', 0); setM('eyeSquint', Math.max(map.eyeSquint || 0, 0.25)); }
      if (has(f.eyes, '大')) setM('eyeWide', Math.max(map.eyeWide || 0, 0.3));
      if (has(f.mouth, '歪') || has(f.mouth, '嘴角上扬')) setM('mouthSmirk', 0.45);
      if (has(f.mouth, '下垂')) setM('mouthFrown', Math.max(map.mouthFrown || 0, 0.45));
      fm.morphTargetInfluences && (fm.morphTargetInfluences = inf);
    }
    /* ---- 3) 肤色 PBR 材质 ---- */
    if (st.mats.face) {
      st.mats.face.color.setHex(skinTint(f.skin_tone));
      st.mats.face.roughness = has(f.skin_tone, '黝黑') ? 0.46 : 0.52;
      st.mats.face.needsUpdate = true;
    }
    /* 眼睛大小 */
    for (var ee = 0; ee < st.eyes.length; ee++) {
      var es = has(f.eyes, '大') ? 1.08 : (has(f.eyes, '小') ? 0.93 : 1.0);
      if (!st.eyes[ee].userData.baseS) st.eyes[ee].userData.baseS = st.eyes[ee].scale.x;
      st.eyes[ee].scale.setScalar(st.eyes[ee].userData.baseS * es);
    }
    if (has(f.eyes, '独眼')) { /* 简化：单眼闭合 */ if (fm && fm.morphTargetDictionary && fm.morphTargetDictionary['eyeBlink_L'] !== undefined) fm.morphTargetInfluences[fm.morphTargetDictionary['eyeBlink_L']] = 1; }

    /* ---- 4) 头部关键坐标 ---- */
    var topY = B.top, faceZ = Math.max(eyeMid.z + 0.05, B.front * 0.86);
    var hc = new T.Vector3(0, (B.top + B.bottom) * 0.5 + 0.08, 0);
    var hR = B.w * 0.5;

    /* ---- 5) 衣着（肩颈/胸廓 + 布料 PBR） ---- */
    (function () {
      var clothHex = col([f.clothing_top, f.clothing_outer, f.clothing, f.clothing_style].join(' '), 0x3b465a);
      var clothMat = new T.MeshPhysicalMaterial({ color: clothHex, roughness: 0.9, metalness: 0.0, sheen: 0.12, sheenColor: new T.Color(0x8c99ad), sheenRoughness: 0.8, envMapIntensity: 0.2 });
      if (has([f.clothing_pattern].join(' '), '条纹') || has([f.clothing_pattern].join(' '), '格子')) {
        var cv = document.createElement('canvas'); cv.width = 64; cv.height = 64; var cx2 = cv.getContext('2d');
        cx2.fillStyle = '#ffffff'; cx2.fillRect(0, 0, 64, 64);
        cx2.fillStyle = 'rgba(0,0,0,.45)';
        for (var q = 0; q < 64; q += 16) { cx2.fillRect(q, 0, 6, 64); if (has(f.clothing_pattern, '格子')) cx2.fillRect(0, q, 64, 6); }
        var tex = new T.CanvasTexture(cv); tex.wrapS = tex.wrapT = T.RepeatWrapping; tex.repeat.set(6, 6);
        clothMat.map = tex; clothMat.color.setHex(clothHex);
      }
      var torso = new T.CylinderGeometry(0.17, 0.56, 0.72, 40, 4, false);
      var tm = mesh(torso, clothMat, 0, -0.98, -0.04);
      tm.scale.set(1.08, 1, 0.62);
      var sh = mesh(new T.SphereGeometry(0.47, 36, 18), clothMat, 0, -0.66, -0.05);
      sh.scale.set(1.12, 0.42, 0.62);
      /* 内搭领口 */
      var innerMat = new T.MeshPhysicalMaterial({ color: 0xe9ecf1, roughness: 0.8 });
      var collar = mesh(new T.CylinderGeometry(0.135, 0.17, 0.12, 24, 1, true), innerMat, 0, -0.60, -0.01);
      collar.scale.set(1.0, 1, 0.8);
      if (has(f.clothing_style, '外套') || has(f.clothing_style, '夹克') || has(f.clothing_style, '夹克') || has([f.clothing_outer].join(' '), '外套') || has([f.clothing_outer].join(' '), '夹克')) {
        var lapMat = clothMat.clone(); lapMat.color.multiplyScalar(0.72);
        var l1 = mesh(new T.BoxGeometry(0.14, 0.42, 0.03), lapMat, -0.12, -0.82, 0.29, 0.18, 0, -0.35);
        var l2 = mesh(new T.BoxGeometry(0.14, 0.42, 0.03), lapMat, 0.12, -0.82, 0.29, 0.18, 0, 0.35);
      }
    })();

    /* ---- 6) 头发（实体壳 + 发丝高光） ---- */
    var hs = S(f.hair_style);
    if (!has(hs, '光头') && hs.length > 0) {
      var hcHex = hairCol(f.hair_color);
      var hairMat = new T.MeshPhysicalMaterial({ color: hcHex, roughness: 0.68, metalness: 0.03, clearcoat: 0.06, clearcoatRoughness: 0.5, sheen: 0.08, sheenColor: new T.Color(hcHex).lerp(new T.Color(0xffffff), 0.2), envMapIntensity: 0.22 });
      var longHair = has(hs, '长发') || has(hs, '波波') || has(hs, '双马尾') || has(hs, '马尾') || has(hs, '盘发') || has(hs, '丸子');
      var rHair = hR * 1.06;
      if (has(hs, '爆炸头')) {
        var rnd0 = rand(11);
        for (var ci = 0; ci < 16; ci++) {
          var ang = (ci / 16) * Math.PI * 2;
          var sph = mesh(new T.SphereGeometry(0.16 + rnd0() * 0.05, 16, 12), hairMat, Math.cos(ang) * 0.3 * (0.7 + rnd0() * 0.3), topY - 0.14 + (rnd0() - 0.5) * 0.22, -0.05 - Math.abs(Math.sin(ang)) * 0.12);
          sph.scale.set(1.1, 1.1, 1.0);
        }
        mesh(new T.SphereGeometry(rHair, 20, 14), hairMat, 0, topY - 0.16, -0.05);
      } else if (has(hs, '卷发')) {
        mesh(new T.SphereGeometry(rHair * 0.98, 24, 16), hairMat, 0, topY - 0.2, -0.03).scale.set(1, 0.72, 1.08);
        var rr2 = rand(23);
        for (var cj = 0; cj < 14; cj++) {
          var a2 = Math.PI * (1.05 + cj * 0.075);
          mesh(new T.SphereGeometry(0.085 + rr2() * 0.03, 12, 10), hairMat, Math.cos(a2) * rHair * 0.95, topY - 0.2 + Math.sin(a2) * rHair * 0.85, -0.03 + (cj % 2 ? 0.05 : -0.06));
        }
      } else {
        /* 顶部发壳：半球壳绕 X 后仰覆盖头顶/后脑/两侧，前缘自然形成发际线 */
        var capThin = has(hs, '寸头') || has(hs, '平头');
        var capR = hR * (capThin ? 0.86 : 0.93);
        var capY = topY - capR * 1.10;
        var cap = mesh(new T.SphereGeometry(capR, 44, 26, 0, Math.PI * 2, 0, capThin ? Math.PI * 0.42 : Math.PI * 0.56), hairMat, 0, capY, -0.02, -0.10, 0, 0);
        cap.scale.set(1.0, 1.04, 1.12);
        if (capThin) cap.scale.set(0.995, 0.98, 1.04);
        if (has(hs, '偏分') || has(hs, '背头')) {
          var side = mesh(new T.SphereGeometry(capR * 0.5, 24, 16), hairMat, 0.07, capY + 0.95 * capR, 0.06, -0.3, 0, 0);
          side.scale.set(1.2, 0.55, 0.9);
        } else if (has(hs, '刘海')) {
          var fr = mesh(new T.CylinderGeometry(capR * 0.98, capR * 0.9, 0.16, 30, 1, true, Math.PI * 1.10, Math.PI * 0.80), hairMat, 0, capY + 0.42 * capR, 0.01, -0.12, 0, 0);
          fr.material.side = T.DoubleSide; fr.material = fr.material.clone(); fr.material.side = T.DoubleSide;
        } else if (has(hs, '刺猬')) {
          var rnd3 = rand(31);
          for (var sp = 0; sp < 24; sp++) {
            var sa = (sp / 24) * Math.PI * 2, sr = rHair * (0.12 + rnd3() * 0.62);
            var sr2 = capR * (0.12 + rnd3() * 0.62); var cone = mesh(new T.ConeGeometry(0.03, 0.11 + rnd3() * 0.05, 8), hairMat, Math.cos(sa) * sr2, capY + capR * (0.96 + rnd3() * 0.05), Math.sin(sa) * sr2 * 0.9 - 0.02);
            cone.rotation.z = -Math.cos(sa) * 0.45; cone.rotation.x = Math.sin(sa) * 0.45;
          }
        } else if (has(hs, '平头')) {
          mesh(new T.SphereGeometry(capR * 0.99, 32, 18, 0, Math.PI * 2, 0, Math.PI * 0.38), hairMat, 0, capY + 0.04, -0.02);
        } else if (has(hs, '地中海')) {
          mesh(new T.SphereGeometry(rHair * 0.30, 24, 16), new T.MeshPhysicalMaterial({ color: skinTint(f.skin_tone), roughness: 0.5 }), 0, capY + rHair * 0.96, 0.10, -0.3, 0, 0).scale.set(1.2, 0.28, 1.1);
        }
        /* 长发/波波/马尾/丸子/双马尾 */
        if (longHair) {
          var backLen = has(hs, '波波') ? 0.34 : (has(hs, '双马尾') ? 0.30 : 0.46);
          mesh(new T.SphereGeometry(rHair * 0.9, 28, 20), hairMat, 0, topY - 0.30 - backLen * 0.25, -0.13).scale.set(1.06, 1.35 + (has(hs, '波波') ? 0 : 0.25), 0.72);
          mesh(T.CapsuleGeometry ? new T.CapsuleGeometry(rHair * 0.28, backLen, 8, 16) : new T.SphereGeometry(rHair * 0.34, 16, 12), hairMat, -rHair * 0.92, topY - 0.36 - backLen * 0.3, -0.04).scale.set(0.9, 1.15, 0.9);
          if (!has(hs, '波波')) mesh(new T.SphereGeometry(rHair * 0.3, 16, 12), hairMat, rHair * 0.92, topY - 0.36 - backLen * 0.3, -0.04).scale.set(0.9, 1.15, 0.9);
          if (has(hs, '丸子') || has(hs, '盘发')) mesh(new T.SphereGeometry(0.12, 20, 16), hairMat, 0, topY + 0.08, -0.16);
          else if (has(hs, '双马尾')) {
            mesh(T.CapsuleGeometry ? new T.CapsuleGeometry(0.065, 0.26, 8, 14) : new T.SphereGeometry(0.07, 14, 10), hairMat, -rHair * 1.02, topY - 0.46, -0.06).rotation.z = 0.15;
            mesh(T.CapsuleGeometry ? new T.CapsuleGeometry(0.065, 0.26, 8, 14) : new T.SphereGeometry(0.07, 14, 10), hairMat, rHair * 1.02, topY - 0.46, -0.06).rotation.z = -0.15;
          } else if (has(hs, '马尾')) {
            mesh(T.CapsuleGeometry ? new T.CapsuleGeometry(0.075, 0.34, 8, 14) : new T.SphereGeometry(0.08, 14, 10), hairMat, 0.04, topY - 0.34, -rHair * 1.0 - 0.08).rotation.x = 0.75;
          }
        }
        if (has(hs, '地中海')) {
          mesh(new T.SphereGeometry(rHair * 0.36, 24, 16), st.mats.face.material ? new T.MeshPhysicalMaterial({ color: skinTint(f.skin_tone), roughness: 0.5 }) : hairMat, 0, topY + 0.02, 0.04).scale.set(1.2, 0.35, 1.1);
        }
      }
    }

    /* ---- 7) 胡须 / 唇须（Raycaster 贴合真实脸部表面取样 + 实例化短毛） ---- */
    var beard = S(f.beard), must = S(f.mustache);
    (function () {
      if (!st.face) return;
      var ray = new T.Raycaster(); var specs = [];
      function surfHit(x, y) {
        ray.set(new T.Vector3(x, y, 2), new T.Vector3(0, 0, -1));
        var hh = ray.intersectObject(st.face, false);
        return hh.length ? hh[0] : null;
      }
      function sample(x0, x1, y0, y1, n, len, seed) {
        var rnd = rand(seed || 77);
        for (var i = 0; i < n; i++) {
          var x = x0 + (x1 - x0) * rnd(), y = y0 + (y1 - y0) * rnd();
          var h = surfHit(x, y); if (!h) continue;
          var nv = h.face ? h.face.normal.clone().transformDirection(st.face.matrixWorld) : new T.Vector3(0, 0, 1);
          specs.push({ p: h.point, n: nv, l: len * (0.65 + rnd() * 0.55) });
        }
      }
      var ey = eyeMid.y;
      if (has(beard, '络腮') || has(beard, '全须')) sample(-hR * 0.62, hR * 0.62, ey - 0.52, ey - 0.24, 1600, 0.018, 11);
      else if (has(beard, '胡茬') || has(beard, '青皮')) sample(-hR * 0.55, hR * 0.55, ey - 0.50, ey - 0.24, 950, 0.007, 21);
      else if (has(beard, '山羊') || has(beard, '下巴短须')) sample(-0.06, 0.06, ey - 0.54, ey - 0.40, 360, has(beard, '山羊') ? 0.04 : 0.014, 31);
      if (has(must, '短须') || has(must, '八字胡') || has(must, '一字胡') || has(must, '浓密') || has(beard, '八字胡') || has(beard, '全须')) sample(-0.095, 0.095, ey - 0.235, ey - 0.195, has(must, '浓密') ? 420 : 240, has(must, '八字胡') ? 0.024 : 0.011, 41);
      if (!specs.length) return;
      var hcHex = hairCol(f.hair_color);
      var bMat = new T.MeshStandardMaterial({ color: new T.Color(hcHex).multiplyScalar(0.55), roughness: 0.85, metalness: 0.0, envMapIntensity: 0.1 });
      var geo = new T.ConeGeometry(0.0017, 1, 5); geo.translate(0, 0.5, 0);
      var inst = new T.InstancedMesh(geo, bMat, specs.length);
      var m4 = new T.Matrix4(), q = new T.Quaternion(), up = new T.Vector3(0, 1, 0), pos = new T.Vector3(), sc = new T.Vector3();
      for (var si2 = 0; si2 < specs.length; si2++) {
        var s2 = specs[si2];
        q.setFromUnitVectors(up, s2.n.clone().normalize());
        pos.copy(s2.p).addScaledVector(s2.n, 0.0015); sc.set(1, s2.l, 1);
        m4.compose(pos, q, sc); inst.setMatrixAt(si2, m4);
      }
      st.dyn.add(inst);
    })();

    /* ---- 8) 眼镜（椭圆镜框 Tube + 物理镜片反光 + 镜腿） ---- */
    var gl = S(f.glasses);
    if (gl && gl !== '无') {
      var gxL = eyeL.x, gxR = eyeR.x, gy = eyeMid.y, gz = eyeMid.z + 0.085;
      var lensRx = Math.max(0.105, eyeSpan * 0.42 + 0.022), lensRy = 0.058;
      var frameHex = has(gl, '黑框') ? 0x141519 : (has(gl, '金属框') ? 0xc3c8d2 : (has(gl, '无框') ? 0xd7dbe2 : 0x23262c));
      var metal = has(gl, '金属框');
      var fMat = new T.MeshPhysicalMaterial({ color: frameHex, roughness: metal ? 0.22 : 0.34, metalness: metal ? 0.92 : 0.04, clearcoat: metal ? 0.5 : 0.28, clearcoatRoughness: 0.18, envMapIntensity: metal ? 1.0 : 0.45 });
      var tubeR = has(gl, '黑框') ? 0.0085 : (has(gl, '无框') ? 0.003 : 0.0058);
      var lensMat;
      if (has(gl, '墨镜')) lensMat = new T.MeshPhysicalMaterial({ color: 0x0b0e13, roughness: 0.04, metalness: 0.2, clearcoat: 1, transparent: true, opacity: 0.86, envMapIntensity: 1.6 });
      else lensMat = new T.MeshPhysicalMaterial({ color: 0xe2ecf7, roughness: 0.035, metalness: 0, clearcoat: 1, clearcoatRoughness: 0.02, transparent: true, opacity: has(gl, '老花') ? 0.2 : 0.11, envMapIntensity: 1.5, side: T.DoubleSide });
      function makeRim(ex) {
        var pts = [];
        for (var ai = 0; ai < 32; ai++) {
          var a = ai / 32 * Math.PI * 2;
          pts.push(new T.Vector3(ex + Math.cos(a) * lensRx, gy + Math.sin(a) * lensRy, gz + Math.sin(a * 1.0) * 0.004));
        }
        var curve = new T.CatmullRomCurve3(pts, true);
        var rm = new T.Mesh(new T.TubeGeometry(curve, 56, tubeR, 8, true), fMat);
        rm.castShadow = true; st.dyn.add(rm);
        var lens = mesh(new T.CircleGeometry(1, 40), lensMat, ex, gy, gz - 0.001);
        lens.scale.set(lensRx, lensRy, 1); lens.castShadow = false;
      }
      makeRim(gxL); makeRim(gxR);
      /* 鼻梁 */
      var innerL = gxL + lensRx, innerR = gxR - lensRx, gap = Math.max(0.004, innerR - innerL);
      mesh(new T.CylinderGeometry(tubeR, tubeR, gap + 0.006, 8), fMat, (innerL + innerR) / 2, gy + lensRy * 0.28, gz).rotation.z = Math.PI / 2;
      /* 镜腿（外缘 → 耳上） */
      function arm(x1, y1, z1, x2, y2, z2) {
        var dir = new T.Vector3(x2 - x1, y2 - y1, z2 - z1); var len = dir.length();
        var m = new T.Mesh(new T.CylinderGeometry(tubeR * 0.82, tubeR * 0.82, len, 8), fMat);
        m.position.set((x1 + x2) / 2, (y1 + y2) / 2, (z1 + z2) / 2);
        m.quaternion.setFromUnitVectors(new T.Vector3(0, 1, 0), dir.clone().normalize());
        m.castShadow = true; st.dyn.add(m);
      }
      arm(gxL - lensRx, gy + 0.012, gz, -hR * 1.02, gy + 0.012, -0.02);
      arm(gxR + lensRx, gy + 0.012, gz, hR * 1.02, gy + 0.012, -0.02);
    }

    /* ---- 9) 帽子 ---- */
    var hat = S(f.hat);
    if (hat && hat !== '无') {
      var hCol = has(hat, '安全') ? 0xf2b705 : (has(hat, '毛线') ? 0x6c3f42 : (has(hat, '渔夫') ? 0x566447 : (has(hat, '礼帽') ? 0x1d2026 : (has(hat, '棒球') ? 0x2f4a7a : (has(hat, '头巾') ? 0x2f5b57 : 0x2a303b)))));
      var hMat = new T.MeshPhysicalMaterial({ color: hCol, roughness: has(hat, '安全') ? 0.25 : 0.75, metalness: has(hat, '安全') ? 0.05 : 0, clearcoat: has(hat, '安全') ? 0.8 : 0.05, envMapIntensity: 0.7, side: T.DoubleSide });
      var domeR = hR * 1.04;
      if (has(hat, '鸭舌') || has(hat, '棒球')) {
        mesh(new T.SphereGeometry(domeR, 36, 20, 0, Math.PI * 2, 0, Math.PI * 0.5), hMat, 0, topY - 0.13, -0.02).scale.set(1.0, 0.82, 1.08);
        var brimMat = new T.MeshPhysicalMaterial({ color: hCol, roughness: 0.7, side: T.DoubleSide });
        var brim = mesh(new T.CylinderGeometry(domeR * 0.98, domeR * 0.98, 0.018, 32, 1, false, Math.PI * 1.05, Math.PI * 0.9), brimMat, 0, topY - 0.145, 0.13);
        brim.rotation.x = -0.12; brim.scale.set(1.0, 1, 1.25);
      } else if (has(hat, '毛线')) {
        mesh(new T.SphereGeometry(domeR * 1.02, 36, 20, 0, Math.PI * 2, 0, Math.PI * 0.58), hMat, 0, topY - 0.17, -0.02).scale.set(1.0, 0.95, 1.06);
        mesh(new T.TorusGeometry(domeR * 0.88, 0.055, 12, 40), hMat, 0, topY - 0.19, -0.02, Math.PI / 2, 0, 0).scale.set(1.0, 1.06, 1.0);
      } else if (has(hat, '安全')) {
        mesh(new T.SphereGeometry(domeR * 1.06, 36, 20, 0, Math.PI * 2, 0, Math.PI * 0.56), hMat, 0, topY - 0.12, -0.02).scale.set(1.0, 0.86, 1.08);
        mesh(new T.TorusGeometry(domeR * 1.04, 0.035, 10, 40), hMat, 0, topY - 0.13, 0.02, Math.PI / 2, 0, 0).scale.set(1.0, 1.35, 1.0);
        mesh(new T.BoxGeometry(0.09, 0.03, domeR * 1.9), hMat, 0, topY + 0.035, -0.02, 0.08, 0, 0);
      } else if (has(hat, '礼帽')) {
        mesh(new T.CylinderGeometry(domeR * 0.78, domeR * 0.86, 0.28, 32), hMat, 0, topY + 0.02, -0.02);
        mesh(new T.CylinderGeometry(domeR * 1.06, domeR * 1.12, 0.025, 40), hMat, 0, topY - 0.13, -0.02);
        mesh(new T.CylinderGeometry(domeR * 0.87, domeR * 0.87, 0.05, 32), new T.MeshPhysicalMaterial({ color: 0x0c0d10, roughness: 0.5 }), 0, topY - 0.09, -0.02);
      } else if (has(hat, '渔夫')) {
        mesh(new T.SphereGeometry(domeR * 0.98, 32, 18, 0, Math.PI * 2, 0, Math.PI * 0.5), hMat, 0, topY - 0.14, -0.02).scale.set(1.0, 0.78, 1.05);
        mesh(new T.CylinderGeometry(domeR * 0.99, domeR * 1.34, 0.03, 36, 1, true), hMat, 0, topY - 0.16, -0.02);
      } else if (has(hat, '头盔')) {
        var hm = new T.MeshPhysicalMaterial({ color: 0x30343c, roughness: 0.3, metalness: 0.3, clearcoat: 0.8, envMapIntensity: 1.0, side: T.DoubleSide });
        mesh(new T.SphereGeometry(domeR * 1.04, 36, 22, 0, Math.PI * 2, 0, Math.PI * 0.62), hm, 0, topY - 0.16, -0.02).scale.set(1.0, 0.95, 1.1);
        var visor = mesh(new T.SphereGeometry(domeR * 1.0, 28, 16, Math.PI * 1.18, Math.PI * 0.64, Math.PI * 0.34, Math.PI * 0.26), new T.MeshPhysicalMaterial({ color: 0x1a2a3a, roughness: 0.05, metalness: 0.1, clearcoat: 1, transparent: true, opacity: 0.55, envMapIntensity: 1.8, side: T.DoubleSide }), 0, topY - 0.1, 0.03);
      } else if (has(hat, '头巾')) {
        mesh(new T.SphereGeometry(domeR * 1.0, 32, 18, 0, Math.PI * 2, 0, Math.PI * 0.42), hMat, 0, topY - 0.1, -0.02).scale.set(1.0, 0.82, 1.06);
      } else {
        mesh(new T.SphereGeometry(domeR, 32, 18, 0, Math.PI * 2, 0, Math.PI * 0.48), hMat, 0, topY - 0.13, -0.02).scale.set(1.0, 0.8, 1.06);
      }
    }

    /* ---- 10) 口罩 / 围巾 ---- */
    var mk = S(f.mask);
    if (has(mk, '口罩') || has(mk, '面罩') || has(mk, '头套')) {
      var mCol = has(mk, '医用') ? 0xa9c6dd : (has(mk, 'N95') ? 0xf1f3f5 : (has(mk, '面罩') || has(mk, '头套') ? 0x22262c : 0xf4f6f8));
      var mMat = new T.MeshPhysicalMaterial({ color: mCol, roughness: 0.78, metalness: 0.0, side: T.DoubleSide });
      var maskMesh = mesh(new T.CylinderGeometry(hR * 0.93, hR * 0.88, 0.25, 36, 1, true, Math.PI * 0.82, Math.PI * 0.72), mMat, 0, eyeMid.y - 0.26, 0.035);
      maskMesh.scale.set(1.0, 1, 0.82);
      var strapMat = new T.MeshStandardMaterial({ color: 0xdddddd, roughness: 0.7 });
      [-1, 1].forEach(function (sd) {
        mesh(new T.TorusGeometry(hR * 0.98, 0.006, 6, 28, Math.PI * 0.62), strapMat, 0, eyeMid.y - 0.2, -0.02, 0, sd > 0 ? 0 : Math.PI, Math.PI * 0.5).rotation.z = sd > 0 ? 0.1 : -0.1;
      });
    } else if (has(mk, '围巾')) {
      var scMat = new T.MeshPhysicalMaterial({ color: 0x7a3a36, roughness: 0.9, sheen: 0.5, sheenColor: new T.Color(0xffcccc) });
      mesh(new T.TorusGeometry(hR * 0.78, 0.055, 12, 32), scMat, 0, eyeMid.y - 0.46, 0.0, Math.PI / 2, 0, 0).scale.set(1.05, 0.85, 1.0);
    }

    /* ---- 11) 疤痕 / 痣 / 胎记 / 纹身（射线贴合脸部表面） ---- */
    var sm = S(f.scar_mark);
    if (sm && sm !== '无' && st.face) {
      var rayS = new T.Raycaster();
      function surfS(x, y) {
        rayS.set(new T.Vector3(x, y, 2), new T.Vector3(0, 0, -1));
        var hh = rayS.intersectObject(st.face, false);
        return hh.length ? hh[0].point : null;
      }
      var eyS = eyeMid.y, sideX = has(f.gender, '女') ? -1 : 1;
      if (has(sm, '疤')) {
        var p1 = surfS(sideX * hR * 0.38, eyS - 0.05), p2 = surfS(sideX * hR * 0.46, eyS - 0.11), p3 = surfS(sideX * hR * 0.50, eyS - 0.16);
        if (p1 && p2 && p3) {
          p1.z += 0.003; p2.z += 0.003; p3.z += 0.003;
          var scarMat = new T.MeshStandardMaterial({ color: 0xb15b56, roughness: 0.5 });
          var scCurve = new T.CatmullRomCurve3([p1, p2, p3]);
          st.dyn.add(new T.Mesh(new T.TubeGeometry(scCurve, 10, 0.0045, 6, false), scarMat));
        }
      }
      if (has(sm, '痣')) {
        var pm = surfS(sideX * hR * 0.42, eyS + 0.045);
        if (pm) mesh(new T.SphereGeometry(0.009, 10, 8), new T.MeshStandardMaterial({ color: 0x2a1f18, roughness: 0.7 }), pm.x, pm.y, pm.z + 0.002).scale.set(1, 1, 0.5);
      }
      if (has(sm, '胎记')) {
        var pt = surfS(sideX * hR * 0.46, eyS + 0.07);
        if (pt) mesh(new T.SphereGeometry(0.028, 12, 10), new T.MeshStandardMaterial({ color: 0x8f5a55, roughness: 0.8, transparent: true, opacity: 0.55 }), pt.x, pt.y, pt.z + 0.001).scale.set(1, 0.7, 0.25);
      }
      if (has(sm, '纹身')) mesh(new T.TorusGeometry(0.035, 0.006, 6, 20), new T.MeshStandardMaterial({ color: 0x2f4a66, roughness: 0.6 }), hR * 0.62, -0.52, 0.16).rotation.y = 1.0;
    }

    if (st.renderer) st.renderer.render(st.scene, st.cam);
  }

    /* ================= 真实人像资产（MakeHuman CC0 解剖网格 + 真实皮肤/眼睛/毛发/服装 + 表情/性别/年龄形变） ================= */
  var REAL_BASE = 'assets/portrait3d/real/';
  var REAL_DEMO = ['male_young', 'male_old', 'female_young', 'female_old'];
  var REAL_EXPRS = ['smile', 'angry', 'shock', 'sad', 'gloomy', 'smug', 'nervous', 'alert', 'pain'];
  var REAL_TEX = {};
  function realTex(name, srgb) {
    var key = name + (srgb ? '|s' : '|l');
    if (REAL_TEX[key]) return REAL_TEX[key];
    var T = G.THREE;
    var t = new T.TextureLoader().load(REAL_BASE + name + '?v=12', function () { try { st.renderer && st.renderer.render(st.scene, st.cam); } catch (e0) {} });
    t.flipY = false;
    if (srgb) t.encoding = T.sRGBEncoding;
    try { t.anisotropy = st.renderer && st.renderer.capabilities ? Math.min(8, st.renderer.capabilities.getMaxAnisotropy()) : 4; } catch (e1) {}
    REAL_TEX[key] = t;
    return t;
  }
  var REAL_EXPR = { '自然': '', '平静': '', '凶狠': 'angry', '愤怒': 'angry', '慌张': 'shock', '惊恐': 'shock', '阴沉': 'gloomy', '微笑': 'smile', '得意': 'smug', '痛苦': 'pain', '悲伤': 'sad', '紧张': 'nervous', '警惕': 'alert', '冷漠': 'gloomy', '疲惫': 'sad' };
  var REAL_HAIR = [['光头', ''], ['地中海', ''], ['寸头', 'short03'], ['平头', 'short03'], ['刺猬', 'short04'], ['爆炸', 'afro01'], ['卷发', 'bob01'], ['波波', 'bob02'], ['双马尾', 'braid01'], ['辫', 'braid01'], ['马尾', 'ponytail01'], ['丸子', 'ponytail01'], ['盘发', 'ponytail01'], ['长发', 'long01'], ['刘海', 'short02'], ['偏分', 'short02'], ['背头', 'short02'], ['短发', 'short02']];
  var REAL_BROW = [['浓', 'eyebrow005'], ['细', 'eyebrow006'], ['柳叶', 'eyebrow001'], ['剑', 'eyebrow002'], ['一字', 'eyebrow004'], ['八字', 'eyebrow011'], ['弯', 'eyebrow012'], ['断', 'eyebrow008']];
  var REAL_CLOTH_DEF = { male_casualsuit01: 0x35639e, male_casualsuit02: 0x6b86ab, male_casualsuit03: 0x56647a, male_casualsuit04: 0x3e6ea8, male_casualsuit05: 0x2c3442, male_casualsuit06: 0xd9dee6, male_elegantsuit01: 0x1d222c, male_worksuit01: 0x2f5f9e, female_casualsuit01: 0x3a5f9e, female_casualsuit02: 0x3c6aa6, female_elegantsuit01: 0x5a3a4a, female_sportsuit01: 0x3a6ea8 };
  var REAL_HAIRCOL = { '黑色': 0x17130f, '棕色': 0x3a2416, '黄色': 0xb0823a, '白色': 0xdedede, '花白': 0xa8a8ac, '红色': 0x7a2f24, '蓝色': 0x2f3f77, '绿色': 0x2f5a44, '紫色': 0x50336a, '灰色': 0x8a8a8e, '染发': 0x6a3a5a };
  function realHairColor(v) { return REAL_HAIRCOL[S(v)] || 0x1a1512; }
  function pickFromTable(tbl, text, def) {
    var t = S(text);
    for (var i = 0; i < tbl.length; i++) if (has(t, tbl[i][0])) return tbl[i][1];
    return def;
  }
  function realClothPick(f, female) {
    var stl = [f.clothing_style, f.clothing_outer, f.clothing_top, f.clothing].join(' ');
    if (female) {
      if (has(stl, '西装') || has(stl, '礼服') || has(stl, '大衣') || has(stl, '风衣') || has(stl, '外套') || has(stl, '夹克')) return 'female_elegantsuit01';
      if (has(stl, '运动') || has(stl, '卫衣') || has(stl, '冲锋')) return 'female_sportsuit01';
      if (has(stl, '衬衫') || has(stl, '衬衣') || has(stl, 'T恤') || has(stl, '毛衣')) return 'female_casualsuit02';
      return 'female_casualsuit01';
    }
    if (has(stl, '西装') || has(stl, '礼服')) return 'male_elegantsuit01';
    if (has(stl, '制服') || has(stl, '工装') || has(stl, '背带')) return 'male_worksuit01';
    if (has(stl, '衬衫') || has(stl, '衬衣')) return 'male_casualsuit02';
    if (has(stl, '卫衣') || has(stl, '毛衣') || has(stl, 'T恤')) return has(stl, 'T恤') ? 'male_casualsuit01' : 'male_casualsuit06';
    if (has(stl, '夹克') || has(stl, '皮') || has(stl, '风衣') || has(stl, '大衣') || has(stl, '外套') || has(stl, '冲锋')) return has(stl, '风衣') || has(stl, '大衣') ? 'male_casualsuit03' : 'male_casualsuit05';
    return 'male_casualsuit05';
  }
  function realSetMorph(weights) {
    var meshes = st.realMeshes || [];
    for (var i = 0; i < meshes.length; i++) {
      var m = meshes[i];
      if (!m.morphTargetDictionary || !m.morphTargetInfluences) continue;
      for (var k in weights) if (Object.prototype.hasOwnProperty.call(weights, k)) {
        var ix = m.morphTargetDictionary[k];
        if (ix !== undefined) m.morphTargetInfluences[ix] = weights[k];
      }
    }
  }
  function realResetMorphTargets(names) {
    var meshes = st.realMeshes || [];
    for (var i = 0; i < meshes.length; i++) {
      var m = meshes[i];
      if (!m.morphTargetDictionary || !m.morphTargetInfluences) continue;
      for (var j = 0; j < names.length; j++) { var ix = m.morphTargetDictionary[names[j]]; if (ix !== undefined) m.morphTargetInfluences[ix] = 0; }
    }
  }
  function realShow(prefix, name) {
    var keys = Object.keys(st.realParts || {});
    for (var i = 0; i < keys.length; i++) {
      if (keys[i].indexOf(prefix) === 0) st.realParts[keys[i]].visible = (keys[i] === name);
    }
    if (name && st.realParts[name]) st.realParts[name].visible = true;
  }
  function applyFeatures(f) {
    if (st.real) applyFeaturesReal(f);
    else applyFeaturesLegacy(f);
  }
  function applyFeaturesReal(f) {
    if (!st.loaded) { st.pending = f; return; }
    f = f || {};
    var T = G.THREE, tune = st.tune || {};
    clearDyn();
    var female = has(f.gender, '女');
    /* ---- 1) 性别/年龄/表情：真实形变目标 ---- */
    var age = S(f.age_range), youngW = 0.85, oldW = 0.15;
    if (has(age, '10-20') || has(age, '20-30')) { youngW = 1; oldW = 0; }
    else if (has(age, '30-40')) { youngW = 0.75; oldW = 0.25; }
    else if (has(age, '40-50')) { youngW = 0.45; oldW = 0.55; }
    else if (has(age, '50-60')) { youngW = 0.22; oldW = 0.78; }
    else if (has(age, '60')) { youngW = 0; oldW = 1; }
    realResetMorphTargets(REAL_DEMO.concat(REAL_EXPRS));
    realSetMorph({ male_young: female ? 0 : youngW, male_old: female ? 0 : oldW, female_young: female ? youngW : 0, female_old: female ? oldW : 0 });
    var ex = S(f.expression), exKey = '';
    var exKeys = Object.keys(REAL_EXPR);
    for (var ei = 0; ei < exKeys.length; ei++) if (has(ex, exKeys[ei])) { exKey = REAL_EXPR[exKeys[ei]]; break; }
    if (exKey) realSetMorph((function () { var o = {}; o[exKey] = 1.0; if (exKey === 'angry') { o['eyebrows-left-down'] = 0; } return o; })());
    /* ---- 2) 头脸比例（脸宽/脸长/脸型/体型） ---- */
    var sx = (tune.faceW != null && isFinite(tune.faceW) ? Number(tune.faceW) : 1), sy = (tune.faceH != null && isFinite(tune.faceH) ? Number(tune.faceH) : 1), sz = 1;
    var fs = S(f.face_shape);
    if (has(fs, '方')) sx *= 1.035; else if (has(fs, '瓜子') || has(fs, '心')) sx *= 0.96; else if (has(fs, '长')) { sx *= 0.965; sy *= 1.035; } else if (has(fs, '圆')) { sx *= 1.025; sy *= 0.985; sz *= 1.015; }
    if (has(f.build, '胖') || has(f.build, '壮') || has(f.build, '健壮')) { sx *= 1.03; sz *= 1.04; } else if (has(f.build, '瘦')) { sx *= 0.97; sz *= 0.96; }
    if (st.root) { st.root.scale.set(sx, sy, sz); st.root.position.set(0, 0, 0); }
    /* 眼睛世界坐标（按当前形变后的真实眼球网格几何中心计算） */
    var eyeL = st.eyeL ? st.eyeL.clone() : new T.Vector3(-0.15, -0.02, 0.37);
    var eyeR = st.eyeR ? st.eyeR.clone() : new T.Vector3(0.15, -0.02, 0.37);
    var headTopM = 0.6;
    try {
      var em = st.realParts.eyes;
      if (em && em.geometry && em.geometry.attributes && em.geometry.attributes.position) {
        var ep = em.geometry.attributes.position, emp = em.geometry.morphAttributes.position || [], einf = em.morphTargetInfluences || [];
        var bL = { minx: 9, maxx: -9, miny: 9, maxy: -9, minz: 9, maxz: -9 }, bR = { minx: 9, maxx: -9, miny: 9, maxy: -9, minz: 9, maxz: -9 };
        for (var vi = 0; vi < ep.count; vi++) {
          var vx = ep.getX(vi), vy = ep.getY(vi), vz = ep.getZ(vi);
          for (var mt = 0; mt < emp.length; mt++) { var mw = einf[mt] || 0; if (mw) { vx += emp[mt].getX(vi) * mw; vy += emp[mt].getY(vi) * mw; vz += emp[mt].getZ(vi) * mw; } }
          var bb = vx < 0 ? bL : bR;
          if (vx < bb.minx) bb.minx = vx; if (vx > bb.maxx) bb.maxx = vx; if (vy < bb.miny) bb.miny = vy; if (vy > bb.maxy) bb.maxy = vy; if (vz < bb.minz) bb.minz = vz; if (vz > bb.maxz) bb.maxz = vz;
        }
        if (bL.maxx > bL.minx) { eyeL.set((bL.minx + bL.maxx) / 2, (bL.miny + bL.maxy) / 2, (bL.minz + bL.maxz) / 2); }
        if (bR.maxx > bR.minx) { eyeR.set((bR.minx + bR.maxx) / 2, (bR.miny + bR.maxy) / 2, (bR.minz + bR.maxz) / 2); }
      }
      var bm = st.realParts.body;
      if (bm && bm.geometry && bm.geometry.attributes && bm.geometry.attributes.position) {
        var bp = bm.geometry.attributes.position, bmp = bm.geometry.morphAttributes.position || [], binf = bm.morphTargetInfluences || [];
        var topY0 = -9;
        for (var bvi = 0; bvi < bp.count; bvi++) {
          var by = bp.getY(bvi);
          for (var bmt = 0; bmt < bmp.length; bmt++) { var bw = binf[bmt] || 0; if (bw) by += bmp[bmt].getY(bvi) * bw; }
          if (by > topY0) topY0 = by;
        }
        if (topY0 > -1) headTopM = topY0;
      }
    } catch (eMorphEye) {}
    eyeL.set(eyeL.x * sx, eyeL.y * sy, eyeL.z * sz); eyeR.set(eyeR.x * sx, eyeR.y * sy, eyeR.z * sz);
    var eyeMid = new T.Vector3().addVectors(eyeL, eyeR).multiplyScalar(0.5);
    var eyeSpan = Math.abs(eyeR.x - eyeL.x) || 0.28;
    st.eyeMidY = eyeMid.y * sy; st.eyeMidZ = eyeMid.z * sz;
    /* ---- 3) 皮肤（真实照片皮肤贴图 + 法线 + 次级表面散射近似） ---- */
    var ageCode = youngW > 0.85 ? 'y' : (oldW > 0.62 ? 'o' : 'm');
    var skinCode = ageCode + (female ? '_female' : '_male');
    if (st.mats.skin) {
      if (st.skinCode !== skinCode) {
        st.skinCode = skinCode;
        st.mats.skin.map = realTex('skin_' + skinCode + '.jpg', true);
        st.mats.skin.normalMap = realTex('skin_' + skinCode + '_n.jpg', false);
        st.mats.skin.needsUpdate = true;
      }
      var sk = S(f.skin_tone);
      if (has(sk, '黝黑')) st.mats.skin.color.setRGB(0.74, 0.62, 0.5);
      else if (has(sk, '偏黑')) st.mats.skin.color.setRGB(0.86, 0.77, 0.68);
      else if (has(sk, '偏白')) st.mats.skin.color.setRGB(1.02, 1.0, 0.98);
      else if (has(sk, '白皙')) st.mats.skin.color.setRGB(1.06, 1.03, 1.0);
      else if (has(sk, '红润')) st.mats.skin.color.setRGB(1.04, 0.94, 0.9);
      else st.mats.skin.color.setRGB(0.92, 0.87, 0.81);
      st.mats.skin.roughness = has(sk, '黝黑') ? 0.5 : (oldW > 0.6 ? 0.62 : 0.54);
      st.mats.skin.needsUpdate = true;
    }
    /* ---- 4) 眼睛 / 牙齿 / 眉毛 / 睫毛 ---- */
    var eyec = S(f.eye_color);
    var eyeFile = has(eyec, '蓝') ? 'eye_blue.jpg' : (has(eyec, '灰') ? 'eye_grey.jpg' : (has(eyec, '其他') || has(eyec, '绿') ? 'eye_green.jpg' : 'eye_brown.jpg'));
    if (st.mats.eyes && st.eyeFile !== eyeFile) { st.eyeFile = eyeFile; st.mats.eyes.map = realTex(eyeFile, true); st.mats.eyes.needsUpdate = true; }
    if (st.realParts.eyes) st.realParts.eyes.visible = true;
    if (st.realParts.teeth) st.realParts.teeth.visible = S(f.expression) && (has(f.expression, '笑') || has(f.expression, '惊') || has(f.expression, '恐') || has(f.expression, '慌') || has(f.expression, '怒'));
    var browName = null;
    var bs = S(f.eyebrows);
    if (bs && bs !== '无') { var bkey = pickFromTable(REAL_BROW, bs, 'eyebrow004'); browName = 'brow_' + bkey; }
    if (!browName && !female) browName = 'brow_eyebrow004';
    if (!browName && female) browName = 'brow_eyebrow001';
    realShow('brow_', browName);
    if (browName && st.realMats[browName]) {
      var bMat = st.realMats[browName];
      if (!bMat.map) { bMat.map = realTex('brow_' + browName.slice(5) + '.png', true); bMat.needsUpdate = true; }
      bMat.color.setHex(has(f.gender, '女') ? 0x2a2019 : 0x221914);
    }
    realShow('lash_', null);
    /* ---- 5) 头发（真实发片模型 + 真实发丝贴图，按发色着色） ---- */
    var hs = S(f.hair_style);
    var hairAsset = hs ? pickFromTable(REAL_HAIR, hs, 'short02') : '';
    if (!hs && !female) hairAsset = 'short02';
    if (hs === '光头' || has(hs, '光头') || has(hs, '地中海')) hairAsset = '';
    realShow('hair_', hairAsset ? ('hair_' + hairAsset) : null);
    var hairHex = realHairColor(f.hair_color);
    if (hairAsset && st.realMats['hair_' + hairAsset]) {
      var hMat = st.realMats['hair_' + hairAsset];
      if (!hMat.map) { hMat.map = realTex('hair_' + hairAsset + '.png', true); hMat.needsUpdate = true; }
      hMat.color.setHex(hairHex);
      var hc = S(f.hair_color);
      if (has(hc, '白色')) hMat.color.setRGB(1.35, 1.35, 1.35);
      else if (has(hc, '黄色')) hMat.color.setRGB(0.92, 0.68, 0.3);
      else if (has(hc, '红色')) hMat.color.setRGB(0.7, 0.2, 0.16);
      else if (has(hc, '蓝色')) hMat.color.setRGB(0.22, 0.32, 0.62);
      else if (has(hc, '绿色')) hMat.color.setRGB(0.22, 0.42, 0.32);
      else if (has(hc, '紫色')) hMat.color.setRGB(0.38, 0.25, 0.52);
      else if (has(hc, '棕色')) hMat.color.setRGB(0.42, 0.28, 0.18);
      hMat.needsUpdate = true;
    }
    /* ---- 6) 衣着（真实服装模型 + 布料法线贴图 + 按衣着颜色着色） ---- */
    var clothAsset = realClothPick(f, female);
    realShow('cloth_', 'cloth_' + clothAsset);
    if (st.realMats['cloth_' + clothAsset]) {
      var cMat = st.realMats['cloth_' + clothAsset];
      if (st.clothAsset !== clothAsset) {
        st.clothAsset = clothAsset;
        cMat.map = realTex('cloth_' + clothAsset + '.jpg', true);
        cMat.normalMap = realTex('cloth_' + clothAsset + '_n.jpg', false);
        cMat.needsUpdate = true;
      }
      var cText = [f.clothing_top, f.clothing_outer, f.clothing_style, f.clothing].join(' ');
      var cHex = col(cText, 0);
      if (!cHex) cHex = REAL_CLOTH_DEF[clothAsset] || 0x2c3442;
      cMat.color.setHex(cHex);
      if (has(cText, '白色') || has(cText, '浅色')) cMat.color.multiplyScalar(1.15);
      cMat.needsUpdate = true;
    }
    /* ---- 7) 头部坐标（供配饰贴合，按形变后的真实头顶/眼部计算） ---- */
    var topY = headTopM * sy, hR = 0.46 * sx;

        /* ---- 7) 胡须 / 唇须（Raycaster 贴合真实脸部表面取样 + 实例化短毛） ---- */
    var beard = S(f.beard), must = S(f.mustache);
    (function () {
      if (!st.face) return;
      var ray = new T.Raycaster(); var specs = [];
      function surfHit(x, y) {
        ray.set(new T.Vector3(x, y, 2), new T.Vector3(0, 0, -1));
        var hh = ray.intersectObject(st.face, false);
        return hh.length ? hh[0] : null;
      }
      function sample(x0, x1, y0, y1, n, len, seed) {
        var rnd = rand(seed || 77);
        for (var i = 0; i < n; i++) {
          var x = x0 + (x1 - x0) * rnd(), y = y0 + (y1 - y0) * rnd();
          var h = surfHit(x, y); if (!h) continue;
          var nv = h.face ? h.face.normal.clone().transformDirection(st.face.matrixWorld) : new T.Vector3(0, 0, 1);
          specs.push({ p: h.point, n: nv, l: len * (0.65 + rnd() * 0.55) });
        }
      }
      var ey = eyeMid.y;
      if (has(beard, '络腮') || has(beard, '全须')) sample(-hR * 0.62, hR * 0.62, ey - 0.64, ey - 0.30, 1600, 0.018, 11);
      else if (has(beard, '胡茬') || has(beard, '青皮')) sample(-hR * 0.55, hR * 0.55, ey - 0.62, ey - 0.30, 950, 0.007, 21);
      else if (has(beard, '山羊') || has(beard, '下巴短须')) sample(-0.06, 0.06, ey - 0.66, ey - 0.48, 360, has(beard, '山羊') ? 0.04 : 0.014, 31);
      if (has(must, '短须') || has(must, '八字胡') || has(must, '一字胡') || has(must, '浓密') || has(beard, '八字胡') || has(beard, '全须')) sample(-0.095, 0.095, ey - 0.37, ey - 0.31, has(must, '浓密') ? 420 : 240, has(must, '八字胡') ? 0.024 : 0.011, 41);
      if (!specs.length) return;
      var hcHex = hairCol(f.hair_color);
      var bMat = new T.MeshStandardMaterial({ color: new T.Color(hcHex).multiplyScalar(0.55), roughness: 0.85, metalness: 0.0, envMapIntensity: 0.1 });
      var geo = new T.ConeGeometry(0.0017, 1, 5); geo.translate(0, 0.5, 0);
      var inst = new T.InstancedMesh(geo, bMat, specs.length);
      var m4 = new T.Matrix4(), q = new T.Quaternion(), up = new T.Vector3(0, 1, 0), pos = new T.Vector3(), sc = new T.Vector3();
      for (var si2 = 0; si2 < specs.length; si2++) {
        var s2 = specs[si2];
        q.setFromUnitVectors(up, s2.n.clone().normalize());
        pos.copy(s2.p).addScaledVector(s2.n, 0.0015); sc.set(1, s2.l, 1);
        m4.compose(pos, q, sc); inst.setMatrixAt(si2, m4);
      }
      st.dyn.add(inst);
    })();

    /* ---- 8) 眼镜（椭圆镜框 Tube + 物理镜片反光 + 镜腿） ---- */
    var gl = S(f.glasses);
    if (gl && gl !== '无') {
      var gxL = eyeL.x, gxR = eyeR.x, gy = eyeMid.y, gz = eyeMid.z + 0.085;
      var lensRx = Math.max(0.105, eyeSpan * 0.42 + 0.022), lensRy = 0.058;
      var frameHex = has(gl, '黑框') ? 0x141519 : (has(gl, '金属框') ? 0xc3c8d2 : (has(gl, '无框') ? 0xd7dbe2 : 0x23262c));
      var metal = has(gl, '金属框');
      var fMat = new T.MeshPhysicalMaterial({ color: frameHex, roughness: metal ? 0.22 : 0.34, metalness: metal ? 0.92 : 0.04, clearcoat: metal ? 0.5 : 0.28, clearcoatRoughness: 0.18, envMapIntensity: metal ? 1.0 : 0.45 });
      var tubeR = has(gl, '黑框') ? 0.0085 : (has(gl, '无框') ? 0.003 : 0.0058);
      var lensMat;
      if (has(gl, '墨镜')) lensMat = new T.MeshPhysicalMaterial({ color: 0x0b0e13, roughness: 0.04, metalness: 0.2, clearcoat: 1, transparent: true, opacity: 0.86, envMapIntensity: 1.6 });
      else lensMat = new T.MeshPhysicalMaterial({ color: 0xe2ecf7, roughness: 0.035, metalness: 0, clearcoat: 1, clearcoatRoughness: 0.02, transparent: true, opacity: has(gl, '老花') ? 0.2 : 0.11, envMapIntensity: 1.5, side: T.DoubleSide });
      function makeRim(ex) {
        var pts = [];
        for (var ai = 0; ai < 32; ai++) {
          var a = ai / 32 * Math.PI * 2;
          pts.push(new T.Vector3(ex + Math.cos(a) * lensRx, gy + Math.sin(a) * lensRy, gz + Math.sin(a * 1.0) * 0.004));
        }
        var curve = new T.CatmullRomCurve3(pts, true);
        var rm = new T.Mesh(new T.TubeGeometry(curve, 56, tubeR, 8, true), fMat);
        rm.castShadow = true; st.dyn.add(rm);
        var lens = mesh(new T.CircleGeometry(1, 40), lensMat, ex, gy, gz - 0.001);
        lens.scale.set(lensRx, lensRy, 1); lens.castShadow = false;
      }
      makeRim(gxL); makeRim(gxR);
      /* 鼻梁 */
      var innerL = gxL + lensRx, innerR = gxR - lensRx, gap = Math.max(0.004, innerR - innerL);
      mesh(new T.CylinderGeometry(tubeR, tubeR, gap + 0.006, 8), fMat, (innerL + innerR) / 2, gy + lensRy * 0.28, gz).rotation.z = Math.PI / 2;
      /* 镜腿（外缘 → 耳上） */
      function arm(x1, y1, z1, x2, y2, z2) {
        var dir = new T.Vector3(x2 - x1, y2 - y1, z2 - z1); var len = dir.length();
        var m = new T.Mesh(new T.CylinderGeometry(tubeR * 0.82, tubeR * 0.82, len, 8), fMat);
        m.position.set((x1 + x2) / 2, (y1 + y2) / 2, (z1 + z2) / 2);
        m.quaternion.setFromUnitVectors(new T.Vector3(0, 1, 0), dir.clone().normalize());
        m.castShadow = true; st.dyn.add(m);
      }
      arm(gxL - lensRx, gy + 0.012, gz, -hR * 1.02, gy + 0.012, -0.02);
      arm(gxR + lensRx, gy + 0.012, gz, hR * 1.02, gy + 0.012, -0.02);
    }

    /* ---- 9) 帽子 ---- */
    var hat = S(f.hat);
    if (hat && hat !== '无') {
      var hCol = has(hat, '安全') ? 0xf2b705 : (has(hat, '毛线') ? 0x6c3f42 : (has(hat, '渔夫') ? 0x566447 : (has(hat, '礼帽') ? 0x1d2026 : (has(hat, '棒球') ? 0x2f4a7a : (has(hat, '头巾') ? 0x2f5b57 : 0x2a303b)))));
      var hMat = new T.MeshPhysicalMaterial({ color: hCol, roughness: has(hat, '安全') ? 0.25 : 0.75, metalness: has(hat, '安全') ? 0.05 : 0, clearcoat: has(hat, '安全') ? 0.8 : 0.05, envMapIntensity: 0.7, side: T.DoubleSide });
      var domeR = hR * 1.04;
      if (has(hat, '鸭舌') || has(hat, '棒球')) {
        mesh(new T.SphereGeometry(domeR, 36, 20, 0, Math.PI * 2, 0, Math.PI * 0.5), hMat, 0, topY - 0.13, -0.02).scale.set(1.0, 0.82, 1.08);
        var brimMat = new T.MeshPhysicalMaterial({ color: hCol, roughness: 0.7, side: T.DoubleSide });
        var brim = mesh(new T.CylinderGeometry(domeR * 0.98, domeR * 0.98, 0.018, 32, 1, false, Math.PI * 1.05, Math.PI * 0.9), brimMat, 0, topY - 0.145, 0.13);
        brim.rotation.x = -0.12; brim.scale.set(1.0, 1, 1.25);
      } else if (has(hat, '毛线')) {
        mesh(new T.SphereGeometry(domeR * 1.02, 36, 20, 0, Math.PI * 2, 0, Math.PI * 0.58), hMat, 0, topY - 0.17, -0.02).scale.set(1.0, 0.95, 1.06);
        mesh(new T.TorusGeometry(domeR * 0.88, 0.055, 12, 40), hMat, 0, topY - 0.19, -0.02, Math.PI / 2, 0, 0).scale.set(1.0, 1.06, 1.0);
      } else if (has(hat, '安全')) {
        mesh(new T.SphereGeometry(domeR * 1.06, 36, 20, 0, Math.PI * 2, 0, Math.PI * 0.56), hMat, 0, topY - 0.12, -0.02).scale.set(1.0, 0.86, 1.08);
        mesh(new T.TorusGeometry(domeR * 1.04, 0.035, 10, 40), hMat, 0, topY - 0.13, 0.02, Math.PI / 2, 0, 0).scale.set(1.0, 1.35, 1.0);
        mesh(new T.BoxGeometry(0.09, 0.03, domeR * 1.9), hMat, 0, topY + 0.035, -0.02, 0.08, 0, 0);
      } else if (has(hat, '礼帽')) {
        mesh(new T.CylinderGeometry(domeR * 0.78, domeR * 0.86, 0.28, 32), hMat, 0, topY + 0.02, -0.02);
        mesh(new T.CylinderGeometry(domeR * 1.06, domeR * 1.12, 0.025, 40), hMat, 0, topY - 0.13, -0.02);
        mesh(new T.CylinderGeometry(domeR * 0.87, domeR * 0.87, 0.05, 32), new T.MeshPhysicalMaterial({ color: 0x0c0d10, roughness: 0.5 }), 0, topY - 0.09, -0.02);
      } else if (has(hat, '渔夫')) {
        mesh(new T.SphereGeometry(domeR * 0.98, 32, 18, 0, Math.PI * 2, 0, Math.PI * 0.5), hMat, 0, topY - 0.14, -0.02).scale.set(1.0, 0.78, 1.05);
        mesh(new T.CylinderGeometry(domeR * 0.99, domeR * 1.34, 0.03, 36, 1, true), hMat, 0, topY - 0.16, -0.02);
      } else if (has(hat, '头盔')) {
        var hm = new T.MeshPhysicalMaterial({ color: 0x30343c, roughness: 0.3, metalness: 0.3, clearcoat: 0.8, envMapIntensity: 1.0, side: T.DoubleSide });
        mesh(new T.SphereGeometry(domeR * 1.04, 36, 22, 0, Math.PI * 2, 0, Math.PI * 0.62), hm, 0, topY - 0.16, -0.02).scale.set(1.0, 0.95, 1.1);
        var visor = mesh(new T.SphereGeometry(domeR * 1.0, 28, 16, Math.PI * 1.18, Math.PI * 0.64, Math.PI * 0.34, Math.PI * 0.26), new T.MeshPhysicalMaterial({ color: 0x1a2a3a, roughness: 0.05, metalness: 0.1, clearcoat: 1, transparent: true, opacity: 0.55, envMapIntensity: 1.8, side: T.DoubleSide }), 0, topY - 0.1, 0.03);
      } else if (has(hat, '头巾')) {
        mesh(new T.SphereGeometry(domeR * 1.0, 32, 18, 0, Math.PI * 2, 0, Math.PI * 0.42), hMat, 0, topY - 0.1, -0.02).scale.set(1.0, 0.82, 1.06);
      } else {
        mesh(new T.SphereGeometry(domeR, 32, 18, 0, Math.PI * 2, 0, Math.PI * 0.48), hMat, 0, topY - 0.13, -0.02).scale.set(1.0, 0.8, 1.06);
      }
    }

    /* ---- 10) 口罩 / 围巾 ---- */
    var mk = S(f.mask);
    if (has(mk, '口罩') || has(mk, '面罩') || has(mk, '头套')) {
      var mCol = has(mk, '医用') ? 0xa9c6dd : (has(mk, 'N95') ? 0xf1f3f5 : (has(mk, '面罩') || has(mk, '头套') ? 0x22262c : 0xf4f6f8));
      var mMat = new T.MeshPhysicalMaterial({ color: mCol, roughness: 0.78, metalness: 0.0, side: T.DoubleSide });
      var maskMesh = mesh(new T.CylinderGeometry(hR * 0.93, hR * 0.88, 0.31, 36, 1, true, Math.PI * 0.82, Math.PI * 0.72), mMat, 0, eyeMid.y - 0.36, 0.045);
      maskMesh.scale.set(1.0, 1, 0.82);
      var strapMat = new T.MeshStandardMaterial({ color: 0xdddddd, roughness: 0.7 });
      [-1, 1].forEach(function (sd) {
        mesh(new T.TorusGeometry(hR * 0.98, 0.006, 6, 28, Math.PI * 0.62), strapMat, 0, eyeMid.y - 0.2, -0.02, 0, sd > 0 ? 0 : Math.PI, Math.PI * 0.5).rotation.z = sd > 0 ? 0.1 : -0.1;
      });
    } else if (has(mk, '围巾')) {
      var scMat = new T.MeshPhysicalMaterial({ color: 0x7a3a36, roughness: 0.9, sheen: 0.5, sheenColor: new T.Color(0xffcccc) });
      mesh(new T.TorusGeometry(hR * 0.78, 0.055, 12, 32), scMat, 0, eyeMid.y - 0.62, 0.0, Math.PI / 2, 0, 0).scale.set(1.05, 0.85, 1.0);
    }

    /* ---- 11) 疤痕 / 痣 / 胎记 / 纹身（射线贴合脸部表面） ---- */
    var sm = S(f.scar_mark);
    if (sm && sm !== '无' && st.face) {
      var rayS = new T.Raycaster();
      function surfS(x, y) {
        rayS.set(new T.Vector3(x, y, 2), new T.Vector3(0, 0, -1));
        var hh = rayS.intersectObject(st.face, false);
        return hh.length ? hh[0].point : null;
      }
      var eyS = eyeMid.y, sideX = has(f.gender, '女') ? -1 : 1;
      if (has(sm, '疤')) {
        var p1 = surfS(sideX * hR * 0.38, eyS - 0.11), p2 = surfS(sideX * hR * 0.46, eyS - 0.18), p3 = surfS(sideX * hR * 0.50, eyS - 0.24);
        if (p1 && p2 && p3) {
          p1.z += 0.003; p2.z += 0.003; p3.z += 0.003;
          var scarMat = new T.MeshStandardMaterial({ color: 0xb15b56, roughness: 0.5 });
          var scCurve = new T.CatmullRomCurve3([p1, p2, p3]);
          st.dyn.add(new T.Mesh(new T.TubeGeometry(scCurve, 10, 0.0045, 6, false), scarMat));
        }
      }
      if (has(sm, '痣')) {
        var pm = surfS(sideX * hR * 0.42, eyS + 0.045);
        if (pm) mesh(new T.SphereGeometry(0.009, 10, 8), new T.MeshStandardMaterial({ color: 0x2a1f18, roughness: 0.7 }), pm.x, pm.y, pm.z + 0.002).scale.set(1, 1, 0.5);
      }
      if (has(sm, '胎记')) {
        var pt = surfS(sideX * hR * 0.46, eyS + 0.07);
        if (pt) mesh(new T.SphereGeometry(0.028, 12, 10), new T.MeshStandardMaterial({ color: 0x8f5a55, roughness: 0.8, transparent: true, opacity: 0.55 }), pt.x, pt.y, pt.z + 0.001).scale.set(1, 0.7, 0.25);
      }
      if (has(sm, '纹身')) mesh(new T.TorusGeometry(0.035, 0.006, 6, 20), new T.MeshStandardMaterial({ color: 0x2f4a66, roughness: 0.6 }), hR * 0.62, -0.52, 0.16).rotation.y = 1.0;
    }

    if (st.renderer) st.renderer.render(st.scene, st.cam);

    if (st.renderer) st.renderer.render(st.scene, st.cam);
  }

/* ================= 车辆 / 物证 / 现场 3D 建模 ================= */
  function clearAlt() {
    if (!st.alt) return;
    while (st.alt.children.length) {
      var c = st.alt.children.pop();
      c.traverse && c.traverse(function (o) { if (o.geometry && o.geometry.dispose) o.geometry.dispose(); if (o.material && o.material.dispose) o.material.dispose(); });
    }
  }
  function P3(hex, rough, metal, clear) {
    var T = G.THREE;
    return new T.MeshPhysicalMaterial({ color: hex, roughness: rough == null ? 0.5 : rough, metalness: metal == null ? 0 : metal, clearcoat: clear == null ? 0.3 : clear, clearcoatRoughness: 0.25, envMapIntensity: 0.8 });
  }
  function addM(group, geo, mat, x, y, z, rx, ry, rz, sx, sy, sz) {
    var T = G.THREE; var m = new T.Mesh(geo, mat);
    m.position.set(x || 0, y || 0, z || 0);
    m.rotation.set(rx || 0, ry || 0, rz || 0);
    if (sx != null || sy != null || sz != null) m.scale.set(sx == null ? 1 : sx, sy == null ? 1 : sy, sz == null ? 1 : sz);
    m.castShadow = true; group.add(m); return m;
  }
  function extrudeProfile(pts, width) {
    var T = G.THREE; var sh = new T.Shape();
    sh.moveTo(pts[0][0], pts[0][1]);
    for (var i = 1; i < pts.length; i++) sh.lineTo(pts[i][0], pts[i][1]);
    sh.closePath();
    var g = new T.ExtrudeGeometry(sh, { depth: width || 0.9, bevelEnabled: true, bevelThickness: 0.05, bevelSize: 0.05, bevelSegments: 2, curveSegments: 8 });
    g.translate(0, 0, -(width || 0.9) / 2);
    return g;
  }
  function buildVehicleAlt(f) {
    var T = G.THREE; var g = new T.Group();
    var vt = S(f.vehicle_type) || '轿车';
    var hex = col(f.color, 0xb23a3a), sec = col(f.color2, 0);
    var paint = P3(hex, 0.22, 0.55, 0.95); paint.envMapIntensity = 1.1;
    var glassMat = new T.MeshPhysicalMaterial({ color: has(f.windows, '深') || has(f.windows, '贴') ? 0x141b27 : 0x8fb2d6, roughness: 0.05, metalness: 0.2, clearcoat: 1, transparent: true, opacity: 0.78, envMapIntensity: 1.4 });
    var tire = new T.MeshStandardMaterial({ color: 0x141518, roughness: 0.85 });
    var hub = new T.MeshStandardMaterial({ color: 0xb8bcc4, roughness: 0.3, metalness: 0.8 });
    var W = 0.92;
    function wheelAt(x, z) {
      var w = addM(g, new T.CylinderGeometry(0.3, 0.3, 0.2, 24), tire, x, 0.3, z, Math.PI / 2, 0, 0);
      addM(g, new T.CylinderGeometry(0.16, 0.16, 0.21, 16), hub, x, 0.3, z, Math.PI / 2, 0, 0);
      return w;
    }
    function body(pts) { return addM(g, extrudeProfile(pts, W), paint, 0, 0, 0); }
    function sideGlass(x, y, z, w, h) { addM(g, new T.BoxGeometry(w, h, 0.02), glassMat, x, y, z, 0, 0, 0); }
    if (has(vt, '摩托')) {
      wheelAt(-0.62, 0); wheelAt(0.62, 0);
      addM(g, new T.BoxGeometry(0.95, 0.16, 0.26), paint, 0, 0.52, 0);
      addM(g, new T.SphereGeometry(0.22, 18, 12), paint, 0.25, 0.62, 0);
      addM(g, new T.BoxGeometry(0.42, 0.07, 0.24), new T.MeshStandardMaterial({ color: 0x1a1b1f, roughness: 0.8 }), -0.2, 0.68, 0);
      addM(g, new T.CylinderGeometry(0.025, 0.025, 0.62, 8), hub, 0.62, 0.78, 0, 0.5, 0, 0);
      addM(g, new T.CylinderGeometry(0.02, 0.02, 0.5, 8), hub, 0.5, 1.0, 0, 0, 0, Math.PI / 2);
    } else if (has(vt, '自行车') || has(vt, '电动')) {
      var wm = new T.MeshStandardMaterial({ color: 0x1b1c1f, roughness: 0.8 });
      [-0.62, 0.62].forEach(function (wx) { addM(g, new T.TorusGeometry(0.3, 0.035, 10, 30), wm, wx, 0.32, 0); });
      var frameMat = has(vt, '电动') ? paint : P3(hex, 0.35, 0.6, 0.6);
      addM(g, new T.BoxGeometry(1.06, 0.055, 0.06), frameMat, 0, 0.58, 0, 0, 0, 0.12);
      addM(g, new T.BoxGeometry(0.055, 0.5, 0.06), frameMat, -0.12, 0.45, 0, 0, 0, 0.3);
      addM(g, new T.BoxGeometry(0.055, 0.55, 0.06), frameMat, 0.42, 0.56, 0, 0, 0, -0.2);
      addM(g, new T.CylinderGeometry(0.022, 0.022, 0.5, 8), hub, 0.6, 0.85, 0, 0, 0, Math.PI / 2);
      addM(g, new T.BoxGeometry(0.32, 0.06, 0.16), new T.MeshStandardMaterial({ color: 0x16171a, roughness: 0.8 }), -0.12, 0.82, 0);
      if (has(vt, '电动')) { addM(g, new T.BoxGeometry(0.42, 0.34, 0.34), paint, 0.05, 0.42, 0); addM(g, new T.BoxGeometry(0.3, 0.22, 0.28), new T.MeshStandardMaterial({ color: 0x2a2d33, roughness: 0.7 }), 0.62, 0.78, 0); }
    } else if (has(vt, '三轮')) {
      wheelAt(-0.95, 0); wheelAt(0.72, 0.36); wheelAt(0.72, -0.36);
      addM(g, new T.BoxGeometry(0.82, 0.72, 0.86), paint, -0.5, 0.62, 0);
      addM(g, new T.BoxGeometry(0.66, 0.3, 0.02), glassMat, -0.52, 0.78, 0.44);
      addM(g, new T.BoxGeometry(1.0, 0.44, 0.9), P3(sec || 0x6a6f78, 0.5, 0.3, 0.4), 0.55, 0.52, 0);
    } else if (has(vt, '货车') || has(vt, '卡车')) {
      wheelAt(-1.05, 0.46); wheelAt(-1.05, -0.46); wheelAt(0.95, 0.46); wheelAt(0.95, -0.46);
      addM(g, new T.BoxGeometry(1.05, 0.95, W), paint, 1.0, 0.85, 0);
      addM(g, new T.BoxGeometry(1.0, 0.34, 0.02), glassMat, 1.02, 1.08, W / 2 + 0.01);
      addM(g, new T.BoxGeometry(1.02, 0.34, 0.02), glassMat, 1.02, 1.08, -W / 2 - 0.01);
      addM(g, new T.BoxGeometry(2.0, 1.06, W + 0.04), P3(sec || 0xdde2e8, 0.55, 0.2, 0.35), -0.55, 1.0, 0);
    } else if (has(vt, '客车') || has(vt, '公交')) {
      wagonLike(0.9, 1.55, 3.1);
    } else if (has(vt, '面包') || has(vt, 'MPV')) {
      body([[-1.45, 0.28], [-1.42, 1.18], [0.85, 1.18], [1.3, 0.72], [1.48, 0.55], [1.48, 0.28]]);
      [-1.0, -0.35, 0.3, 0.85, 1.05].forEach(function (wx) { sideGlass(wx, 0.88, W / 2 + 0.01, 0.5, 0.36); sideGlass(wx, 0.88, -W / 2 - 0.01, 0.5, 0.36); });
      wheelAt(-0.92, 0.46); wheelAt(-0.92, -0.46); wheelAt(0.92, 0.46); wheelAt(0.92, -0.46);
      if (sec) addM(g, new T.BoxGeometry(2.9, 0.14, W + 0.03), P3(sec, 0.4, 0.4, 0.8), 0, 0.52, 0);
    } else if (has(vt, 'SUV')) {
      body([[-1.45, 0.3], [-1.4, 0.68], [-1.05, 1.16], [0.78, 1.16], [1.2, 0.76], [1.45, 0.66], [1.45, 0.3]]);
      sideGlass(-0.62, 0.9, W / 2 + 0.01, 0.56, 0.38); sideGlass(-0.62, 0.9, -W / 2 - 0.01, 0.56, 0.38);
      sideGlass(0.06, 0.9, W / 2 + 0.01, 0.56, 0.38); sideGlass(0.06, 0.9, -W / 2 - 0.01, 0.56, 0.38);
      sideGlass(0.7, 0.88, W / 2 + 0.01, 0.36, 0.34); sideGlass(0.7, 0.88, -W / 2 - 0.01, 0.36, 0.34);
      wheelAt(-0.95, 0.46); wheelAt(-0.95, -0.46); wheelAt(0.95, 0.46); wheelAt(0.95, -0.46);
      if (sec) addM(g, new T.BoxGeometry(2.9, 0.14, W + 0.03), P3(sec, 0.3, 0.5, 0.8), 0, 0.6, 0);
      if (S(f.cargo)) addM(g, new T.BoxGeometry(0.8, 0.24, 0.7), P3(0x8a6a3a, 0.8, 0, 0.1), -0.1, 1.3, 0);
    } else if (has(vt, '船')) {
      body([[-1.5, 0.35], [1.6, 0.35], [1.2, 0.1], [-1.2, 0.1]]);
      addM(g, new T.BoxGeometry(0.95, 0.42, 0.7), P3(sec || 0xdde2e8, 0.5, 0.1, 0.4), -0.15, 0.58, 0);
      sideGlass(-0.15, 0.65, 0.36, 0.7, 0.2);
      addM(g, new T.CylinderGeometry(0.025, 0.025, 0.9, 8), hub, 0.9, 0.9, 0);
    } else {
      body([[-1.48, 0.28], [-1.42, 0.62], [-0.78, 0.72], [-0.38, 1.08], [0.5, 1.08], [0.96, 0.72], [1.46, 0.6], [1.48, 0.28]]);
      sideGlass(-0.28, 0.86, W / 2 + 0.01, 0.62, 0.32); sideGlass(-0.28, 0.86, -W / 2 - 0.01, 0.62, 0.32);
      sideGlass(0.42, 0.84, W / 2 + 0.01, 0.48, 0.3); sideGlass(0.42, 0.84, -W / 2 - 0.01, 0.48, 0.3);
      wheelAt(-0.95, 0.46); wheelAt(-0.95, -0.46); wheelAt(0.95, 0.46); wheelAt(0.95, -0.46);
      if (sec) addM(g, new T.BoxGeometry(2.94, 0.14, W + 0.03), P3(sec, 0.28, 0.5, 0.85), 0, 0.56, 0);
    }
    function wagonLike(rad, height, len) {
      addM(g, new T.BoxGeometry(len, height - 0.25, W), paint, 0, 0.25 + (height - 0.25) / 2, 0);
      for (var wx = -1.1; wx <= 1.1; wx += 0.55) { sideGlass(wx, 0.25 + (height - 0.25) * 0.68, W / 2 + 0.01, 0.42, 0.36); sideGlass(wx, 0.25 + (height - 0.25) * 0.68, -W / 2 - 0.01, 0.42, 0.36); }
      wheelAt(-len * 0.32, 0.46); wheelAt(-len * 0.32, -0.46); wheelAt(len * 0.32, 0.46); wheelAt(len * 0.32, -0.46);
    }
    /* 车牌 / 车灯 / 文字标识 / 破损 / 改装 / 车顶灯牌 */
    addM(g, new T.BoxGeometry(0.04, 0.16, 0.4), P3(0x1f5fbf, 0.5, 0.2, 0.3), 1.49, 0.45, 0);
    addM(g, new T.BoxGeometry(0.04, 0.13, 0.28), new T.MeshStandardMaterial({ color: 0xfff2c0, emissive: 0xffe08a, emissiveIntensity: 0.9, roughness: 0.3 }), 1.49, 0.58, 0.28);
    addM(g, new T.BoxGeometry(0.04, 0.13, 0.28), new T.MeshStandardMaterial({ color: 0xfff2c0, emissive: 0xffe08a, emissiveIntensity: 0.9, roughness: 0.3 }), 1.49, 0.58, -0.28);
    addM(g, new T.BoxGeometry(0.04, 0.14, 0.24), new T.MeshStandardMaterial({ color: 0xd83a3a, emissive: 0x8a1f1f, emissiveIntensity: 0.6, roughness: 0.3 }), -1.49, 0.58, 0.3);
    addM(g, new T.BoxGeometry(0.04, 0.14, 0.24), new T.MeshStandardMaterial({ color: 0xd83a3a, emissive: 0x8a1f1f, emissiveIntensity: 0.6, roughness: 0.3 }), -1.49, 0.58, -0.3);
    if (has(f.roof_sign, '警灯')) { addM(g, new T.BoxGeometry(0.22, 0.1, 0.34), new T.MeshStandardMaterial({ color: 0xd83434, emissive: 0xd83434, emissiveIntensity: 0.9 }), 0, 1.24, 0.12); addM(g, new T.BoxGeometry(0.22, 0.1, 0.34), new T.MeshStandardMaterial({ color: 0x3452d8, emissive: 0x3452d8, emissiveIntensity: 0.9 }), 0, 1.24, -0.12); }
    if (has(f.roof_sign, '出租车') || has(f.roof_sign, '顶灯')) addM(g, new T.BoxGeometry(0.34, 0.1, 0.16), new T.MeshStandardMaterial({ color: 0xf2e14a, emissive: 0xf2e14a, emissiveIntensity: 0.6 }), 0, 1.24, 0);
    if (has(f.roof_sign, '行李架') || has(f.modification, '行李架') || has(f.modification, '尾翼')) { addM(g, new T.BoxGeometry(1.1, 0.04, 0.05), hub, 0, 1.24, 0.3); addM(g, new T.BoxGeometry(1.1, 0.04, 0.05), hub, 0, 1.24, -0.3); if (has(f.modification, '尾翼')) addM(g, new T.BoxGeometry(0.1, 0.05, W), paint, -1.4, 1.0, 0); }
    if (S(f.text_mark)) addM(g, new T.BoxGeometry(0.5, 0.12, 0.01), P3(0xffffff, 0.5, 0, 0.2), 0.2, 0.5, W / 2 + 0.013);
    if (S(f.cargo) && !has(vt, 'SUV')) addM(g, new T.BoxGeometry(0.7, 0.22, 0.6), P3(0x8a6a3a, 0.8, 0, 0.1), -0.4, 1.26, 0);
    if (S(f.damage) && !has(f.damage, '无') && !has(f.damage, '不明')) addM(g, new T.BoxGeometry(0.34, 0.03, 0.012), P3(0xd9d9d9, 0.4, 0.3, 0.4), 0.75, 0.72, W / 2 + 0.014, 0, 0, 0.5);
    addM(g, new T.PlaneGeometry(3.4, 1.7), new T.MeshStandardMaterial({ color: 0x000000, transparent: true, opacity: 0.28 }), 0, 0.005, 0, -Math.PI / 2, 0, 0);
    return g;
  }

  function buildEvidenceAlt(f) {
    var T = G.THREE; var g = new T.Group();
    var cat = S(f.category) || '物证';
    var hex = col(f.color, 0x3b4a63), sec = col(f.color2, 0);
    var matName = S(f.material);
    var rough = has(matName, '金属') ? 0.25 : (has(matName, '玻璃') ? 0.08 : (has(matName, '皮革') ? 0.5 : (has(matName, '纸质') || has(matName, '织物') || has(matName, '帆布') ? 0.85 : 0.55)));
    var metal = has(matName, '金属') ? 0.9 : (has(matName, '玻璃') ? 0.1 : 0.05);
    var clear = has(matName, '玻璃') ? 1 : (has(matName, '塑料') ? 0.6 : 0.15);
    var m = P3(hex, rough, metal, clear);
    var m2 = sec ? P3(sec, rough, metal, clear) : null;
    var dark = P3(0x1a1c20, 0.4, 0.2, 0.4), metalMat = P3(0xc6ccd6, 0.25, 0.9, 0.5);
    if (has(cat, '手机')) {
      addM(g, new T.BoxGeometry(0.46, 0.95, 0.045), P3(0x15171b, 0.3, 0.3, 0.5), 0, 0.48, 0, 0, 0, 0);
      addM(g, new T.BoxGeometry(0.42, 0.88, 0.012), P3(hex, 0.25, 0.4, 0.8), 0, 0.48, 0.026);
      addM(g, new T.BoxGeometry(0.38, 0.8, 0.006), new T.MeshPhysicalMaterial({ color: 0x9cc4e8, roughness: 0.06, clearcoat: 1, transparent: true, opacity: 0.75 }), 0, 0.48, 0.034);
    } else if (has(cat, '双肩包') || has(cat, '背包')) {
      addM(g, new T.BoxGeometry(0.75, 0.95, 0.42), m, 0, 0.5, 0).scale.set(1, 1, 1);
      addM(g, new T.SphereGeometry(0.34, 20, 14), m, 0, 1.05, -0.02).scale.set(1.05, 0.85, 0.55);
      addM(g, new T.BoxGeometry(0.5, 0.4, 0.12), m2 || dark, 0, 0.36, 0.23);
      addM(g, new T.TorusGeometry(0.26, 0.035, 10, 24, Math.PI), dark, 0, 1.05, 0);
    } else if (has(cat, '手提包') || has(cat, '斜挎包') || has(cat, '单肩包')) {
      addM(g, new T.BoxGeometry(0.95, 0.62, 0.3), m, 0, 0.4, 0);
      if (m2) addM(g, new T.BoxGeometry(0.96, 0.18, 0.31), m2, 0, 0.34, 0);
      addM(g, new T.TorusGeometry(0.22, 0.03, 10, 26, Math.PI), dark, 0, 0.72, 0);
      if (has(cat, '斜挎')) addM(g, new T.TorusGeometry(0.5, 0.025, 8, 30, Math.PI), dark, 0.1, 0.7, 0, 0, 0, 0.2);
    } else if (has(cat, '拉杆箱') || has(cat, '行李箱')) {
      addM(g, new T.BoxGeometry(0.62, 0.95, 0.34), m, 0, 0.5, 0);
      addM(g, new T.CylinderGeometry(0.015, 0.015, 0.5, 8), metalMat, -0.14, 1.22, 0);
      addM(g, new T.CylinderGeometry(0.015, 0.015, 0.5, 8), metalMat, 0.14, 1.22, 0);
      addM(g, new T.BoxGeometry(0.34, 0.035, 0.035), metalMat, 0, 1.47, 0);
      addM(g, new T.CylinderGeometry(0.07, 0.07, 0.06, 14), dark, -0.2, 0.07, 0.15, Math.PI / 2);
      addM(g, new T.CylinderGeometry(0.07, 0.07, 0.06, 14), dark, 0.2, 0.07, 0.15, Math.PI / 2);
    } else if (has(cat, '刀')) {
      var blade = new T.Shape(); blade.moveTo(0, 0); blade.lineTo(0.9, 0.02); blade.lineTo(0.76, 0.16); blade.lineTo(0, 0.17); blade.closePath();
      addM(g, new T.ExtrudeGeometry(blade, { depth: 0.025, bevelEnabled: false }), metalMat, -0.9, 0.1, -0.012, 0, 0, 0.1);
      addM(g, new T.CylinderGeometry(0.045, 0.05, 0.42, 12), m, -1.1, 0.12, 0, 0, 0, Math.PI / 2);
    } else if (has(cat, '鞋')) {
      addM(g, new T.BoxGeometry(0.9, 0.22, 0.34), m, 0, 0.14, 0);
      addM(g, new T.SphereGeometry(0.24, 16, 12), m, 0.28, 0.25, 0).scale.set(1.3, 0.7, 0.72);
      addM(g, new T.BoxGeometry(0.95, 0.05, 0.36), P3(0xeeeae2, 0.7, 0, 0.1), 0, 0.03, 0);
    } else if (has(cat, '手表')) {
      addM(g, new T.TorusGeometry(0.23, 0.045, 12, 32), m, 0, 0.45, 0).rotation.x = Math.PI / 2;
      addM(g, new T.CylinderGeometry(0.17, 0.17, 0.05, 24), metalMat, 0, 0.5, 0);
      addM(g, new T.CylinderGeometry(0.14, 0.14, 0.012, 24), P3(0xf2f5f9, 0.2, 0, 0.6), 0, 0.53, 0);
      addM(g, new T.BoxGeometry(0.012, 0.012, 0.12), dark, 0, 0.54, -0.05);
    } else if (has(cat, '笔记本') || has(cat, '平板')) {
      addM(g, new T.BoxGeometry(0.95, 0.04, 0.66), metalMat, 0, 0.2, 0, 0, 0, 0);
      addM(g, new T.BoxGeometry(0.92, 0.6, 0.025), dark, 0, 0.52, -0.33, -0.25, 0, 0);
      addM(g, new T.BoxGeometry(0.84, 0.52, 0.008), new T.MeshPhysicalMaterial({ color: 0x8fb6dd, roughness: 0.06, clearcoat: 1, transparent: true, opacity: 0.7 }), 0, 0.52, -0.313, -0.25, 0, 0);
    } else if (has(cat, '瓶') || has(cat, '水杯')) {
      var lathePts = []; for (var li = 0; li < 12; li++) { var tt2 = li / 11; var rr = tt2 < 0.2 ? 0.13 : (tt2 < 0.8 ? 0.28 : 0.2 * (1 - (tt2 - 0.8) * 3.2) + 0.07); lathePts.push(new T.Vector2(rr, tt2 * 0.9)); }
      addM(g, new T.LatheGeometry(lathePts, 24), has(materialOf(f), '玻璃') || has(f.material, '玻璃') ? new T.MeshPhysicalMaterial({ color: hex, roughness: 0.05, transmission: 0, clearcoat: 1, transparent: true, opacity: 0.55, envMapIntensity: 1.4 }) : m, 0, 0.02, 0);
      addM(g, new T.CylinderGeometry(0.1, 0.1, 0.1, 16), dark, 0, 0.95, 0);
    } else if (has(cat, '雨伞')) {
      addM(g, new T.ConeGeometry(0.5, 0.34, 16, 1, true), m, 0, 0.95, 0);
      addM(g, new T.CylinderGeometry(0.02, 0.02, 1.0, 8), metalMat, 0, 0.42, 0);
    } else if (has(cat, '钥匙')) {
      addM(g, new T.TorusGeometry(0.12, 0.03, 10, 22), metalMat, -0.35, 0.3, 0);
      addM(g, new T.BoxGeometry(0.55, 0.06, 0.025), metalMat, 0.05, 0.3, 0);
      addM(g, new T.BoxGeometry(0.06, 0.16, 0.025), metalMat, 0.28, 0.24, 0);
      addM(g, new T.BoxGeometry(0.06, 0.12, 0.025), metalMat, 0.12, 0.26, 0);
    } else if (has(cat, '工具')) {
      addM(g, new T.CylinderGeometry(0.05, 0.05, 0.9, 12), m, 0, 0.45, 0);
      addM(g, new T.BoxGeometry(0.36, 0.16, 0.12), metalMat, 0.1, 0.95, 0).rotation.z = 0.3;
    } else if (has(cat, '证件')) {
      addM(g, new T.BoxGeometry(0.62, 0.9, 0.035), m, 0, 0.47, 0).rotation.x = -0.25;
      addM(g, new T.BoxGeometry(0.26, 0.32, 0.01), P3(0xd9dee6, 0.4, 0, 0.2), -0.1, 0.56, 0.02);
      addM(g, new T.BoxGeometry(0.42, 0.05, 0.01), P3(0xf2f4f8, 0.4, 0, 0.2), 0.02, 0.38, 0.02);
    } else {
      addM(g, new T.BoxGeometry(0.9, 0.75, 0.6), m, 0, 0.45, 0);
      if (m2) addM(g, new T.BoxGeometry(0.92, 0.16, 0.62), m2, 0, 0.45, 0);
      addM(g, new T.BoxGeometry(0.5, 0.3, 0.01), P3(0xffffff, 0.5, 0, 0.2), 0, 0.5, 0.31);
    }
    if (S(f.text_mark) && (has(cat, '手机') || has(cat, '瓶'))) addM(g, new T.CylinderGeometry(0.02, 0.02, 0.25, 8), dark, 0.2, 0.97, 0);
    if (S(f.damage) && !has(f.damage, '无') && !has(f.damage, '不明')) addM(g, new T.BoxGeometry(0.03, 0.42, 0.014), P3(0xd8d2c4, 0.6, 0.1, 0.2), 0.22, 0.42, 0.215, 0, 0, -0.55);
    addM(g, new T.CylinderGeometry(0.85, 0.95, 0.04, 40), P3(0x8b93a3, 0.7, 0.1, 0.1), 0, 0.02, 0);
    addM(g, new T.PlaneGeometry(1.9, 1.9), new T.MeshStandardMaterial({ color: 0x000000, transparent: true, opacity: 0.25 }), 0, 0.001, 0, -Math.PI / 2, 0, 0);
    return g;
  }
  function materialOf(f) { return S(f.material); }

  function buildSceneAlt(sc, f) {
    var T = G.THREE; var g = new T.Group();
    var metalMat = P3(0xc6ccd6, 0.25, 0.9, 0.5);
    var hairMat2 = P3(0x1c1a18, 0.7, 0.05, 0.1);
    sc = sc || {};
    var envt = S(sc.env_type), tod = S(sc.time_of_day), wth = S(sc.weather), light = S(sc.lighting), gnd = S(sc.ground);
    var night = has(tod, '夜') || has(tod, '深夜') || has(tod, '傍晚') || has(tod, '凌晨');
    var indoor = has(envt, '室内') || has(envt, '商铺') || has(envt, '便利店') || has(envt, '超市') || has(envt, '药店') || has(envt, '餐厅') || has(envt, '饭店') || has(envt, '酒吧') || has(envt, 'KTV') || has(envt, '网吧') || has(envt, '办公室') || has(envt, '会议室') || has(envt, '仓库') || has(envt, '卧室') || has(envt, '客厅') || has(envt, '厨房') || has(envt, '出租屋') || has(envt, '旅馆') || has(envt, '娱乐');
    var gHex = has(gnd, '木') ? 0x7a5a3c : (has(gnd, '地砖') || has(gnd, '瓷砖') ? 0x8d8a84 : (has(gnd, '草地') ? 0x4f7a4a : (has(gnd, '泥土') ? 0x8a7253 : (has(gnd, '地毯') ? 0x7a3a3a : 0x3d4048))));
    if (has(wth, '雪')) gHex = 0xdfe6ee;
    var ground = addM(g, new T.PlaneGeometry(15, 10), P3(gHex, 0.9, 0.0, 0.05), 0, 0, 0, -Math.PI / 2, 0, 0);
    /* 环境建筑/室内结构 */
    if (indoor) {
      var wallC = night ? 0x4a4f5c : 0xd6d8dc;
      addM(g, new T.BoxGeometry(12, 3.4, 0.2), P3(wallC, 0.9, 0, 0.05), 0, 1.7, -2.6);
      addM(g, new T.BoxGeometry(0.2, 3.4, 6), P3(wallC, 0.9, 0, 0.05), -5.2, 1.7, -0.6);
      addM(g, new T.BoxGeometry(0.2, 3.4, 6), P3(wallC, 0.9, 0, 0.05), 5.2, 1.7, -0.6);
      if (has(envt, '商铺') || has(envt, '便利店') || has(envt, '超市') || has(envt, '药店') || has(envt, '餐厅') || has(envt, '饭店')) {
        addM(g, new T.BoxGeometry(7.5, 1.8, 0.5), P3(0x8a6a48, 0.8, 0, 0.1), 0, 0.9, -2.1);
        for (var si = 0; si < 5; si++) addM(g, new T.BoxGeometry(1.1, 1.1, 0.4), new T.MeshStandardMaterial({ color: night ? 0xfff0c0 : 0xc9d4e2, emissive: night ? 0xffe8a8 : 0x000000, emissiveIntensity: night ? 0.5 : 0 }), -3 + si * 1.5, 2.35, -2.45);
        addM(g, new T.BoxGeometry(5.0, 0.5, 0.15), new T.MeshStandardMaterial({ color: 0xd83434, emissive: 0xb02a2a, emissiveIntensity: night ? 0.9 : 0.3 }), 0, 2.35, -2.3);
      } else if (has(envt, '办公室') || has(envt, '会议室')) {
        addM(g, new T.BoxGeometry(2.6, 0.12, 1.1), P3(0xc8b28a, 0.6, 0, 0.2), 0, 0.75, -0.6);
        addM(g, new T.BoxGeometry(0.1, 0.75, 0.9), P3(0x6a6f78, 0.6, 0.4, 0.2), -1.1, 0.37, -0.6);
        addM(g, new T.BoxGeometry(0.1, 0.75, 0.9), P3(0x6a6f78, 0.6, 0.4, 0.2), 1.1, 0.37, -0.6);
      } else {
        addM(g, new T.BoxGeometry(2.2, 1.1, 1.0), P3(0x9a8a72, 0.7, 0, 0.1), -1.6, 0.55, -1.4);
        addM(g, new T.BoxGeometry(2.6, 0.6, 1.2), P3(0x6a8ab0, 0.8, 0, 0.1), 1.2, 0.3, -1.2);
      }
    } else {
      /* 室外街区/店铺/建筑/树木等 */
      var bcols = night ? [0x2a3040, 0x323a4c, 0x252b3a] : [0x9aa4b6, 0xb3bccb, 0x8c96a8];
      for (var bi = 0; bi < 7; bi++) {
        var bh = 1.6 + ((bi * 37) % 10) * 0.28;
        addM(g, new T.BoxGeometry(1.9, bh, 1.8), P3(bcols[bi % 3], 0.9, 0, 0.05), -5.4 + bi * 1.8, bh / 2, -3.2);
        if (night) for (var wi = 0; wi < 4; wi++) addM(g, new T.BoxGeometry(0.28, 0.3, 0.05), new T.MeshStandardMaterial({ color: 0xffe6a8, emissive: 0xffdc90, emissiveIntensity: 0.9 }), -5.4 + bi * 1.8 - 0.5 + (wi % 2) * 0.9, 0.6 + Math.floor(wi / 2) * 0.65, -2.28);
      }
      if (has(envt, '商铺') || has(envt, '便利店') || has(envt, '超市')) {
        addM(g, new T.BoxGeometry(3.0, 1.9, 1.4), P3(night ? 0x3a4254 : 0xbfc7d2, 0.8, 0, 0.1), 0.4, 0.95, -2.0);
        addM(g, new T.BoxGeometry(2.2, 0.22, 0.1), new T.MeshStandardMaterial({ color: 0xd83a3a, emissive: 0xd83a3a, emissiveIntensity: night ? 1.0 : 0.4 }), 0.4, 1.95, -1.35);
        addM(g, new T.BoxGeometry(1.1, 1.35, 0.05), new T.MeshPhysicalMaterial({ color: 0xbfe0ff, roughness: 0.05, clearcoat: 1, transparent: true, opacity: 0.55, emissive: night ? 0xfff2d0 : 0x000000, emissiveIntensity: night ? 0.55 : 0 }), 0.4, 0.72, -1.3);
      }
      if (has(envt, '公园') || has(envt, '乡村') || has(envt, '野外') || has(envt, '山林') || has(envt, '景区')) {
        for (var ti = 0; ti < 4; ti++) {
          var tx = -3.8 + ti * 2.4;
          addM(g, new T.CylinderGeometry(0.09, 0.12, 1.0, 8), P3(0x5a4632, 0.9, 0, 0.05), tx, 0.5, -2.0);
          addM(g, new T.ConeGeometry(0.55, 1.3, 12), P3(night ? 0x1f3a2c : 0x4f8a58, 0.85, 0, 0.05), tx, 1.65, -2.0);
        }
      }
      if (has(envt, '街道') || has(envt, '公路') || has(envt, '小巷') || has(envt, '主干道') || has(envt, '十字路口')) {
        var lampXs = [-3.4, 3.4];
        for (var li2 = 0; li2 < lampXs.length; li2++) {
          var lx = lampXs[li2];
          addM(g, new T.CylinderGeometry(0.05, 0.07, 2.4, 8), P3(0x3a3f48, 0.6, 0.6, 0.3), lx, 1.2, 1.6);
          addM(g, new T.SphereGeometry(0.14, 12, 10), new T.MeshStandardMaterial({ color: 0xffe9b0, emissive: 0xffe0a0, emissiveIntensity: night ? 1.6 : 0.3 }), lx, 2.45, 1.6);
        }
      }
    }
    /* 天气：雨/雪 */
    if (has(wth, '雨')) {
      var rndR = rand(77); var rainG = new T.BufferGeometry(); var pos = [];
      for (var ri = 0; ri < 500; ri++) { var rx = (rndR() - 0.5) * 12, ry = rndR() * 4.5, rz = (rndR() - 0.5) * 8; pos.push(rx, ry, rz, rx - 0.04, ry - 0.28, rz); }
      rainG.setAttribute('position', new T.Float32BufferAttribute(pos, 3));
      g.add(new T.LineSegments(rainG, new T.LineBasicMaterial({ color: 0xbcd4f0, transparent: true, opacity: 0.5 })));
    }
    if (has(wth, '雪')) {
      var rndS = rand(88); var snowG = new T.BufferGeometry(); var sp = [];
      for (var si3 = 0; si3 < 600; si3++) sp.push((rndS() - 0.5) * 12, rndS() * 4.5, (rndS() - 0.5) * 8);
      snowG.setAttribute('position', new T.Float32BufferAttribute(sp, 3));
      g.add(new T.Points(snowG, new T.PointsMaterial({ color: 0xffffff, size: 0.06, transparent: true, opacity: 0.85 })));
    }
    /* 实体（人物/车辆/物证） */
    var ents = sc.entities || [];
    var POSN = { '画面左侧前景': [-2.6, 1.4, 1.15], '画面左侧中景': [-2.4, 0.4, 0.95], '画面中央前景': [0, 1.5, 1.2], '画面中央': [0, 0.6, 1.0], '画面中央中景': [0, 0.2, 0.88], '画面右侧前景': [2.6, 1.4, 1.15], '画面右侧中景': [2.5, 0.4, 0.95], '画面远景': [0, -1.2, 0.75], '背景左侧': [-2.8, -1.0, 0.8], '背景右侧': [2.8, -1.0, 0.8] };
    for (var ej = 0; ej < ents.length; ej++) {
      var ent = ents[ej] || {}; var ef = ent.features || {};
      var pn = POSN[S(ent.position)] || [ (ej - (ents.length - 1) / 2) * 1.8, 0.8 - ej * 0.4, 1.0 ];
      var ex2 = pn[0], ez2 = pn[1] === undefined ? 0.8 : pn[1], es2 = pn[2] || 1;
      var kind = S(ent.kind) || 'suspect';
      var enT = ent.tune || {};
      var enX = Number(enT.x) || 0, enY = Number(enT.y) || 0, enS = enT.scale == null ? 1 : (Number(enT.scale) || 1), enR = Number(enT.rotY) || 0;
      if (kind === 'vehicle') {
        var vg = buildVehicleAlt(ef); vg.scale.setScalar(0.42 * es2 * enS); vg.position.set(ex2 + enX, 0.02 + enY, ez2); vg.rotation.y = -0.5 + enR; g.add(vg);
      } else if (kind === 'evidence') {
        var og = buildEvidenceAlt(ef); og.scale.setScalar(0.4 * es2 * enS); og.position.set(ex2 + enX, 0.05 + enY, ez2); og.rotation.y = enR; g.add(og);
      } else if (st.sceneProto) {
        var clothHex2 = col([ef.clothing_top, ef.clothing_outer, ent.clothing].join(' '), 0x2c3442);
        var act2 = S(ent.action);
        var pgs = st.sceneProto.clone(true);
        pgs.traverse(function (o) {
          if (!o.isMesh) return;
          if (o.name === 'sp_cloth') { o.material = o.material.clone(); o.material.color.setHex(clothHex2); }
          else if (o.name === 'sp_hair') { o.material = o.material.clone(); o.material.color.setHex(hairCol(ef.hair_color)); }
          else if (o.name === 'sp_body') { o.material = o.material.clone(); }
        });
        var pg = new T.Group(); pg.add(pgs);
        pg.scale.setScalar(0.96 * es2 * enS);
        pg.position.set(ex2 + enX, 0.02 + enY, ez2);
        if (has(act2, '倒地') || has(act2, '卧')) { pg.rotation.z = Math.PI / 2 - 0.12; pg.position.y = 0.16 + enY; }
        if (has(act2, '奔跑') || has(act2, '逃跑')) { pg.rotation.x = 0.14; }
        if (has(act2, '持刀') || has(act2, '威胁')) { addM(pg, new T.BoxGeometry(0.035, 0.36, 0.008), metalMat, 0.42, 0.95, 0.16, 0, 0, -0.35); }
        if (has(act2, '持枪')) { addM(pg, new T.BoxGeometry(0.3, 0.07, 0.05), P3(0x15171b, 0.4, 0.3, 0.3), 0.42, 0.9, 0.16); }
        if (has(ent.facing, '右')) pg.rotation.y = -0.85;
        else if (has(ent.facing, '左')) pg.rotation.y = 0.85;
        else if (has(ent.facing, '背')) pg.rotation.y = Math.PI;
        pg.rotation.y += enR;
        g.add(pg);
      } else {
        var eg = new T.Group();
        var clothHex = col([ef.clothing_top, ef.clothing_outer, ent.clothing].join(' '), 0x34445c);
        var skinHex = skinTint(ef.skin_tone) & 0xffffff;
        var act = S(ent.action);
        var bodyMat = P3(clothHex, 0.85, 0, 0.1), skinMat = P3(skinHex, 0.6, 0, 0.05), legMat = P3(col(ef.clothing_bottom, 0x262c36), 0.85, 0, 0.1), hairMat2 = P3(hairCol(ef.hair_color), 0.7, 0.05, 0.1);
        addM(eg, T.CapsuleGeometry ? new T.CapsuleGeometry(0.26, 0.62, 8, 16) : new T.CylinderGeometry(0.28, 0.26, 1.0, 16), bodyMat, 0, 1.05, 0);
        addM(eg, new T.CylinderGeometry(0.12, 0.11, 0.72, 12), legMat, -0.14, 0.38, 0);
        addM(eg, new T.CylinderGeometry(0.12, 0.11, 0.72, 12), legMat, 0.14, 0.38, 0);
        addM(eg, new T.CylinderGeometry(0.085, 0.075, 0.7, 10), bodyMat, -0.36, 1.05, 0, 0, 0, 0.16);
        addM(eg, new T.CylinderGeometry(0.085, 0.075, 0.7, 10), bodyMat, 0.36, 1.05, 0, 0, 0, -0.16);
        addM(eg, new T.SphereGeometry(0.18, 20, 16), skinMat, 0, 1.72, 0).scale.set(0.92, 1.05, 0.95);
        addM(eg, new T.SphereGeometry(0.19, 20, 14), hairMat2, 0, 1.78, -0.03, -0.25, 0, 0, 1.0, 0.7, 1.0);
        if (S(ef.glasses) && !has(ef.glasses, '无')) { addM(eg, new T.TorusGeometry(0.045, 0.008, 6, 16), P3(0x111111, 0.3, 0.1, 0.4), -0.07, 1.73, 0.17); addM(eg, new T.TorusGeometry(0.045, 0.008, 6, 16), P3(0x111111, 0.3, 0.1, 0.4), 0.07, 1.73, 0.17); }
        if (has(act, '持刀') || has(act, '威胁')) { addM(eg, new T.BoxGeometry(0.03, 0.28, 0.006), metalMat, 0.55, 1.32, 0.1, 0, 0, -0.4); }
        if (has(act, '持枪')) { addM(eg, new T.BoxGeometry(0.3, 0.07, 0.05), P3(0x15171b, 0.4, 0.3, 0.3), 0.56, 1.25, 0.1); }
        if (has(act, '倒地') || has(act, '卧')) { eg.rotation.z = Math.PI / 2 - 0.1; eg.position.y = 0.25; }
        if (has(act, '奔跑') || has(act, '逃跑')) { eg.rotation.x = 0.18; }
        eg.scale.setScalar(1.0 * es2 * enS); eg.position.set(ex2 + enX, 0.02 + enY, ez2); eg.rotation.y += enR;
        g.add(eg);
      }
    }
    return g;
  }

  function update(features, opts) {
    if (!st.renderer) return;
    opts = opts || {};
    var mode = opts.type || 'suspect';
    st.curFeatures = features || {};
    st.tune = opts.tune || {};
    st.sceneData = opts.scene || null;
    if (mode !== st.mode) {
      st.mode = mode; st.yaw = 0; st.pitch = 0;
      if (mode === 'suspect') st.camCfg = st.real ? { x: 0, y: -0.06, z: 3.0, ly: -0.16 } : { x: 0, y: 0.04, z: 2.14, ly: 0.02 };
      else if (mode === 'scene') st.camCfg = { x: 0, y: 2.9, z: 7.2, ly: 0.75 };
      else if (mode === 'vehicle') st.camCfg = { x: 0, y: 1.9, z: 7.0, ly: 0.65 };
      else st.camCfg = { x: 0, y: 1.5, z: 5.4, ly: 0.55 };
    }
    if (mode === 'suspect') {
      if (st.alt) st.alt.visible = false;
      if (st.model) st.model.visible = true;
      if (st.dyn) st.dyn.visible = true;
      st.scene.background = new G.THREE.Color(0x262b35);
      if (st.scene.fog) st.scene.fog = null;
      if (st.lights.hemi) { st.lights.hemi.intensity = 0.34; st.lights.key.intensity = 0.86; st.lights.fill.intensity = 0.24; st.lights.rim.intensity = 0.36; st.lights.key.color.setHex(0xfff5ea); }
      if (!st.loaded) { st.pending = features || {}; return; }
      applyFeatures(features || {});
      return;
    }
    /* 车辆 / 物证 / 现场：程序化 3D */
    if (st.model) st.model.visible = false;
    if (st.dyn) st.dyn.visible = false;
    if (!st.alt) return;
    st.alt.visible = true;
    clearAlt();
    var T = G.THREE;
    var lighten = 0.8, bg = 0x232830, hemiI = 0.5, keyI = 0.95, fillI = 0.3, rimI = 0.45;
    if (mode === 'scene') {
      var sc = st.sceneData || {}; var tod = S(sc.time_of_day), wth = S(sc.weather), lt = S(sc.lighting);
      var night = has(tod, '夜') || has(tod, '深夜') || has(tod, '傍晚') || has(tod, '凌晨');
      bg = night ? 0x0d1526 : (has(tod, '傍晚') ? 0x4a4460 : 0x9cc0e8);
      if (has(wth, '雾')) { st.scene.fog = new T.Fog(0xd8dde5, 4.5, 13); bg = 0xc8cdd6; } else st.scene.fog = null;
      hemiI = night ? 0.28 : 0.62; keyI = night ? 0.45 : 1.05; fillI = night ? 0.12 : 0.3; rimI = night ? 0.3 : 0.4;
      if (st.lights.key) { st.lights.key.color.setHex(night ? 0x9fb6e8 : 0xfff5ea); }
      if (has(wth, '雨')) { lighten = 0.55; }
      st.alt.add(buildSceneAlt(sc, features || {}));
    } else {
      st.scene.fog = null;
      bg = 0x232830;
      if (mode === 'vehicle') st.alt.add(buildVehicleAlt(features || {}));
      else st.alt.add(buildEvidenceAlt(features || {}));
    }
    st.scene.background = new T.Color(bg);
    if (st.lights.hemi) { st.lights.hemi.intensity = hemiI; st.lights.key.intensity = keyI; st.lights.fill.intensity = fillI; st.lights.rim.intensity = rimI; }
    st.renderer.render(st.scene, st.cam);
  }

  function snapshot() {
    try {
      if (!st.renderer) return '';
      st.renderer.render(st.scene, st.cam);
      return st.renderer.domElement.toDataURL('image/png');
    } catch (e) { return ''; }
  }
  function setSize(w, h) {
    if (!st.renderer || !st.cam) return;
    w = Math.max(120, Math.round(w || 520)); h = Math.max(120, Math.round(h || 520));
    st.renderer.setSize(w, h, false);
    st.renderer.domElement.style.width = w + 'px'; st.renderer.domElement.style.height = h + 'px';
    if (st.host) { st.host.style.width = w + 'px'; st.host.style.height = h + 'px'; }
    st.cam.aspect = w / h; st.cam.updateProjectionMatrix();
  }
  function dispose() {
    if (st.raf) cancelAnimationFrame(st.raf);
    st.raf = 0; st.loaded = false; st.loading = false; st.model = null; st.dyn = null; st.eyes = []; st.face = null;
    try { if (st.renderer) { st.renderer.dispose(); if (st.renderer.domElement && st.renderer.domElement.parentNode) st.renderer.domElement.parentNode.removeChild(st.renderer.domElement); } } catch (e) {}
    st.renderer = null; st.scene = null; st.cam = null; st.host = null;
  }
  st.err = '';
  G.XzPortrait3D = {
    _st: st,
    create: function (host) { init(host); },
    update: update,
    snapshot: snapshot,
    setSize: setSize,
    dispose: dispose
  };
})();
