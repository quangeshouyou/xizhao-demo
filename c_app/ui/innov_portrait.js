/* innov_portrait.js - 犀照「模拟画像室」
 * 对象：嫌疑人 / 物证·物体 / 车辆·交通工具 / 现场瞬间还原（多人物+车辆+物证+环境）
 * 能力：
 *   - 本地分层矢量拼图（全量细节特征库，Canvas 2D，离线可用）
 *   - 现场还原拼图：环境模板（地点/时段/天气/光线/地面/氛围）+ 多实体（角色/动作/朝向/位置/衣着/特征）实时合成
 *   - 口述描述 → AI 抽取结构化特征（/portrait/ai_features；scene 输出环境+实体结构），只抽取不编造
 *   - AI 精修（/portrait/ai_refine）：以本地拼图 PNG 为参考图做写实精修（优先图生图，回退如实标注）
 *   - 现场瞬间还原图（/portrait/scene_recon）：结构化现场 + 口述 + 拼图 + 事后补拍照片 → 详细提示词 → 写实还原图
 *   - AI 写实（/portrait/ai_image）；保存入库（/portrait/save，可存入证据链 SHA-256+保管链+审计+时间线）
 *   - 语义直达：XzPortrait.nlSolve(text)（command_bus case.portrait.nl 调用）
 * 所有用户/模型文本以 textContent 渲染。 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : {};
  if (G.XzPortrait) return;
  var STYLE_ID = 'xzPortraitStyle';
  var styleInjected = false;
  var state = {
    caseId: '', editingId: '', target: 'suspect', features: {}, aiGen: 0,
    aiImageB64: '', aiImageUrl: '', refineB64: '', refineUrl: '',
    sceneB64: '', sceneUrl: '', promptText: '',
    resultB64: '', resultUrl: '', resultLabel: '', showResult: false, stageMode: 'placeholder',
    desc: '', note: '', name: '', busy: false,
    scene: emptyScene(), sceneSel: -1, photos: [],
    tune: { x: 0, y: 0, scale: 1, rotY: 0, rotX: 0, faceW: 1, faceH: 1 }
  };
  var els = {};
  var active = null;
  var TABS = ['suspect', 'evidence', 'vehicle', 'scene'];

  function emptyScene() {
    return { title: '', moment: '', time_of_day: '', weather: '', lighting: '', ground: '', environment: '', atmosphere: '', other_notes: '', summary: '', entities: [] };
  }
  function defaultTune() { return { x: 0, y: 0, scale: 1, rotY: 0, rotX: 0, faceW: 1, faceH: 1 }; }
  function el(tag, cls, txt) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (txt != null) e.textContent = String(txt);
    return e;
  }
  function apiBase() { return (G.__xzApiBase || 'http://127.0.0.1:8766').replace(/\/+$/, ''); }
  function postJson(path, payload) {
    return fetch(apiBase() + path, {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(payload || {})
    }).then(function (r) {
      return r.text().then(function (t) {
        var o = null; try { o = JSON.parse(t); } catch (e) { o = null; }
        if (!r.ok) throw new Error('HTTP ' + r.status + '：' + ((o && (o.message || o.error)) || t.slice(0, 160)));
        if (!o || typeof o !== 'object') throw new Error('后端返回不是合法 JSON');
        return o;
      });
    });
  }
  function getJson(path) {
    return fetch(apiBase() + path).then(function (r) {
      return r.text().then(function (t) {
        var o = null; try { o = JSON.parse(t); } catch (e) { o = null; }
        if (!r.ok) throw new Error('HTTP ' + r.status + '：' + ((o && (o.message || o.error)) || t.slice(0, 160)));
        if (!o || typeof o !== 'object') throw new Error('后端返回不是合法 JSON');
        return o;
      });
    });
  }
  function toastSafe(m) { try { if (typeof toast === 'function') toast(m); } catch (e) {} }
  function str(v) { return v == null ? '' : String(v); }
  function g(id) { return document.getElementById(id); }
  function has(s, k) { return str(s).indexOf(k) >= 0; }

  /* ------------------------------------------------------------- 全量细节特征库 */
  var FIELDS = {
    suspect: [
      ['gender', '性别', ['', '男', '女', '不确定']],
      ['age_range', '年龄段', ['', '10-20岁', '20-30岁', '30-40岁', '40-50岁', '50-60岁', '60岁以上']],
      ['face_shape', '脸型', ['', '圆脸', '方脸', '长脸', '瓜子脸', '菱形脸', '鹅蛋脸']],
      ['skin_tone', '肤色', ['', '白皙', '偏白', '正常', '偏黑', '黝黑']],
      ['forehead', '额头', ['', '正常', '宽', '窄', '有皱纹']],
      ['hair_style', '发型', ['', '短发', '长发', '寸头', '光头', '卷发', '马尾', '丸子头', '刘海', '偏分', '背头', '平头', '刺猬头', '波波头', '双马尾', '脏辫', '爆炸头', '地中海', '盘发']],
      ['hair_color', '发色', ['', '黑色', '棕色', '黄色', '白色', '花白', '红色', '蓝色', '绿色', '紫色', '染发']],
      ['hairline', '发际线', ['', '正常', '高', '低', '后移']],
      ['eyebrows', '眉毛', ['', '浓眉', '细眉', '柳叶眉', '剑眉', '一字眉', '八字眉', '弯眉', '断眉']],
      ['eyes', '眼睛', ['', '大眼', '小眼', '双眼皮', '单眼皮', '三角眼', '丹凤眼', '下垂眼', '上挑眼', '独眼']],
      ['eye_color', '眼色', ['', '黑色', '棕色', '蓝色', '灰色', '其他']],
      ['eyelids', '眼皮', ['', '双眼皮', '单眼皮', '内双']],
      ['nose', '鼻子', ['', '高鼻梁', '塌鼻梁', '鹰钩鼻', '宽鼻', '蒜头鼻', '朝天鼻', '直鼻', '歪鼻']],
      ['mouth', '嘴型', ['', '薄唇', '厚唇', '宽嘴', '小嘴', '嘴角上扬', '嘴角下垂', '歪嘴']],
      ['lips', '嘴唇', ['', '正常', '薄', '厚', '发绀']],
      ['ears', '耳朵', ['', '正常', '招风耳', '耳廓小', '耳垂大', '缺耳']],
      ['teeth', '牙齿', ['', '正常', '不齐', '缺牙', '黄牙', '戴牙套', '金牙']],
      ['beard', '胡须', ['', '无', '胡茬', '络腮胡', '山羊胡', '八字胡', '全须']],
      ['mustache', '唇须', ['', '无', '短须', '八字胡', '一字胡']],
      ['glasses', '眼镜', ['', '无', '黑框眼镜', '金属框眼镜', '无框眼镜', '墨镜', '老花镜', '护目镜']],
      ['hat', '帽子', ['', '无', '鸭舌帽', '棒球帽', '毛线帽', '渔夫帽', '安全帽', '礼帽', '头巾', '头盔']],
      ['mask', '口罩面罩', ['', '无', '口罩', '医用口罩', '面罩', '围巾遮脸']],
      ['build', '体型', ['', '瘦', '中等', '壮实', '偏胖', '健壮']],
      ['height', '身高', null],
      ['posture', '体态步态', null],
      ['clothing_top', '上衣（颜色/描述）', null],
      ['clothing_outer', '外套（颜色/描述）', null],
      ['clothing_style', '上衣款式', ['']],
      ['clothing_pattern', '衣着花纹', ['']],
      ['clothing_bottom', '下装', null],
      ['shoes', '鞋（颜色/描述）', null],
      ['shoes_type', '鞋类', ['']],
      ['bag', '背包/携带物', null],
      ['bag_style', '包袋款式', ['']],
      ['accessories', '饰品/配件', null],
      ['scar_mark', '疤痕/痣/胎记/纹身', null],
      ['expression', '表情', ['', '自然', '凶狠', '慌张', '平静', '阴沉', '微笑', '愤怒', '痛苦']],
      ['voice', '口音/声音', null],
      ['other_notes', '其他细节', null],
      ['summary', '要点摘要', null]
    ],
    vehicle: [
      ['vehicle_type', '车辆/交通工具类型', ['', '轿车', 'SUV', 'MPV面包车', '货车', '客车', '摩托车', '电动自行车', '自行车', '三轮车', '船', '其他', '不确定']],
      ['color', '主色', ['', '黑色', '白色', '银灰', '灰色', '红色', '蓝色', '黄色', '绿色', '棕色', '橙色', '紫色', '其他']],
      ['color2', '副色/双拼', ['', '无', '黑色', '白色', '银灰', '灰色', '红色', '蓝色', '黄色', '绿色', '棕色']],
      ['pattern', '涂装样式', ['', '纯色', '双拼', '条纹', '迷彩', '贴膜', '警用涂装', '其他']],
      ['body_style', '车身形式', ['', '两厢', '三厢', '高顶', '厢式', '平板', 'MPV', '越野', '敞篷', '皮卡', '厢货']],
      ['windows', '车窗', ['', '透明', '深色', '贴膜', '部分遮挡', '无窗']],
      ['wheels', '车轮轮毂', ['', '普通', '大轮毂', '破损', '备胎', '无牌']],
      ['lights', '车灯', ['', '普通', '圆形大灯', '方形大灯', '贯穿尾灯', 'LED', '破损', '关闭']],
      ['plate', '车牌（看不清写部分/看不清）', null],
      ['brand_mark', '车标/品牌', null],
      ['text_mark', '车身文字/广告/编号', null],
      ['roof_sign', '车顶标识/灯牌', ['', '无', '警灯', '出租车顶灯', '行李架', '广告牌', '大喇叭']],
      ['cargo', '载物（货物/箱体/梯子/油桶/篷布）', null],
      ['damage', '破损', ['', '无', '划痕', '凹陷', '破损', '多处破损', '泥渍']],
      ['modification', '改装（尾翼/行李架/警灯/喇叭）', null],
      ['direction', '行驶方向/朝向', ['', '由东向西', '由西向东', '由南向北', '由北向南', '向左侧', '向右侧', '背向镜头', '面向镜头']],
      ['size', '尺寸/车型大小', ['', '小型', '中型', '大型', '不确定']],
      ['occupants', '车内人员', null],
      ['other_notes', '其他细节', null],
      ['summary', '要点摘要', null]
    ],
    evidence: [
      ['category', '物品类别', ['', '手机', '双肩包', '手提包', '斜挎包', '拉杆箱', '行李箱', '纸袋', '塑料袋', '刀具', '箱子', '鞋', '手表', '首饰', '证件', '笔记本电脑', '平板', '电子设备', '钥匙', '雨伞', '口罩', '手套', '帽子', '水杯', '瓶子', '工具', '现金', '其他']],
      ['shape', '形状', ['', '圆形', '方形', '长条形', '椭圆形', '不规则']],
      ['color', '主色', ['', '黑色', '白色', '灰色', '红色', '蓝色', '黄色', '绿色', '棕色', '银色', '金色', '橙色', '紫色', '透明', '其他']],
      ['color2', '副色', ['', '无', '黑色', '白色', '红色', '蓝色', '银色', '金色']],
      ['material', '材质', ['', '塑料', '金属', '皮革', '帆布', '玻璃', '木质', '纸质', '织物', '其他']],
      ['size', '尺寸', null],
      ['brand', '品牌/型号', null],
      ['text_mark', '文字/编号/logo 标识', null],
      ['damage', '破损', ['', '无', '划痕', '污渍', '破损', '缺失部件']],
      ['features', '明显特征（挂件/贴纸/定制等）', null],
      ['quantity', '数量', null],
      ['stains', '污渍/残留物', null],
      ['other_notes', '其他细节', null],
      ['summary', '要点摘要', null]
    ]
  };
  var SCENE_FIELDS = [
    ['env_type', '场景类型', ['', '街道', '小巷', '室内房间', '商铺/便利店', '办公室', '工地', '公园', '乡村', '公路', '停车场', '车站', '码头', '野外', '娱乐场所', '餐厅/饭店', '其他']],
    ['time_of_day', '时段', ['', '清晨', '白天', '正午', '傍晚', '夜晚', '深夜', '不明']],
    ['weather', '天气', ['', '晴', '多云', '阴', '雨', '雪', '雾', '大风', '不明']],
    ['lighting', '光线', ['', '自然光', '路灯', '室内灯光', '霓虹灯', '昏暗', '强光', '火光', '不明']],
    ['ground', '地面', ['', '柏油路', '水泥地', '地砖', '木地板', '泥土地', '草地', '地毯', '台阶', '不明']],
    ['atmosphere', '氛围', ['', '平静', '紧张', '混乱', '昏暗', '拥挤', '空旷']],
    ['moment', '时间/先后顺序', null],
    ['environment', '环境描述', null],
    ['other_notes', '场景补充', null]
  ];
  var ENTITY_ROLES = ['嫌疑人', '被害人', '目击者', '路人', '民警', '其他'];
  var ENTITY_ACTIONS = ['站立', '行走', '奔跑', '持刀威胁', '持刀', '持枪', '持械', '挥手', '蹲下', '倒地', '坐着', '张望', '交谈', '逃跑', '驾驶车辆', '骑车', '搬运物品', '手持物品', '放置', '遗落', '其他'];
  var ENTITY_FACINGS = ['正面', '左侧面', '右侧面', '背面', '面向右侧', '面向左侧', '背对镜头', '面向镜头'];
  var ENTITY_POSITIONS = ['画面左侧前景', '画面左侧中景', '画面中央前景', '画面中央', '画面中央中景', '画面右侧前景', '画面右侧中景', '画面远景', '背景左侧', '背景右侧'];
  var POS_MAP = {
    '画面左侧前景': [0.22, 0.77, 1.0], '画面左侧中景': [0.22, 0.65, 0.78], '画面中央前景': [0.50, 0.81, 1.06],
    '画面中央': [0.50, 0.70, 0.92], '画面中央中景': [0.50, 0.63, 0.78], '画面右侧前景': [0.78, 0.77, 1.0],
    '画面右侧中景': [0.78, 0.65, 0.78], '画面远景': [0.50, 0.52, 0.55], '背景左侧': [0.18, 0.52, 0.55], '背景右侧': [0.82, 0.52, 0.55]
  };
  var TARGET_LABEL = { suspect: '嫌疑人画像', vehicle: '车辆/交通工具', evidence: '物证/物体', scene: '现场还原' };
  /* 合并 portrait_taxonomy.js 公开数据集归纳分类库，扩充全量细节选项 */
  (function () {
    var tx = (typeof window !== 'undefined' && window.XZPortraitTaxonomy) ? window.XZPortraitTaxonomy : null;
    if (!tx) return;
    function applyFields(fields, src) {
      if (!src) return;
      fields.forEach(function (d) {
        var list = src[d[0]];
        if (!list || !list.length || !d[2]) return;
        var base = d[2].slice();
        for (var i = 0; i < list.length; i++) if (base.indexOf(list[i]) < 0) base.push(list[i]);
        d[2] = base;
      });
    }
    if (tx.suspect) {
      applyFields(FIELDS.suspect, tx.suspect);
      if (tx.clothing) {
        function setOpts(k, list) {
          for (var i = 0; i < FIELDS.suspect.length; i++) {
            if (FIELDS.suspect[i][0] === k) {
              var base = [''];
              (list || []).forEach(function (o) { if (base.indexOf(o) < 0) base.push(o); });
              FIELDS.suspect[i][2] = base;
              return;
            }
          }
        }
        setOpts('clothing_style', tx.clothing.tops);
        setOpts('clothing_pattern', tx.clothing.patterns);
        setOpts('shoes_type', tx.clothing.shoes);
        setOpts('bag_style', tx.clothing.bags);
      }
    }
    if (tx.vehicle) applyFields(FIELDS.vehicle, tx.vehicle);
    if (tx.evidence) applyFields(FIELDS.evidence, tx.evidence);
    if (tx.scene) applyFields(SCENE_FIELDS, tx.scene);
    if (tx.entity) {
      if (tx.entity.roles) tx.entity.roles.forEach(function (r) { if (ENTITY_ROLES.indexOf(r) < 0) ENTITY_ROLES.push(r); });
      if (tx.entity.actions) tx.entity.actions.forEach(function (r) { if (ENTITY_ACTIONS.indexOf(r) < 0) ENTITY_ACTIONS.push(r); });
      if (tx.entity.facings) tx.entity.facings.forEach(function (r) { if (ENTITY_FACINGS.indexOf(r) < 0) ENTITY_FACINGS.push(r); });
    }
  })();

  /* ------------------------------------------------------------- 颜色映射 */
  var COL = {
    '黑色': '#22252c', '深色': '#2b3040', '白色': '#eef1f5', '银灰': '#b9c0c9', '灰色': '#7c828c',
    '红色': '#b23a3a', '蓝色': '#2f5d9e', '黄色': '#d9a92b', '绿色': '#3a7a55', '棕色': '#6e4a2f',
    '银色': '#c8cdd4', '金色': '#c9a23a', '橙色': '#d17a2f', '紫色': '#6d4a9e', '透明': '#cfe0ea', '其他': '#5b6b82', '无': ''
  };
  var SKIN = { '白皙': '#f8e6d8', '偏白': '#f2d9c6', '正常': '#e8c3a0', '偏黑': '#cfa07a', '黝黑': '#a9764f' };
  var HAIR = { '黑色': '#1d1f27', '棕色': '#4a2f22', '黄色': '#c79a4b', '白色': '#dadada', '花白': '#9a9a9a', '红色': '#8a3a2a', '蓝色': '#3a4a8a', '绿色': '#3a6a4a', '紫色': '#5a3a6a', '染发': '#7b3a5a' };
  function colOf(v, def) { var c = COL[str(v).trim()]; return (c && c.length) ? c : def; }
  var EXTRA_COLORS = { '深蓝': '#1f3a6e', '浅蓝': '#6fa3d8', '深灰': '#4a4f59', '军绿': '#4b5d3a', '米色': '#d8cbb0', '卡其': '#b09a6a', '粉色': '#d98ca0', '藏青': '#1c2c4a', '酒红': '#7a2a30' };
  var COLOR_WORDS = ['黑色', '白色', '银灰', '灰色', '红色', '蓝色', '黄色', '绿色', '棕色', '橙色', '紫色', '粉色', '深蓝', '浅蓝', '深灰', '军绿', '米色', '卡其', '藏青', '酒红', '银色', '金色'];
  var SINGLE_COLORS = { '黑': '#22252c', '白': '#eef1f5', '红': '#b23a3a', '蓝': '#2f5d9e', '黄': '#d9a92b', '绿': '#3a7a55', '棕': '#6e4a2f', '灰': '#7c828c', '银': '#c8cdd4', '金': '#c9a23a', '橙': '#d17a2f', '紫': '#6d4a9e', '粉': '#d98ca0' };
  function colorFromText(t, def) {
    t = str(t);
    for (var i = 0; i < COLOR_WORDS.length; i++) {
      if (t.indexOf(COLOR_WORDS[i]) >= 0) { var w = COLOR_WORDS[i]; return EXTRA_COLORS[w] || COL[w] || def; }
    }
    for (var ch in SINGLE_COLORS) { if (t.indexOf(ch) >= 0) return SINGLE_COLORS[ch]; }
    return def;
  }
  function shade(hex, d) {
    var h = str(hex).replace('#', '');
    if (h.length === 3) h = h[0] + h[0] + h[1] + h[1] + h[2] + h[2];
    var n = parseInt(h, 16);
    if (isNaN(n)) return hex || '#000';
    var r = Math.min(255, Math.max(0, (n >> 16) + d)), gg = Math.min(255, Math.max(0, ((n >> 8) & 255) + d)), b = Math.min(255, Math.max(0, (n & 255) + d));
    return 'rgb(' + r + ',' + gg + ',' + b + ')';
  }
  function rr(ctx, x, y, w, h, r) {
    ctx.beginPath();
    ctx.moveTo(x + r, y); ctx.lineTo(x + w - r, y); ctx.quadraticCurveTo(x + w, y, x + w, y + r);
    ctx.lineTo(x + w, y + h - r); ctx.quadraticCurveTo(x + w, y + h, x + w - r, y + h);
    ctx.lineTo(x + r, y + h); ctx.quadraticCurveTo(x, y + h, x, y + h - r);
    ctx.lineTo(x, y + r); ctx.quadraticCurveTo(x, y, x + r, y); ctx.closePath();
  }
  function badge(ctx, W, H, opt) {
    if (opt && opt.noBadge) return;
    ctx.fillStyle = 'rgba(244,240,231,.94)';
    ctx.fillRect(0, H - 28, W, 28);
    ctx.strokeStyle = 'rgba(60,54,46,.5)'; ctx.lineWidth = 1.2;
    ctx.beginPath(); ctx.moveTo(0, H - 28); ctx.lineTo(W, H - 28); ctx.stroke();
    ctx.fillStyle = '#2c2926'; ctx.font = '12px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'left'; ctx.textBaseline = 'middle';
    var nm = (opt && opt.name) ? (' · ' + str(opt.name).slice(0, 16)) : '';
    ctx.fillText('模拟画像（写实铅笔素描拼图）' + nm + ' · 仅供参考 · 以办案人员核实为准', 12, H - 14);
  }

  /* ------------------------------------------------------------- 写实数字画像渲染（柔和阴影/渐变/发丝纹理） */
  var SKIN_PAL = {
    '白皙': { base: '#f6e3d2', light: '#fff3e6', mid: '#efd0b8', shadow: '#d3a98c', deep: '#b88a6e' },
    '偏白': { base: '#f0d6c0', light: '#fcebd9', mid: '#e6c1a4', shadow: '#c69a7c', deep: '#a97c60' },
    '正常': { base: '#e8c1a0', light: '#f7dcc2', mid: '#d9ab86', shadow: '#b68562', deep: '#94664a' },
    '偏黑': { base: '#cfa07a', light: '#e4bb96', mid: '#b98a64', shadow: '#966a4a', deep: '#74503a' },
    '黝黑': { base: '#a9764f', light: '#c19068', mid: '#93633f', shadow: '#734a2d', deep: '#573720' }
  };
  var HAIR_PAL = {
    '黑色': { base: '#1e1f26', light: '#3d4150', dark: '#0f1014' },
    '棕色': { base: '#4a2f22', light: '#744c36', dark: '#2c1a11' },
    '黄色': { base: '#b98c3f', light: '#e0b96f', dark: '#856022' },
    '白色': { base: '#d7d7d7', light: '#f6f6f6', dark: '#9f9f9f' },
    '花白': { base: '#8f9095', light: '#cfd0d4', dark: '#585a60' },
    '红色': { base: '#7a3026', light: '#a8503e', dark: '#4c1a13' },
    '蓝色': { base: '#2d3f6e', light: '#4d67a8', dark: '#192440' },
    '绿色': { base: '#2f5a44', light: '#4f8667', dark: '#183526' },
    '紫色': { base: '#4d3566', light: '#735396', dark: '#2c1c3d' },
    '染发': { base: '#5c3550', light: '#8f5479', dark: '#381c2f' }
  };
  function ptRand(seed) {
    var s = (seed || 1) >>> 0;
    return function () { s = (s * 1664525 + 1013904223) >>> 0; return s / 4294967296; };
  }
  function hexA(hex, a) {
    var h = str(hex).replace('#', '');
    if (h.length === 3) h = h[0] + h[0] + h[1] + h[1] + h[2] + h[2];
    var n = parseInt(h, 16);
    if (isNaN(n)) return 'rgba(0,0,0,' + a + ')';
    return 'rgba(' + (n >> 16) + ',' + ((n >> 8) & 255) + ',' + (n & 255) + ',' + a + ')';
  }
  function mixHex(a, b, t) {
    function p(c) { c = str(c).replace('#', ''); if (c.length === 3) c = c[0] + c[0] + c[1] + c[1] + c[2] + c[2]; var n = parseInt(c, 16); return isNaN(n) ? 128 : n; }
    var A = p(a), B = p(b);
    var r = Math.round(((A >> 16) & 255) * (1 - t) + ((B >> 16) & 255) * t);
    var gg = Math.round(((A >> 8) & 255) * (1 - t) + ((B >> 8) & 255) * t);
    var bb = Math.round((A & 255) * (1 - t) + (B & 255) * t);
    return 'rgb(' + r + ',' + gg + ',' + bb + ')';
  }
  /* 柔和径向阴影/高光（椭圆），用于立体肤色与明暗过渡 */
  function softBlob(ctx, x, y, rx, ry, rgba, rot) {
    if (!(rx > 0) || !(ry > 0) || !rgba) return;
    ctx.save();
    ctx.translate(x, y);
    if (rot) ctx.rotate(rot);
    ctx.scale(1, ry / rx);
    var gr = ctx.createRadialGradient(0, 0, 0, 0, 0, rx);
    gr.addColorStop(0, rgba);
    gr.addColorStop(0.55, rgba.replace(/,[\d.]+\)$/, function (m0) { return ',' + (parseFloat(m0.slice(1, -1)) * 0.45) + ')'; }));
    gr.addColorStop(1, 'rgba(0,0,0,0)');
    ctx.fillStyle = gr;
    ctx.beginPath(); ctx.arc(0, 0, rx, 0, Math.PI * 2); ctx.fill();
    ctx.restore();
  }
  /* 发片填充：纵向渐变 + 发丝纹理 + 顶部高光带 */
  function fillHairPath(ctx, build, cx, y0, y1, pal, rnd, strandDir, strandCount) {
    ctx.save();
    ctx.beginPath(); build(ctx);
    var g = ctx.createLinearGradient(0, y0, 0, y1);
    g.addColorStop(0, pal.light); g.addColorStop(0.45, pal.base); g.addColorStop(1, pal.dark);
    ctx.fillStyle = g; ctx.fill();
    ctx.clip();
    var n = strandCount || 46;
    for (var i = 0; i < n; i++) {
      var sx = cx - 112 + rnd() * 224;
      var sy = y0 + rnd() * (y1 - y0);
      ctx.strokeStyle = i % 3 === 0 ? hexA(pal.light, 0.42) : hexA(pal.dark, 0.42);
      ctx.lineWidth = 0.8 + rnd() * 1.6;
      ctx.beginPath();
      ctx.moveTo(sx, sy);
      ctx.quadraticCurveTo(sx + (strandDir || 0) * 14 + (rnd() - 0.5) * 12, sy + 14, sx + (strandDir || 0) * 26 + (rnd() - 0.5) * 18, sy + 30);
      ctx.stroke();
    }
    softBlob(ctx, cx - 34, y0 + (y1 - y0) * 0.3, 66, 16, hexA(pal.light, 0.34), -0.25);
    ctx.restore();
  }
  /* 模糊绘制（利用 Canvas2D filter 模拟喷枪柔和过渡；不支持时自动降级为清晰绘制） */
  function blurred(ctx, px, fn) {
    ctx.save();
    try { ctx.filter = 'blur(' + px + 'px)'; } catch (e0) {}
    try { fn(); } finally { ctx.restore(); }
  }
  /* 写实眼睛（杏形眼白 + 虹膜径向渐变 + 高光 + 上睑阴影 + 眼睑褶皱） */
  function drawEyeReal(ctx, ex, ey, eyeW, eyeH, irisCol, lids) {
    ctx.save();
    ctx.beginPath();
    ctx.moveTo(ex - eyeW, ey + 1);
    ctx.bezierCurveTo(ex - eyeW * 0.55, ey - eyeH * 1.15, ex + eyeW * 0.55, ey - eyeH * 1.15, ex + eyeW, ey + 1);
    ctx.bezierCurveTo(ex + eyeW * 0.55, ey + eyeH * 0.95, ex - eyeW * 0.55, ey + eyeH * 0.95, ex - eyeW, ey + 1);
    ctx.closePath();
    ctx.fillStyle = '#ece7df'; ctx.fill();
    ctx.save(); ctx.clip();
    var ir = ctx.createRadialGradient(ex, ey, 0.5, ex, ey, eyeH * 1.02);
    ir.addColorStop(0, shade(irisCol, 40)); ir.addColorStop(0.55, irisCol); ir.addColorStop(0.92, shade(irisCol, -44)); ir.addColorStop(1, '#140e0a');
    ctx.fillStyle = ir; ctx.beginPath(); ctx.arc(ex, ey, eyeH * 0.96, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = '#080605'; ctx.beginPath(); ctx.arc(ex, ey, eyeH * 0.42, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = 'rgba(255,255,255,.9)'; ctx.beginPath(); ctx.arc(ex - eyeH * 0.28, ey - eyeH * 0.3, eyeH * 0.19, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = 'rgba(255,255,255,.28)'; ctx.beginPath(); ctx.arc(ex + eyeH * 0.24, ey + eyeH * 0.24, eyeH * 0.1, 0, Math.PI * 2); ctx.fill();
    var sg = ctx.createLinearGradient(0, ey - eyeH * 1.25, 0, ey - eyeH * 0.1);
    sg.addColorStop(0, 'rgba(35,22,14,.52)'); sg.addColorStop(1, 'rgba(35,22,14,0)');
    ctx.fillStyle = sg; ctx.fillRect(ex - eyeW * 1.1, ey - eyeH * 1.3, eyeW * 2.2, eyeH * 1.25);
    ctx.restore();
    /* 上眼线（柔边 + 细线） */
    blurred(ctx, 0.8, function () {
      ctx.strokeStyle = 'rgba(36,25,18,.55)'; ctx.lineWidth = 3.4; ctx.lineCap = 'round';
      ctx.beginPath(); ctx.moveTo(ex - eyeW * 0.96, ey + 1);
      ctx.bezierCurveTo(ex - eyeW * 0.55, ey - eyeH * 1.15, ex + eyeW * 0.55, ey - eyeH * 1.15, ex + eyeW * 0.98, ey + 1);
      ctx.stroke();
    });
    ctx.strokeStyle = 'rgba(30,20,14,.82)'; ctx.lineWidth = 1.7; ctx.lineCap = 'round';
    ctx.beginPath(); ctx.moveTo(ex - eyeW, ey + 1);
    ctx.bezierCurveTo(ex - eyeW * 0.55, ey - eyeH * 1.15, ex + eyeW * 0.55, ey - eyeH * 1.15, ex + eyeW, ey + 1);
    ctx.stroke();
    blurred(ctx, 1.0, function () {
      ctx.strokeStyle = 'rgba(80,50,35,.45)'; ctx.lineWidth = 2.4;
      ctx.beginPath(); ctx.moveTo(ex - eyeW * 0.82, ey + eyeH * 0.42);
      ctx.bezierCurveTo(ex - eyeW * 0.3, ey + eyeH * 0.95, ex + eyeW * 0.4, ey + eyeH * 0.95, ex + eyeW * 0.9, ey + eyeH * 0.3);
      ctx.stroke();
    });
    if (has(lids, '双')) {
      blurred(ctx, 1.2, function () {
        ctx.strokeStyle = 'rgba(80,50,32,.55)'; ctx.lineWidth = 2.4;
        ctx.beginPath(); ctx.moveTo(ex - eyeW * 0.86, ey - eyeH * 1.12);
        ctx.bezierCurveTo(ex - eyeW * 0.4, ey - eyeH * 1.88, ex + eyeW * 0.4, ey - eyeH * 1.88, ex + eyeW * 0.94, ey - eyeH * 1.02);
        ctx.stroke();
      });
    } else if (has(lids, '单') || has(lids, '内')) {
      blurred(ctx, 1.2, function () {
        ctx.strokeStyle = 'rgba(80,50,32,.4)'; ctx.lineWidth = 1.8;
        ctx.beginPath(); ctx.moveTo(ex - eyeW * 0.8, ey - eyeH * 1.25);
        ctx.bezierCurveTo(ex - eyeW * 0.3, ey - eyeH * 1.55, ex + eyeW * 0.3, ey - eyeH * 1.55, ex + eyeW * 0.86, ey - eyeH * 1.2);
        ctx.stroke();
      });
    }
    ctx.restore();
  }
  /* 写实眉毛（柔边底形 + 细毛发丝） */
  function drawBrowReal(ctx, bx, by, dir, pal, thick, style, rnd) {
    ctx.save();
    ctx.lineCap = 'round';
    function browPath(c) {
      c.beginPath();
      if (has(style, '剑')) { c.moveTo(bx - dir * 24, by + 4); c.lineTo(bx + dir * 32, by - 9); }
      else if (has(style, '一字')) { c.moveTo(bx - dir * 26, by + 1); c.lineTo(bx + dir * 32, by + 1); }
      else if (has(style, '八字')) { c.moveTo(bx - dir * 22, by - 7); c.lineTo(bx + dir * 30, by + 6); }
      else if (has(style, '细') || has(style, '柳叶')) { c.moveTo(bx - dir * 24, by + 5); c.quadraticCurveTo(bx + dir * 2, by - 10, bx + dir * 32, by + 2); }
      else { c.moveTo(bx - dir * 24, by + 6); c.quadraticCurveTo(bx + dir * 2, by - 11, bx + dir * 32, by + 2); }
    }
    blurred(ctx, 1.6, function () {
      ctx.strokeStyle = hexA(pal.base, 0.5); ctx.lineWidth = thick ? 10 : 6.5;
      browPath(ctx); ctx.stroke();
    });
    ctx.strokeStyle = hexA(pal.base, 0.55); ctx.lineWidth = thick ? 6 : 3.6;
    browPath(ctx); ctx.stroke();
    var n = thick ? 34 : 20;
    for (var i = 0; i < n; i++) {
      var t = i / (n - 1);
      var px = bx - dir * 22 + dir * 52 * t;
      var py = by + 4 - 9 * Math.sin(t * Math.PI) + (rnd() - 0.5) * (thick ? 9 : 5) + (has(style, '八字') ? (t * 10 - 3) : 0);
      ctx.strokeStyle = i % 4 === 0 ? hexA(pal.light, 0.4) : hexA(pal.dark, 0.45);
      ctx.lineWidth = 0.8 + rnd() * 0.9;
      ctx.beginPath(); ctx.moveTo(px, py + (rnd() - 0.5) * 3); ctx.lineTo(px + dir * 4.5 + (rnd() - 0.5) * 2, py - 3.2 - rnd() * 2.4); ctx.stroke();
    }
    ctx.restore();
  }
  function facePath(ctx, shape, cx, cy) {
    ctx.beginPath();
    if (has(shape, '方')) {
      ctx.moveTo(cx - 94, cy - 70); ctx.quadraticCurveTo(cx - 98, cy - 108, cx - 60, cy - 112);
      ctx.lineTo(cx + 60, cy - 112); ctx.quadraticCurveTo(cx + 98, cy - 108, cx + 94, cy - 70);
      ctx.lineTo(cx + 90, cy + 70); ctx.quadraticCurveTo(cx + 86, cy + 108, cx + 48, cy + 112);
      ctx.lineTo(cx - 48, cy + 112); ctx.quadraticCurveTo(cx - 86, cy + 108, cx - 90, cy + 70);
      ctx.closePath();
    } else if (has(shape, '长')) {
      ctx.moveTo(cx, cy - 130); ctx.bezierCurveTo(cx + 74, cy - 130, cx + 83, cy - 56, cx + 80, cy + 10);
      ctx.bezierCurveTo(cx + 76, cy + 78, cx + 42, cy + 130, cx, cy + 132);
      ctx.bezierCurveTo(cx - 42, cy + 130, cx - 76, cy + 78, cx - 80, cy + 10);
      ctx.bezierCurveTo(cx - 83, cy - 56, cx - 74, cy - 130, cx, cy - 130); ctx.closePath();
    } else if (has(shape, '瓜子') || has(shape, '心')) {
      ctx.moveTo(cx, cy - 114); ctx.bezierCurveTo(cx + 84, cy - 114, cx + 96, cy - 30, cx + 78, cy + 32);
      ctx.bezierCurveTo(cx + 62, cy + 90, cx + 22, cy + 128, cx, cy + 136);
      ctx.bezierCurveTo(cx - 22, cy + 128, cx - 62, cy + 90, cx - 78, cy + 32);
      ctx.bezierCurveTo(cx - 96, cy - 30, cx - 84, cy - 114, cx, cy - 114); ctx.closePath();
    } else if (has(shape, '菱')) {
      ctx.moveTo(cx, cy - 122); ctx.bezierCurveTo(cx + 52, cy - 108, cx + 92, cy - 36, cx + 78, cy + 24);
      ctx.bezierCurveTo(cx + 62, cy + 88, cx + 22, cy + 126, cx, cy + 132);
      ctx.bezierCurveTo(cx - 22, cy + 126, cx - 62, cy + 88, cx - 78, cy + 24);
      ctx.bezierCurveTo(cx - 92, cy - 36, cx - 52, cy - 108, cx, cy - 122); ctx.closePath();
    } else if (has(shape, '鹅蛋')) {
      ctx.moveTo(cx, cy - 124); ctx.bezierCurveTo(cx + 72, cy - 124, cx + 88, cy - 50, cx + 82, cy + 16);
      ctx.bezierCurveTo(cx + 76, cy + 84, cx + 40, cy + 126, cx, cy + 128);
      ctx.bezierCurveTo(cx - 40, cy + 126, cx - 76, cy + 84, cx - 82, cy + 16);
      ctx.bezierCurveTo(cx - 88, cy - 50, cx - 72, cy - 124, cx, cy - 124); ctx.closePath();
    } else {
      ctx.ellipse(cx, cy + 2, 98, 110, 0, 0, Math.PI * 2);
    }
  }

  /* ------------------------------------------------------------- 写实铅笔素描渲染辅助 */
  function gr(a) { return 'rgba(38,36,34,' + a + ')'; }
  function darkFactorOfColor(hex) {
    var h = str(hex).replace('#', '');
    if (h.length === 3) h = h[0] + h[0] + h[1] + h[1] + h[2] + h[2];
    var n = parseInt(h, 16);
    if (isNaN(n)) return 0.4;
    var lum = 0.299 * ((n >> 16) & 255) + 0.587 * ((n >> 8) & 255) + 0.114 * (n & 255);
    return Math.max(0, Math.min(1, 1 - lum / 255));
  }
  function graphiteHairPal(colorName) {
    if (has(colorName, '白') || has(colorName, '花白')) return { base: '#8b8782', light: '#bcb8b1', dark: '#58544f' };
    if (has(colorName, '黄')) return { base: '#6b6660', light: '#99948d', dark: '#3e3a36' };
    return { base: '#2e2b29', light: '#5c5751', dark: '#131110' };
  }
  function paperBg(ctx, W, H, rnd) {
    ctx.fillStyle = '#f4f0e7'; ctx.fillRect(0, 0, W, H);
    var vg = ctx.createRadialGradient(W / 2, H * 0.44, 60, W / 2, H * 0.5, W * 0.78);
    vg.addColorStop(0, 'rgba(255,255,255,.30)'); vg.addColorStop(1, 'rgba(104,94,78,.22)');
    ctx.fillStyle = vg; ctx.fillRect(0, 0, W, H);
    for (var i = 0; i < 2600; i++) {
      ctx.fillStyle = rnd() > 0.5 ? 'rgba(116,104,88,.055)' : 'rgba(255,255,255,.07)';
      ctx.fillRect(rnd() * W, rnd() * H, 1 + rnd() * 1.4, 1 + rnd() * 1.4);
    }
  }
  /* 铅笔排线（可配合裁剪路径） */
  function hatchRegion(ctx, clipFn, box, angle, gap, alpha, lw, rnd) {
    ctx.save();
    ctx.beginPath(); clipFn(ctx); ctx.clip();
    var ccx = (box[0] + box[1]) / 2, ccy = (box[2] + box[3]) / 2;
    var r = Math.hypot(box[1] - box[0], box[3] - box[2]) / 2 + 30;
    ctx.translate(ccx, ccy); ctx.rotate(angle || -0.62);
    ctx.strokeStyle = gr(alpha || 0.18); ctx.lineWidth = lw || 1;
    for (var yy = -r; yy < r; yy += (gap || 5)) {
      var j1 = (rnd() - 0.5) * 1.8, j2 = (rnd() - 0.5) * 1.8;
      ctx.beginPath(); ctx.moveTo(-r, yy + j1); ctx.lineTo(r, yy + j2); ctx.stroke();
    }
    ctx.restore();
  }
  /* 铅笔双线（带轻微抖动，模拟手绘笔触） */
  function pencilLine(ctx, drawPath, lw, alpha, rnd) {
    for (var pass = 0; pass < 2; pass++) {
      ctx.save();
      ctx.strokeStyle = gr(alpha * (pass ? 0.55 : 0.95));
      ctx.lineWidth = lw * (pass ? 0.65 : 1);
      ctx.lineCap = 'round'; ctx.lineJoin = 'round';
      ctx.translate((rnd() - 0.5) * 1.8, (rnd() - 0.5) * 1.8);
      ctx.beginPath(); drawPath(ctx); ctx.stroke();
      ctx.restore();
    }
  }
  /* 通用素描滤镜：把彩色矢量绘制转换为铅笔画风（灰度纸底 + 铅笔明暗 + 排线 + 勾边） */
  function sketchify(cv) {
    try {
      var ctx = cv.getContext('2d');
      var W = cv.width, H = cv.height;
      var img = ctx.getImageData(0, 0, W, H);
      var d = img.data;
      var gray = new Float32Array(W * H);
      var i, j;
      for (i = 0, j = 0; i < d.length; i += 4, j++) gray[j] = 0.299 * d[i] + 0.587 * d[i + 1] + 0.114 * d[i + 2];
      var out = ctx.createImageData(W, H);
      var o = out.data;
      var pR = 244, pG = 239, pB = 230;
      for (var y = 0; y < H; y++) {
        for (var x = 0; x < W; x++) {
          var idx = y * W + x, l = gray[idx];
          var gx = 0, gy = 0;
          if (x > 0 && x < W - 1 && y > 0 && y < H - 1) {
            var a = gray[idx - W - 1], b = gray[idx - W], c = gray[idx - W + 1];
            var dd = gray[idx - 1], f2 = gray[idx + 1];
            var g = gray[idx + W - 1], h = gray[idx + W], k = gray[idx + W + 1];
            gx = (c + 2 * f2 + k) - (a + 2 * dd + g);
            gy = (g + 2 * h + k) - (a + 2 * b + c);
          }
          var edge = Math.hypot(gx, gy) / 230;
          if (edge > 1) edge = 1;
          var dark = (250 - l) / 235;
          if (dark < 0) dark = 0; if (dark > 1) dark = 1;
          var hatch = 0.5 + 0.5 * Math.sin(x * 0.85 + y * 0.55 + Math.sin(y * 0.13) * 1.8);
          var hatch2 = 0.5 + 0.5 * Math.sin(x * 0.5 - y * 0.82 + Math.sin(x * 0.11) * 1.5);
          var tone = dark * 0.66 + dark * dark * (0.30 * hatch + 0.12 * hatch2) + edge * 0.62;
          if (tone > 1) tone = 1;
          var grain = (Math.sin(x * 12.9898 + y * 78.233) * 43758.5453 % 1 - 0.5) * 0.05;
          var pp = 1 - tone * 0.84 + grain;
          var q = idx * 4;
          o[q] = pR * pp > 255 ? 255 : (pR * pp < 0 ? 0 : pR * pp);
          o[q + 1] = pG * pp > 255 ? 255 : (pG * pp < 0 ? 0 : pG * pp);
          o[q + 2] = pB * pp > 255 ? 255 : (pB * pp < 0 ? 0 : pB * pp);
          o[q + 3] = 255;
        }
      }
      ctx.putImageData(out, 0, 0);
    } catch (e0) {}
  }

  function drawSuspect(ctx, W, H, f, opt) {
    /* ===== 写实铅笔/炭笔素描风格嫌疑人画像（纸面 + 石墨明暗 + 排线 + 写实五官比例） ===== */
    var cx = W / 2, cy = H * 0.405;
    var fs = str((opt && opt.name) || '') + '|' + str(f.gender) + str(f.face_shape) + str(f.hair_style) + str(f.glasses);
    var seed = 1; for (var si = 0; si < fs.length; si++) seed = (seed * 131 + fs.charCodeAt(si)) >>> 0;
    var rnd = ptRand(seed);
    var toneName = str(f.skin_tone).trim();
    var skinMul = (toneName === '偏黑' || toneName === '黝黑') ? 1.35 : ((toneName === '白皙' || toneName === '偏白') ? 0.82 : 1.0);
    var hp = graphiteHairPal(str(f.hair_color));
    var hs = str(f.hair_style), gl = str(f.glasses), hat = str(f.hat), mask = str(f.mask), ex = str(f.expression), sm = str(f.scar_mark);
    var clothSrc = [str(f.clothing_top), str(f.clothing_outer), str(f.clothing), str(f.clothing_style), str(f.clothing_pattern)].join(' ');
    var clothBase = colorFromText(clothSrc, '#4a4f59');
    var clothDark = darkFactorOfColor(clothBase);
    var jawW = has(f.face_shape, '方') ? 1.05 : (has(f.face_shape, '瓜子') || has(f.face_shape, '心') ? 0.9 : (has(f.face_shape, '长') ? 0.93 : (has(f.face_shape, '菱') ? 1.0 : (has(f.face_shape, '鹅蛋') ? 0.97 : 1.02))));
    var faceH = has(f.face_shape, '长') ? 1.06 : (has(f.face_shape, '圆') ? 0.98 : 1.0);
    var fx = 1.04;
    var fat = has(f.build, '胖') || has(f.build, '壮') || has(f.build, '健壮');
    var thin = !fat && has(f.build, '瘦');
    var bw = fat ? 1.12 : (thin ? 0.93 : 1.0);
    var shY = H * 0.735;

    /* 素描纸底 + 淡背景调子 */
    paperBg(ctx, W, H, rnd);
    softBlob(ctx, cx, cy + 16, 225, 236, 'rgba(255,255,255,.55)');
    blurred(ctx, 14, function () { softBlob(ctx, cx, H * 0.62, 210, 200, 'rgba(72,66,58,.10)'); });

    /* ===== 肩部与衣着（铅笔灰调 + 排线 + 褶皱阴影） ===== */
    var cTone = 0.09 + clothDark * 0.44;
    ctx.save();
    var cg = ctx.createLinearGradient(cx - 210, 0, cx + 210, 0);
    cg.addColorStop(0, gr(cTone + 0.13)); cg.addColorStop(0.3, gr(cTone * 0.8)); cg.addColorStop(0.5, gr(cTone * 0.6)); cg.addColorStop(0.72, gr(cTone * 0.8)); cg.addColorStop(1, gr(cTone + 0.13));
    ctx.fillStyle = cg;
    ctx.beginPath();
    ctx.moveTo(cx - 216 * bw, H + 10);
    ctx.bezierCurveTo(cx - 212 * bw, H * 0.82, cx - 152 * bw, shY + 14, cx - 56, shY);
    ctx.lineTo(cx + 56, shY);
    ctx.bezierCurveTo(cx + 152 * bw, shY + 14, cx + 212 * bw, H * 0.82, cx + 216 * bw, H + 10);
    ctx.closePath(); ctx.fill();
    hatchRegion(ctx, function (c) {
      c.moveTo(cx - 216 * bw, H + 10); c.bezierCurveTo(cx - 212 * bw, H * 0.82, cx - 152 * bw, shY + 14, cx - 56, shY);
      c.lineTo(cx + 56, shY); c.bezierCurveTo(cx + 152 * bw, shY + 14, cx + 212 * bw, H * 0.82, cx + 216 * bw, H + 10); c.closePath();
    }, [cx - 216, cx + 216, shY, H], -0.62, 4.6, 0.13 + clothDark * 0.13, 1.0, rnd);
    ctx.save();
    ctx.beginPath();
    ctx.moveTo(cx - 216 * bw, H + 10); ctx.bezierCurveTo(cx - 212 * bw, H * 0.82, cx - 152 * bw, shY + 14, cx - 56, shY);
    ctx.lineTo(cx + 56, shY); ctx.bezierCurveTo(cx + 152 * bw, shY + 14, cx + 212 * bw, H * 0.82, cx + 216 * bw, H + 10); ctx.closePath(); ctx.clip();
    blurred(ctx, 8, function () {
      softBlob(ctx, cx - 122 * bw, shY + 40, 78, 46, 'rgba(255,255,255,.40)');
      softBlob(ctx, cx - 176 * bw, H * 0.94, 36, 76, gr(0.45), 0.2);
      softBlob(ctx, cx + 176 * bw, H * 0.94, 36, 76, gr(0.45), -0.2);
      softBlob(ctx, cx, H * 0.92, 90, 36, gr(0.26));
      softBlob(ctx, cx - 64, H * 0.86, 15, 58, gr(0.30), 0.18);
      softBlob(ctx, cx + 70, H * 0.86, 15, 58, gr(0.30), -0.18);
    });
    ctx.restore();
    ctx.restore();
    /* 内搭 V 领留白 + 铅笔线 */
    ctx.fillStyle = '#f6f3ec';
    ctx.beginPath(); ctx.moveTo(cx - 40, shY - 1); ctx.quadraticCurveTo(cx - 18, shY + 34, cx, shY + 40); ctx.quadraticCurveTo(cx + 18, shY + 34, cx + 40, shY - 1); ctx.closePath(); ctx.fill();
    pencilLine(ctx, function (c) { c.moveTo(cx - 40, shY - 1); c.quadraticCurveTo(cx - 18, shY + 34, cx, shY + 40); c.quadraticCurveTo(cx + 18, shY + 34, cx + 40, shY - 1); }, 1.7, 0.5, rnd);
    if (has(clothSrc, '外套') || has(clothSrc, '夹克') || has(clothSrc, '连帽') || has(clothSrc, '西服') || has(clothSrc, '大衣') || has(clothSrc, '风衣')) {
      pencilLine(ctx, function (c) { c.moveTo(cx - 52, shY + 4); c.lineTo(cx - 24, shY + 82); c.lineTo(cx - 42, shY + 56); }, 2.0, 0.55, rnd);
      pencilLine(ctx, function (c) { c.moveTo(cx + 52, shY + 4); c.lineTo(cx + 24, shY + 82); c.lineTo(cx + 42, shY + 56); }, 2.0, 0.55, rnd);
      pencilLine(ctx, function (c) { c.moveTo(cx, shY + 40); c.lineTo(cx, H - 4); }, 1.3, 0.32, rnd);
    }
    if (has(clothSrc, '条纹') || has(clothSrc, '格子')) {
      ctx.save(); ctx.beginPath(); ctx.rect(cx - 220, shY - 4, 440, H - shY + 8); ctx.clip();
      ctx.strokeStyle = gr(0.26); ctx.lineWidth = 2.2;
      for (var sx = -224; sx < 230; sx += 30) { ctx.beginPath(); ctx.moveTo(cx + sx, shY - 6); ctx.lineTo(cx + sx + 26, H); ctx.stroke(); }
      if (has(clothSrc, '格子')) { for (var gy2 = shY + 14; gy2 < H; gy2 += 30) { ctx.beginPath(); ctx.moveTo(cx - 220, gy2); ctx.lineTo(cx + 220, gy2 + 6); ctx.stroke(); } }
      ctx.restore();
    }
    if (has(clothSrc, '警') || has(clothSrc, '制服')) {
      pencilLine(ctx, function (c) { rr(c, cx - 104 * bw, shY + 40, 62, 20, 4); }, 1.5, 0.5, rnd);
      ctx.fillStyle = gr(0.36); ctx.fillRect(cx - 42 * bw, shY + 62, 86, 7);
    }
    if (has(clothSrc, '连帽') || has(clothSrc, '卫衣')) {
      pencilLine(ctx, function (c) { c.moveTo(cx - 22, shY + 8); c.lineTo(cx - 25, shY + 66); c.moveTo(cx + 22, shY + 8); c.lineTo(cx + 25, shY + 66); }, 2.4, 0.5, rnd);
    }
    if (has(str(f.bag), '背') || has(str(f.bag), '包')) {
      ctx.strokeStyle = gr(0.5); ctx.lineWidth = 20; ctx.lineCap = 'round';
      ctx.beginPath(); ctx.moveTo(cx - 150 * bw, shY + 26); ctx.lineTo(cx - 112 * bw, H); ctx.moveTo(cx + 150 * bw, shY + 26); ctx.lineTo(cx + 112 * bw, H); ctx.stroke();
      ctx.strokeStyle = 'rgba(255,255,255,.22)'; ctx.lineWidth = 4;
      ctx.beginPath(); ctx.moveTo(cx - 154 * bw, shY + 30); ctx.lineTo(cx - 116 * bw, H); ctx.stroke();
    }

    /* ===== 后发（长发/马尾/波波/双马尾/盘发/卷发/脏辫，炭笔发丝） ===== */
    var longBack = !has(hs, '光头') && (has(hs, '长发') || has(hs, '马尾') || has(hs, '波波') || has(hs, '双马尾') || has(hs, '盘发') || has(hs, '卷发') || has(hs, '脏辫'));
    if (longBack) {
      blurred(ctx, 1.0, function () {
        fillHairPath(ctx, function (c) {
          c.moveTo(cx - 88, cy - 66);
          c.bezierCurveTo(cx - 122, cy + 20, cx - 116, cy + 120, cx - 100, cy + 168);
          c.quadraticCurveTo(cx - 86, cy + 158, cx - 74, cy + 152);
          c.bezierCurveTo(cx - 88, cy + 70, cx - 84, cy - 16, cx - 78, cy - 64);
          c.closePath();
          c.moveTo(cx + 88, cy - 66);
          c.bezierCurveTo(cx + 122, cy + 20, cx + 116, cy + 120, cx + 100, cy + 168);
          c.quadraticCurveTo(cx + 86, cy + 158, cx + 74, cy + 152);
          c.bezierCurveTo(cx + 88, cy + 70, cx + 84, cy - 16, cx + 78, cy - 64);
          c.closePath();
        }, cx, cy - 70, cy + 170, hp, rnd, 0, 44);
      });
      if (has(hs, '双马尾')) {
        blurred(ctx, 1.0, function () {
          fillHairPath(ctx, function (c) { c.ellipse(cx - 108, cy + 52, 24, 68, -0.22, 0, Math.PI * 2); c.closePath(); }, cx, cy - 16, cy + 120, hp, rnd, 0, 18);
          fillHairPath(ctx, function (c) { c.ellipse(cx + 108, cy + 52, 24, 68, 0.22, 0, Math.PI * 2); c.closePath(); }, cx, cy - 16, cy + 120, hp, rnd, 0, 18);
        });
      }
      if (has(hs, '马尾')) {
        fillHairPath(ctx, function (c) { c.moveTo(cx - 8, cy - 136); c.bezierCurveTo(cx + 60, cy - 156, cx + 74, cy - 60, cx + 38, cy - 22); c.bezierCurveTo(cx + 32, cy - 70, cx + 20, cy - 108, cx - 12, cy - 118); c.closePath(); }, cx, cy - 150, cy - 10, hp, rnd, 0, 26);
      }
    }

    /* ===== 脖颈（留白 + 下巴重影 + 颈侧排线） ===== */
    ctx.save();
    ctx.beginPath();
    ctx.moveTo(cx - 28, cy + 74); ctx.lineTo(cx + 28, cy + 74);
    ctx.bezierCurveTo(cx + 30, cy + 120, cx + 32, shY - 30, cx + 37, shY + 2);
    ctx.lineTo(cx - 37, shY + 2);
    ctx.bezierCurveTo(cx - 32, shY - 30, cx - 30, cy + 120, cx - 28, cy + 74);
    ctx.closePath();
    ctx.fillStyle = 'rgba(246,242,234,.9)'; ctx.fill();
    ctx.save(); ctx.clip();
    blurred(ctx, 6, function () {
      softBlob(ctx, cx, cy + 104, 46, 26, gr(0.50 * skinMul));
      softBlob(ctx, cx - 27, cy + 140, 9, 42, gr(0.34), 0.05);
      softBlob(ctx, cx + 27, cy + 140, 9, 42, gr(0.34), -0.05);
    });
    hatchRegion(ctx, function (c) { c.rect(cx - 42, cy + 112, 20, 120); }, [cx - 42, cx - 22, cy + 112, shY], -1.2, 4.4, 0.18 * skinMul, 0.9, rnd);
    hatchRegion(ctx, function (c) { c.rect(cx + 22, cy + 112, 20, 120); }, [cx + 22, cx + 42, cy + 112, shY], -1.2, 4.4, 0.18 * skinMul, 0.9, rnd);
    ctx.restore();
    pencilLine(ctx, function (c) { c.moveTo(cx - 28, cy + 78); c.bezierCurveTo(cx - 30, cy + 120, cx - 32, shY - 30, cx - 37, shY + 2); }, 1.8, 0.42, rnd);
    pencilLine(ctx, function (c) { c.moveTo(cx + 28, cy + 78); c.bezierCurveTo(cx + 30, cy + 120, cx + 32, shY - 30, cx + 37, shY + 2); }, 1.8, 0.42, rnd);
    ctx.restore();

    /* ===== 耳朵 ===== */
    var bigEar = has(f.ears, '招风');
    [[-1, cx - 95 * jawW * fx], [1, cx + 95 * jawW * fx]].forEach(function (pe) {
      var dir = pe[0], exx = pe[1];
      ctx.save(); ctx.translate(exx, cy + 8); ctx.scale(bigEar ? 1.3 : 1, 1);
      ctx.fillStyle = 'rgba(246,242,233,.92)';
      ctx.beginPath(); ctx.ellipse(0, 0, 16, 28, dir * 0.1, 0, Math.PI * 2); ctx.fill();
      ctx.save(); ctx.beginPath(); ctx.ellipse(0, 0, 16, 28, dir * 0.1, 0, Math.PI * 2); ctx.clip();
      blurred(ctx, 5, function () { softBlob(ctx, dir * 3, 2, 11, 20, gr(0.42)); softBlob(ctx, dir * -3, 2, 6, 14, 'rgba(255,255,255,.5)'); });
      hatchRegion(ctx, function (c) { c.rect(-18, -30, 36, 60); }, [-18, 18, -30, 30], -0.9, 4.2, 0.16, 0.8, rnd);
      ctx.restore();
      pencilLine(ctx, function (c) { c.ellipse(0, 0, 16, 28, dir * 0.1, 0, Math.PI * 2); }, 1.8, 0.5, rnd);
      pencilLine(ctx, function (c) { c.arc(dir * 1, 1, 9, Math.PI * 0.4, Math.PI * 1.55); }, 1.4, 0.4, rnd);
      ctx.restore();
    });

    /* ===== 脸部轮廓与石墨明暗（柔边涂抹 + 侧面排线） ===== */
    ctx.save();
    ctx.translate(cx, cy); ctx.scale(jawW * fx, faceH);
    facePath(ctx, f.face_shape, 0, 0);
    ctx.fillStyle = 'rgba(248,244,237,.94)'; ctx.fill();
    ctx.save(); ctx.clip();
    blurred(ctx, 9, function () {
      softBlob(ctx, -8, -78, 60, 30, 'rgba(255,255,255,.65)');
      softBlob(ctx, -58, 44, 36, 54, gr(0.24 * skinMul));
      softBlob(ctx, 58, 44, 36, 54, gr(0.24 * skinMul));
      softBlob(ctx, 0, 132, 98, 44, gr(0.36 * skinMul));
      softBlob(ctx, -76, -4, 28, 78, gr(0.26 * skinMul));
      softBlob(ctx, 76, -4, 28, 78, gr(0.26 * skinMul));
      softBlob(ctx, -54, -6, 42, 24, gr(0.34 * skinMul));
      softBlob(ctx, 54, -6, 42, 24, gr(0.34 * skinMul));
      softBlob(ctx, -58, 96, 34, 16, gr(0.22 * skinMul), 0.5);
      softBlob(ctx, 58, 96, 34, 16, gr(0.22 * skinMul), -0.5);
    });
    hatchRegion(ctx, function (c) { c.rect(-86, -24, 22, 120); }, [-86, -64, -24, 96], -1.05, 4.2, 0.14 * skinMul, 0.85, rnd);
    hatchRegion(ctx, function (c) { c.rect(64, -24, 22, 120); }, [64, 86, -24, 96], -1.05, 4.2, 0.14 * skinMul, 0.85, rnd);
    ctx.restore();
    ctx.restore();
    /* 脸轮廓铅笔线（双线轻描） */
    pencilLine(ctx, function (c) {
      c.save(); c.translate(cx, cy); c.scale(jawW * fx, faceH);
      if (has(f.face_shape, '方')) { c.moveTo(-94, -70); c.quadraticCurveTo(-98, -108, -60, -112); c.lineTo(60, -112); c.quadraticCurveTo(98, -108, 94, -70); c.lineTo(90, 70); c.quadraticCurveTo(86, 108, 48, 112); c.lineTo(-48, 112); c.quadraticCurveTo(-86, 108, -90, 70); c.closePath(); }
      else if (has(f.face_shape, '长')) { c.moveTo(0, -130); c.bezierCurveTo(74, -130, 83, -56, 80, 10); c.bezierCurveTo(76, 78, 42, 130, 0, 132); c.bezierCurveTo(-42, 130, -76, 78, -80, 10); c.bezierCurveTo(-83, -56, -74, -130, 0, -130); c.closePath(); }
      else if (has(f.face_shape, '瓜子') || has(f.face_shape, '心')) { c.moveTo(0, -114); c.bezierCurveTo(84, -114, 96, -30, 78, 32); c.bezierCurveTo(62, 90, 22, 128, 0, 136); c.bezierCurveTo(-22, 128, -62, 90, -78, 32); c.bezierCurveTo(-96, -30, -84, -114, 0, -114); c.closePath(); }
      else if (has(f.face_shape, '菱')) { c.moveTo(0, -122); c.bezierCurveTo(52, -108, 92, -36, 78, 24); c.bezierCurveTo(62, 88, 22, 126, 0, 132); c.bezierCurveTo(-22, 126, -62, 88, -78, 24); c.bezierCurveTo(-92, -36, -52, -108, 0, -122); c.closePath(); }
      else if (has(f.face_shape, '鹅蛋')) { c.moveTo(0, -124); c.bezierCurveTo(72, -124, 88, -50, 82, 16); c.bezierCurveTo(76, 84, 40, 126, 0, 128); c.bezierCurveTo(-40, 126, -76, 84, -82, 16); c.bezierCurveTo(-88, -50, -72, -124, 0, -124); c.closePath(); }
      else { c.ellipse(0, 2, 98, 110, 0, 0, Math.PI * 2); }
      c.restore();
    }, 2.0, 0.42, rnd);

    /* ===== 眼睛与眉毛（石墨版，复用写实眼部结构） ===== */
    var irisCol = '#2f2b28';
    var eyeW = has(f.eyes, '大') ? 23.5 : (has(f.eyes, '小') ? 18 : 21);
    var eyeH = has(f.eyes, '小') ? 9 : (has(ex, '慌张') || has(ex, '凶狠') ? 12 : 10.5);
    var lids = str(f.eyelids) + ' ' + str(f.eyes);
    var eo = 43 * jawW;
    drawEyeReal(ctx, cx - eo, cy - 6, eyeW, eyeH, irisCol, lids);
    drawEyeReal(ctx, cx + eo, cy - 6, eyeW, eyeH, irisCol, lids);
    if (has(f.eyes, '下垂')) { ctx.strokeStyle = gr(0.5); ctx.lineWidth = 1.5; ctx.beginPath(); ctx.moveTo(cx - eo - eyeW - 2, cy - 4); ctx.lineTo(cx - eo - eyeW - 8, cy + 3); ctx.moveTo(cx + eo + eyeW + 2, cy - 4); ctx.lineTo(cx + eo + eyeW + 8, cy + 3); ctx.stroke(); }
    if (has(f.eyes, '上挑')) { ctx.strokeStyle = gr(0.5); ctx.lineWidth = 1.5; ctx.beginPath(); ctx.moveTo(cx - eo - eyeW - 2, cy - 8); ctx.lineTo(cx - eo - eyeW - 9, cy - 14); ctx.moveTo(cx + eo + eyeW + 2, cy - 8); ctx.lineTo(cx + eo + eyeW + 9, cy - 14); ctx.stroke(); }
    if (has(f.eyes, '三角')) { ctx.strokeStyle = gr(0.55); ctx.lineWidth = 1.5; ctx.beginPath(); ctx.moveTo(cx - eo - eyeW, cy - eyeH); ctx.lineTo(cx - eo - eyeW - 6, cy - eyeH - 6); ctx.moveTo(cx + eo + eyeW, cy - eyeH); ctx.lineTo(cx + eo + eyeW + 6, cy - eyeH - 6); ctx.stroke(); }
    var browUp = (has(ex, '慌张') ? -6 : 0) + (has(ex, '凶狠') || has(ex, '愤怒') ? 5 : 0);
    var browThick = has(f.eyebrows, '浓');
    drawBrowReal(ctx, cx - 41 * jawW, cy - 35 + browUp, -1, hp, browThick, str(f.eyebrows), rnd);
    drawBrowReal(ctx, cx + 41 * jawW, cy - 35 + browUp, 1, hp, browThick, str(f.eyebrows), rnd);
    if (has(f.forehead, '皱')) {
      blurred(ctx, 1.2, function () {
        ctx.strokeStyle = gr(0.42); ctx.lineWidth = 1.8; ctx.lineCap = 'round';
        ctx.beginPath(); ctx.moveTo(cx - 38, cy - 66); ctx.quadraticCurveTo(cx, cy - 72, cx + 38, cy - 66); ctx.stroke();
        ctx.beginPath(); ctx.moveTo(cx - 32, cy - 56); ctx.quadraticCurveTo(cx, cy - 61, cx + 32, cy - 56); ctx.stroke();
      });
    }

    /* ===== 鼻子（石墨柔边明暗 + 极少轮廓线） ===== */
    var n = str(f.nose);
    var tipY = cy + 46, nw2 = has(n, '宽') || has(n, '蒜头') ? 18 : 13;
    blurred(ctx, 4, function () {
      softBlob(ctx, cx - 12, cy + 22, 9, 34, gr(0.32 * skinMul), 0.08);
      softBlob(ctx, cx + 12, cy + 22, 9, 34, gr(0.32 * skinMul), -0.08);
      softBlob(ctx, cx - nw2, tipY - 1, 10, 8, gr(0.28 * skinMul));
      softBlob(ctx, cx + nw2, tipY - 1, 10, 8, gr(0.28 * skinMul));
      softBlob(ctx, cx, tipY + 7, 15, 6, gr(0.32 * skinMul));
      if (has(n, '塌')) softBlob(ctx, cx, cy + 14, 7, 26, gr(0.22));
      if (has(n, '朝天')) softBlob(ctx, cx, tipY - 5, 14, 6, gr(0.34));
      if (has(n, '钩')) softBlob(ctx, cx + 8, cy + 30, 8, 16, gr(0.3), -0.1);
    });
    softBlob(ctx, cx, cy + 18, 5, 34, 'rgba(255,255,255,.65)');
    softBlob(ctx, cx - 2, cy + 40, 8, 7, 'rgba(255,255,255,.55)');
    blurred(ctx, 1.2, function () {
      softBlob(ctx, cx - 10, tipY + 5, 6, 3.4, gr(0.66));
      softBlob(ctx, cx + 10, tipY + 5, 6, 3.4, gr(0.66));
    });
    pencilLine(ctx, function (c) { c.moveTo(cx - nw2 - 3, tipY - 3); c.quadraticCurveTo(cx - nw2 - 1, tipY + 7, cx - 5, tipY + 8); }, 1.6, 0.4, rnd);
    pencilLine(ctx, function (c) { c.moveTo(cx + nw2 + 3, tipY - 3); c.quadraticCurveTo(cx + nw2 + 1, tipY + 7, cx + 5, tipY + 8); }, 1.6, 0.4, rnd);
    softBlob(ctx, cx, cy + 64, 4, 9, gr(0.22));

    /* ===== 胡须底层（络腮 / 胡茬） ===== */
    if (has(f.beard, '络腮') || has(f.beard, '全须')) {
      ctx.save();
      ctx.beginPath();
      ctx.moveTo(cx - 90 * jawW * fx, cy + 32);
      ctx.bezierCurveTo(cx - 86 * jawW * fx, cy + 106, cx - 40, cy + 130, cx, cy + 132);
      ctx.bezierCurveTo(cx + 40, cy + 130, cx + 86 * jawW * fx, cy + 106, cx + 90 * jawW * fx, cy + 32);
      ctx.bezierCurveTo(cx + 62, cy + 68, cx + 42, cy + 84, cx, cy + 84);
      ctx.bezierCurveTo(cx - 42, cy + 84, cx - 62, cy + 68, cx - 90 * jawW * fx, cy + 32);
      ctx.closePath();
      ctx.fillStyle = 'rgba(56,52,48,.16)';
      blurred(ctx, 1.0, function () { ctx.fill(); });
      hatchRegion(ctx, function (c) { c.rect(cx - 96, cy + 44, 192, 92); }, [cx - 96, cx + 96, cy + 44, cy + 136], -0.7, 3.4, 0.24, 1.0, rnd);
      ctx.save(); ctx.clip();
      for (var bi = 0; bi < 170; bi++) {
        var bx2 = cx - 90 + rnd() * 180, by2 = cy + 50 + rnd() * 82;
        ctx.strokeStyle = bi % 3 === 0 ? gr(0.3) : gr(0.62); ctx.lineWidth = 0.9 + rnd() * 1.1;
        ctx.beginPath(); ctx.moveTo(bx2, by2); ctx.lineTo(bx2 + (rnd() - 0.5) * 3, by2 + 4 + rnd() * 4); ctx.stroke();
      }
      ctx.restore(); ctx.restore();
    } else if (has(f.beard, '胡茬')) {
      blurred(ctx, 5, function () { softBlob(ctx, cx, cy + 108, 48, 26, gr(0.16)); });
      for (var di = 0; di < 320; di++) {
        var dx2 = cx - 60 + rnd() * 120, dy2 = cy + 52 + rnd() * 74;
        var el = Math.sqrt(Math.pow((dx2 - cx) / 68, 2) + Math.pow((dy2 - (cy + 90)) / 44, 2));
        if (el > 1) continue;
        if (Math.abs(dx2 - cx) < 38 && dy2 > cy + 70 && dy2 < cy + 104) continue;
        ctx.fillStyle = gr(0.18 + rnd() * 0.22);
        ctx.fillRect(dx2, dy2, 1.3, 2.4);
      }
    }

    /* ===== 嘴（石墨唇线 + 上下唇灰调 + 留白高光） ===== */
    var thick = has(f.mouth, '厚') || has(f.lips, '厚');
    var thinL = has(f.mouth, '薄') || has(f.lips, '薄');
    var mw = has(f.mouth, '宽') ? 36 : (has(f.mouth, '小') ? 23 : 29);
    var curve = 0;
    if (has(f.mouth, '上扬') || has(ex, '微笑')) curve = -4.5;
    if (has(f.mouth, '下垂') || has(ex, '凶狠') || has(ex, '阴沉') || has(ex, '愤怒') || has(ex, '痛苦')) curve = 4.5;
    if (has(ex, '慌张')) curve = 3;
    var my = cy + 84;
    var th = thick ? 10 : (thinL ? 5.5 : 7.5);
    blurred(ctx, 1.3, function () {
      ctx.fillStyle = gr(0.42);
      ctx.beginPath();
      ctx.moveTo(cx - mw, my + curve * 0.25);
      ctx.bezierCurveTo(cx - mw * 0.62, my - th * 0.92, cx - mw * 0.26, my - th * 1.2, cx - mw * 0.09, my - th * 0.52);
      ctx.quadraticCurveTo(cx, my - th * 0.88, cx + mw * 0.09, my - th * 0.52);
      ctx.bezierCurveTo(cx + mw * 0.26, my - th * 1.2, cx + mw * 0.62, my - th * 0.92, cx + mw, my + curve * 0.25);
      ctx.quadraticCurveTo(cx + mw * 0.42, my + 3 + curve * 0.6, cx, my + 4 + curve * 0.7);
      ctx.quadraticCurveTo(cx - mw * 0.42, my + 3 + curve * 0.6, cx - mw, my + curve * 0.25);
      ctx.closePath(); ctx.fill();
      ctx.fillStyle = gr(0.26);
      ctx.beginPath();
      ctx.moveTo(cx - mw * 0.86, my + 2 + curve * 0.4);
      ctx.quadraticCurveTo(cx, my + (thick ? 22 : (thinL ? 14 : 17.5)), cx + mw * 0.86, my + 2 + curve * 0.4);
      ctx.quadraticCurveTo(cx + mw * 0.34, my + 6 + curve * 0.6, cx, my + 5 + curve * 0.7);
      ctx.quadraticCurveTo(cx - mw * 0.34, my + 6 + curve * 0.6, cx - mw * 0.86, my + 2 + curve * 0.4);
      ctx.closePath(); ctx.fill();
    });
    softBlob(ctx, cx - mw * 0.16, my + 10, mw * 0.28, 4, 'rgba(255,255,255,.5)');
    pencilLine(ctx, function (c) { c.moveTo(cx - mw, my + curve * 0.25); c.quadraticCurveTo(cx, my + 3 + curve * 0.72, cx + mw, my + curve * 0.25); }, 1.8, 0.55, rnd);
    if (has(f.mouth, '歪')) pencilLine(ctx, function (c) { c.moveTo(cx - mw + 3, my); c.lineTo(cx + mw - 3, my + 6); }, 1.5, 0.5, rnd);
    blurred(ctx, 2, function () {
      softBlob(ctx, cx - mw - 1, my + 2, 5, 5, gr(0.42));
      softBlob(ctx, cx + mw + 1, my + 2, 5, 5, gr(0.42));
      softBlob(ctx, cx, my + (thick ? 28 : 23), 24, 7, gr(0.26));
    });

    /* ===== 唇须 / 山羊胡（炭笔细毛） ===== */
    if (has(f.mustache, '八字') || has(f.mustache, '短须') || has(f.mustache, '一字') || has(f.beard, '八字胡') || has(f.beard, '全须')) {
      ctx.save();
      blurred(ctx, 1.4, function () {
        ctx.fillStyle = gr(0.5);
        if (has(f.mustache, '八字') || has(f.beard, '八字胡')) {
          [-1, 1].forEach(function (dir) {
            ctx.beginPath();
            ctx.moveTo(cx + dir * 4, my - th * 0.7);
            ctx.quadraticCurveTo(cx + dir * 26, my - th * 1.15, cx + dir * 42, my + 3);
            ctx.quadraticCurveTo(cx + dir * 24, my - 1, cx + dir * 6, my + 2);
            ctx.closePath(); ctx.fill();
          });
        } else {
          ctx.beginPath(); ctx.ellipse(cx - 18, my - th * 0.85, 17, 5, 0.08, 0, Math.PI * 2); ctx.fill();
          ctx.beginPath(); ctx.ellipse(cx + 18, my - th * 0.85, 17, 5, -0.08, 0, Math.PI * 2); ctx.fill();
        }
      });
      for (var mi2 = 0; mi2 < 46; mi2++) {
        var mx2 = cx - 30 + rnd() * 60, my2 = my - th * 0.7 + (rnd() - 0.5) * 6;
        ctx.strokeStyle = gr(0.4 + rnd() * 0.25); ctx.lineWidth = 0.9 + rnd();
        ctx.beginPath(); ctx.moveTo(mx2, my2); ctx.lineTo(mx2 + (rnd() - 0.5) * 5, my2 + 3 + rnd() * 3); ctx.stroke();
      }
      ctx.restore();
    }
    if (has(f.beard, '山羊')) {
      ctx.save();
      blurred(ctx, 1.6, function () {
        ctx.fillStyle = gr(0.55);
        ctx.beginPath(); ctx.moveTo(cx - 15, my + 22); ctx.quadraticCurveTo(cx, my + 56, cx + 15, my + 22); ctx.closePath(); ctx.fill();
      });
      for (var gi2 = 0; gi2 < 26; gi2++) {
        var gx2 = cx - 12 + rnd() * 24, gy2 = my + 24 + rnd() * 22;
        ctx.strokeStyle = gr(0.4 + rnd() * 0.2); ctx.lineWidth = 1;
        ctx.beginPath(); ctx.moveTo(gx2, gy2); ctx.lineTo(gx2 + (rnd() - 0.5) * 3, gy2 + 5 + rnd() * 4); ctx.stroke();
      }
      ctx.restore();
    }

    /* ===== 前发（炭笔发片 + 发丝） ===== */
    if (!has(hs, '光头')) {
      if (has(hs, '爆炸头') || has(hs, '卷发')) {
        var big = has(hs, '爆炸头');
        var cl = big ? 12 : 9, cr = big ? 38 : 27;
        for (var hi2 = 0; hi2 < cl; hi2++) {
          var ang = Math.PI * (1.02 + hi2 * (0.98 / (cl - 1)));
          var hx = cx + Math.cos(ang) * (big ? 88 : 94), hy2 = (cy - 34) + Math.sin(ang) * (big ? 106 : 94);
          var hgc = ctx.createRadialGradient(hx - cr * 0.3, hy2 - cr * 0.35, 2, hx, hy2, cr);
          hgc.addColorStop(0, hp.light); hgc.addColorStop(0.55, hp.base); hgc.addColorStop(1, hp.dark);
          ctx.fillStyle = hgc; ctx.beginPath(); ctx.arc(hx, hy2, cr, 0, Math.PI * 2); ctx.fill();
          ctx.strokeStyle = gr(0.35); ctx.lineWidth = 1.3;
          for (var cs = 0; cs < 5; cs++) { ctx.beginPath(); ctx.arc(hx + (rnd() - 0.5) * cr * 0.6, hy2 + (rnd() - 0.5) * cr * 0.6, cr * 0.55, rnd() * 6.28, rnd() * 6.28 + 2.2); ctx.stroke(); }
        }
        ctx.fillStyle = hp.base; ctx.beginPath(); ctx.ellipse(cx, cy - 66, 78, 24, 0, Math.PI, Math.PI * 2); ctx.fill();
      } else if (has(hs, '脏辫')) {
        ctx.save();
        for (var dbi = 0; dbi < 15; dbi++) {
          var tt = dbi / 14;
          var ang2 = Math.PI * (1.03 + tt * 0.94);
          var x0 = cx + Math.cos(ang2) * 86, y0 = (cy - 40) + Math.sin(ang2) * 90;
          var x1 = cx + Math.cos(ang2) * 102 + (rnd() - 0.5) * 12, y1 = (cy - 10) + Math.sin(ang2) * 102 + rnd() * 14;
          ctx.strokeStyle = hp.base; ctx.lineWidth = 8; ctx.lineCap = 'round';
          ctx.beginPath(); ctx.moveTo(x0, y0); ctx.quadraticCurveTo(x0 + (rnd() - 0.5) * 18, (y0 + y1) / 2, x1, y1); ctx.stroke();
          ctx.strokeStyle = gr(0.4); ctx.lineWidth = 1.8;
          ctx.beginPath(); ctx.moveTo(x0 - 2, y0); ctx.quadraticCurveTo(x0 + (rnd() - 0.5) * 18, (y0 + y1) / 2, x1 - 2, y1); ctx.stroke();
        }
        ctx.fillStyle = hp.base; ctx.beginPath(); ctx.ellipse(cx, cy - 96, 86, 42, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.restore();
      } else if (has(hs, '地中海')) {
        fillHairPath(ctx, function (c) {
          c.moveTo(cx - 98, cy - 26); c.bezierCurveTo(cx - 100, cy - 82, cx - 80, cy - 104, cx - 54, cy - 108);
          c.bezierCurveTo(cx - 50, cy - 74, cx - 44, cy - 58, cx - 52, cy - 30); c.closePath();
          c.moveTo(cx + 98, cy - 26); c.bezierCurveTo(cx + 100, cy - 82, cx + 80, cy - 104, cx + 54, cy - 108);
          c.bezierCurveTo(cx + 50, cy - 74, cx + 44, cy - 58, cx + 52, cy - 30); c.closePath();
        }, cx, cy - 110, cy - 24, hp, rnd, 0, 26);
        blurred(ctx, 6, function () { softBlob(ctx, cx - 10, cy - 96, 46, 22, 'rgba(255,255,255,.6)'); });
      } else if (has(hs, '寸头') || has(hs, '平头') || has(hs, '刺猬头')) {
        var capPts = function (c) {
          c.moveTo(cx - 94, cy - 44);
          if (has(hs, '刺猬')) {
            c.lineTo(cx - 94, cy - 94);
            for (var sp = 0; sp < 12; sp++) {
              var sx2 = cx - 94 + sp * 16;
              c.lineTo(sx2 + 8, cy - (112 + (sp % 2) * 15 + rnd() * 6));
              c.lineTo(sx2 + 16, cy - 98);
            }
            c.lineTo(cx + 94, cy - 44);
          } else {
            c.bezierCurveTo(cx - 92, cy - 126, cx + 92, cy - 126, cx + 94, cy - 44);
          }
          c.quadraticCurveTo(cx + 58, cy - 86, cx, cy - 90);
          c.quadraticCurveTo(cx - 58, cy - 86, cx - 94, cy - 44);
          c.closePath();
        };
        fillHairPath(ctx, capPts, cx, cy - 130, cy - 44, hp, rnd, 0, has(hs, '刺猬') ? 56 : 30);
        if (has(hs, '寸头') || has(hs, '平头')) {
          for (var bi2 = 0; bi2 < 150; bi2++) {
            var bx3 = cx - 82 + rnd() * 164, by3 = cy - 120 + rnd() * 64;
            if (((bx3 - cx) * (bx3 - cx)) / (90 * 90) + ((by3 - (cy - 86)) * (by3 - (cy - 86))) / (44 * 44) > 1) continue;
            ctx.fillStyle = gr(0.22 + rnd() * 0.2);
            ctx.fillRect(bx3, by3, 1.5, 2.2);
          }
        }
      } else if (has(hs, '刘海')) {
        fillHairPath(ctx, function (c) {
          c.moveTo(cx - 98, cy - 34);
          c.bezierCurveTo(cx - 100, cy - 110, cx - 58, cy - 132, cx, cy - 132);
          c.bezierCurveTo(cx + 58, cy - 132, cx + 100, cy - 110, cx + 98, cy - 34);
          c.lineTo(cx + 80, cy - 40);
          c.quadraticCurveTo(cx + 64, cy - 50, cx + 44, cy - 44);
          c.quadraticCurveTo(cx + 22, cy - 56, cx, cy - 46);
          c.quadraticCurveTo(cx - 22, cy - 56, cx - 44, cy - 44);
          c.quadraticCurveTo(cx - 64, cy - 50, cx - 80, cy - 40);
          c.closePath();
        }, cx, cy - 132, cy - 36, hp, rnd, 0, 54);
      } else if (has(hs, '偏分') || has(hs, '背头')) {
        fillHairPath(ctx, function (c) {
          c.moveTo(cx - 98, cy - 32);
          c.bezierCurveTo(cx - 102, cy - 120, cx - 38, cy - 134, cx + 14, cy - 130);
          c.bezierCurveTo(cx + 78, cy - 126, cx + 102, cy - 90, cx + 98, cy - 34);
          c.quadraticCurveTo(cx + 74, cy - 76, cx + 38, cy - 70);
          c.quadraticCurveTo(cx - 8, cy - 96, cx - 42, cy - 66);
          c.quadraticCurveTo(cx - 72, cy - 66, cx - 98, cy - 32);
          c.closePath();
        }, cx, cy - 134, cy - 32, hp, rnd, -1, 62);
        pencilLine(ctx, function (c) { c.moveTo(cx - 22, cy - 126); c.quadraticCurveTo(cx + 26, cy - 100, cx + 40, cy - 70); }, 2.0, 0.45, rnd);
      } else if (has(hs, '长发') || has(hs, '波波') || has(hs, '双马尾') || has(hs, '盘发')) {
        fillHairPath(ctx, function (c) {
          c.moveTo(cx - 98, cy - 36);
          c.bezierCurveTo(cx - 100, cy - 110, cx - 54, cy - 134, cx, cy - 134);
          c.bezierCurveTo(cx + 54, cy - 134, cx + 100, cy - 110, cx + 98, cy - 36);
          c.quadraticCurveTo(cx + 86, cy - 80, cx + 48, cy - 90);
          c.quadraticCurveTo(cx + 16, cy - 100, cx - 4, cy - 94);
          c.quadraticCurveTo(cx - 38, cy - 100, cx - 68, cy - 78);
          c.quadraticCurveTo(cx - 86, cy - 62, cx - 98, cy - 36);
          c.closePath();
        }, cx, cy - 134, cy - 36, hp, rnd, 0, 56);
        blurred(ctx, 4, function () { softBlob(ctx, cx + 34, cy - 70, 26, 14, gr(0.22), 0.4); });
        if (has(hs, '丸子') || has(hs, '盘发')) {
          var bg2 = ctx.createRadialGradient(cx - 12, cy - 152, 3, cx, cy - 140, 40);
          bg2.addColorStop(0, hp.light); bg2.addColorStop(0.55, hp.base); bg2.addColorStop(1, hp.dark);
          ctx.fillStyle = bg2; ctx.beginPath(); ctx.arc(cx, cy - 142, 36, 0, Math.PI * 2); ctx.fill();
        }
      } else {
        var hpCap = function (c) {
          c.moveTo(cx - 98, cy - 34);
          c.bezierCurveTo(cx - 100, cy - 104, cx - 56, cy - 130, cx, cy - 130);
          c.bezierCurveTo(cx + 56, cy - 130, cx + 100, cy - 104, cx + 98, cy - 34);
          c.quadraticCurveTo(cx + 84, cy - 70, cx + 56, cy - 82);
          c.quadraticCurveTo(cx + 24, cy - 64, cx, cy - 72);
          c.quadraticCurveTo(cx - 24, cy - 64, cx - 56, cy - 82);
          c.quadraticCurveTo(cx - 84, cy - 70, cx - 98, cy - 34);
          c.closePath();
        };
        fillHairPath(ctx, hpCap, cx, cy - 130, cy - 34, hp, rnd, 0, 48);
        if (has(hs, '丸子') || has(hs, '盘发')) {
          var bg3 = ctx.createRadialGradient(cx - 12, cy - 150, 3, cx, cy - 138, 38);
          bg3.addColorStop(0, hp.light); bg3.addColorStop(0.55, hp.base); bg3.addColorStop(1, hp.dark);
          ctx.fillStyle = bg3; ctx.beginPath(); ctx.arc(cx, cy - 140, 34, 0, Math.PI * 2); ctx.fill();
        }
      }
      /* 鬓角碎发 */
      for (var bh = 0; bh < 18; bh++) {
        var side = bh % 2 === 0 ? -1 : 1;
        var bxp = cx + side * (86 + rnd() * 8), byp = cy - 66 + rnd() * 36;
        ctx.strokeStyle = gr(0.2 + rnd() * 0.16); ctx.lineWidth = 0.9;
        ctx.beginPath(); ctx.moveTo(bxp, byp); ctx.lineTo(bxp + side * 2, byp + 5 + rnd() * 4); ctx.stroke();
      }
    } else {
      softBlob(ctx, cx - 16, cy - 96, 34, 18, 'rgba(255,255,255,.35)', -0.3);
      softBlob(ctx, cx + 30, cy - 70, 22, 12, 'rgba(255,255,255,.22)', 0.2);
    }

    /* ===== 口罩 / 围巾（留白折叠 + 排线） ===== */
    if (has(mask, '口罩') || has(mask, '面罩')) {
      ctx.save();
      ctx.fillStyle = '#f7f4ee';
      ctx.beginPath();
      ctx.moveTo(cx - 64, cy + 22);
      ctx.quadraticCurveTo(cx, cy + 10, cx + 64, cy + 22);
      ctx.quadraticCurveTo(cx + 72, cy + 66, cx + 56, cy + 100);
      ctx.quadraticCurveTo(cx, cy + 122, cx - 56, cy + 100);
      ctx.quadraticCurveTo(cx - 72, cy + 66, cx - 64, cy + 22);
      ctx.closePath(); ctx.fill();
      ctx.save(); ctx.clip();
      blurred(ctx, 5, function () {
        softBlob(ctx, cx, cy + 108, 50, 18, gr(0.26));
        softBlob(ctx, cx - 54, cy + 60, 14, 40, gr(0.22));
        softBlob(ctx, cx + 54, cy + 60, 14, 40, gr(0.22));
      });
      hatchRegion(ctx, function (c) { c.rect(cx - 80, cy + 60, 160, 66); }, [cx - 80, cx + 80, cy + 60, cy + 126], -0.7, 4.4, 0.16, 0.85, rnd);
      ctx.restore();
      pencilLine(ctx, function (c) { c.moveTo(cx - 64, cy + 22); c.quadraticCurveTo(cx, cy + 10, cx + 64, cy + 22); c.quadraticCurveTo(cx + 72, cy + 66, cx + 56, cy + 100); c.quadraticCurveTo(cx, cy + 122, cx - 56, cy + 100); c.quadraticCurveTo(cx - 72, cy + 66, cx - 64, cy + 22); c.closePath(); }, 1.8, 0.5, rnd);
      pencilLine(ctx, function (c) { c.moveTo(cx - 46, cy + 46); c.quadraticCurveTo(cx, cy + 54, cx + 46, cy + 46); c.moveTo(cx - 42, cy + 72); c.quadraticCurveTo(cx, cy + 82, cx + 42, cy + 72); }, 1.4, 0.36, rnd);
      ctx.strokeStyle = gr(0.42); ctx.lineWidth = 1.6;
      ctx.beginPath(); ctx.moveTo(cx - 64, cy + 32); ctx.quadraticCurveTo(cx - 94, cy + 6, cx - 94, cy - 4); ctx.stroke();
      ctx.beginPath(); ctx.moveTo(cx + 64, cy + 32); ctx.quadraticCurveTo(cx + 94, cy + 6, cx + 94, cy - 4); ctx.stroke();
      ctx.restore();
    } else if (has(mask, '围巾')) {
      ctx.save();
      ctx.fillStyle = gr(0.42);
      ctx.beginPath(); ctx.moveTo(cx - 92, cy + 84); ctx.quadraticCurveTo(cx, cy + 106, cx + 92, cy + 84);
      ctx.quadraticCurveTo(cx + 100, cy + 118, cx + 66, cy + 136); ctx.quadraticCurveTo(cx, cy + 150, cx - 66, cy + 136);
      ctx.quadraticCurveTo(cx - 100, cy + 118, cx - 92, cy + 84); ctx.closePath(); ctx.fill();
      hatchRegion(ctx, function (c) { c.moveTo(cx - 92, cy + 84); c.quadraticCurveTo(cx, cy + 106, cx + 92, cy + 84); c.quadraticCurveTo(cx + 100, cy + 118, cx + 66, cy + 136); c.quadraticCurveTo(cx, cy + 150, cx - 66, cy + 136); c.quadraticCurveTo(cx - 100, cy + 118, cx - 92, cy + 84); c.closePath(); }, [cx - 100, cx + 100, cy + 84, cy + 150], -0.6, 4.2, 0.25, 1.0, rnd);
      pencilLine(ctx, function (c) { c.moveTo(cx - 66, cy + 108); c.quadraticCurveTo(cx, cy + 126, cx + 66, cy + 108); }, 1.6, 0.45, rnd);
      ctx.restore();
    }

    /* ===== 眼镜（铅笔框 + 镜片留白反光） ===== */
    if (gl && gl !== '无') {
      var frameA = has(gl, '无框') ? 0.45 : (has(gl, '金属框') ? 0.62 : 0.88);
      var frameW = has(gl, '黑框') ? 4.2 : (has(gl, '无框') ? 1.4 : 2.6);
      var lensY = cy - 6, lensX = 43 * jawW, lrx = 30, lry = 21;
      if (has(gl, '墨镜')) {
        [-1, 1].forEach(function (dir) {
          var lx = cx + dir * lensX;
          ctx.fillStyle = gr(0.82);
          ctx.beginPath();
          ctx.moveTo(lx - lrx, lensY - lry + 4);
          ctx.quadraticCurveTo(lx, lensY - lry - 4, lx + lrx, lensY - lry + 4);
          ctx.quadraticCurveTo(lx + lrx + 2, lensY + lry * 0.5, lx + lrx * 0.6, lensY + lry);
          ctx.quadraticCurveTo(lx - lrx * 0.2, lensY + lry + 4, lx - lrx, lensY + lry * 0.2);
          ctx.closePath(); ctx.fill();
          blurred(ctx, 2, function () { softBlob(ctx, lx - lrx * 0.3, lensY - lry * 0.3, 14, 6, 'rgba(255,255,255,.45)', -0.5); });
        });
        pencilLine(ctx, function (c) { c.moveTo(cx - lensX + lrx, lensY - 4); c.quadraticCurveTo(cx, lensY - 12, cx + lensX - lrx, lensY - 4); }, 3.0, 0.8, rnd);
        pencilLine(ctx, function (c) { c.moveTo(cx - lensX - lrx, lensY - 6); c.lineTo(cx - 95 * jawW * fx, lensY - 10); c.moveTo(cx + lensX + lrx, lensY - 6); c.lineTo(cx + 95 * jawW * fx, lensY - 10); }, 2.6, 0.75, rnd);
      } else {
        [-1, 1].forEach(function (dir) {
          var lx = cx + dir * lensX;
          ctx.save();
          ctx.beginPath(); ctx.ellipse(lx, lensY, lrx, lry, 0, 0, Math.PI * 2);
          ctx.strokeStyle = gr(frameA); ctx.lineWidth = frameW;
          ctx.beginPath(); ctx.ellipse(lx, lensY, lrx, lry, 0, 0, Math.PI * 2); ctx.stroke();
          ctx.strokeStyle = gr(0.18); ctx.lineWidth = 1.8;
          ctx.beginPath(); ctx.ellipse(lx, lensY, lrx - 4, lry - 4, 0, Math.PI * 1.05, Math.PI * 1.75); ctx.stroke();
          ctx.strokeStyle = gr(0.55); ctx.lineWidth = 2.0;
          ctx.beginPath(); ctx.moveTo(lx - lrx * 0.5, lensY - lry * 0.34); ctx.lineTo(lx - lrx * 0.14, lensY - lry * 0.66); ctx.stroke();
          ctx.strokeStyle = gr(frameA * 0.85); ctx.lineWidth = frameW * 0.85;
          ctx.beginPath(); ctx.moveTo(lx + dir * lrx, lensY - lry * 0.28); ctx.lineTo(lx + dir * (lrx + 22) + dir * 22, lensY - lry * 0.38); ctx.stroke();
          ctx.restore();
        });
        pencilLine(ctx, function (c) { c.moveTo(cx - lensX + lrx, lensY - lry * 0.3); c.quadraticCurveTo(cx, lensY - lry * 0.62, cx + lensX - lrx, lensY - lry * 0.3); }, 2.2, frameA * 0.9, rnd);
        pencilLine(ctx, function (c) { c.moveTo(cx - lensX - lrx, lensY - lry * 0.28); c.lineTo(cx - 95 * jawW * fx, lensY - lry * 0.38); c.moveTo(cx + lensX + lrx, lensY - lry * 0.28); c.lineTo(cx + 95 * jawW * fx, lensY - lry * 0.38); }, 1.8, frameA * 0.85, rnd);
      }
    }

    /* ===== 帽子（铅笔灰调 + 排线 + 帽檐投影） ===== */
    if (hat && hat !== '无') {
      ctx.save();
      var hatTone = has(hat, '安全') ? 0.12 : (has(hat, '草') ? 0.16 : (has(hat, '头巾') ? 0.3 : 0.55));
      ctx.fillStyle = gr(hatTone);
      if (has(hat, '鸭舌')) {
        ctx.beginPath(); ctx.ellipse(cx, cy - 84, 100, 54, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.fillRect(cx - 100, cy - 88, 200, 13);
        ctx.fillStyle = gr(hatTone + 0.16);
        ctx.beginPath(); ctx.ellipse(cx + 6, cy - 72, 100, 15, 0.03, 0, Math.PI); ctx.fill();
        pencilLine(ctx, function (c) { c.moveTo(cx, cy - 134); c.lineTo(cx, cy - 90); }, 1.8, 0.5, rnd);
      } else if (has(hat, '棒球')) {
        ctx.beginPath(); ctx.ellipse(cx, cy - 88, 98, 58, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.fillStyle = gr(hatTone + 0.14); ctx.beginPath(); ctx.ellipse(cx, cy - 86, 98, 13, 0, 0, Math.PI); ctx.fill();
      } else if (has(hat, '毛线')) {
        ctx.beginPath(); ctx.ellipse(cx, cy - 84, 100, 62, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.fillRect(cx - 100, cy - 90, 200, 18);
        ctx.strokeStyle = gr(0.3); ctx.lineWidth = 2;
        for (var mi = 0; mi < 10; mi++) { var mx = cx - 90 + mi * 20; ctx.beginPath(); ctx.moveTo(mx, cy - 88); ctx.lineTo(mx, cy - 72); ctx.stroke(); }
      } else if (has(hat, '安全')) {
        ctx.beginPath(); ctx.ellipse(cx, cy - 80, 102, 64, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.fillStyle = gr(0.3); ctx.beginPath(); ctx.ellipse(cx, cy - 80, 118, 14, 0, 0, Math.PI); ctx.fill();
        blurred(ctx, 5, function () { softBlob(ctx, cx - 24, cy - 118, 16, 32, 'rgba(255,255,255,.6)', -0.2); });
        pencilLine(ctx, function (c) { c.moveTo(cx, cy - 142); c.lineTo(cx, cy - 84); }, 2.2, 0.45, rnd);
      } else if (has(hat, '渔夫')) {
        ctx.beginPath(); ctx.ellipse(cx, cy - 84, 102, 48, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.fillStyle = gr(hatTone + 0.06); ctx.beginPath(); ctx.ellipse(cx, cy - 78, 124, 15, 0, 0, Math.PI * 2); ctx.fill();
      } else if (has(hat, '礼帽')) {
        ctx.beginPath(); ctx.ellipse(cx, cy - 96, 84, 54, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.beginPath(); ctx.ellipse(cx, cy - 88, 122, 14, 0, 0, Math.PI * 2); ctx.fill();
        ctx.fillStyle = gr(0.82); ctx.fillRect(cx - 84, cy - 84, 168, 10);
        blurred(ctx, 4, function () { softBlob(ctx, cx - 18, cy - 122, 40, 12, 'rgba(255,255,255,.4)', -0.2); });
      } else if (has(hat, '头盔')) {
        ctx.beginPath(); ctx.ellipse(cx, cy - 76, 104, 74, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.fillStyle = gr(0.22); rr(ctx, cx - 76, cy - 80, 152, 46, 14); ctx.fill();
        ctx.save(); ctx.beginPath(); rr(ctx, cx - 76, cy - 80, 152, 46, 14); ctx.clip();
        blurred(ctx, 4, function () { softBlob(ctx, cx - 30, cy - 62, 40, 16, 'rgba(255,255,255,.55)', -0.4); });
        ctx.restore();
        pencilLine(ctx, function (c) { rr(c, cx - 76, cy - 80, 152, 46, 14); }, 1.8, 0.5, rnd);
      } else if (has(hat, '头巾')) {
        ctx.beginPath(); ctx.ellipse(cx, cy - 90, 100, 46, 0, Math.PI, Math.PI * 2); ctx.fill();
        ctx.beginPath(); ctx.moveTo(cx + 92, cy - 92); ctx.quadraticCurveTo(cx + 130, cy - 60, cx + 120, cy - 20); ctx.quadraticCurveTo(cx + 104, cy - 46, cx + 90, cy - 60); ctx.closePath(); ctx.fill();
      } else {
        ctx.beginPath(); ctx.ellipse(cx, cy - 92, 102, 52, 0, Math.PI, Math.PI * 2); ctx.fill();
      }
      hatchRegion(ctx, function (c) { c.ellipse(cx, cy - 86, 104, 66, 0, 0, Math.PI * 2); }, [cx - 104, cx + 104, cy - 152, cy - 20], -0.65, 4.4, 0.2, 0.95, rnd);
      blurred(ctx, 5, function () { softBlob(ctx, cx, cy - 52, 76, 16, gr(0.4)); });
      ctx.restore();
    }

    /* ===== 疤痕 / 痣 / 胎记 / 纹身 ===== */
    if (sm && sm !== '无') {
      if (has(sm, '疤')) {
        blurred(ctx, 0.8, function () {
          ctx.strokeStyle = gr(0.65); ctx.lineWidth = 3.2; ctx.lineCap = 'round';
          ctx.beginPath(); ctx.moveTo(cx + 34, cy + 8); ctx.quadraticCurveTo(cx + 50, cy + 24, cx + 62, cy + 44); ctx.stroke();
        });
        ctx.strokeStyle = 'rgba(255,255,255,.5)'; ctx.lineWidth = 1.1;
        ctx.beginPath(); ctx.moveTo(cx + 36, cy + 10); ctx.quadraticCurveTo(cx + 51, cy + 25, cx + 61, cy + 42); ctx.stroke();
      }
      if (has(sm, '痣')) { ctx.fillStyle = gr(0.8); ctx.beginPath(); ctx.ellipse(cx - 50, cy + 46, 3.8, 3.2, 0.2, 0, Math.PI * 2); ctx.fill(); }
      if (has(sm, '胎记')) { blurred(ctx, 2, function () { softBlob(ctx, cx + 56, cy + 22, 15, 11, gr(0.34), 0.3); }); }
      if (has(sm, '纹身')) {
        ctx.save(); ctx.strokeStyle = gr(0.5); ctx.lineWidth = 2.2; ctx.lineCap = 'round';
        ctx.beginPath(); ctx.arc(cx - 132, H * 0.84, 16, 0.2, Math.PI * 1.5); ctx.stroke();
        ctx.beginPath(); ctx.moveTo(cx - 140, H * 0.85); ctx.quadraticCurveTo(cx - 124, H * 0.80, cx - 112, H * 0.86); ctx.stroke();
        ctx.restore();
      }
    }

    /* 纸纹颗粒 + 暗角（素描质感） */
    for (var gi = 0; gi < 700; gi++) {
      ctx.fillStyle = rnd() > 0.5 ? 'rgba(255,255,255,.04)' : 'rgba(60,52,42,.04)';
      ctx.fillRect(rnd() * W, rnd() * H, 1.2, 1.2);
    }
    var vg2 = ctx.createRadialGradient(cx, cy + 20, 150, cx, cy + 20, 400);
    vg2.addColorStop(0, 'rgba(0,0,0,0)'); vg2.addColorStop(1, 'rgba(70,56,36,.20)');
    ctx.fillStyle = vg2; ctx.fillRect(0, 0, W, H);

    badge(ctx, W, H, opt);
  }

  /* ------------------------------------------------------------- 车辆/交通工具 */
  function wheel(ctx, x, y, r) {
    ctx.fillStyle = '#15171c'; ctx.beginPath(); ctx.arc(x, y, r, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = '#9aa2ad'; ctx.beginPath(); ctx.arc(x, y, r * 0.52, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = '#4a515c'; ctx.beginPath(); ctx.arc(x, y, r * 0.2, 0, Math.PI * 2); ctx.fill();
  }
  function plate(ctx, x, y, text, bg2) {
    ctx.fillStyle = bg2 || '#1f5fbf';
    ctx.fillRect(x, y, 74, 20);
    ctx.fillStyle = '#fff'; ctx.font = 'bold 12px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center'; ctx.textBaseline = 'middle';
    ctx.fillText(str(text).slice(0, 8), x + 37, y + 11);
  }
  /* 仅绘制车辆本体（520x520 坐标系），供单体画像与现场还原复用 */
  function drawVehicleShape(ctx, f) {
    var main = colOf(f.color, '#b23a3a');
    var second = colOf(f.color2, '');
    var vt = str(f.vehicle_type);
    function bodyPath(pts) { ctx.beginPath(); pts.forEach(function (p, i) { if (i === 0) ctx.moveTo(p[0], p[1]); else ctx.lineTo(p[0], p[1]); }); ctx.closePath(); ctx.fill(); }
    function glass(x1, y1, x2, y2, x3, y3, x4, y4) {
      var gg2 = ctx.createLinearGradient(x1, y1, x4, y3);
      if (has(f.windows, '深') || has(f.windows, '贴')) { gg2.addColorStop(0, '#3f4e66'); gg2.addColorStop(0.5, '#141b27'); gg2.addColorStop(1, '#2a3648'); }
      else { gg2.addColorStop(0, 'rgba(196,224,247,.92)'); gg2.addColorStop(0.5, 'rgba(118,163,209,.84)'); gg2.addColorStop(1, 'rgba(154,194,230,.82)'); }
      ctx.fillStyle = gg2;
      ctx.beginPath(); ctx.moveTo(x1, y1); ctx.lineTo(x2, y2); ctx.lineTo(x3, y3); ctx.lineTo(x4, y4); ctx.closePath(); ctx.fill();
      ctx.strokeStyle = 'rgba(255,255,255,.38)'; ctx.lineWidth = 2;
      ctx.beginPath(); ctx.moveTo((x1 + x4) / 2 - 8, (y1 + y4) / 2 - 2); ctx.lineTo((x2 + x3) / 2 - 12, (y2 + y3) / 2 + 2); ctx.stroke();
    }
    ctx.fillStyle = main;
    if (has(vt, '摩托')) {
      wheel(ctx, 150, 352, 48); wheel(ctx, 362, 352, 48);
      ctx.fillStyle = main;
      bodyPath([[150, 352], [210, 300], [300, 288], [350, 320], [356, 352], [300, 340], [236, 340], [190, 352]]);
      ctx.fillStyle = '#2a2d33'; ctx.fillRect(232, 280, 96, 16);
      ctx.strokeStyle = '#3a3f48'; ctx.lineWidth = 8; ctx.beginPath(); ctx.moveTo(372, 352); ctx.lineTo(392, 268); ctx.lineTo(362, 258); ctx.stroke();
      ctx.fillStyle = main; ctx.beginPath(); ctx.arc(322, 318, 30, 0, Math.PI * 2); ctx.fill();
      if (str(f.text_mark)) { ctx.fillStyle = '#fff'; ctx.font = 'bold 14px sans-serif'; ctx.textAlign = 'left'; ctx.fillText(str(f.text_mark).slice(0, 6), 236, 330); }
      if (str(f.cargo)) { ctx.fillStyle = '#8a6a3a'; ctx.fillRect(206, 252, 52, 34); }
      if (has(f.damage, '破') || has(f.damage, '划')) { ctx.strokeStyle = 'rgba(255,255,255,.6)'; ctx.lineWidth = 3; ctx.beginPath(); ctx.moveTo(300, 310); ctx.lineTo(340, 336); ctx.stroke(); }
    } else if (has(vt, '自行车') || has(vt, '电动')) {
      var R = 50;
      wheel(ctx, 140, 350, R); wheel(ctx, 380, 350, R);
      ctx.strokeStyle = main; ctx.lineWidth = 8;
      ctx.beginPath(); ctx.moveTo(140, 350); ctx.lineTo(236, 350); ctx.lineTo(300, 286); ctx.lineTo(380, 350); ctx.stroke();
      ctx.beginPath(); ctx.moveTo(236, 350); ctx.lineTo(280, 276); ctx.lineTo(258, 276); ctx.stroke();
      ctx.beginPath(); ctx.moveTo(300, 286); ctx.lineTo(296, 248); ctx.lineTo(340, 246); ctx.stroke();
      ctx.fillStyle = '#2a2d33'; ctx.fillRect(254, 262, 60, 12);
      if (has(vt, '电动')) {
        ctx.fillStyle = main; ctx.beginPath(); ctx.moveTo(300, 286); ctx.lineTo(372, 350); ctx.lineTo(356, 306); ctx.lineTo(312, 268); ctx.closePath(); ctx.fill();
        ctx.fillStyle = '#2f343c'; ctx.fillRect(322, 248, 46, 18);
      }
    } else if (has(vt, '三轮')) {
      wheel(ctx, 130, 352, 46); wheel(ctx, 320, 352, 46); wheel(ctx, 388, 352, 46);
      ctx.fillStyle = main; bodyPath([[96, 352], [120, 286], [220, 282], [240, 352]]);
      glass(118, 296, 130, 296, 146, 330, 122, 330);
      ctx.fillStyle = '#7a7f88'; ctx.fillRect(240, 292, 176, 46);
      if (str(f.cargo)) { ctx.fillStyle = '#8a6a3a'; ctx.fillRect(258, 252, 120, 40); }
    } else if (has(vt, '货车')) {
      wheel(ctx, 142, 356, 40); wheel(ctx, 386, 356, 40);
      ctx.fillStyle = main; bodyPath([[66, 356], [66, 286], [176, 286], [198, 236], [292, 236], [292, 356]]);
      glass(206, 250, 246, 250, 276, 284, 206, 284);
      ctx.fillStyle = second || '#dfe3e8'; ctx.fillRect(292, 250, 214, 106);
      ctx.strokeStyle = 'rgba(0,0,0,.18)'; ctx.lineWidth = 2; ctx.strokeRect(292, 250, 214, 106);
      if (str(f.text_mark)) { ctx.fillStyle = '#334'; ctx.font = 'bold 18px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center'; ctx.fillText(str(f.text_mark).slice(0, 8), 400, 306); }
      plate(ctx, 90, 336, str(f.plate) || '');
      ctx.fillStyle = '#ffe9a8'; ctx.beginPath(); ctx.ellipse(72, 318, 8, 10, 0, 0, Math.PI * 2); ctx.fill();
    } else if (has(vt, '客车')) {
      wheel(ctx, 140, 358, 40); wheel(ctx, 372, 358, 40);
      ctx.fillStyle = main; bodyPath([[50, 356], [50, 240], [86, 218], [444, 218], [466, 244], [466, 356]]);
      for (var wx = 0; wx < 5; wx++) glass(92 + wx * 70, 236, 136 + wx * 70, 236, 136 + wx * 70, 286, 92 + wx * 70, 286);
      glass(56, 252, 80, 232, 82, 286, 56, 300);
      plate(ctx, 400, 334, str(f.plate) || '');
    } else if (has(vt, '面包') || has(vt, 'MPV')) {
      wheel(ctx, 148, 356, 38); wheel(ctx, 376, 356, 38);
      ctx.fillStyle = main; bodyPath([[52, 356], [52, 292], [80, 222], [436, 218], [452, 250], [452, 356]]);
      glass(92, 240, 130, 240, 130, 288, 76, 288);
      glass(146, 240, 206, 240, 206, 288, 146, 288);
      glass(222, 240, 282, 240, 282, 288, 222, 288);
      glass(298, 240, 420, 240, 438, 288, 298, 288);
      if (second) { ctx.fillStyle = second; ctx.fillRect(52, 318, 400, 20); }
      plate(ctx, 70, 334, str(f.plate) || '');
      if (str(f.text_mark)) { ctx.fillStyle = '#fff'; ctx.font = 'bold 16px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center'; ctx.fillText(str(f.text_mark).slice(0, 8), 280, 322); }
    } else if (has(vt, 'SUV')) {
      wheel(ctx, 148, 356, 40); wheel(ctx, 376, 356, 40);
      ctx.fillStyle = main; bodyPath([[46, 356], [46, 306], [70, 292], [104, 232], [402, 232], [436, 272], [470, 292], [474, 356]]);
      glass(116, 246, 176, 246, 176, 292, 96, 292);
      glass(192, 246, 262, 246, 262, 292, 192, 292);
      glass(278, 246, 392, 246, 420, 292, 278, 292);
      if (second) { ctx.fillStyle = second; ctx.fillRect(46, 316, 428, 18); }
      if (str(f.modification) || has(f.roof_sign, '行李架')) { ctx.fillStyle = '#33383f'; ctx.fillRect(120, 220, 180, 10); }
      plate(ctx, 396, 332, str(f.plate) || '');
      ctx.fillStyle = '#ffe9a8'; ctx.beginPath(); ctx.ellipse(470, 308, 7, 10, 0, 0, Math.PI * 2); ctx.fill();
    } else if (has(vt, '船')) {
      ctx.fillStyle = main; ctx.beginPath(); ctx.moveTo(60, 320); ctx.lineTo(470, 320); ctx.lineTo(420, 372); ctx.lineTo(120, 372); ctx.closePath(); ctx.fill();
      ctx.fillStyle = second || '#dfe3e8'; ctx.fillRect(180, 250, 150, 70);
      glass(196, 262, 240, 262, 240, 288, 196, 288); glass(252, 262, 314, 262, 314, 288, 252, 288);
      ctx.strokeStyle = '#3a3f48'; ctx.lineWidth = 5; ctx.beginPath(); ctx.moveTo(360, 320); ctx.lineTo(360, 200); ctx.stroke();
      if (str(f.text_mark)) { ctx.fillStyle = '#fff'; ctx.font = 'bold 16px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center'; ctx.fillText(str(f.text_mark).slice(0, 8), 265, 356); }
    } else {
      wheel(ctx, 150, 356, 38); wheel(ctx, 372, 356, 38);
      ctx.fillStyle = main; bodyPath([[44, 356], [44, 314], [78, 302], [128, 246], [346, 242], [420, 292], [474, 304], [478, 356]]);
      glass(144, 256, 196, 256, 196, 296, 118, 296);
      glass(212, 256, 270, 256, 270, 296, 212, 296);
      glass(286, 256, 340, 252, 404, 296, 286, 296);
      if (second) { ctx.fillStyle = second; ctx.fillRect(44, 322, 434, 18); }
      plate(ctx, 62, 332, str(f.plate) || '');
      ctx.fillStyle = '#ffe9a8'; ctx.beginPath(); ctx.ellipse(474, 316, 7, 9, 0, 0, Math.PI * 2); ctx.fill();
      ctx.fillStyle = '#e05a4a'; ctx.fillRect(46, 308, 8, 14);
      if (str(f.text_mark)) { ctx.fillStyle = '#fff'; ctx.font = 'bold 16px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center'; ctx.fillText(str(f.text_mark).slice(0, 8), 330, 328); }
      if (str(f.cargo)) { ctx.fillStyle = '#8a6a3a'; ctx.fillRect(190, 212, 120, 30); }
    }
    if (has(f.roof_sign, '警灯')) { ctx.fillStyle = '#d83a3a'; rr(ctx, 210, 226, 26, 14, 5); ctx.fill(); ctx.fillStyle = '#3a6ad8'; rr(ctx, 240, 226, 26, 14, 5); ctx.fill(); }
    if (has(f.roof_sign, '出租车')) { ctx.fillStyle = '#f2e14a'; rr(ctx, 236, 220, 48, 16, 6); ctx.fill(); }
    if (has(f.pattern, '迷彩')) {
      ctx.fillStyle = 'rgba(60,80,40,.45)';
      for (var mp = 0; mp < 5; mp++) { ctx.beginPath(); ctx.ellipse(110 + mp * 72, 300 + (mp % 2) * 26, 26, 14, 0.4, 0, Math.PI * 2); ctx.fill(); }
    }
    if (has(f.pattern, '警用')) {
      ctx.fillStyle = '#fff'; ctx.fillRect(250, 306, 70, 8);
      ctx.fillStyle = '#1f3a6e'; ctx.fillRect(250, 314, 70, 6);
    }
    if (str(f.damage) && (has(f.damage, '划') || has(f.damage, '凹') || has(f.damage, '破'))) {
      ctx.strokeStyle = 'rgba(255,255,255,.75)'; ctx.lineWidth = 3;
      ctx.beginPath(); ctx.moveTo(300, 306); ctx.lineTo(344, 330); ctx.moveTo(316, 302); ctx.lineTo(330, 322); ctx.stroke();
    }
  }
  function drawVehicle(ctx, W, H, f, opt) {
    var bg = ctx.createLinearGradient(0, 0, 0, H);
    bg.addColorStop(0, '#eef2f9'); bg.addColorStop(1, '#dfe6f2');
    ctx.fillStyle = bg; ctx.fillRect(0, 0, W, H);
    ctx.strokeStyle = 'rgba(60,80,110,.25)'; ctx.lineWidth = 3;
    ctx.beginPath(); ctx.moveTo(30, 402); ctx.lineTo(W - 30, 402); ctx.stroke();
    softBlob(ctx, W / 2, 404, 230, 22, 'rgba(28,44,72,.26)');
    drawVehicleShape(ctx, f);
    softBlob(ctx, W / 2, 286, 190, 38, 'rgba(255,255,255,.10)');
    badge(ctx, W, H, opt);
  }

  /* ------------------------------------------------------------- 物证/物体 */
  function drawObject(ctx, W, H, f, opt) {
    var bg = ctx.createLinearGradient(0, 0, 0, H);
    bg.addColorStop(0, '#eef2f9'); bg.addColorStop(1, '#dfe6f2');
    ctx.fillStyle = bg; ctx.fillRect(0, 0, W, H);
    var cx = W / 2, cy = H * 0.5;
    softBlob(ctx, cx, cy + 142, 160, 20, 'rgba(28,44,72,.20)');
    var main = colOf(f.color, '#5b6b82');
    var sec = colOf(f.color2, '');
    var cat = str(f.category);
    ctx.save();
    ctx.translate(cx, cy);
    ctx.fillStyle = main;
    if (has(cat, '手机')) {
      ctx.fillStyle = '#22252c'; rr(ctx, -78, -150, 156, 300, 24); ctx.fill();
      ctx.fillStyle = main; rr(ctx, -70, -142, 140, 284, 18); ctx.fill();
      ctx.fillStyle = 'rgba(160,200,235,.65)'; rr(ctx, -60, -128, 120, 244, 10); ctx.fill();
      ctx.fillStyle = '#15171c'; rr(ctx, -56, -136, 46, 46, 10); ctx.fill();
      ctx.fillStyle = '#2a2f38'; for (var i = 0; i < 3; i++) { ctx.beginPath(); ctx.arc(-44 + i * 18, -124, 5, 0, Math.PI * 2); ctx.fill(); }
      if (str(f.text_mark)) { ctx.fillStyle = '#fff'; ctx.font = 'bold 16px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center'; ctx.fillText(str(f.text_mark).slice(0, 6), 0, 130); }
    } else if (has(cat, '双肩包')) {
      ctx.fillStyle = main; rr(ctx, -110, -110, 220, 260, 26); ctx.fill();
      if (sec) { ctx.fillStyle = sec; rr(ctx, -110, -12, 220, 162, 26); ctx.fill(); }
      ctx.fillStyle = 'rgba(0,0,0,.22)'; rr(ctx, -74, 36, 148, 90, 16); ctx.fill();
      ctx.strokeStyle = shade(main, -30); ctx.lineWidth = 14; ctx.lineCap = 'round';
      ctx.beginPath(); ctx.moveTo(-70, -100); ctx.quadraticCurveTo(0, -190, 70, -100); ctx.stroke();
    } else if (has(cat, '手提包') || has(cat, '斜挎包')) {
      ctx.fillStyle = main; rr(ctx, -120, -60, 240, 190, 22); ctx.fill();
      if (sec) { ctx.fillStyle = sec; rr(ctx, -120, 62, 240, 68, 22); ctx.fill(); }
      ctx.strokeStyle = shade(main, -30); ctx.lineWidth = 14; ctx.lineCap = 'round';
      ctx.beginPath(); ctx.moveTo(-60, -58); ctx.quadraticCurveTo(-56, -150, 0, -150); ctx.quadraticCurveTo(56, -150, 60, -58); ctx.stroke();
      if (has(cat, '斜挎')) { ctx.beginPath(); ctx.moveTo(-110, -50); ctx.quadraticCurveTo(60, -170, 130, -40); ctx.stroke(); }
    } else if (has(cat, '拉杆箱') || has(cat, '行李箱')) {
      ctx.fillStyle = main; rr(ctx, -105, -90, 210, 240, 18); ctx.fill();
      if (sec) { ctx.fillStyle = sec; rr(ctx, -105, 16, 210, 24, 6); ctx.fill(); }
      ctx.strokeStyle = shade(main, -30); ctx.lineWidth = 10; ctx.beginPath(); ctx.moveTo(-34, -88); ctx.lineTo(-34, -150); ctx.lineTo(34, -150); ctx.lineTo(34, -88); ctx.stroke();
      ctx.fillStyle = '#22252c'; ctx.beginPath(); ctx.arc(-66, 152, 14, 0, Math.PI * 2); ctx.fill(); ctx.beginPath(); ctx.arc(66, 152, 14, 0, Math.PI * 2); ctx.fill();
    } else if (has(cat, '刀')) {
      ctx.fillStyle = '#c9ced6'; ctx.beginPath(); ctx.moveTo(-160, 14); ctx.quadraticCurveTo(-40, -40, 96, -8); ctx.lineTo(96, 18); ctx.lineTo(-160, 34); ctx.closePath(); ctx.fill();
      ctx.fillStyle = main; rr(ctx, 96, -18, 120, 44, 12); ctx.fill();
      ctx.fillStyle = '#8a8f98'; ctx.fillRect(84, -24, 16, 56);
    } else if (has(cat, '箱')) {
      ctx.fillStyle = main; rr(ctx, -130, -90, 260, 190, 14); ctx.fill();
      ctx.fillStyle = 'rgba(0,0,0,.2)'; ctx.fillRect(-14, -90, 28, 190);
      ctx.fillStyle = 'rgba(255,255,255,.35)'; ctx.fillRect(-130, -16, 260, 12);
      if (str(f.text_mark)) { ctx.fillStyle = '#fff'; ctx.font = 'bold 20px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center'; ctx.fillText(str(f.text_mark).slice(0, 8), 0, 70); }
    } else if (has(cat, '鞋')) {
      ctx.fillStyle = main; ctx.beginPath(); ctx.moveTo(-140, 30); ctx.quadraticCurveTo(-130, -30, -50, -46); ctx.lineTo(20, -20); ctx.quadraticCurveTo(90, 6, 140, 22); ctx.quadraticCurveTo(150, 46, 120, 48); ctx.lineTo(-130, 48); ctx.closePath(); ctx.fill();
      ctx.fillStyle = '#e8ecf2'; ctx.fillRect(-140, 48, 270, 20);
      ctx.strokeStyle = 'rgba(255,255,255,.6)'; ctx.lineWidth = 4; for (var k = 0; k < 3; k++) { ctx.beginPath(); ctx.moveTo(-40 + k * 34, -12 + k * 4); ctx.lineTo(-24 + k * 34, 12 + k * 4); ctx.stroke(); }
    } else if (has(cat, '手表')) {
      ctx.fillStyle = '#33383f'; ctx.fillRect(-34, -170, 68, 110); ctx.fillRect(-34, 60, 68, 110);
      ctx.fillStyle = main; ctx.beginPath(); ctx.arc(0, 0, 86, 0, Math.PI * 2); ctx.fill();
      ctx.fillStyle = '#f2f5f9'; ctx.beginPath(); ctx.arc(0, 0, 68, 0, Math.PI * 2); ctx.fill();
      ctx.strokeStyle = '#33383f'; ctx.lineWidth = 5; ctx.beginPath(); ctx.moveTo(0, 0); ctx.lineTo(0, -40); ctx.moveTo(0, 0); ctx.lineTo(28, 14); ctx.stroke();
    } else if (has(cat, '证件')) {
      ctx.fillStyle = main; rr(ctx, -150, -96, 300, 192, 16); ctx.fill();
      ctx.fillStyle = 'rgba(255,255,255,.28)'; rr(ctx, -126, -68, 90, 120, 8); ctx.fill();
      ctx.fillStyle = 'rgba(255,255,255,.6)'; ctx.fillRect(-20, -56, 150, 14); ctx.fillRect(-20, -24, 130, 10); ctx.fillRect(-20, 2, 150, 10); ctx.fillRect(-20, 28, 110, 10);
    } else if (has(cat, '笔记本') || has(cat, '平板') || has(cat, '电子')) {
      ctx.fillStyle = '#22252c'; rr(ctx, -150, -100, 300, 200, 14); ctx.fill();
      ctx.fillStyle = main; rr(ctx, -140, -90, 280, 180, 8); ctx.fill();
      ctx.fillStyle = 'rgba(160,200,235,.5)'; rr(ctx, -124, -74, 248, 148, 4); ctx.fill();
    } else if (has(cat, '瓶子')) {
      ctx.fillStyle = main; rr(ctx, -52, -40, 104, 190, 20); ctx.fill();
      rr(ctx, -28, -120, 56, 60, 8); ctx.fill();
      ctx.fillStyle = '#2a2f38'; rr(ctx, -32, -146, 64, 30, 6); ctx.fill();
      ctx.fillStyle = 'rgba(255,255,255,.5)'; ctx.fillRect(-36, -26, 14, 150);
    } else if (has(cat, '雨伞')) {
      ctx.fillStyle = main; ctx.beginPath(); ctx.arc(0, 10, 120, Math.PI, Math.PI * 2); ctx.fill();
      ctx.strokeStyle = '#33383f'; ctx.lineWidth = 6; ctx.beginPath(); ctx.moveTo(0, 10); ctx.lineTo(0, 150); ctx.quadraticCurveTo(0, 176, 24, 170); ctx.stroke();
    } else if (has(cat, '钥匙')) {
      ctx.strokeStyle = '#9aa2ad'; ctx.lineWidth = 12; ctx.beginPath(); ctx.arc(-70, 0, 34, 0, Math.PI * 2); ctx.stroke();
      ctx.lineWidth = 10; ctx.beginPath(); ctx.moveTo(-36, 0); ctx.lineTo(120, 0); ctx.lineTo(120, 30); ctx.moveTo(80, 0); ctx.lineTo(80, 24); ctx.stroke();
      if (main) { ctx.fillStyle = main; rr(ctx, -100, -60, 46, 34, 10); ctx.fill(); }
    } else if (has(cat, '工具')) {
      ctx.strokeStyle = main; ctx.lineWidth = 22; ctx.lineCap = 'round'; ctx.beginPath(); ctx.moveTo(-110, 80); ctx.lineTo(60, -70); ctx.stroke();
      ctx.fillStyle = '#9aa2ad'; rr(ctx, 34, -120, 110, 54, 10); ctx.fill();
    } else {
      ctx.fillStyle = main; rr(ctx, -130, -100, 260, 200, 18); ctx.fill();
      if (sec) { ctx.fillStyle = sec; rr(ctx, -130, 30, 260, 70, 18); ctx.fill(); }
      if (str(f.text_mark)) { ctx.fillStyle = '#fff'; ctx.font = 'bold 20px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center'; ctx.fillText(str(f.text_mark).slice(0, 8), 0, 0); }
    }
    ctx.restore();
    softBlob(ctx, cx - 46, cy - 74, 90, 62, 'rgba(255,255,255,.12)');
    if (str(f.text_mark) && (has(cat, '双肩包') || has(cat, '手提包') || has(cat, '鞋') || has(cat, '工具') || has(cat, '瓶'))) {
      ctx.fillStyle = '#fff'; ctx.font = 'bold 18px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'center';
      ctx.fillText(str(f.text_mark).slice(0, 10), cx, cy + 66);
    }
    if (str(f.brand)) { ctx.fillStyle = 'rgba(40,55,80,.75)'; ctx.font = '13px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'left'; ctx.fillText('品牌/型号：' + str(f.brand).slice(0, 16), 24, H - 74); }
    if (str(f.damage) && f.damage !== '无') {
      ctx.strokeStyle = 'rgba(180,40,40,.75)'; ctx.lineWidth = 3;
      ctx.beginPath(); ctx.moveTo(cx + 40, cy - 60); ctx.lineTo(cx + 86, cy - 12); ctx.moveTo(cx + 52, cy - 66); ctx.lineTo(cx + 74, cy - 34); ctx.stroke();
    }
    if (str(f.features)) { ctx.fillStyle = 'rgba(40,55,80,.75)'; ctx.font = '13px "Microsoft YaHei",sans-serif'; ctx.textAlign = 'left'; ctx.fillText('特征：' + str(f.features).slice(0, 22), 24, H - 52); }
    badge(ctx, W, H, opt);
  }

  /* ------------------------------------------------------------- 现场还原画布（环境 + 多实体） */
  function posXY(p) {
    var k = str(p);
    if (POS_MAP[k]) return { x: POS_MAP[k][0], y: POS_MAP[k][1], scale: POS_MAP[k][2] };
    return { x: 0.5, y: 0.72, scale: 0.9 };
  }
  function drawTag(ctx, x, y, text, color) {
    ctx.save();
    ctx.font = 'bold 12px "Microsoft YaHei",sans-serif';
    var t = str(text).slice(0, 22);
    var w = ctx.measureText(t).width + 16;
    var bx = Math.max(4, Math.min(x - w / 2, 640 - w - 4));
    ctx.fillStyle = color || '#1f3a6e';
    rr(ctx, bx, y - 20, w, 20, 6); ctx.fill();
    ctx.fillStyle = '#fff'; ctx.textAlign = 'left'; ctx.textBaseline = 'middle';
    ctx.fillText(t, bx + 8, y - 9);
    ctx.restore();
  }
  function drawSceneBg(ctx, W, H, sc) {
    var night = has(sc.time_of_day, '夜') || has(sc.time_of_day, '深夜') || has(sc.time_of_day, '傍晚');
    var envt = str(sc.env_type);
    var indoor = has(envt, '室内') || has(envt, '商铺') || has(envt, '办公室') || has(envt, '娱乐') || has(envt, '餐厅') || has(envt, '房间');
    var i, x;
    if (indoor) {
      var hz = H * 0.62;
      var g1 = ctx.createLinearGradient(0, 0, 0, hz);
      g1.addColorStop(0, night ? '#2b3140' : '#dfe6f0'); g1.addColorStop(1, night ? '#3a4152' : '#e9edf4');
      ctx.fillStyle = g1; ctx.fillRect(0, 0, W, hz);
      ctx.fillStyle = has(sc.ground, '木') ? '#7a5a3c' : (has(sc.ground, '地砖') ? '#8d8a84' : '#6f6b64');
      ctx.fillRect(0, hz, W, H - hz);
      ctx.strokeStyle = 'rgba(0,0,0,.10)'; ctx.lineWidth = 1;
      for (i = 0; i < 6; i++) { ctx.beginPath(); ctx.moveTo(0, hz + i * (H - hz) / 6); ctx.lineTo(W, hz + i * (H - hz) / 6); ctx.stroke(); }
      if (has(envt, '商铺') || has(envt, '餐厅') || has(envt, '娱乐')) {
        ctx.fillStyle = 'rgba(255,255,255,.25)';
        for (i = 0; i < 5; i++) ctx.fillRect(24 + i * 122, hz - 128, 92, 86);
        ctx.fillStyle = 'rgba(120,90,60,.55)'; ctx.fillRect(24, hz - 44, 592, 14);
        if (has(envt, '餐厅')) { ctx.fillStyle = 'rgba(180,200,220,.5)'; ctx.fillRect(110, hz - 10, 120, 44); ctx.fillRect(400, hz - 10, 120, 44); }
      } else if (has(envt, '办公室')) {
        ctx.fillStyle = 'rgba(160,200,235,.55)'; ctx.fillRect(W * 0.56, hz - 172, 150, 110);
        ctx.fillStyle = '#c8b28a'; ctx.fillRect(56, hz - 70, 170, 16); ctx.fillRect(66, hz - 54, 12, 54); ctx.fillRect(204, hz - 54, 12, 54);
      } else {
        ctx.fillStyle = 'rgba(160,200,235,.55)'; rr(ctx, W - 190, hz - 180, 130, 120, 6); ctx.fill();
        ctx.fillStyle = '#5a4632'; ctx.fillRect(70, hz - 160, 92, 160);
        ctx.fillStyle = '#c8b48a'; ctx.beginPath(); ctx.arc(152, hz - 80, 5, 0, Math.PI * 2); ctx.fill();
        if (has(envt, '娱乐')) { ctx.fillStyle = 'rgba(200,120,255,.35)'; ctx.fillRect(0, 20, W, 16); }
      }
      if (has(sc.lighting, '霓虹') || has(envt, '娱乐')) { ctx.fillStyle = 'rgba(255,80,180,.22)'; ctx.fillRect(0, 0, W, 40); ctx.fillStyle = 'rgba(80,180,255,.22)'; ctx.fillRect(0, 40, W, 24); }
      if (has(sc.lighting, '室内灯光') || has(sc.lighting, '昏暗') || night) {
        var rg = ctx.createRadialGradient(W / 2, 20, 8, W / 2, 20, 280);
        rg.addColorStop(0, has(sc.lighting, '昏暗') ? 'rgba(255,230,160,.25)' : 'rgba(255,236,170,.45)');
        rg.addColorStop(1, 'rgba(255,236,170,0)');
        ctx.fillStyle = rg; ctx.fillRect(0, 0, W, H);
      }
    } else {
      var g2 = ctx.createLinearGradient(0, 0, 0, H * 0.62);
      if (night) { g2.addColorStop(0, '#0f1830'); g2.addColorStop(1, '#28324e'); } else { g2.addColorStop(0, '#9fc4ea'); g2.addColorStop(1, '#dfe9f4'); }
      ctx.fillStyle = g2; ctx.fillRect(0, 0, W, H * 0.62);
      var bw = [70, 96, 60, 120, 80, 54, 104, 88];
      ctx.fillStyle = night ? '#1c2438' : '#8a94a8';
      x = 0;
      for (i = 0; i < bw.length && x < W; i++) { ctx.fillRect(x, H * 0.62 - bw[i] * 0.8, bw[i] - 8, bw[i] * 0.8); x += bw[i]; }
      if (night) {
        ctx.fillStyle = 'rgba(255,220,130,.75)';
        for (i = 0; i < 3; i++) for (var wx = 0; wx < 15; wx++) ctx.fillRect(22 + wx * 42, H * 0.62 - 74 + i * 26, 8, 10);
      }
      var gr = has(sc.ground, '草地') ? '#5f8a55' : (has(sc.ground, '泥土') ? '#8a7253' : (has(sc.ground, '地砖') ? '#9a968f' : '#5c6068'));
      ctx.fillStyle = night ? '#2b2f3a' : gr; ctx.fillRect(0, H * 0.62, W, H * 0.38);
      if (has(envt, '街道') || has(envt, '公路') || has(envt, '小巷') || has(envt, '停车场')) {
        ctx.fillStyle = night ? '#3a3f4a' : '#63676f';
        ctx.beginPath(); ctx.moveTo(W * 0.30, H * 0.62); ctx.lineTo(W * 0.70, H * 0.62); ctx.lineTo(W * 0.92, H); ctx.lineTo(W * 0.08, H); ctx.closePath(); ctx.fill();
        ctx.strokeStyle = 'rgba(255,255,255,.55)'; ctx.lineWidth = 3;
        try { ctx.setLineDash([14, 12]); } catch (e0) {}
        ctx.beginPath(); ctx.moveTo(W * 0.5, H * 0.66); ctx.lineTo(W * 0.5, H); ctx.stroke();
        try { ctx.setLineDash([]); } catch (e1) {}
      }
      if (has(envt, '公园') || has(envt, '乡村') || has(envt, '野外')) {
        for (i = 0; i < 4; i++) {
          var tx = 66 + i * 156, ty = H * 0.60;
          ctx.fillStyle = '#5a4632'; ctx.fillRect(tx - 5, ty - 48, 10, 48);
          ctx.fillStyle = night ? '#1f3a2c' : '#4f8a58'; ctx.beginPath(); ctx.arc(tx, ty - 64, 32, 0, Math.PI * 2); ctx.fill();
        }
      }
      if (has(envt, '工地')) {
        ctx.strokeStyle = night ? '#8a7a3a' : '#d9a92b'; ctx.lineWidth = 6;
        ctx.beginPath(); ctx.moveTo(78, H * 0.62); ctx.lineTo(78, 36); ctx.lineTo(252, 36); ctx.stroke();
        ctx.beginPath(); ctx.moveTo(220, 36); ctx.lineTo(220, 118); ctx.stroke();
        ctx.fillStyle = 'rgba(180,160,120,.6)'; ctx.fillRect(330, H * 0.44, 120, H * 0.18);
      }
      if (has(envt, '码头')) {
        ctx.fillStyle = night ? '#1a2c44' : '#3a76a8'; ctx.fillRect(0, H * 0.72, W, H * 0.28);
        ctx.fillStyle = '#6a5a44'; ctx.fillRect(0, H * 0.62, W * 0.62, H * 0.10);
        ctx.fillStyle = night ? '#22303f' : '#5a6a7a'; ctx.fillRect(W * 0.66, H * 0.50, 150, 40);
      }
      if (has(envt, '车站')) {
        ctx.fillStyle = night ? '#2a3140' : '#b6bcc8'; ctx.fillRect(0, H * 0.50, W, 18);
        ctx.fillStyle = 'rgba(0,0,0,.25)'; ctx.fillRect(W * 0.18, H * 0.50, 8, H * 0.14); ctx.fillRect(W * 0.72, H * 0.50, 8, H * 0.14);
      }
      if (night || has(sc.lighting, '路灯')) {
        ctx.strokeStyle = '#3a3f48'; ctx.lineWidth = 5;
        ctx.beginPath(); ctx.moveTo(W * 0.86, H * 0.82); ctx.lineTo(W * 0.86, H * 0.30); ctx.lineTo(W * 0.80, H * 0.26); ctx.stroke();
        var lg = ctx.createRadialGradient(W * 0.80, H * 0.27, 4, W * 0.80, H * 0.27, 120);
        lg.addColorStop(0, 'rgba(255,230,150,.75)'); lg.addColorStop(1, 'rgba(255,230,150,0)');
        ctx.fillStyle = lg; ctx.beginPath(); ctx.arc(W * 0.80, H * 0.27, 120, 0, Math.PI * 2); ctx.fill();
      }
    }
    if (has(sc.weather, '雨')) {
      ctx.strokeStyle = 'rgba(200,220,240,.55)'; ctx.lineWidth = 2;
      for (i = 0; i < 64; i++) { var rx = (i * 97) % W, ry = (i * 53) % H; ctx.beginPath(); ctx.moveTo(rx, ry); ctx.lineTo(rx - 5, ry + 16); ctx.stroke(); }
      if (!indoor) { ctx.fillStyle = 'rgba(40,60,90,.18)'; ctx.fillRect(0, 0, W, H); }
    }
    if (has(sc.weather, '雪')) {
      ctx.fillStyle = 'rgba(255,255,255,.85)';
      for (i = 0; i < 70; i++) { ctx.beginPath(); ctx.arc((i * 71) % W, (i * 43) % H, 2, 0, Math.PI * 2); ctx.fill(); }
      if (!indoor) { ctx.fillStyle = 'rgba(255,255,255,.15)'; ctx.fillRect(0, 0, W, H); }
    }
    if (has(sc.weather, '雾')) { ctx.fillStyle = 'rgba(220,225,232,.55)'; ctx.fillRect(0, 0, W, H); }
    if (night && !indoor) { ctx.fillStyle = 'rgba(8,14,36,.28)'; ctx.fillRect(0, 0, W, H); }
  }
  function drawFigure(ctx, ent, x, y, sc) {
    var f = ent.features || {};
    var role = str(ent.role) || '人员';
    var act = str(ent.action);
    var skin = SKIN_PAL[str(f.skin_tone).trim()] || SKIN_PAL['正常'];
    var hp = HAIR_PAL[str(f.hair_color).trim()] || HAIR_PAL['黑色'];
    var clothSrc = [str(ent.clothing), str(f.clothing_top), str(f.clothing_outer)].join(' ');
    var cloth = colorFromText(clothSrc, role === '被害人' ? '#7a6252' : (role === '民警' ? '#1d3666' : '#34445c'));
    var pants = colorFromText(str(f.clothing_bottom), '#262c36');
    var fat = has(f.build, '胖') || has(f.build, '壮') || has(f.build, '健壮');
    var run = has(act, '跑') || has(act, '逃');
    var sit = has(act, '坐') || has(act, '蹲');
    var down = has(act, '倒地');
    softBlob(ctx, x, y + 4 * sc, 48 * sc, 10 * sc, 'rgba(0,0,0,.35)');
    ctx.save();
    ctx.translate(x, y);
    ctx.scale(sc, sc);
    if (down) { ctx.translate(0, -20); ctx.rotate(-Math.PI / 2 + 0.12); }
    var legLen = sit ? 30 : 66;
    ctx.lineCap = 'round';
    ctx.strokeStyle = shade(pants, -18); ctx.lineWidth = 15;
    ctx.beginPath(); ctx.moveTo(-11, -8); ctx.lineTo(run ? -32 : -13, legLen); ctx.stroke();
    ctx.strokeStyle = pants; ctx.lineWidth = 15;
    ctx.beginPath(); ctx.moveTo(11, -8); ctx.lineTo(run ? 26 : 13, legLen); ctx.stroke();
    ctx.fillStyle = colorFromText(str(f.shoes), '#1b1e24');
    ctx.beginPath(); ctx.ellipse(run ? -35 : -13, legLen + 6, 13, 7, 0, 0, Math.PI * 2); ctx.fill();
    ctx.beginPath(); ctx.ellipse(run ? 29 : 13, legLen + 6, 13, 7, 0, 0, Math.PI * 2); ctx.fill();
    var tw = fat ? 34 : 29;
    var tg = ctx.createLinearGradient(-tw, 0, tw, 0);
    tg.addColorStop(0, shade(cloth, -30)); tg.addColorStop(0.45, cloth); tg.addColorStop(0.62, shade(cloth, 18)); tg.addColorStop(1, shade(cloth, -30));
    ctx.fillStyle = tg;
    ctx.beginPath();
    ctx.moveTo(-tw, -112); ctx.quadraticCurveTo(0, -122, tw, -112);
    ctx.quadraticCurveTo(tw + 6, -70, tw - 2, -18); ctx.lineTo(-tw + 2, -18);
    ctx.quadraticCurveTo(-tw - 6, -70, -tw, -112); ctx.closePath(); ctx.fill();
    ctx.fillStyle = 'rgba(240,244,249,.9)'; ctx.beginPath(); ctx.moveTo(-11, -112); ctx.lineTo(0, -96); ctx.lineTo(11, -112); ctx.closePath(); ctx.fill();
    softBlob(ctx, 0, -60, 22, 30, 'rgba(255,255,255,.10)');
    ctx.fillStyle = shade(skin.base, -22); ctx.fillRect(-7, -128, 14, 20);
    var armCol = shade(cloth, -8);
    ctx.strokeStyle = armCol; ctx.lineWidth = 13; ctx.lineCap = 'round';
    ctx.beginPath(); ctx.moveTo(-tw + 2, -104);
    if (has(act, '挥手') || has(act, '举')) ctx.lineTo(-58, -158);
    else if (has(act, '持刀') || has(act, '威胁') || has(act, '持枪') || has(act, '持械')) ctx.lineTo(-54, -86);
    else if (has(act, '张望')) ctx.lineTo(-44, -122);
    else ctx.lineTo(-tw - 6, -42);
    ctx.stroke();
    ctx.beginPath(); ctx.moveTo(tw - 2, -104);
    if (has(act, '持刀') || has(act, '威胁') || has(act, '持枪') || has(act, '持械') || has(act, '搬运') || has(act, '手持')) ctx.lineTo(56, -104);
    else if (has(act, '挥手')) ctx.lineTo(60, -150);
    else if (has(act, '张望')) ctx.lineTo(44, -122);
    else ctx.lineTo(tw + 6, -42);
    ctx.stroke();
    if (has(act, '持刀') || has(act, '威胁')) {
      ctx.strokeStyle = '#cfd4dc'; ctx.lineWidth = 5; ctx.beginPath(); ctx.moveTo(56, -104); ctx.lineTo(84, -130); ctx.stroke();
      ctx.strokeStyle = '#2e221c'; ctx.lineWidth = 7; ctx.beginPath(); ctx.moveTo(51, -99); ctx.lineTo(60, -108); ctx.stroke();
    }
    if (has(act, '持枪') || has(act, '持械')) { ctx.fillStyle = '#16181d'; rr(ctx, 54, -110, 38, 9, 2); ctx.fill(); rr(ctx, 56, -106, 10, 22, 2); ctx.fill(); }
    if (has(act, '搬运') || has(act, '手持')) { ctx.fillStyle = '#8a6a3a'; rr(ctx, 32, -146, 46, 36, 4); ctx.fill(); }
    var hy = -144, hr = 21;
    var hgr = ctx.createRadialGradient(-6, hy - 8, 2, 0, hy, hr + 4);
    hgr.addColorStop(0, skin.light); hgr.addColorStop(0.6, skin.base); hgr.addColorStop(1, skin.shadow);
    ctx.fillStyle = hgr; ctx.beginPath(); ctx.ellipse(0, hy, hr * 0.9, hr * 1.06, 0, 0, Math.PI * 2); ctx.fill();
    var hs = str(f.hair_style);
    if (!has(hs, '光头')) {
      ctx.fillStyle = hp.base;
      if (has(hs, '长发') || has(hs, '马尾') || has(hs, '波波') || has(hs, '双马尾') || has(hs, '盘发')) {
        ctx.beginPath(); ctx.ellipse(0, hy - 2, hr + 3, hr + 5, 0, Math.PI * 0.9, Math.PI * 2.1); ctx.fill();
        ctx.fillRect(-hr - 3, hy - 2, 9, 40); ctx.fillRect(hr - 6, hy - 2, 9, 40);
      } else {
        ctx.beginPath(); ctx.ellipse(0, hy - 4, hr, hr * 0.72, 0, Math.PI, Math.PI * 2); ctx.fill();
      }
    }
    var hat2 = str(f.hat);
    if (hat2 && hat2 !== '无') {
      ctx.fillStyle = has(hat2, '安全') ? '#e0a81f' : (has(hat2, '毛线') ? '#7a4a4a' : '#39424f');
      ctx.beginPath(); ctx.ellipse(0, hy - 8, hr + 2, hr * 0.8, 0, Math.PI, Math.PI * 2); ctx.fill();
      ctx.fillRect(-hr - 2, hy - 10, (hr + 2) * 2, 6);
    }
    var gl = str(f.glasses);
    if (gl && gl !== '无') { ctx.strokeStyle = has(gl, '墨镜') ? '#111' : '#2a2d33'; ctx.lineWidth = 2.4; ctx.beginPath(); ctx.arc(-7, hy - 2, 5, 0, Math.PI * 2); ctx.stroke(); ctx.beginPath(); ctx.arc(7, hy - 2, 5, 0, Math.PI * 2); ctx.stroke(); }
    if (has(f.mask, '口罩') || has(f.mask, '面罩')) { ctx.fillStyle = '#e8eef5'; rr(ctx, -13, hy + 2, 26, 14, 5); ctx.fill(); }
    if (has(f.beard, '络腮') || has(f.beard, '全须')) { ctx.fillStyle = hp.base; ctx.beginPath(); ctx.ellipse(0, hy + 8, hr * 0.8, hr * 0.5, 0, 0.1, Math.PI - 0.1); ctx.fill(); }
    ctx.restore();
    var tagTxt = (role + (ent.name ? ' ' + str(ent.name).slice(0, 8) : '')) + (act ? ' · ' + act : '');
    drawTag(ctx, x, y - 178 * sc - 4, tagTxt, role === '被害人' ? '#8a4b3a' : (role === '民警' ? '#1f3a6e' : '#3a3f9e'));
  }
  function drawVehicleMini(ctx, ent, x, y, sc) {
    var f = ent.features || {};
    ctx.save();
    ctx.translate(x, y);
    ctx.scale(sc * 0.60, sc * 0.60);
    ctx.translate(-260, -388);
    drawVehicleShape(ctx, f);
    ctx.restore();
    var vt = str(f.vehicle_type) || '车辆';
    drawTag(ctx, x, y - 140 * sc * 0.60 + 10, (str(ent.name) || vt) + (ent.action ? ' · ' + str(ent.action) : ''), '#7a3b2e');
  }
  function drawObjectMini(ctx, ent, x, y, sc) {
    var f = ent.features || {};
    var main = colOf(f.color, '#5b6b82');
    ctx.save();
    ctx.translate(x, y - 46 * sc);
    ctx.scale(sc * 0.52, sc * 0.52);
    ctx.fillStyle = main;
    rr(ctx, -110, -96, 220, 180, 18); ctx.fill();
    var sec = colOf(f.color2, '');
    if (sec) { ctx.fillStyle = sec; rr(ctx, -110, 20, 220, 64, 16); ctx.fill(); }
    ctx.strokeStyle = 'rgba(255,255,255,.4)'; ctx.lineWidth = 5; rr(ctx, -84, -70, 168, 60, 10); ctx.stroke();
    ctx.restore();
    var cat = str(f.category) || '物证';
    drawTag(ctx, x, y - 128 * sc, (str(ent.name) || cat) + (ent.action ? ' · ' + str(ent.action) : ''), '#4b5d3a');
  }
  function drawScene(ctx, W, H, sc, opt) {
    ctx.clearRect(0, 0, W, H);
    drawSceneBg(ctx, W, H, sc);
    var ents = (sc.entities || []).slice();
    ents.sort(function (a, b) { return posXY(a.position).y - posXY(b.position).y; });
    ents.forEach(function (ent) {
      var px = posXY(ent.position);
      var x = px.x * W, y = px.y * H, s = px.scale * (W / 640);
      if (ent.kind === 'vehicle') drawVehicleMini(ctx, ent, x, y, s);
      else if (ent.kind === 'evidence') drawObjectMini(ctx, ent, x, y, s);
      else drawFigure(ctx, ent, x, y, s);
    });
    if (!(opt && opt.noBadge)) {
      var title = str(sc.title) || (opt && opt.name) || '现场瞬间还原';
      ctx.font = 'bold 15px "Microsoft YaHei",sans-serif';
      var tw = Math.min(W - 20, ctx.measureText(title.slice(0, 24)).width + 24);
      var tg0 = ctx.fillStyle;
      ctx.fillStyle = 'rgba(244,240,231,.94)'; rr(ctx, 10, 10, tw, 30, 8); ctx.fill();
      ctx.strokeStyle = 'rgba(60,54,46,.5)'; ctx.lineWidth = 1.2; rr(ctx, 10, 10, tw, 30, 8); ctx.stroke();
      ctx.fillStyle = '#2c2926'; ctx.textAlign = 'left'; ctx.textBaseline = 'middle';
      ctx.fillText(title.slice(0, 24), 22, 25);
      ctx.fillStyle = 'rgba(244,240,231,.94)'; ctx.fillRect(0, H - 24, W, 24);
      ctx.strokeStyle = 'rgba(60,54,46,.5)'; ctx.beginPath(); ctx.moveTo(0, H - 24); ctx.lineTo(W, H - 24); ctx.stroke();
      ctx.fillStyle = '#2c2926'; ctx.font = '11px "Microsoft YaHei",sans-serif';
      ctx.fillText('现场还原草图（写实铅笔速写风格：环境 + 人物 + 车辆 + 物证）· 仅供参考 · 以办案人员核实为准', 10, H - 12);
    }
  }

  /* ------------------------------------------------------------- 状态与渲染 */
  function syncTabs(tabsEl) {
    if (!tabsEl) return;
    Array.prototype.forEach.call(tabsEl.children, function (c, idx) { c.classList.toggle('on', TABS[idx] === state.target); });
  }
  function setCanvasForTarget() {
    var cv = els.canvas; if (!cv) return;
    if (state.target === 'scene') { cv.width = 640; cv.height = 360; cv.className = 'pt-canvas wide'; }
    else { cv.width = 520; cv.height = 520; cv.className = 'pt-canvas'; }
  }
  function renderCanvas() {
    var cv = els.canvas; if (!cv) return;
    if (window.XzPortrait3D && els.host3d) {
      var wide3d = state.target === 'scene';
      els.host3d.style.display = 'block';
      cv.style.display = 'none';
      try { if (window.XzPortrait3D.setSize) window.XzPortrait3D.setSize(520, wide3d ? 320 : 520); } catch (e1) {}
      try { window.XzPortrait3D.update(state.features, { type: state.target, scene: state.scene, tune: state.tune }); } catch (e0) {}
      return;
    }
    if (els.host3d) els.host3d.style.display = 'none';
    cv.style.display = 'block';
    var ctx = cv.getContext('2d');
    ctx.clearRect(0, 0, cv.width, cv.height);
    var opt = { name: (els.name && els.name.value) || state.name };
    if (state.target === 'scene') {
      if (els.name && els.name.value) state.scene.title = els.name.value;
      drawScene(ctx, cv.width, cv.height, state.scene, opt);
      sketchify(cv);
    } else if (state.target === 'vehicle') { drawVehicle(ctx, cv.width, cv.height, state.features, opt); sketchify(cv); }
    else if (state.target === 'evidence') { drawObject(ctx, cv.width, cv.height, state.features, opt); sketchify(cv); }
    else drawSuspect(ctx, cv.width, cv.height, state.features, opt);
  }
  function renderAiResult() {
    if (els.aiImgWrap) els.aiImgWrap.innerHTML = '';
    if (els.bUseAi) els.bUseAi.disabled = true;
    if (els.aiMsg) { els.aiMsg.className = 'pt-msg'; els.aiMsg.textContent = ''; }
    if (els.refineWrap) els.refineWrap.innerHTML = '';
    if (els.bUseRefine) els.bUseRefine.disabled = true;
    if (els.refineMsg) { els.refineMsg.className = 'pt-msg'; els.refineMsg.textContent = ''; }
    if (els.sceneImgWrap) els.sceneImgWrap.innerHTML = '';
    if (els.bUseScene) els.bUseScene.disabled = true;
    if (els.sceneMsg) { els.sceneMsg.className = 'pt-msg'; els.sceneMsg.textContent = ''; }
    if (els.promptBox) { els.promptBox.textContent = ''; els.promptBox.style.display = 'none'; }
  }

  function buildFieldControl(grid, featObj, d, onChange) {
    var k = d[0], lab = d[1], opt = d[2];
    grid.appendChild(el('div', 'pt-fl', lab));
    var ctl;
    if (opt) {
      ctl = document.createElement('select'); ctl.className = 'pt-sel';
      var cur = str(featObj[k]);
      opt.forEach(function (o) { var op = document.createElement('option'); op.value = o; op.textContent = o || '（未选）'; ctl.appendChild(op); });
      if (cur && opt.indexOf(cur) < 0) { var o2 = document.createElement('option'); o2.value = cur; o2.textContent = cur; ctl.appendChild(o2); }
      ctl.value = cur || '';
      ctl.onchange = function () { featObj[k] = ctl.value; if (onChange) onChange(); };
    } else {
      ctl = document.createElement('input'); ctl.className = 'pt-inp'; ctl.value = str(featObj[k]);
      ctl.placeholder = '可手动填写或由 AI 解析填入';
      ctl.oninput = function () { featObj[k] = ctl.value; if (onChange) onChange(); };
    }
    ctl.setAttribute('data-k', k);
    grid.appendChild(ctl);
    return ctl;
  }
  function setFeatures(f) {
    state.features = {};
    if (f && typeof f === 'object') {
      Object.keys(f).forEach(function (k) {
        var v = f[k];
        if (Array.isArray(v)) v = v.join('、');
        if (v && typeof v === 'object') return;
        state.features[k] = str(v);
      });
    }
  }
  function applySceneFeatures(f) {
    f = f && typeof f === 'object' ? f : {};
    ['title', 'moment', 'time_of_day', 'weather', 'lighting', 'ground', 'environment', 'atmosphere', 'other_notes', 'summary'].forEach(function (k) {
      if (f[k] != null && str(f[k])) state.scene[k] = str(f[k]);
    });
    if (Array.isArray(f.entities)) {
      state.scene.entities = f.entities.slice(0, 12).map(function (e, i) {
        e = (e && typeof e === 'object') ? e : {};
        var kind = ['suspect', 'vehicle', 'evidence'].indexOf(e.kind) >= 0 ? e.kind : 'suspect';
        var feats = {};
        if (e.features && typeof e.features === 'object') {
          Object.keys(e.features).forEach(function (k) { var v = e.features[k]; feats[k] = Array.isArray(v) ? v.join('、') : str(v); });
        }
        var role = str(e.role) || (kind === 'vehicle' ? '其他' : (kind === 'evidence' ? '其他' : '嫌疑人'));
        var tn0 = (e.tune && typeof e.tune === 'object') ? { x: Number(e.tune.x) || 0, y: Number(e.tune.y) || 0, scale: e.tune.scale == null ? 1 : (Number(e.tune.scale) || 1), rotY: Number(e.tune.rotY) || 0 } : null;
        return {
          role: role, kind: kind,
          name: str(e.name) || (role + (i + 1)),
          position: str(e.position) || ENTITY_POSITIONS[(i * 3) % ENTITY_POSITIONS.length],
          facing: str(e.facing) || '面向镜头',
          action: str(e.action) || (kind === 'vehicle' ? '驾驶车辆' : '站立'),
          clothing: str(e.clothing),
          features: feats,
          tune: tn0
        };
      });
      state.sceneSel = state.scene.entities.length ? 0 : -1;
    }
    if (state.scene.title) state.name = state.scene.title;
  }
  function loadSceneFromFeatures(f) {
    state.scene = emptyScene();
    applySceneFeatures(f || {});
  }
  function sceneFeatureObj() {
    var sc = state.scene, o = {};
    SCENE_FIELDS.forEach(function (d) { o[d[0]] = str(sc[d[0]]); });
    o.title = str(sc.title);
    o.summary = str(sc.summary);
    o.entities = (sc.entities || []).map(function (ent) {
      var feats = {};
      Object.keys(ent.features || {}).forEach(function (k) { feats[k] = str(ent.features[k]); });
      return { role: str(ent.role), kind: ent.kind || 'suspect', name: str(ent.name), position: str(ent.position), facing: str(ent.facing), action: str(ent.action), clothing: str(ent.clothing), features: feats, tune: ent.tune || undefined };
    });
    return o;
  }

  /* ------------------------------------------------------------- 样式 */
  function injectStyle() {
    if (styleInjected && g(STYLE_ID)) return;
    styleInjected = true;
    var st = document.createElement('style'); st.id = STYLE_ID;
    st.textContent = [
      '#xzPortraitBtn{flex:none;height:30px;margin:0 6px 0 8px;padding:0 12px;display:flex;align-items:center;gap:6px;border-radius:9px;cursor:pointer;font-family:inherit;font-size:11.5px;color:#4a53c0;border:1px solid rgba(124,92,255,.35);background:rgba(124,92,255,.16);user-select:none;white-space:nowrap}',
      '#xzPortraitBtn:hover{background:rgba(124,92,255,.24)}',
      '#xzPortraitLayer{position:fixed;inset:0;z-index:9997;display:none;place-items:center;background:rgba(238,242,250,.62);backdrop-filter:blur(18px)}',
      '#xzPortraitLayer.show{display:grid}',
      '#xzPortraitLayer .pt-card{width:min(1240px,97vw);height:min(90vh,920px);display:flex;flex-direction:column;border-radius:20px;overflow:hidden;background:linear-gradient(165deg,rgba(255,255,255,.98),rgba(248,250,255,.98));border:1px solid rgba(23,38,74,.10);box-shadow:0 30px 90px rgba(50,70,130,.24)}',
      '#xzPortraitLayer .pt-hd{flex:none;display:flex;align-items:center;justify-content:space-between;padding:12px 18px;border-bottom:1px solid rgba(23,38,74,.08);background:linear-gradient(180deg,rgba(124,92,255,.07),rgba(255,255,255,0))}',
      '#xzPortraitLayer .pt-hd b{font-size:15px;color:#16203a}',
      '#xzPortraitLayer .pt-x{font-size:11.5px;color:#4a53c0;border:1px solid rgba(124,92,255,.3);background:rgba(124,92,255,.08);border-radius:8px;padding:3px 10px;cursor:pointer}',
      '.pt-wrap{display:flex;gap:12px;padding:12px 14px;min-height:0;flex:1}',
      '.pt-left{flex:none;width:544px;display:flex;flex-direction:column;gap:8px;min-width:0;overflow:auto}',
      '.pt-right{flex:1;min-width:0;overflow:auto;padding-right:4px;display:flex;flex-direction:column;gap:8px}',
      '.pt-tabs{display:flex;gap:6px}',
      '.pt-tab{flex:1;height:34px;border-radius:9px;border:1px solid rgba(124,92,255,.25);background:rgba(124,92,255,.06);color:#3b3fa8;font-size:12.5px;cursor:pointer}',
      '.pt-tab.on{background:#2f6be0;color:#fff;border-color:#2f6be0}',
      '.pt-canvas{width:520px;height:520px;border-radius:14px;border:1px solid rgba(23,38,74,.12);box-shadow:0 8px 26px rgba(50,70,130,.12);background:#eef2f9;display:block;margin:0 auto}',
      '.pt-canvas.wide{width:520px;height:292.5px}',
      '.pt-result-img{object-fit:cover;background:#fff;cursor:zoom-in}',
      '.pt-placeholder{width:520px;min-height:340px;border-radius:14px;border:1px dashed rgba(23,38,74,.28);background:linear-gradient(160deg,#f5f7fb,#e7edf6);display:flex;flex-direction:column;align-items:center;justify-content:center;gap:8px;color:#4b5675;text-align:center;padding:20px;box-sizing:border-box}',
      '.pt-ph-title{font-size:15px;font-weight:700;color:#25305a}',
      '.pt-ph-sub{font-size:12px;line-height:1.6;color:#5b6b82;max-width:420px}',
      '.pt-result-badge{display:none;font-size:11px;color:#4b5675;text-align:center;margin-top:2px}',
      '.pt-row{display:flex;gap:6px;align-items:center;flex-wrap:wrap}',
      '.pt-btn{height:30px;padding:0 12px;border-radius:9px;border:1px solid rgba(124,92,255,.3);background:#fff;color:#333b9e;font-size:12px;cursor:pointer}',
      '.pt-btn.primary{background:#2f6be0;border-color:#2f6be0;color:#fff}',
      '.pt-btn.warn{background:#fff7ed;border-color:#f59e0b;color:#b45309}',
      '.pt-btn:disabled{opacity:.55;cursor:default}',
      '.pt-inp,.pt-sel{height:28px;border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:0 8px;font-size:12px;color:#16203a;background:#fff;font-family:inherit;min-width:0}',
      '.pt-fgrid{display:grid;grid-template-columns:88px 1fr 88px 1fr;gap:6px 8px;align-items:center}',
      '.pt-fl{font-size:11.5px;color:#4b5675;text-align:right;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}',
      '.pt-card{border:1px solid rgba(23,38,74,.09);border-radius:12px;padding:8px 10px;background:#f8fafc}',
      '.pt-ct{font-size:12px;font-weight:700;color:#25305a;margin-bottom:6px}',
      '.pt-ta{width:100%;min-height:66px;border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:6px 8px;font-size:12px;font-family:inherit;color:#16203a;resize:vertical;box-sizing:border-box}',
      '.pt-msg{font-size:11.5px;color:#4b5675;line-height:1.5;word-break:break-all}',
      '.pt-ai-img{max-width:100%;border-radius:10px;border:1px solid rgba(23,38,74,.1);display:block;margin:6px 0}',
      '.pt-list{display:grid;grid-template-columns:repeat(auto-fill,minmax(96px,1fr));gap:6px}',
      '.pt-item{position:relative;border:1px solid rgba(23,38,74,.1);border-radius:8px;overflow:hidden;cursor:pointer;background:#fff}',
      '.pt-item img{width:100%;height:64px;object-fit:cover;display:block}',
      '.pt-item .nm{font-size:10px;color:#334;padding:2px 4px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}',
      '.pt-item .del{position:absolute;right:2px;top:2px;width:16px;height:16px;line-height:14px;text-align:center;border-radius:8px;background:rgba(239,68,68,.9);color:#fff;font-size:11px}',
      '.pt-badge{display:inline-block;padding:1px 6px;border-radius:6px;font-size:10px;background:#eef2ff;color:#3b4bd8}',
      '.pt-err{color:#b42318;font-size:11.5px;white-space:pre-wrap}',
      '.pt-ent{display:flex;align-items:center;gap:6px;padding:4px 6px;border-radius:8px;border:1px solid rgba(23,38,74,.08);background:#fff;cursor:pointer;margin-top:4px;font-size:11.5px;color:#25305a}',
      '.pt-ent.on{border-color:#2f6be0;background:rgba(47,107,224,.06)}',
      '.pt-ent-ic{flex:none;width:20px;height:20px;border-radius:5px;background:#1f3a6e;color:#fff;font-size:11px;display:flex;align-items:center;justify-content:center}',
      '.pt-ent-nm{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}',
      '.pt-ent-del{flex:none;height:22px;padding:0 8px;border-radius:6px;border:1px solid rgba(180,35,24,.3);background:#fff5f5;color:#b42318;font-size:10.5px;cursor:pointer}',
      '.pt-prompt{display:none;margin-top:6px;padding:8px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;font-size:11.5px;color:#25305a;line-height:1.55;white-space:pre-wrap;word-break:break-all;max-height:150px;overflow:auto}',
      '.pt-thumbs{display:flex;gap:6px;flex-wrap:wrap;margin-top:6px}',
      '.pt-thumb{position:relative;width:84px;height:56px;border-radius:6px;overflow:hidden;border:1px solid rgba(23,38,74,.12)}',
      '.pt-thumb img{width:100%;height:100%;object-fit:cover;display:block}',
      '.pt-thumb span{position:absolute;right:2px;top:2px;width:16px;height:16px;line-height:14px;text-align:center;border-radius:8px;background:rgba(239,68,68,.9);color:#fff;font-size:11px;cursor:pointer}'
    ].join('');
    document.head.appendChild(st);
  }

  /* ------------------------------------------------------------- 现场还原卡片构建（实体/环境/照片/生成） */
  function detectKindLabel(k) { return k === 'vehicle' ? '车' : (k === 'evidence' ? '物' : '人'); }

  /* ------------------------------------------------------------- 编辑器（弹层与案件详情共用） */
  function resetState(caseId) {
    state.caseId = caseId || '';
    state.editingId = '';
    state.target = 'suspect';
    state.features = {};
    state.aiGen = 0;
    state.aiImageB64 = ''; state.aiImageUrl = '';
    state.refineB64 = ''; state.refineUrl = '';
    state.sceneB64 = ''; state.sceneUrl = ''; state.promptText = '';
    state.desc = ''; state.note = ''; state.name = '';
    state.scene = emptyScene(); state.sceneSel = -1; state.photos = [];
    state.tune = defaultTune(); state.stageMode = 'sketch'; state.resultB64 = ''; state.resultUrl = ''; state.resultLabel = ''; state.showResult = false;
  }

  function buildEditor(container, caseId, opts) {
    opts = opts || {};
    injectStyle();
    resetState(caseId);
    container.innerHTML = '';
    els = {};

    var wrap = el('div', 'pt-wrap');
    var left = el('div', 'pt-left'), right = el('div', 'pt-right');
    wrap.appendChild(left); wrap.appendChild(right);

    /* 目标类型页签 */
    var tabs = el('div', 'pt-tabs');
    TABS.forEach(function (tk) {
      var b = el('button', 'pt-tab' + (tk === state.target ? ' on' : ''), TARGET_LABEL[tk]);
      b.type = 'button';
      b.onclick = function () {
        if (state.target === tk) return;
        state.target = tk; state.editingId = ''; state.aiGen = 0;
        state.tune = defaultTune();
        if (tk !== 'scene') state.features = {};
        state.aiImageB64 = ''; state.aiImageUrl = ''; state.refineB64 = ''; state.refineUrl = ''; state.sceneB64 = ''; state.sceneUrl = '';
        clearStageResult();
        syncTabs(tabs);
        setCanvasForTarget(); renderRight(); renderCanvas();
        if (els.msg) { els.msg.className = 'pt-msg'; els.msg.textContent = '已切换到「' + TARGET_LABEL[tk] + '」。' + (tk === 'scene' ? '先选环境卡片、添加多个实体（右侧图示卡片+微调滑块），或用口述让 AI 解析现场结构，左侧实时 3D 预览，再生成现场还原图。' : '点击右侧图示卡片选择细节（可横向滑动）、用下方微调滑块调整位置/角度/大小，左侧实时 3D 预览并自动生成写实画像。'); }
      };
      tabs.appendChild(b);
    });
    left.appendChild(tabs);

    var nameRow = el('div', 'pt-row');
    var nmLab = el('span', 'pt-fl', '名称'); nmLab.style.textAlign = 'left';
    var nmInp = el('input', 'pt-inp'); nmInp.placeholder = '如：嫌疑人甲（目击者描述）/ 嫌疑车辆 / 涉案背包 / 便利店门口案发瞬间';
    nmInp.style.flex = '1';
    nmInp.oninput = function () { state.name = nmInp.value; if (state.target === 'scene') state.scene.title = nmInp.value; renderCanvas(); };
    els.name = nmInp;
    nameRow.appendChild(nmLab); nameRow.appendChild(nmInp);
    left.appendChild(nameRow);

    var cv = el('canvas', 'pt-canvas'); cv.width = 520; cv.height = 520;
    els.canvas = cv;
    var cvWrap = el('div', 'pt-stage-wrap'); cvWrap.style.display = 'none'; cvWrap.appendChild(cv); els.cvWrap = cvWrap;
    var host3d = el('div', 'pt-3d-host'); host3d.style.cssText = 'width:520px;height:520px;display:none';
    cvWrap.appendChild(host3d); els.host3d = host3d;
    var phWrap = el('div', 'pt-placeholder');
    phWrap.appendChild(el('div', 'pt-ph-title', '3D 立体画像 / 照片级写实预览'));
    phWrap.appendChild(el('div', 'pt-ph-sub', '右侧以图示卡片展示全部备选细节（横向滑动选择），选中后左侧实时 3D 渲染；输入口述或修改任意特征会自动生成照片级写实画像（开源写实模型 Realistic Vision，离线 GPU 加速，首次约 10–40 秒，之后约 5–10 秒）'));
    phWrap.appendChild(el('div', 'pt-ph-sub', '3D 视图可拖拽旋转、滚轮缩放；下方「3D 造型微调」滑块可调整位置、大小、角度（嫌疑人还可微调脸宽/脸长），做到和游戏捏脸捏人一样。'));
    els.phWrap = phWrap;
    var resWrap = el('div', 'pt-stage-wrap'); resWrap.style.display = 'none';
    var resImg = el('img', 'pt-canvas pt-result-img'); resImg.alt = '照片级写实结果';
    resImg.title = '点击查看大图';
    resImg.onclick = function () {
      try {
        if (resImg.src && resImg.src !== window.location.href) {
          var w = window.open('', '_blank');
          if (w) { w.document.title = '写实画像'; w.document.body.style.margin = '0'; w.document.body.style.background = '#111'; w.document.body.innerHTML = '<img src="' + resImg.src + '" style="max-width:100vw;max-height:100vh;display:block;margin:0 auto">'; }
        }
      } catch (e0) {}
    };
    resWrap.appendChild(resImg);
    var resBadge = el('div', 'pt-result-badge', 'AI 写实生成 · 仅作辅助参考');
    els.resWrap = resWrap; els.resultImg = resImg; els.resultBadge = resBadge;
    left.appendChild(phWrap); left.appendChild(cvWrap); left.appendChild(resWrap); left.appendChild(resBadge);
    var viewRow = el('div', 'pt-row'); viewRow.style.display = 'flex';
    var bViewSketch = el('button', 'pt-btn', '3D 立体模型（可拖拽旋转/捏脸微调）'); bViewSketch.type = 'button';
    var bViewResult = el('button', 'pt-btn primary', '照片级写实结果'); bViewResult.type = 'button'; bViewResult.disabled = true;
    bViewSketch.onclick = function () { state.stageMode = 'sketch'; updateStage(); renderCanvas(); };
    bViewResult.onclick = function () { if (state.resultB64 || state.resultUrl) { state.stageMode = 'result'; updateStage(); } };
    viewRow.appendChild(bViewSketch); viewRow.appendChild(bViewResult);
    left.appendChild(viewRow);
    els.viewRow = viewRow; els.bViewSketch = bViewSketch; els.bViewResult = bViewResult;

    var tuneCard = el('div', 'pt-card');
    var tuneHost = el('div'); tuneCard.appendChild(tuneHost);
    left.appendChild(tuneCard);
    els.tuneCard = tuneCard; els.tuneHost = tuneHost;
    function rebuildTune() {
      if (!els.tuneHost) return;
      if (state.target === 'scene' || !window.XzPortraitPicker || !window.XzPortraitPicker.buildTune) { tuneCard.style.display = 'none'; return; }
      tuneCard.style.display = '';
      window.XzPortraitPicker.buildTune(els.tuneHost, state.tune, { target: state.target, title: '3D 造型微调（捏人：位置 / 大小 / 角度，实时生效）' }, function () { showSketchStage(); renderCanvas(); });
    }
    function showSketchStage() {
      if (state.stageMode === 'result') { state.stageMode = 'sketch'; updateStage(); }
      else if (!state.stageMode) { state.stageMode = 'sketch'; updateStage(); }
    }

    var btns = el('div', 'pt-row');
    var bSave = el('button', 'pt-btn primary', '保存画像'); els.bSave = bSave;
    var chkEv = el('input'); chkEv.type = 'checkbox'; chkEv.checked = true;
    var lblEv = el('label', 'pt-msg', '同时存入案件证据（SHA-256 + 保管链 + 审计）');
    lblEv.style.display = 'inline-flex'; lblEv.style.alignItems = 'center'; lblEv.style.gap = '4px';
    lblEv.insertBefore(chkEv, lblEv.firstChild);
    var bExp = el('button', 'pt-btn', '导出 PNG');
    var bNew = el('button', 'pt-btn', '清空重画');
    btns.appendChild(bSave); btns.appendChild(bExp); btns.appendChild(bNew);
    left.appendChild(btns);
    left.appendChild(lblEv);
    var msg = el('div', 'pt-msg', '提示：左侧默认显示照片级写实画像；输入口述点「AI 解析并生成写实画像」，或手动修改任意特征，都会自动用写实模型生成真实比例、真实细节的人像/车辆/物证（未配置云端 Key 时使用本机离线写实引擎；AI 结果仅作办案辅助参考）。');
    els.msg = msg; left.appendChild(msg);
    left.appendChild(el('div', 'pt-msg', '现场还原：可叠加多人/车辆/物证/环境，并附加事后补拍照片作为参考，由 AI 编译提示词生成写实还原图（需配置图像生成 Key；未配置时会给出完整提示词）。'));

    function updateStage() {
      var hasRes = !!(state.resultB64 || state.resultUrl);
      var mode = state.stageMode || (hasRes ? 'result' : 'sketch');
      if (mode === 'result' && !hasRes) mode = 'sketch';
      if (mode === 'placeholder' && window.XzPortrait3D && els.host3d) mode = 'sketch';
      if (mode === 'sketch') state.showResult = false;
      else if (mode === 'result') state.showResult = true;
      if (els.phWrap) els.phWrap.style.display = mode === 'placeholder' ? 'flex' : 'none';
      if (els.cvWrap) els.cvWrap.style.display = mode === 'sketch' ? 'block' : 'none';
      if (els.resWrap) els.resWrap.style.display = mode === 'result' ? 'block' : 'none';
      if (els.resultBadge) els.resultBadge.style.display = mode === 'result' ? 'block' : 'none';
      if (els.viewRow) els.viewRow.style.display = 'flex';
      if (els.bViewSketch) els.bViewSketch.className = 'pt-btn' + (mode === 'sketch' ? ' primary' : '');
      if (els.bViewResult) {
        els.bViewResult.disabled = !hasRes;
        els.bViewResult.className = 'pt-btn' + (mode === 'result' ? ' primary' : '');
      }
      if (mode === 'sketch' && els.host3d && els.canvas) {
        var wide = state.target === 'scene';
        try { if (window.XzPortrait3D && window.XzPortrait3D.setSize) window.XzPortrait3D.setSize(520, wide ? 320 : 520); } catch (e5) {}
      }
    }
    function setStageResult(b64, url, label) {
      state.resultB64 = b64 || ''; state.resultUrl = url || '';
      state.resultLabel = label || 'AI 写实生成 · 仅作辅助参考';
      state.showResult = !!(state.resultB64 || state.resultUrl);
      state.stageMode = state.showResult ? 'result' : 'sketch';
      if (els.resultImg) els.resultImg.src = state.resultB64 ? ('data:image/png;base64,' + state.resultB64) : (state.resultUrl || '');
      if (els.resultBadge) els.resultBadge.textContent = state.resultLabel;
      updateStage();
    }
    function clearStageResult() {
      state.resultB64 = ''; state.resultUrl = ''; state.resultLabel = ''; state.showResult = false; state.stageMode = 'sketch';
      try { if (els.resultImg) els.resultImg.removeAttribute('src'); } catch (e0) {}
      updateStage();
    }

    function clearCurrent() {
      state.editingId = ''; state.aiGen = 0;
      state.aiImageB64 = ''; state.aiImageUrl = ''; state.refineB64 = ''; state.refineUrl = ''; state.sceneB64 = ''; state.sceneUrl = ''; state.promptText = '';
      state.features = {}; state.scene = emptyScene(); state.sceneSel = -1; state.photos = []; state.desc = '';
      if (els.name) els.name.value = '';
      state.name = ''; state.note = '';
      clearStageResult();
      renderRight(); renderCanvas();
      msg.className = 'pt-msg'; msg.textContent = '已清空，可重新选择特征/添加实体或输入口述解析。';
    }
    bNew.onclick = clearCurrent;
    bExp.onclick = function () {
      try {
        var a = document.createElement('a');
        var fb = cleanSketchDataUrl() || cv.toDataURL('image/png');
        a.href = (state.resultB64 ? ('data:image/png;base64,' + state.resultB64) : (state.resultUrl ? state.resultUrl : fb));
        a.download = (state.name || state.scene.title || '模拟画像') + '.png'; a.click();
      } catch (e) { msg.textContent = '导出失败：' + (e && e.message ? e.message : e); }
    };
    bSave.onclick = function () { savePortrait(chkEv.checked).catch(function (e) { msg.className = 'pt-err'; msg.textContent = '保存失败：' + (e && e.message ? e.message : e); }); };

    var tabsRef = tabs;

    /* ============ 右列动态渲染 ============ */
    function syncInputsFromState() {
      if (els.name && state.name) els.name.value = state.name;
      if (els.note) els.note.value = state.note;
    }

    function renderRight() {
      right.innerHTML = '';
      els.ta = null; els.fgrid = null; els.listBox = null; els.note = null;
      els.aiMsg = null; els.aiImgWrap = null; els.bUseAi = null;
      els.refineMsg = null; els.refineWrap = null; els.bUseRefine = null;
      els.sceneMsg = null; els.sceneImgWrap = null; els.bUseScene = null; els.promptBox = null;
      els.envGrid = null; els.entList = null; els.entEditor = null; els.photoList = null;
      var isScene = state.target === 'scene';
      if (els.bSave) els.bSave.textContent = isScene ? '保存还原图' : '保存画像';

      /* 口述描述卡 */
      var cDesc = el('div', 'pt-card');
      cDesc.appendChild(el('div', 'pt-ct', isScene ? '目击者口述 / 现场瞬间描述（文字）' : '目击者口述 / 描述（文字）'));
      var ta = el('textarea', 'pt-ta');
      ta.placeholder = isScene
        ? '把群众描述的案发瞬间写在这里，例如：晚上八点左右，便利店门口，下着小雨，路灯下……嫌疑人男，三十多岁，穿深蓝色夹克，手持刀具站在门口左侧；被害人倒在门口右侧；旁边停着一辆白色SUV……'
        : (state.target === 'vehicle'
          ? '例如：白色 SUV，车顶有行李架，后窗贴深色膜，车牌看不清，右前门有划痕……'
          : (state.target === 'evidence'
            ? '例如：黑色双肩包，帆布材质，正面有红色logo，拉链坏了，里面露出纸袋……'
            : '例如：男，三十多岁，圆脸，短头发偏分，浓眉，戴黑框眼镜，穿深蓝色夹克，左脸有疤……'));
      ta.value = state.desc || '';
      ta.oninput = function () { state.desc = ta.value; scheduleAutoGen(); };
      els.ta = ta; cDesc.appendChild(ta);
      var aiRow = el('div', 'pt-row'); aiRow.style.marginTop = '6px';
      var bAiF = el('button', 'pt-btn warn', isScene ? 'AI 解析为现场结构' : 'AI 解析并生成写实画像'); bAiF.type = 'button';
      var aiNote = el('span', 'pt-msg', isScene ? 'AI 只从口述中抽取环境与人物/车辆/物证结构，不编造；可逐项调整。' : 'AI 只从口述中抽取特征，不编造；解析后可手动调整。');
      aiRow.appendChild(bAiF); aiRow.appendChild(aiNote);
      cDesc.appendChild(aiRow);
      var auRow = el('div', 'pt-row'); auRow.style.marginTop = '4px';
      var chkAuto = document.createElement('input'); chkAuto.type = 'checkbox'; chkAuto.checked = true;
      var lblAuto = el('label', 'pt-msg', '自动生成照片级写实' + (isScene ? '还原图' : '画像') + '（口述解析后/手动修改特征后自动更新，显示在左侧大图）');
      lblAuto.style.display = 'inline-flex'; lblAuto.style.alignItems = 'center'; lblAuto.style.gap = '4px';
      lblAuto.insertBefore(chkAuto, lblAuto.firstChild);
      auRow.appendChild(lblAuto);
      cDesc.appendChild(auRow);
      els.chkAuto = chkAuto;
      bAiF.onclick = function () {
        bAiF.disabled = true; aiNote.textContent = '正在请求大模型解析口述…';
        runAiParse().then(function (r) {
          if (!r || !r.ok) { bAiF.disabled = false; aiNote.textContent = '解析失败：' + ((r && (r.error || r.message)) || '未知错误'); return; }
          aiNote.textContent = r.note || (isScene ? '已从口述抽取现场结构与实体' : '已由 AI 解析为特征');
          if (els.chkAuto && els.chkAuto.checked) {
            aiNote.textContent = '解析完成，正在生成照片级写实' + (isScene ? '现场还原图' : '画像') + '（首次需加载模型，约 10–40 秒）…';
            var p = isScene ? runSceneRecon() : runAiRefine();
            Promise.resolve(p).catch(function () {}).then(function () { bAiF.disabled = false; });
          } else {
            bAiF.disabled = false;
          }
        }).catch(function (e) { bAiF.disabled = false; aiNote.textContent = '解析失败：' + (e && e.message ? e.message : e); });
      };
      right.appendChild(cDesc);

      if (isScene) buildSceneCards(right);
      else buildObjectCards(right);

      /* 已保存列表卡 */
      var cList = el('div', 'pt-card');
      var listHead = el('div', 'pt-row'); listHead.style.justifyContent = 'space-between';
      listHead.appendChild(el('div', 'pt-ct', '已保存画像 / 还原图'));
      var bRefresh = el('button', 'pt-btn', '刷新'); bRefresh.type = 'button';
      listHead.appendChild(bRefresh);
      cList.appendChild(listHead);
      var listBox = el('div', 'pt-list'); els.listBox = listBox; cList.appendChild(listBox);
      right.appendChild(cList);
      bRefresh.onclick = loadList;
      rebuildTune();
      syncInputsFromState();
    }

    /* 非现场：AI 写实/精修 + 特征表单 */
    function buildObjectCards(root) {
      /* AI 精修卡 */
      var cRefine = el('div', 'pt-card');
      cRefine.appendChild(el('div', 'pt-ct', 'AI 精修（基于左侧本地拼图 → 写实照片质感；需图像生成 Key，标注 AI 仅辅助）'));
      var rRow = el('div', 'pt-row');
      var bRefine = el('button', 'pt-btn warn', 'AI 精修（拼图→写实）'); bRefine.type = 'button';
      var bUseRefine = el('button', 'pt-btn', '采用为当前画像'); bUseRefine.type = 'button'; bUseRefine.disabled = true;
      var bCfg = el('button', 'pt-btn', 'AI 写实设置 ▾'); bCfg.type = 'button';
      rRow.appendChild(bRefine); rRow.appendChild(bUseRefine); rRow.appendChild(bCfg);
      cRefine.appendChild(rRow);
      var refineMsg = el('div', 'pt-msg'); cRefine.appendChild(refineMsg);
      var refineWrap = el('div'); cRefine.appendChild(refineWrap);
      els.refineMsg = refineMsg; els.refineWrap = refineWrap; els.bUseRefine = bUseRefine;
      cRefine.appendChild(el('div', 'pt-msg', 'AI 精修会把当前拼图（不含水印）作为参考图交给写实引擎：未配置 Ark Key 时自动使用本机离线写实引擎（Stable Diffusion 1.5 写实模型 Realistic Vision，照片级写实，GPU 加速约 5 秒）；配置 Ark Key 后改用云端 Seedream（支持 2K 与图生图）。'));

      /* 纯文字 AI 写实 */
      var cAiImg = el('div', 'pt-card');
      cAiImg.appendChild(el('div', 'pt-ct', 'AI 写实模拟画像（纯文字特征生成，可选）'));
      var aiImgRow = el('div', 'pt-row');
      var bAiImg = el('button', 'pt-btn', '生成 AI 写实画像'); bAiImg.type = 'button';
      var bUseAi = el('button', 'pt-btn', '采用为当前画像'); bUseAi.type = 'button'; bUseAi.disabled = true;
      aiImgRow.appendChild(bAiImg); aiImgRow.appendChild(bUseAi);
      cAiImg.appendChild(aiImgRow);
      var aiMsg = el('div', 'pt-msg'); cAiImg.appendChild(aiMsg);
      var aiImgWrap = el('div'); cAiImg.appendChild(aiImgWrap);
      els.aiMsg = aiMsg; els.aiImgWrap = aiImgWrap; els.bUseAi = bUseAi;
      cAiImg.appendChild(el('div', 'pt-msg', '说明：AI 写实画像为辅助参考（不构成鉴定意见）；未配置图像 Key 时自动使用本机离线写实引擎生成照片级写实画像，本地拼图不受影响。'));

      /* 配置折叠区（精修/写实共用） */
      var cfgWrap = el('div'); cfgWrap.style.display = 'none'; cfgWrap.style.marginTop = '6px';
      var cfgRow1 = el('div', 'pt-row');
      var cfgKey = el('input', 'pt-inp', ''); cfgKey.type = 'password'; cfgKey.placeholder = '图像生成 API Key（如火山方舟 Ark Key）'; cfgKey.style.flex = '1';
      var cfgModel = el('input', 'pt-inp', ''); cfgModel.placeholder = '写实模型（默认 doubao-seedream-3-0-t2i-250415）'; cfgModel.style.flex = '1';
      var cfgEdit = el('input', 'pt-inp', ''); cfgEdit.placeholder = '精修/还原模型（默认 doubao-seedream-4-0-250828）'; cfgEdit.style.flex = '1';
      var cfgBase = el('input', 'pt-inp', ''); cfgBase.placeholder = 'API 地址（默认 Ark images/generations）'; cfgBase.style.flex = '1';
      var cfgSave = el('button', 'pt-btn', '保存配置'); cfgSave.type = 'button';
      cfgRow1.appendChild(cfgKey); cfgRow1.appendChild(cfgModel); cfgRow1.appendChild(cfgEdit); cfgRow1.appendChild(cfgBase); cfgRow1.appendChild(cfgSave);
      cfgWrap.appendChild(cfgRow1);
      var cfgMsg = el('div', 'pt-msg'); cfgWrap.appendChild(cfgMsg);
      cRefine.appendChild(cfgWrap);
      els.cfgWrap = cfgWrap; els.cfgMsg = cfgMsg; els.cfgInputs = { key: cfgKey, model: cfgModel, edit: cfgEdit, base: cfgBase };
      bCfg.onclick = function () { toggleConfig(cfgWrap, cfgMsg); };
      cfgSave.onclick = function () { saveConfig(cfgMsg, cfgWrap); };

      bRefine.onclick = function () { runAiRefine(); };
      bAiImg.onclick = function () { runAiImage(); };
      bUseRefine.onclick = function () { adoptImage('refine', chkEv.checked); };
      bUseAi.onclick = function () { adoptImage('aiimg', chkEv.checked); };
      root.appendChild(cRefine);
      root.appendChild(cAiImg);

      /* 特征表单卡 */
      var cFeat = el('div', 'pt-card');
      cFeat.appendChild(el('div', 'pt-ct', '图示特征库（' + (FIELDS[state.target] || []).length + ' 项细节 · 点击卡片选择，横向滑动查看更多）'));
      cFeat.appendChild(el('div', 'pt-pk-tip', '每项都配有图示缩略图（颜色/发型/眉眼鼻嘴/服装/车型/物证等）；点「✎ 自定义」可输入补充描述；选中即实时更新左侧 3D 模型并自动生成写实画像。'));
      var fgrid = el('div', 'pt-pk-list');
      els.fgrid = fgrid; cFeat.appendChild(fgrid);
      root.appendChild(cFeat);
      rebuildFields();
      /* 备注卡 */
      buildNoteCard(root);
    }

    function buildNoteCard(root) {
      var cNote = el('div', 'pt-card');
      cNote.appendChild(el('div', 'pt-ct', '备注（可留空）'));
      var noteInp = el('input', 'pt-inp'); noteInp.style.width = '100%'; noteInp.style.boxSizing = 'border-box';
      noteInp.placeholder = '如：目击者张某（2026-12-30）描述；可疑程度等';
      noteInp.value = state.note || '';
      noteInp.oninput = function () { state.note = noteInp.value; };
      els.note = noteInp; cNote.appendChild(noteInp);
      root.appendChild(cNote);
    }

    function toggleConfig(wrap, m) {
      wrap.style.display = wrap.style.display === 'none' ? 'block' : 'none';
      if (wrap.style.display === 'block') {
        var ins = els.cfgInputs || {};
        getJson('/portrait/config').then(function (r) {
          if (ins.model && r && r.model) ins.model.value = r.model;
          if (ins.edit && r && r.edit_model) ins.edit.value = r.edit_model;
          if (ins.base && r && r.base) ins.base.value = r.base;
          m.textContent = '当前：' + (r && r.has_key ? '已配置图像 Key' : '未配置图像 Key') + '；Key 仅保存在本机（加密），留空表示不修改。';
        }).catch(function () {});
      }
    }
    function saveConfig(m, wrap) {
      var ins = els.cfgInputs || {};
      var payload = {};
      if (ins.key && ins.key.value.trim()) payload.key = ins.key.value.trim();
      if (ins.model && ins.model.value.trim()) payload.model = ins.model.value.trim();
      if (ins.edit && ins.edit.value.trim()) payload.edit_model = ins.edit.value.trim();
      if (ins.base && ins.base.value.trim()) payload.base = ins.base.value.trim();
      postJson('/portrait/config', payload).then(function (r) {
        if (ins.key) ins.key.value = '';
        m.textContent = r && r.has_key ? '已保存：图像 Key 已配置' + (r.edit_model ? '；精修模型：' + r.edit_model : '') : '已保存（仍未配置图像 Key）';
      }).catch(function (e) { m.textContent = '保存失败：' + (e && e.message ? e.message : e); });
    }

    /* 现场还原卡片集 */
    function buildSceneCards(root) {
      /* 生成还原图 */
      var cGen = el('div', 'pt-card');
      cGen.appendChild(el('div', 'pt-ct', '现场还原图（多人 / 多车 / 多物 / 环境 → 写实还原；需图像生成 Key）'));
      var gRow = el('div', 'pt-row');
      var bGen = el('button', 'pt-btn primary', '生成现场还原图'); bGen.type = 'button';
      var bUseS = el('button', 'pt-btn', '采用并保存还原图'); bUseS.type = 'button'; bUseS.disabled = true;
      var bCfg2 = el('button', 'pt-btn', 'AI 写实设置 ▾'); bCfg2.type = 'button';
      var bCopy = el('button', 'pt-btn', '复制提示词'); bCopy.type = 'button';
      gRow.appendChild(bGen); gRow.appendChild(bUseS); gRow.appendChild(bCopy); gRow.appendChild(bCfg2);
      cGen.appendChild(gRow);
      var sMsg = el('div', 'pt-msg'); cGen.appendChild(sMsg);
      var pBox = el('div', 'pt-prompt'); cGen.appendChild(pBox);
      var sWrap = el('div'); cGen.appendChild(sWrap);
      els.sceneMsg = sMsg; els.promptBox = pBox; els.sceneImgWrap = sWrap; els.bUseScene = bUseS;
      cGen.appendChild(el('div', 'pt-msg', '未配置 Ark Key 时自动使用本机离线写实引擎（SD1.5 Realistic Vision，离线照片级，约 5 秒），以现场拼图（不含水印）作构图参考；配置 Ark Key 后改用 Seedream 4.0（支持事后补拍照片参考图与 2K）。AI 还原图仅作侦查辅助参考。'));
      var cfgWrap2 = el('div'); cfgWrap2.style.display = 'none'; cfgWrap2.style.marginTop = '6px';
      var cfgRow2 = el('div', 'pt-row');
      var k2 = el('input', 'pt-inp'); k2.type = 'password'; k2.placeholder = '图像生成 API Key（如火山方舟 Ark Key）'; k2.style.flex = '1';
      var m2 = el('input', 'pt-inp'); m2.placeholder = '精修/还原模型（默认 doubao-seedream-4-0-250828）'; m2.style.flex = '1';
      var b2 = el('input', 'pt-inp'); b2.placeholder = 'API 地址（默认 Ark images/generations）'; b2.style.flex = '1';
      var sv2 = el('button', 'pt-btn', '保存配置'); sv2.type = 'button';
      cfgRow2.appendChild(k2); cfgRow2.appendChild(m2); cfgRow2.appendChild(b2); cfgRow2.appendChild(sv2);
      cfgWrap2.appendChild(cfgRow2);
      var ms2 = el('div', 'pt-msg'); cfgWrap2.appendChild(ms2);
      cGen.appendChild(cfgWrap2);
      bCfg2.onclick = function () {
        cfgWrap2.style.display = cfgWrap2.style.display === 'none' ? 'block' : 'none';
        if (cfgWrap2.style.display === 'block') {
          getJson('/portrait/config').then(function (r) {
            if (r && r.edit_model) m2.value = r.edit_model;
            if (r && r.base) b2.value = r.base;
            ms2.textContent = '当前：' + (r && r.has_key ? '已配置图像 Key' : '未配置图像 Key') + '；Key 仅保存在本机（加密），留空表示不修改。';
          }).catch(function () {});
        }
      };
      sv2.onclick = function () {
        var pl = {};
        if (k2.value.trim()) pl.key = k2.value.trim();
        if (m2.value.trim()) pl.edit_model = m2.value.trim();
        if (b2.value.trim()) pl.base = b2.value.trim();
        if (!pl.key && !pl.edit_model && !pl.base) { ms2.textContent = '没有填写要修改的项。'; return; }
        postJson('/portrait/config', pl).then(function (r) {
          k2.value = '';
          ms2.textContent = r && r.has_key ? '已保存：图像 Key 已配置' + (r.edit_model ? '；精修模型：' + r.edit_model : '') : '已保存（仍未配置图像 Key）';
        }).catch(function (e) { ms2.textContent = '保存失败：' + (e && e.message ? e.message : e); });
      };
      bGen.onclick = function () { runSceneRecon(); };
      bUseS.onclick = function () { adoptImage('scene', chkEv.checked); };
      bCopy.onclick = function () {
        var t = state.promptText || '';
        if (!t) { sMsg.textContent = '暂无提示词（点击「生成现场还原图」后返回提示词）。'; return; }
        try {
          if (navigator.clipboard && navigator.clipboard.writeText) navigator.clipboard.writeText(t).then(function () { sMsg.textContent = '提示词已复制到剪贴板。'; }, function () { sMsg.textContent = '复制失败，请手动选择提示词文本复制。'; });
          else sMsg.textContent = '当前环境不支持自动复制，请手动选择提示词文本复制。';
        } catch (e0) { sMsg.textContent = '复制失败，请手动选择提示词文本复制。'; }
      };
      root.appendChild(cGen);

      /* 环境与场景卡 */
      var cEnv = el('div', 'pt-card');
      cEnv.appendChild(el('div', 'pt-ct', '现场环境（地点 / 时段 / 天气 / 光线 / 地面 / 氛围 · 图示卡片横向滑动选择）'));
      var egrid = el('div', 'pt-pk-list'); els.envGrid = egrid; cEnv.appendChild(egrid);
      root.appendChild(cEnv);

      /* 实体卡 */
      var cEnt = el('div', 'pt-card');
      cEnt.appendChild(el('div', 'pt-ct', '画面实体（多人 / 车辆 / 物证：角色、动作、朝向、位置、衣着与外观特征）'));
      var eBtn = el('div', 'pt-row');
      [['suspect', '添加人物'], ['vehicle', '添加车辆'], ['evidence', '添加物证']].forEach(function (p) {
        var b = el('button', 'pt-btn', p[1]); b.type = 'button';
        b.onclick = function () { addEntity(p[0]); };
        eBtn.appendChild(b);
      });
      cEnt.appendChild(eBtn);
      var entList = el('div'); els.entList = entList; cEnt.appendChild(entList);
      var entEditor = el('div'); entEditor.style.marginTop = '8px'; els.entEditor = entEditor; cEnt.appendChild(entEditor);
      root.appendChild(cEnt);

      /* 事后照片卡 */
      var cPhoto = el('div', 'pt-card');
      cPhoto.appendChild(el('div', 'pt-ct', '现场事后补拍照片（可选，最多 4 张；仅作环境/衣着参考，随生成请求作为参考图）'));
      var pRow = el('div', 'pt-row');
      var fi = document.createElement('input'); fi.type = 'file'; fi.accept = 'image/*'; fi.multiple = true; fi.style.maxWidth = '100%';
      pRow.appendChild(fi); cPhoto.appendChild(pRow);
      var pList = el('div', 'pt-thumbs'); els.photoList = pList; cPhoto.appendChild(pList);
      fi.onchange = function () {
        readPhotoFiles(fi.files).then(function () { fi.value = ''; renderPhotoList(); });
      };
      root.appendChild(cPhoto);

      buildNoteCard(root);

      rebuildSceneEnv();
      renderEntityList();
      renderEntityEditor();
      renderPhotoList();
    }

    /* ============ 表单/实体/照片渲染 ============ */
    function rebuildFields() {
      if (!els.fgrid) return;
      var fields = FIELDS[state.target] || [];
      var pk = window.XzPortraitPicker;
      if (pk && pk.buildFields) {
        pk.buildFields(els.fgrid, fields, state.features, function () { showSketchStage(); renderCanvas(); scheduleAutoGen(); });
        return;
      }
      els.fgrid.innerHTML = '';
      fields.forEach(function (d) { buildFieldControl(els.fgrid, state.features, d, function () { showSketchStage(); renderCanvas(); scheduleAutoGen(); }); });
    }
    function rebuildSceneEnv() {
      if (!els.envGrid) return;
      var pk = window.XzPortraitPicker;
      if (pk && pk.buildFields) {
        pk.buildFields(els.envGrid, SCENE_FIELDS, state.scene, function () { renderCanvas(); });
        return;
      }
      els.envGrid.innerHTML = '';
      SCENE_FIELDS.forEach(function (d) { buildFieldControl(els.envGrid, state.scene, d, renderCanvas); });
    }
    function addEntity(kind, init) {
      var ents = state.scene.entities || (state.scene.entities = []);
      if (ents.length >= 12) { if (els.sceneMsg) els.sceneMsg.textContent = '实体最多 12 个（保持画面可控）。'; return; }
      var defPos = kind === 'vehicle'
        ? ['画面右侧中景', '画面左侧中景', '画面中央中景', '画面远景'][ents.length % 4]
        : ENTITY_POSITIONS[(ents.length * 3) % ENTITY_POSITIONS.length];
      var ent = {
        role: kind === 'vehicle' || kind === 'evidence' ? '其他' : '嫌疑人',
        kind: kind,
        name: (kind === 'vehicle' ? '车辆' : (kind === 'evidence' ? '物证' : '嫌疑人')) + (ents.length + 1),
        position: defPos, facing: '面向镜头',
        action: kind === 'vehicle' ? '驾驶车辆' : (kind === 'evidence' ? '放置' : '站立'),
        clothing: '', features: {}
      };
      if (init && typeof init === 'object') {
        Object.keys(init).forEach(function (k) {
          if (k === 'features' && init.features && typeof init.features === 'object') {
            Object.keys(init.features).forEach(function (fk) { ent.features[fk] = str(init.features[fk]); });
          } else if (k in ent) ent[k] = str(init[k]);
        });
      }
      ents.push(ent); state.sceneSel = ents.length - 1;
      renderEntityList(); renderEntityEditor(); renderCanvas();
    }
    function renderEntityList() {
      var box = els.entList; if (!box) return;
      box.innerHTML = '';
      var ents = state.scene.entities || [];
      if (!ents.length) { box.appendChild(el('div', 'pt-msg', '尚未添加实体。点击上方「添加人物/车辆/物证」，或用「AI 解析为现场结构」从口述中自动抽取。')); return; }
      ents.forEach(function (ent, idx) {
        var row = el('div', 'pt-ent' + (idx === state.sceneSel ? ' on' : ''));
        row.appendChild(el('span', 'pt-ent-ic', detectKindLabel(ent.kind)));
        row.appendChild(el('span', 'pt-ent-nm', (idx + 1) + '. ' + (ent.role || '人员') + (ent.name ? '「' + ent.name + '」' : '') + ' · ' + (ent.action || '站立') + ' · ' + (ent.position || '')));
        var del = el('button', 'pt-ent-del', '删除'); del.type = 'button';
        del.onclick = function (ev) {
          ev.stopPropagation();
          state.scene.entities.splice(idx, 1);
          if (state.sceneSel >= state.scene.entities.length) state.sceneSel = state.scene.entities.length - 1;
          renderEntityList(); renderEntityEditor(); renderCanvas();
        };
        row.appendChild(del);
        row.onclick = function () { state.sceneSel = idx; renderEntityList(); renderEntityEditor(); };
        box.appendChild(row);
      });
    }
    function renderEntityEditor() {
      var box = els.entEditor; if (!box) return;
      box.innerHTML = '';
      var ents = state.scene.entities || [];
      var idx = state.sceneSel;
      if (idx < 0 || idx >= ents.length) { box.appendChild(el('div', 'pt-msg', '点击上方实体列表中的一项进行编辑（角色、名称、动作、朝向、位置与外观特征）。')); return; }
      var ent = ents[idx];
      if (!ent.features) ent.features = {};
      box.appendChild(el('div', 'pt-ct', '实体编辑：第 ' + (idx + 1) + ' 项（图示卡片选择，点击即选中）'));
      var metaFields = [
        ['kind', '实体类型', [{ v: 'suspect', l: '人物' }, { v: 'vehicle', l: '车辆/交通工具' }, { v: 'evidence', l: '物证/物品' }]],
        ['role', '角色', ENTITY_ROLES],
        ['name', '名称', null],
        ['clothing', '衣着概述', null],
        ['action', '动作', ENTITY_ACTIONS],
        ['facing', '朝向', ENTITY_FACINGS],
        ['position', '位置', ENTITY_POSITIONS]
      ];
      var allFields = metaFields.concat(FIELDS[ent.kind] || FIELDS.suspect);
      var fwrap = el('div', 'pt-pk-list');
      var pk2 = window.XzPortraitPicker;
      if (pk2 && pk2.buildFields) {
        var META_KEYS = { kind: 1, role: 1, name: 1, clothing: 1, action: 1, facing: 1, position: 1 };
        var ep = {};
        allFields.forEach(function (d) {
          var fk = d[0];
          try {
            Object.defineProperty(ep, fk, {
              enumerable: true, configurable: true,
              get: function () { return META_KEYS[fk] ? str(ent[fk]) : str(ent.features[fk]); },
              set: function (v) { if (META_KEYS[fk]) ent[fk] = v; else ent.features[fk] = v; }
            });
          } catch (e0) {}
        });
        pk2.buildFields(fwrap, allFields, ep, function (k2) {
          if (k2 === 'kind') { renderEntityEditor(); }
          if (k2 === 'position') { renderEntityList(); }
          renderCanvas();
        });
      } else {
        box.appendChild(el('div', 'pt-msg', '图示选择器未加载，使用简化编辑。'));
      }
      box.appendChild(fwrap);

      /* 实体 3D 微调：位置 / 大小 / 角度 */
      if (pk2 && pk2.buildTune) {
        if (!ent.tune) ent.tune = { x: 0, y: 0, scale: 1, rotY: 0 };
        var tuneBox = el('div', 'pt-card'); tuneBox.style.marginTop = '6px';
        var tuneHost = el('div'); tuneBox.appendChild(tuneHost);
        pk2.buildTune(tuneHost, ent.tune, { entity: true, title: '实体 3D 微调（位置 / 大小 / 角度）' }, function () { renderCanvas(); });
        box.appendChild(tuneBox);
      }

      var row = el('div', 'pt-row'); row.style.marginTop = '6px';
      var ti = el('input', 'pt-inp'); ti.placeholder = '针对该实体的口述片段（可选），如：男，三十多岁，圆脸，黑框眼镜…'; ti.style.flex = '1';
      var bt = el('button', 'pt-btn warn', 'AI 解析此实体'); bt.type = 'button';
      var tm = el('span', 'pt-msg');
      bt.onclick = function () {
        var txt = (ti.value || '').trim();
        if (!txt) { tm.textContent = '请先输入针对该实体的描述。'; return; }
        bt.disabled = true; tm.textContent = '解析中…';
        postJson('/portrait/ai_features', { text: txt, target_type: ent.kind, case_id: state.caseId || '' }).then(function (r) {
          bt.disabled = false;
          if (!r || !r.ok) { tm.textContent = '解析失败：' + ((r && (r.error || r.message)) || '未知错误'); return; }
          var feats = r.features || {};
          Object.keys(feats).forEach(function (k) { var v = feats[k]; if (Array.isArray(v)) v = v.join('、'); if (v != null && typeof v !== 'object') ent.features[k] = str(v); });
          renderEntityEditor(); renderCanvas();
          tm.textContent = '已解析并填入该实体特征（AI 仅供参考）。';
        }).catch(function (e) { bt.disabled = false; tm.textContent = '解析失败：' + (e && e.message ? e.message : e); });
      };
      row.appendChild(ti); row.appendChild(bt);
      box.appendChild(row);
      box.appendChild(tm);
    }
    function readPhotoFiles(files) {
      var arr = Array.prototype.slice.call(files || []).slice(0, Math.max(0, 4 - state.photos.length));
      if (!arr.length) return Promise.resolve();
      return Promise.all(arr.map(function (f) {
        return new Promise(function (resolve) {
          try {
            var fr = new FileReader();
            fr.onload = function () {
              var img = new Image();
              img.onload = function () {
                try {
                  var maxDim = 1280, w = img.width, h = img.height, sc = Math.min(1, maxDim / Math.max(w, h || 1));
                  var c = document.createElement('canvas'); c.width = Math.max(1, Math.round(w * sc)); c.height = Math.max(1, Math.round(h * sc));
                  c.getContext('2d').drawImage(img, 0, 0, c.width, c.height);
                  var out = c.toDataURL('image/jpeg', 0.82);
                  if (out.length > 2300000) out = c.toDataURL('image/jpeg', 0.6);
                  resolve({ data: out, name: f.name || '' });
                } catch (e0) { resolve(null); }
              };
              img.onerror = function () { resolve(null); };
              img.src = String(fr.result || '');
            };
            fr.onerror = function () { resolve(null); };
            fr.readAsDataURL(f);
          } catch (e1) { resolve(null); }
        });
      })).then(function (list) {
        list.forEach(function (p) { if (p && state.photos.length < 4) state.photos.push(p); });
        if (list.some(function (p) { return !p; })) { if (els.sceneMsg) els.sceneMsg.textContent = '部分照片读取失败（已跳过）。'; }
      });
    }
    function renderPhotoList() {
      var box = els.photoList; if (!box) return;
      box.innerHTML = '';
      state.photos.forEach(function (p, idx) {
        var d = el('div', 'pt-thumb');
        var img = el('img'); img.src = p.data;
        var x = el('span', '', '×');
        x.onclick = function () { state.photos.splice(idx, 1); renderPhotoList(); };
        d.appendChild(img); d.appendChild(x);
        box.appendChild(d);
      });
      if (state.photos.length) box.appendChild(el('div', 'pt-msg', '已选 ' + state.photos.length + '/4 张事后照片（将作为参考图随生成请求提交）。'));
    }

    /* ============ AI 调用（返回 Promise） ============ */
    function cleanSketchDataUrl() {
      try {
        if (window.XzPortrait3D && typeof window.XzPortrait3D.snapshot === 'function') {
          var st3 = window.XzPortrait3D._st;
          if (st3 && st3.renderer) { var sn = window.XzPortrait3D.snapshot(); if (sn) return sn; }
        }
        var cv = els.canvas;
        if (!cv) return '';
        var c2 = document.createElement('canvas'); c2.width = cv.width; c2.height = cv.height;
        var ctx = c2.getContext('2d');
        var opt = { name: '', noBadge: true };
        if (state.target === 'scene') drawScene(ctx, c2.width, c2.height, state.scene, opt);
        else if (state.target === 'vehicle') drawVehicle(ctx, c2.width, c2.height, state.features, opt);
        else if (state.target === 'evidence') drawObject(ctx, c2.width, c2.height, state.features, opt);
        else drawSuspect(ctx, c2.width, c2.height, state.features, opt);
        return c2.toDataURL('image/png');
      } catch (e) { try { return els.canvas.toDataURL('image/png'); } catch (e2) { return ''; } }
    }
    function runAiParse() {
      var txt = (els.ta && els.ta.value || state.desc || '').trim();
      if (!txt) return Promise.resolve({ ok: false, error: '请先在「口述 / 描述」中输入内容。' });
      state.desc = txt;
      return postJson('/portrait/ai_features', { text: txt, target_type: state.target, case_id: state.caseId || '' }).then(function (r) {
        if (!r || !r.ok) return r || { ok: false, error: '解析失败' };
        if (state.target === 'scene') {
          applySceneFeatures(r.features || {});
          if (els.name && state.scene.title) els.name.value = state.scene.title;
          renderRight(); renderCanvas();
          msg.className = 'pt-msg'; msg.textContent = '已从口述解析现场结构与 ' + state.scene.entities.length + ' 个实体（AI 仅供参考）；可逐项调整后生成现场还原图。';
        } else {
          setFeatures(r.features || {});
          rebuildFields(); renderCanvas();
          aiMsgSet(r.note || '已由 AI 解析为特征，可手动调整');
          msg.className = 'pt-msg'; msg.textContent = '已把口述解析为结构化特征并填入右侧表单；请核对后保存（AI 仅供参考）。';
        }
        return r;
      });
    }
    function aiMsgSet(t) {
      /* 更新口述卡解析提示（不持有引用时兜底写到左侧 msg） */
      try {
        var notes = document.querySelectorAll('.pt-card .pt-row .pt-msg');
        if (notes && notes.length) { /* 不覆盖其他文案，保持简单 */ }
      } catch (e0) {}
    }
    var autoTimer = null, autoPending = false;
    function scheduleAutoGen() {
      if (state.target === 'scene') return;
      if (els.chkAuto && !els.chkAuto.checked) return;
      if (autoTimer) { clearTimeout(autoTimer); autoTimer = null; }
      autoTimer = setTimeout(function () {
        autoTimer = null;
        if (state.busy) { autoPending = true; return; }
        var hasF = Object.keys(state.features).length > 0;
        var hasD = !!(els.ta && els.ta.value && els.ta.value.trim().length > 0);
        if (!hasF && !hasD) return;
        runAiRefine();
      }, 900);
    }
    function afterGenDone() {
      if (autoPending && !state.busy) { autoPending = false; scheduleAutoGen(); }
    }
    function runAiRefine() {
      if (state.busy) return Promise.resolve({ ok: false, error: '正在处理中，请稍候…' });
      if (autoTimer) { clearTimeout(autoTimer); autoTimer = null; }
      var cv = els.canvas; if (!cv) return Promise.resolve({ ok: false, error: '画布未就绪' });
      state.busy = true;
      if (els.refineMsg) { els.refineMsg.className = 'pt-msg'; els.refineMsg.textContent = '正在请求图像模型做写实精修（图生图，可能需要 10–60 秒）…'; }
      var png = cleanSketchDataUrl();
      return postJson('/portrait/ai_refine', {
        case_id: state.caseId || '', target_type: state.target,
        name: (els.name && els.name.value.trim()) || state.name || '',
        description: (els.ta && els.ta.value) || state.desc || '',
        features: state.features, png_b64: png
      }).then(function (r) {
        state.busy = false;
        handleRefineResp(r);
        afterGenDone();
        return r || { ok: false, error: '精修失败' };
      }).catch(function (e) {
        state.busy = false;
        var er = '精修请求失败：' + (e && e.message ? e.message : e);
        if (els.refineMsg) { els.refineMsg.className = 'pt-err'; els.refineMsg.textContent = er; }
        afterGenDone();
        return { ok: false, error: er };
      });
    }
    function handleRefineResp(r) {
      if (!r || !r.ok) {
        if (els.refineMsg) {
          els.refineMsg.className = 'pt-err';
          els.refineMsg.textContent = (r && (r.error || r.message)) || 'AI 精修失败';
          if (r && r.prompt) els.refineMsg.textContent += '\n已编译提示词：' + String(r.prompt).slice(0, 600) + (String(r.prompt).length > 600 ? '…' : '');
        }
        if (r && r.need_key && els.cfgWrap) els.cfgWrap.style.display = 'block';
        return;
      }
      state.refineB64 = r.image_b64 || ''; state.refineUrl = r.image_url || '';
      setStageResult(state.refineB64, state.refineUrl, 'AI 照片级写实画像（' + (r.backend === 'local-diffusion' ? '本地离线写实引擎' : (r.model || 'AI 模型')) + '）· 仅作辅助参考');
      var modeTxt = r.backend === 'local-diffusion' ? '本地离线写实引擎（照片级，按特征与描述生成）' : (r.refine_mode === 'image-to-image' ? '图生图（以拼图为参考）' : '纯文字提示词（已回退）');
      if (els.refineMsg) {
        els.refineMsg.className = 'pt-msg';
        els.refineMsg.textContent = '精修完成：' + modeTxt + ' · 模型 ' + (r.model || '') + (r.note ? '；' + r.note : '') + '。' + (r.disclaimer || 'AI 生成仅作辅助参考。');
      }
      if (els.bUseRefine) els.bUseRefine.disabled = !(state.refineB64 || state.refineUrl);
      if (els.refineWrap) {
        els.refineWrap.innerHTML = '';
        var img = el('img', 'pt-ai-img');
        img.src = state.refineB64 ? ('data:image/png;base64,' + state.refineB64) : state.refineUrl;
        els.refineWrap.appendChild(img);
        els.refineWrap.appendChild(el('span', 'pt-badge', 'AI 精修 · 仅作辅助参考'));
      }
      msg.className = 'pt-msg'; msg.textContent = 'AI 精修完成（' + modeTxt + '）；可点「采用为当前画像」保存（标记 ai_generated）。';
    }
    function runAiImage() {
      if (state.busy) return Promise.resolve({ ok: false, error: '正在处理中，请稍候…' });
      if (autoTimer) { clearTimeout(autoTimer); autoTimer = null; }
      state.busy = true;
      if (els.aiMsg) { els.aiMsg.className = 'pt-msg'; els.aiMsg.textContent = '正在请求图像生成 API（可能需要 10–60 秒）…'; }
      return postJson('/portrait/ai_image', {
        case_id: state.caseId || '', target_type: state.target,
        name: (els.name && els.name.value.trim()) || state.name || '',
        description: (els.ta && els.ta.value) || state.desc || '', features: state.features
      }).then(function (r) {
        state.busy = false;
        if (!r || !r.ok) {
          var er = (r && (r.error || r.message)) || '生成失败';
          if (els.aiMsg) { els.aiMsg.className = 'pt-err'; els.aiMsg.textContent = er; if (r && r.prompt) els.aiMsg.textContent += '\n已编译提示词：' + String(r.prompt).slice(0, 500); }
          if (r && r.need_key && els.cfgWrap) els.cfgWrap.style.display = 'block';
          return r || { ok: false, error: er };
        }
        state.aiImageB64 = r.image_b64 || ''; state.aiImageUrl = r.image_url || '';
        setStageResult(state.aiImageB64, state.aiImageUrl, 'AI 照片级写实画像（' + (r.backend === 'local-diffusion' ? '本地离线写实引擎' : (r.model || 'AI 模型')) + '）· 仅作辅助参考');
        if (els.aiMsg) { els.aiMsg.className = 'pt-msg'; els.aiMsg.textContent = (r.disclaimer || 'AI 生成，仅辅助参考') + '（模型：' + (r.model || '') + '）'; }
        if (els.bUseAi) els.bUseAi.disabled = !(state.aiImageB64 || state.aiImageUrl);
        if (els.aiImgWrap) {
          els.aiImgWrap.innerHTML = '';
          var img = el('img', 'pt-ai-img');
          img.src = state.aiImageB64 ? ('data:image/png;base64,' + state.aiImageB64) : state.aiImageUrl;
          els.aiImgWrap.appendChild(img);
          els.aiImgWrap.appendChild(el('span', 'pt-badge', 'AI 生成 · 仅作辅助参考'));
        }
        return r;
      }).catch(function (e) {
        state.busy = false;
        var er = '生成失败：' + (e && e.message ? e.message : e);
        if (els.aiMsg) { els.aiMsg.className = 'pt-err'; els.aiMsg.textContent = er; }
        return { ok: false, error: er };
      });
    }
    function runSceneRecon() {
      if (state.busy) return Promise.resolve({ ok: false, error: '正在处理中，请稍候…' });
      if (autoTimer) { clearTimeout(autoTimer); autoTimer = null; }
      var cv = els.canvas; if (!cv) return Promise.resolve({ ok: false, error: '画布未就绪' });
      var title = (els.name && els.name.value.trim()) || state.scene.title || state.name || '';
      state.scene.title = title || state.scene.title;
      state.busy = true;
      if (els.sceneMsg) { els.sceneMsg.className = 'pt-msg'; els.sceneMsg.textContent = '正在编译现场提示词并请求图像模型（可能需要 10–60 秒）…'; }
      var png = cleanSketchDataUrl();
      var payload = {
        case_id: state.caseId || '', title: title, description: (els.ta && els.ta.value) || state.desc || '',
        features: sceneFeatureObj(), png_b64: png,
        photos: state.photos.map(function (p) { return p.data; }),
        polish: true
      };
      return postJson('/portrait/scene_recon', payload).then(function (r) {
        state.busy = false;
        if (r && r.prompt) { state.promptText = r.prompt; }
        if (els.promptBox) {
          els.promptBox.style.display = (r && r.prompt) ? 'block' : 'none';
          els.promptBox.textContent = (r && r.prompt) ? ('提示词：\n' + r.prompt) : '';
        }
        if (!r || !r.ok) {
          var er = (r && (r.error || r.message)) || '生成失败';
          if (els.sceneMsg) { els.sceneMsg.className = 'pt-err'; els.sceneMsg.textContent = er; }
          if (r && r.need_key) {
            var wrap2 = els.promptBox ? els.promptBox.parentNode : null;
            try { var allBtn = wrap2 ? wrap2.querySelectorAll('button') : null; } catch (e1) {}
            msg.className = 'pt-msg'; msg.textContent = '未配置图像生成 Key：已编译完整提示词（见右侧「提示词」），可复制后手动用于图像工具，或在「AI 写实设置」配置 Key 后重试。';
          }
          return r || { ok: false, error: er };
        }
        state.sceneB64 = r.image_b64 || ''; state.sceneUrl = r.image_url || '';
        setStageResult(state.sceneB64, state.sceneUrl, 'AI 现场还原图（' + (r.backend === 'local-diffusion' ? '本地离线写实引擎' : (r.model || 'AI 模型')) + '）· 仅作辅助参考');
        var modeTxt = r.backend === 'local-diffusion' ? '本地离线写实引擎（照片级）' : (r.recon_mode === 'image-to-image' ? '参考拼图/照片图生图' : '纯文字提示词生成（已回退）');
        if (els.sceneMsg) {
          els.sceneMsg.className = 'pt-msg';
          els.sceneMsg.textContent = '还原图已生成：' + modeTxt + ' · 实体 ' + (r.entities_count || 0) + ' 个 · 参考图 ' + (r.refs_count || 0) + ' 张 · 模型 ' + (r.model || '') + (r.note ? '；' + r.note : '') + '。' + (r.disclaimer || 'AI 生成仅作辅助参考。');
        }
        if (els.bUseScene) els.bUseScene.disabled = !(state.sceneB64 || state.sceneUrl);
        if (els.sceneImgWrap) {
          els.sceneImgWrap.innerHTML = '';
          var img = el('img', 'pt-ai-img');
          img.src = state.sceneB64 ? ('data:image/png;base64,' + state.sceneB64) : state.sceneUrl;
          els.sceneImgWrap.appendChild(img);
          els.sceneImgWrap.appendChild(el('span', 'pt-badge', 'AI 现场还原图 · 仅作辅助参考'));
        }
        msg.className = 'pt-msg'; msg.textContent = '现场还原图已生成；可点击「采用并保存还原图」保存入库（标记 ai_generated）。';
        return r;
      }).catch(function (e) {
        state.busy = false;
        var er = '生成失败：' + (e && e.message ? e.message : e);
        if (els.sceneMsg) { els.sceneMsg.className = 'pt-err'; els.sceneMsg.textContent = er; }
        return { ok: false, error: er };
      });
    }

    /* 采用 AI 结果图片并保存 */
    function adoptImage(which, asEvidence) {
      var b64 = '', url = '';
      if (which === 'refine') { b64 = state.refineB64; url = state.refineUrl; }
      else if (which === 'aiimg') { b64 = state.aiImageB64; url = state.aiImageUrl; }
      else { b64 = state.sceneB64; url = state.sceneUrl; }
      if (!(b64 || url)) return;
      if (b64) {
        savePortrait(asEvidence, b64, 1).catch(function (e) { msg.className = 'pt-err'; msg.textContent = '保存失败：' + (e && e.message ? e.message : e); });
      } else {
        fetch(url).then(function (rsp) { return rsp.blob(); }).then(function (blob) {
          var fr = new FileReader();
          fr.onload = function () { var s = String(fr.result || ''); savePortrait(asEvidence, s.replace(/^data:[^,]*,/, ''), 1).catch(function (e) { msg.className = 'pt-err'; msg.textContent = '保存失败：' + (e && e.message ? e.message : e); }); };
          fr.readAsDataURL(blob);
        }).catch(function (e) { msg.className = 'pt-err'; msg.textContent = 'AI 图片为 URL 形式且拉取失败：' + (e && e.message ? e.message : e); });
      }
    }

    function savePortrait(asEvidence, overridePng, aiGenFlag) {
      return new Promise(function (resolve, reject) {
        var useResult = !overridePng && !!(state.resultB64 || state.resultUrl) && state.target !== 'scene' ? true : (!overridePng && !!(state.resultB64 || state.resultUrl));
        var fbSnap = cleanSketchDataUrl();
        var fbB64 = fbSnap ? fbSnap.replace(/^data:[^,]*,/, '') : (els.canvas ? els.canvas.toDataURL('image/png').replace(/^data:[^,]*,/, '') : '');
        var pngB64 = overridePng || (useResult && state.resultB64 ? state.resultB64 : fbB64);
        var autoAi = aiGenFlag != null ? aiGenFlag : (useResult ? 1 : 0);
        if (!pngB64) { reject(new Error('画布为空')); return; }
        if (useResult && !state.resultB64 && state.resultUrl) { reject(new Error('结果图片为 URL 形式，请先点「采用并保存」')); return; }
        var isScene = state.target === 'scene';
        if (isScene && state.scene.title && els.name && !els.name.value.trim()) els.name.value = state.scene.title;
        els.msg.className = 'pt-msg'; els.msg.textContent = '正在保存…';
        postJson('/portrait/save', {
          id: state.editingId || undefined,
          case_id: state.caseId || '',
          target_type: state.target,
          name: (els.name && els.name.value.trim()) || state.name || (isScene ? (state.scene.title || '') : ''),
          features: isScene ? sceneFeatureObj() : state.features,
          note: (els.note && els.note.value.trim()) || state.note || '',
          png_b64: pngB64,
          source: 'desktop',
          ai_generated: autoAi,
          as_evidence: asEvidence ? true : false,
          by: (typeof window !== 'undefined' && window.__xzUser) || 'admin'
        }).then(function (r) {
          if (!r || !r.ok) { reject(new Error((r && (r.error || r.message)) || '保存失败')); return; }
          state.editingId = r.id || state.editingId;
          els.msg.className = 'pt-msg';
          els.msg.textContent = '已保存：' + (r.name || '') + '（id ' + (r.id || '') + '，SHA-256 ' + str(r.sha256).slice(0, 12) + '…）' +
            (r.evidence_id ? '；已存入案件证据 ' + (r.evidence_code || r.evidence_id) : '') + (r.ai_generated ? '；AI 生成（仅辅助）' : '');
          toastSafe('模拟画像已保存' + (r.evidence_id ? '并存入证据链' : ''));
          loadList();
          resolve(r);
        }).catch(reject);
      });
    }

    function loadList() {
      if (!els.listBox) return;
      els.listBox.innerHTML = '';
      var q = '/portrait/list?limit=24&with_png=1' + (state.caseId ? ('&case_id=' + encodeURIComponent(state.caseId)) : '');
      getJson(q).then(function (r) {
        var arr = (r && r.portraits) || [];
        if (!arr.length) { els.listBox.appendChild(el('div', 'pt-msg', state.caseId ? '本案暂无已保存画像' : '暂无已保存画像')); return; }
        arr.forEach(function (it) {
          var d = el('div', 'pt-item');
          var img = el('img');
          img.src = it.png_b64 ? ('data:image/png;base64,' + it.png_b64) : '';
          var nm = el('div', 'nm', (it.name || '未命名') + ' · ' + (TARGET_LABEL[it.target_type] || it.target_type) + (it.ai_generated ? ' · AI' : '') + (it.evidence_id ? ' · 已存证' : ''));
          d.appendChild(img); d.appendChild(nm);
          var del = el('span', 'del', '×');
          del.onclick = function (ev) {
            ev.stopPropagation();
            if (!confirm('删除画像「' + (it.name || '') + '」？（已存入证据链的证据记录不会删除）')) return;
            postJson('/portrait/delete', { id: it.id }).then(function () { loadList(); }).catch(function (e) { msg.className = 'pt-err'; msg.textContent = '删除失败：' + (e && e.message ? e.message : e); });
          };
          d.appendChild(del);
          d.onclick = function () { loadOne(it.id); };
          els.listBox.appendChild(d);
        });
      }).catch(function (e) { els.listBox.appendChild(el('div', 'pt-msg', '加载列表失败：' + (e && e.message ? e.message : e))); });
    }
    function loadOne(id) {
      getJson('/portrait/get?id=' + encodeURIComponent(id)).then(function (rr) {
        var p = rr && rr.portrait; if (!p) return;
        state.target = p.target_type || 'suspect';
        state.editingId = p.id;
        state.aiGen = p.ai_generated ? 1 : 0;
        state.name = p.name || '';
        if (els.name) els.name.value = state.name;
        state.note = p.note || '';
        if (els.note) els.note.value = state.note;
        state.refineB64 = ''; state.refineUrl = ''; state.aiImageB64 = ''; state.aiImageUrl = ''; state.sceneB64 = ''; state.sceneUrl = '';
        state.photos = []; state.tune = defaultTune();
        if (state.target === 'scene') {
          loadSceneFromFeatures(p.features || {});
          if (!state.name && state.scene.title) state.name = state.scene.title;
          if (els.name && state.name) els.name.value = state.name;
        } else {
          setFeatures(p.features || {});
          state.scene = emptyScene(); state.sceneSel = -1;
        }
        clearStageResult();
        syncTabs(tabsRef);
        setCanvasForTarget(); renderRight(); renderCanvas();
        msg.className = 'pt-msg';
        msg.textContent = '已载入「' + (p.name || '') + '」（' + (TARGET_LABEL[state.target] || state.target) + '，可继续修改后再次保存）';
      }).catch(function (e) { msg.className = 'pt-err'; msg.textContent = '载入失败：' + (e && e.message ? e.message : e); });
    }

    container.appendChild(wrap);

    /* 初始渲染 */
    setCanvasForTarget();
    if (els.host3d && window.XzPortrait3D) { try { window.XzPortrait3D.create(els.host3d); } catch (e3d) {} }
    renderRight();
    renderCanvas();
    updateStage();
    loadList();

    active = {
      caseId: state.caseId,
      setTarget: function (tk) {
        if (TABS.indexOf(tk) < 0) tk = 'suspect';
        if (state.target === tk) return;
        state.target = tk; state.editingId = ''; state.aiGen = 0;
        state.tune = defaultTune();
        if (tk !== 'scene') state.features = {};
        state.aiImageB64 = ''; state.aiImageUrl = ''; state.refineB64 = ''; state.refineUrl = ''; state.sceneB64 = ''; state.sceneUrl = '';
        clearStageResult();
        syncTabs(tabs);
        setCanvasForTarget(); renderRight(); renderCanvas();
      },
      setDesc: function (t) { state.desc = str(t); if (els.ta) els.ta.value = state.desc; },
      runAiParse: runAiParse,
      runAiRefine: runAiRefine,
      runAiImage: runAiImage,
      runSceneRecon: runSceneRecon,
      loadList: loadList
    };
    return { reloadList: loadList };
  }

  /* ------------------------------------------------------------- 弹层（标题栏按钮） */
  function ensureLayer() {
    var layer = g('xzPortraitLayer');
    if (layer) return layer;
    injectStyle();
    layer = document.createElement('div'); layer.id = 'xzPortraitLayer';
    layer.innerHTML = '<div class="pt-card"><div class="pt-hd"><b>模拟画像室（嫌疑人 / 物证物体 / 车辆交通工具 / 现场瞬间还原 · 本地拼图 + AI 精修 + 现场还原图）</b><span class="pt-x" id="xzPortraitClose">关闭 ×</span></div><div id="xzPortraitBody" style="flex:1;min-height:0;display:flex;flex-direction:column"></div></div>';
    document.body.appendChild(layer);
    layer.addEventListener('click', function (ev) {
      if (ev.target !== layer) return;
      if (Date.now() - (layer.__openedAt || 0) < 450) return;
      layer.classList.remove('show');
    });
    g('xzPortraitClose').onclick = function () { layer.classList.remove('show'); };
    document.addEventListener('keydown', function (ev) {
      if (ev.key === 'Escape') { var l2 = g('xzPortraitLayer'); if (l2 && l2.classList.contains('show')) l2.classList.remove('show'); }
    });
    return layer;
  }

  function resolveCaseId() {
    try { var d = window.__xzDetail; if (d && d.case_id) return Promise.resolve(String(d.case_id)); if (d && d.key === 'cases' && d.id) return Promise.resolve(String(d.id)); } catch (e0) {}
    try { var v2 = window.XZCaseDetailV2; var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null; if (ctl && ctl.caseId) return Promise.resolve(String(ctl.caseId)); } catch (e1) {}
    try {
      if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') {
        return Promise.resolve(bridge.call('action', 'case.list', '{}')).then(function (raw) {
          try { var j = JSON.parse(raw); var rows = (j && j.rows) || (j && j.data && j.data.rows) || (j && j.data) || []; if (rows.length && rows[0] && rows[0].id) return String(rows[0].id); } catch (e2) {}
          return '';
        }).catch(function () { return ''; });
      }
    } catch (e3) {}
    return Promise.resolve('');
  }

  function openModal(initialCaseId) {
    var layer = ensureLayer();
    var body = g('xzPortraitBody');
    body.innerHTML = '<div class="pt-msg" style="padding:18px">正在加载模拟画像室…</div>';
    active = null;
    layer.__openedAt = Date.now();
    layer.classList.add('show');
    var p = initialCaseId ? Promise.resolve(initialCaseId) : resolveCaseId();
    return p.then(function (cid) {
      body.innerHTML = '';
      try { buildEditor(body, cid || '', { modal: true }); }
      catch (e) {
        active = null;
        body.innerHTML = '';
        var er = document.createElement('div'); er.className = 'pt-err'; er.style.padding = '16px';
        er.textContent = '模拟画像室打开失败：' + (e && e.message ? e.message : e); body.appendChild(er);
      }
    });
  }

  /* 从自然语言判断目标类型 */
  function detectTargetFromText(text) {
    var t = str(text);
    if (/(现场.*(还原|画面|场景|环境|拼图)|还原.*(现场|瞬间|画面|现场图)|案发.*(瞬间|经过|现场)|发生.*(瞬间|经过)|案发现场|现场还原|多人|被害人|受害人|目击现场|监控画面)/.test(t)) return 'scene';
    if (/(车辆|交通工具|轿车|SUV|suv|面包车|货车|卡车|客车|公交车|大巴|摩托|电动车|电动自行车|自行车|三轮车|车牌|车身|车的|一辆|白色车|黑色车|银色车|红色车|蓝车)/.test(t)) return 'vehicle';
    if (/(物证|背包|双肩包|手提包|斜挎包|拉杆箱|行李箱|手机|刀具|刀|箱子|鞋|手表|首饰|证件|瓶子|水杯|雨伞|口罩|手套|钥匙|工具|纸袋|塑料袋|物品)/.test(t)) return 'evidence';
    return 'suspect';
  }

  /* 语义直达：打开画像室 → 按描述解析 → 可选自动生成（AI 精修 / 现场还原图） */
  function nlSolve(text, opts) {
    text = str(text).trim();
    opts = opts || {};
    if (!text) return Promise.resolve({ ok: false, reply: '请先描述要绘制的内容（如：男，三十多岁，圆脸，短发偏分，黑框眼镜，深蓝色夹克）。' });
    return openModal().then(function () {
      if (!active) return { ok: false, reply: '模拟画像室未就绪。' };
      var t = detectTargetFromText(text);
      active.setTarget(t); active.setDesc(text);
      return active.runAiParse().then(function (r) {
        if (!r || !r.ok) return { ok: false, reply: (r && (r.error || r.message)) || '口述解析失败（请检查大模型配置），仍可在画像室手动拼图。' };
        var autoGen = opts.autoGenerate !== false;
        if (!autoGen) return { ok: true, reply: '已从描述解析并填入「' + TARGET_LABEL[t] + '」特征（' + (t === 'scene' ? '现场结构与实体' : '右侧特征表单') + '），可继续调整后保存或点击 AI 生成。' };
        if (t === 'scene') {
          return active.runSceneRecon().then(function (g2) {
            if (g2 && g2.ok) return { ok: true, reply: '已根据描述生成现场还原图（' + (g2.backend === 'local-diffusion' ? '本地离线写实引擎，照片级' : (g2.recon_mode === 'image-to-image' ? '拼图/照片参考图生图' : '文字提示词生成')) + '），可在画像室查看、采用并保存入库。' };
            return { ok: false, reply: (g2 && (g2.error || g2.message)) || '现场还原图生成失败（已编译提示词，可在画像室查看并配置图像 Key 后重试）。' };
          });
        }
        return active.runAiRefine().then(function (g3) {
          if (g3 && g3.ok) return { ok: true, reply: '已根据描述完成模拟画像（' + (g3.backend === 'local-diffusion' ? '本地离线写实引擎，照片级写实' : (g3.refine_mode === 'image-to-image' ? 'AI 精修图生图' : '文字提示词生成')) + '），可在画像室查看、采用为当前画像并保存入库。' };
          return { ok: false, reply: (g3 && (g3.error || g3.message)) || 'AI 精修未完成（本地拼图已生成，可在画像室手动保存）。' };
        });
      });
    }).catch(function (e) { return { ok: false, reply: '模拟画像处理失败：' + (e && e.message ? e.message : e) }; });
  }

  function injectTitleButton() {
    injectStyle();
    if (g('xzPortraitBtn')) return;
    var btn = el('button', 'chip', '模拟画像'); btn.id = 'xzPortraitBtn';
    btn.title = '模拟画像室：根据群众/目击者描述绘制嫌疑人、物证物体、车辆交通模拟画像与多人现场还原图（本地拼图 + AI 精修/写实，可存入证据链）';
    btn.onclick = function () { openModal(); };
    var tb = document.querySelector('.titlebar');
    var anchor = g('xzDevFab') || (tb ? tb.querySelector('.win-actions') : null);
    if (tb && anchor) tb.insertBefore(btn, anchor); else if (tb) tb.appendChild(btn); else document.body.appendChild(btn);
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', injectTitleButton);
  else setTimeout(injectTitleButton, 120);

  G.XzPortrait = {
    open: function (caseId) { return openModal(caseId); },
    close: function () { var l = g('xzPortraitLayer'); if (l) l.classList.remove('show'); },
    nlSolve: nlSolve,
    detectTargetFromText: detectTargetFromText,
    attachCaseDetail: function (box, caseId) {
      if (!box) return;
      box.innerHTML = '';
      var holder = document.createElement('div');
      holder.style.cssText = 'padding:4px 2px';
      box.appendChild(holder);
      buildEditor(holder, caseId || '', { inline: true });
    }
  };
})();
