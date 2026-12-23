/* sign_sentence_data.js - 犀照「手语句子级 3D 数字人引擎」· 高频刑侦/应急词 3D 动作扩展（数据驱动）
 *
 * 导出：
 *   浏览器 window.XZ_SIGN_SENTENCE_EXTRA_ACTIONS = { 词: 动作模板, ... }（36 个高频刑侦/应急词）
 *          window.XZ_SIGN_SENTENCE_EXTRA_ALIASES   = { 别名: 标准词 }（由 sign_sentence.js 注册时展开）
 *          window.XZ_SIGN_SENTENCE_EXTRA_VERSION   = '1.0'
 *   Node   module.exports = { version, source, disclaimer, coordinate, actions, aliases, words }
 *
 * 结构：与 sign_avatar_data.js 完全一致（同供 sign_avatar.js 解析、avatar3d.js 受控骨骼接口执行）：
 *   每词：{ word, desc, durationMs, expression, steps:[ { t0, t1, l?:手, r?:手, head?:[x,y,z], spine?:[x,y,z] } ] }
 *   手：{ pos:[x,y,z] 相对该侧肩关节的手腕目标（米）, palm:'up'|'down'|'fwd'|'back'|'in'|'out',
 *         shape:'relax'|'flat'|'open'|'five'|'bend'|'fist'|'point'|'peace'|'three'|'six'|'thumbUp'|
 *               'pinch'|'ok'|'cup'|'hold'|'claw' }
 *   角色空间：+X = 角色左侧，+Y = 上，+Z = 朝向镜头（前）；steps 每步 [t0,t1] 为「上一姿态→本步姿态」过渡区间（毫秒）。
 *   未列出的手默认回到自然垂手站姿；expression ∈ happy|sad|serious|surprised|relaxed|neutral。
 *
 * 说明：以下为基于通用手语常见词形的「3D 示意动画」艺术化示意，非官方标准动作库，仅供辅助演示；
 *       可通过 XZSignAvatar.saveCustomAction / 校准数据覆盖。与 sign_avatar_data.js 中已有词不重复
 *       （「电话」虽在 sign_avatar_data.aliases 中指向「报警」，但自定义动作优先于别名，可被本扩展覆盖）。
 */
(function (root) {
  'use strict';
  var VERSION = '1.0';
  var DISCLAIMER = '3D 示意动画（基于通用手语词形的艺术化示意），非官方标准动作库；仅供辅助演示，可由校准数据重录/覆盖。';
  var A = {};

  A['救命'] = {
    word: '救命', desc: '右手张开高举过头顶左右挥动，左手向前伸出呼救，表情急切', durationMs: 1600, expression: 'serious',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.08, -0.10, 0.28], palm: 'fwd', shape: 'open' }, r: { pos: [-0.10, 0.22, 0.16], palm: 'fwd', shape: 'open' }, head: [0, 0, 0] },
      { t0: 320, t1: 600, l: { pos: [-0.08, -0.06, 0.32], palm: 'fwd', shape: 'open' }, r: { pos: [-0.22, 0.24, 0.16], palm: 'fwd', shape: 'open' }, head: [-0.04, 0, 0] },
      { t0: 600, t1: 880, l: { pos: [-0.08, -0.06, 0.32], palm: 'fwd', shape: 'open' }, r: { pos: [-0.04, 0.24, 0.16], palm: 'fwd', shape: 'open' } },
      { t0: 880, t1: 1160, l: { pos: [-0.08, -0.08, 0.30], palm: 'fwd', shape: 'open' }, r: { pos: [-0.22, 0.26, 0.16], palm: 'fwd', shape: 'open' }, head: [0.04, 0, 0] },
      { t0: 1160, t1: 1560, l: { pos: [-0.08, -0.14, 0.22], palm: 'fwd', shape: 'open' }, r: { pos: [-0.10, 0.22, 0.18], palm: 'fwd', shape: 'open' }, head: [0, 0, 0] }
    ]
  };

  A['危险'] = {
    word: '危险', desc: '双拳抬起在胸前左右急促晃动，表情警惕', durationMs: 1400, expression: 'serious',
    steps: [
      { t0: 0, t1: 280, l: { pos: [-0.14, 0.00, 0.22], palm: 'in', shape: 'fist' }, r: { pos: [0.14, 0.00, 0.22], palm: 'in', shape: 'fist' }, head: [0, 0, 0] },
      { t0: 280, t1: 560, l: { pos: [-0.22, 0.06, 0.24], palm: 'in', shape: 'fist' }, r: { pos: [0.22, 0.06, 0.24], palm: 'in', shape: 'fist' }, head: [0, -0.08, 0] },
      { t0: 560, t1: 840, l: { pos: [-0.14, 0.00, 0.22], palm: 'in', shape: 'fist' }, r: { pos: [0.14, 0.00, 0.22], palm: 'in', shape: 'fist' }, head: [0, 0.08, 0] },
      { t0: 840, t1: 1120, l: { pos: [-0.22, 0.06, 0.24], palm: 'in', shape: 'fist' }, r: { pos: [0.22, 0.06, 0.24], palm: 'in', shape: 'fist' }, head: [0, -0.04, 0] },
      { t0: 1120, t1: 1360, l: { pos: [-0.16, -0.04, 0.20], palm: 'in', shape: 'fist' }, r: { pos: [0.16, -0.04, 0.20], palm: 'in', shape: 'fist' }, head: [0, 0, 0] }
    ]
  };

  A['身份证'] = {
    word: '身份证', desc: '双手平托卡片置于胸前，右手轻点卡片两次', durationMs: 1500, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.10, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.14, 0.26], palm: 'up', shape: 'flat' } },
      { t0: 340, t1: 680, l: { pos: [-0.08, -0.08, 0.30], palm: 'up', shape: 'flat' }, r: { pos: [0.08, -0.06, 0.30], palm: 'down', shape: 'flat' }, head: [0.08, 0, 0] },
      { t0: 680, t1: 1020, l: { pos: [-0.08, -0.08, 0.30], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.12, 0.28], palm: 'up', shape: 'flat' }, head: [0.04, 0, 0] },
      { t0: 1020, t1: 1440, l: { pos: [-0.10, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.10, 0.28], palm: 'down', shape: 'flat' }, head: [0, 0, 0] }
    ]
  };

  A['电话'] = {
    word: '电话', desc: '右手拇指与小指伸出作听筒状贴于耳侧，轻点两下', durationMs: 1500, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, r: { pos: [-0.12, 0.14, 0.10], palm: 'in', shape: 'six' }, head: [0, -0.06, 0] },
      { t0: 340, t1: 700, r: { pos: [-0.14, 0.18, 0.08], palm: 'in', shape: 'six' }, head: [0, -0.12, 0] },
      { t0: 700, t1: 1060, r: { pos: [-0.12, 0.14, 0.10], palm: 'in', shape: 'six' }, head: [0, -0.04, 0] },
      { t0: 1060, t1: 1440, r: { pos: [-0.14, 0.18, 0.08], palm: 'in', shape: 'six' }, head: [0, 0, 0] }
    ]
  };

  A['地址'] = {
    word: '地址', desc: '左手掌心向上平托，右手食指指向左掌并下点两次', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.12, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.04, -0.04, 0.30], palm: 'down', shape: 'point' } },
      { t0: 320, t1: 660, l: { pos: [-0.12, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.14, 0.28], palm: 'down', shape: 'point' }, head: [0.08, 0, 0] },
      { t0: 660, t1: 1000, l: { pos: [-0.12, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.04, 0.30], palm: 'down', shape: 'point' }, head: [0.04, 0, 0] },
      { t0: 1000, t1: 1360, l: { pos: [-0.12, -0.16, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.14, 0.28], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['时间'] = {
    word: '时间', desc: '左手握拳于胸前作表盘，右手食指轻点左手腕两次', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.12, -0.10, 0.24], palm: 'in', shape: 'fist' }, r: { pos: [0.06, -0.06, 0.28], palm: 'down', shape: 'point' }, head: [0.06, 0, 0] },
      { t0: 320, t1: 660, l: { pos: [-0.12, -0.10, 0.24], palm: 'in', shape: 'fist' }, r: { pos: [0.04, -0.12, 0.26], palm: 'down', shape: 'point' }, head: [0.10, 0, 0] },
      { t0: 660, t1: 1000, l: { pos: [-0.12, -0.10, 0.24], palm: 'in', shape: 'fist' }, r: { pos: [0.06, -0.06, 0.28], palm: 'down', shape: 'point' }, head: [0.04, 0, 0] },
      { t0: 1000, t1: 1360, l: { pos: [-0.12, -0.12, 0.22], palm: 'in', shape: 'fist' }, r: { pos: [0.04, -0.12, 0.26], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['家'] = {
    word: '家', desc: '双手掌心向上在头顶相对成屋顶，向下收拢至胸前', durationMs: 1350, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.12, 0.16, 0.16], palm: 'down', shape: 'flat' }, r: { pos: [0.12, 0.16, 0.16], palm: 'down', shape: 'flat' }, head: [-0.04, 0, 0] },
      { t0: 340, t1: 700, l: { pos: [-0.06, 0.22, 0.14], palm: 'down', shape: 'flat' }, r: { pos: [0.06, 0.22, 0.14], palm: 'down', shape: 'flat' }, head: [-0.06, 0, 0] },
      { t0: 700, t1: 1050, l: { pos: [-0.10, 0.02, 0.20], palm: 'down', shape: 'flat' }, r: { pos: [0.10, 0.02, 0.20], palm: 'down', shape: 'flat' }, head: [0.02, 0, 0] },
      { t0: 1050, t1: 1300, l: { pos: [-0.10, -0.10, 0.24], palm: 'down', shape: 'flat' }, r: { pos: [0.10, -0.10, 0.24], palm: 'down', shape: 'flat' }, head: [0, 0, 0] }
    ]
  };

  A['受伤'] = {
    word: '受伤', desc: '左手掌心向上伸出，右手食指在左掌上点按，表示伤痛', durationMs: 1400, expression: 'sad',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.12, -0.12, 0.28], palm: 'up', shape: 'open' }, r: { pos: [0.06, -0.02, 0.30], palm: 'down', shape: 'point' } },
      { t0: 320, t1: 640, l: { pos: [-0.12, -0.12, 0.28], palm: 'up', shape: 'open' }, r: { pos: [0.02, -0.08, 0.28], palm: 'down', shape: 'point' }, head: [0.10, 0, 0] },
      { t0: 640, t1: 960, l: { pos: [-0.12, -0.12, 0.28], palm: 'up', shape: 'open' }, r: { pos: [0.06, -0.02, 0.30], palm: 'down', shape: 'point' }, head: [0.04, 0, 0] },
      { t0: 960, t1: 1360, l: { pos: [-0.12, -0.16, 0.24], palm: 'up', shape: 'open' }, r: { pos: [0.04, -0.10, 0.24], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['血'] = {
    word: '血', desc: '右手食指指向下方，手指颤动并缓缓下移（滴落）', durationMs: 1350, expression: 'serious',
    steps: [
      { t0: 0, t1: 320, r: { pos: [0.08, -0.04, 0.26], palm: 'down', shape: 'point' } },
      { t0: 320, t1: 620, r: { pos: [0.08, -0.14, 0.26], palm: 'down', shape: 'point' }, head: [0.08, 0, 0] },
      { t0: 620, t1: 920, r: { pos: [0.06, -0.24, 0.24], palm: 'down', shape: 'point' }, head: [0.12, 0, 0] },
      { t0: 920, t1: 1300, r: { pos: [0.08, -0.30, 0.22], palm: 'down', shape: 'point' }, head: [0.06, 0, 0] }
    ]
  };

  A['刀'] = {
    word: '刀', desc: '右手五指并拢作刀状，沿左手掌心向下切划一次', durationMs: 1350, expression: 'serious',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.10, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.08, 0.06, 0.26], palm: 'down', shape: 'flat' } },
      { t0: 320, t1: 700, l: { pos: [-0.10, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.06, -0.16, 0.26], palm: 'down', shape: 'flat' }, head: [0.06, 0, 0] },
      { t0: 700, t1: 1050, l: { pos: [-0.10, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.08, 0.04, 0.26], palm: 'down', shape: 'flat' }, head: [0.02, 0, 0] },
      { t0: 1050, t1: 1300, l: { pos: [-0.12, -0.16, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.12, 0.24], palm: 'down', shape: 'flat' }, head: [0, 0, 0] }
    ]
  };

  A['车'] = {
    word: '车', desc: '双手握拳于胸前作握方向盘状，左右转动', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 300, l: { pos: [-0.12, -0.10, 0.28], palm: 'in', shape: 'fist' }, r: { pos: [0.12, -0.06, 0.28], palm: 'in', shape: 'fist' } },
      { t0: 300, t1: 650, l: { pos: [-0.08, -0.06, 0.28], palm: 'in', shape: 'fist' }, r: { pos: [0.16, -0.12, 0.28], palm: 'in', shape: 'fist' }, head: [0, 0.08, 0] },
      { t0: 650, t1: 1000, l: { pos: [-0.16, -0.14, 0.28], palm: 'in', shape: 'fist' }, r: { pos: [0.08, -0.04, 0.28], palm: 'in', shape: 'fist' }, head: [0, -0.08, 0] },
      { t0: 1000, t1: 1360, l: { pos: [-0.12, -0.10, 0.28], palm: 'in', shape: 'fist' }, r: { pos: [0.12, -0.06, 0.28], palm: 'in', shape: 'fist' }, head: [0, 0, 0] }
    ]
  };

  A['钱'] = {
    word: '钱', desc: '左手掌心向上，右手拇指食指捏合在左掌上捻动两次', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.12, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.04, -0.02, 0.30], palm: 'down', shape: 'pinch' } },
      { t0: 320, t1: 660, l: { pos: [-0.12, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.10, 0.28], palm: 'down', shape: 'pinch' }, head: [0.08, 0, 0] },
      { t0: 660, t1: 1000, l: { pos: [-0.12, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.06, -0.04, 0.30], palm: 'down', shape: 'pinch' }, head: [0.04, 0, 0] },
      { t0: 1000, t1: 1360, l: { pos: [-0.12, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.10, 0.28], palm: 'down', shape: 'pinch' }, head: [0, 0, 0] }
    ]
  };

  A['银行卡'] = {
    word: '银行卡', desc: '双手平托卡片于胸前，右手沿左掌向前轻刷', durationMs: 1450, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.10, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.14, 0.26], palm: 'up', shape: 'flat' } },
      { t0: 340, t1: 700, l: { pos: [-0.10, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.08, -0.10, 0.32], palm: 'down', shape: 'flat' }, head: [0.06, 0, 0] },
      { t0: 700, t1: 1060, l: { pos: [-0.10, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.14, 0.26], palm: 'down', shape: 'flat' }, head: [0.02, 0, 0] },
      { t0: 1060, t1: 1400, l: { pos: [-0.12, -0.16, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.16, 0.24], palm: 'up', shape: 'flat' }, head: [0, 0, 0] }
    ]
  };

  A['偷'] = {
    word: '偷', desc: '右手成爪形从前方悄悄探出，再收回到胸前', durationMs: 1450, expression: 'serious',
    steps: [
      { t0: 0, t1: 340, r: { pos: [0.12, -0.10, 0.30], palm: 'down', shape: 'claw' }, head: [0, -0.10, 0] },
      { t0: 340, t1: 700, r: { pos: [0.14, -0.12, 0.36], palm: 'down', shape: 'claw' }, head: [0, -0.14, 0] },
      { t0: 700, t1: 1060, r: { pos: [0.08, -0.14, 0.20], palm: 'in', shape: 'fist' }, head: [0.06, 0, 0] },
      { t0: 1060, t1: 1400, r: { pos: [0.06, -0.18, 0.16], palm: 'in', shape: 'fist' }, head: [0, 0, 0] }
    ]
  };

  A['抓'] = {
    word: '抓', desc: '右手成爪向前方迅速探出并握紧（抓取）', durationMs: 1250, expression: 'serious',
    steps: [
      { t0: 0, t1: 300, r: { pos: [0.10, -0.06, 0.22], palm: 'fwd', shape: 'claw' }, head: [0, 0, 0] },
      { t0: 300, t1: 650, r: { pos: [0.10, -0.04, 0.36], palm: 'fwd', shape: 'claw' }, head: [-0.02, 0, 0] },
      { t0: 650, t1: 950, r: { pos: [0.10, -0.06, 0.34], palm: 'fwd', shape: 'fist' }, head: [0.04, 0, 0] },
      { t0: 950, t1: 1200, r: { pos: [0.08, -0.12, 0.24], palm: 'in', shape: 'fist' }, head: [0, 0, 0] }
    ]
  };

  A['跑'] = {
    word: '跑', desc: '双臂屈肘握拳在体侧交替前后摆动（奔跑）', durationMs: 1400, expression: 'serious',
    steps: [
      { t0: 0, t1: 280, l: { pos: [-0.10, -0.06, 0.10], palm: 'in', shape: 'fist' }, r: { pos: [0.10, -0.10, 0.28], palm: 'in', shape: 'fist' }, head: [0.04, 0, 0] },
      { t0: 280, t1: 640, l: { pos: [-0.10, -0.10, 0.28], palm: 'in', shape: 'fist' }, r: { pos: [0.10, -0.06, 0.08], palm: 'in', shape: 'fist' }, head: [0.02, 0, 0] },
      { t0: 640, t1: 1000, l: { pos: [-0.10, -0.06, 0.10], palm: 'in', shape: 'fist' }, r: { pos: [0.10, -0.10, 0.28], palm: 'in', shape: 'fist' }, head: [0.04, 0, 0] },
      { t0: 1000, t1: 1360, l: { pos: [-0.10, -0.10, 0.28], palm: 'in', shape: 'fist' }, r: { pos: [0.10, -0.06, 0.08], palm: 'in', shape: 'fist' }, head: [0, 0, 0] }
    ]
  };

  A['监控'] = {
    word: '监控', desc: '右手食指伸出作摄像头左右巡视，左手平托于胸前', durationMs: 1650, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.04, 0.04, 0.32], palm: 'fwd', shape: 'point' }, head: [0, 0, 0] },
      { t0: 320, t1: 660, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.18, 0.04, 0.30], palm: 'fwd', shape: 'point' }, head: [0, -0.12, 0] },
      { t0: 660, t1: 1000, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.04, 0.04, 0.32], palm: 'fwd', shape: 'point' }, head: [0, 0, 0] },
      { t0: 1000, t1: 1340, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [-0.04, 0.04, 0.32], palm: 'fwd', shape: 'point' }, head: [0, 0.12, 0] },
      { t0: 1340, t1: 1600, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.04, 0.02, 0.30], palm: 'fwd', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['证据'] = {
    word: '证据', desc: '左手托起物件，右手食指指向该物并向上强调', durationMs: 1450, expression: 'serious',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.10, -0.12, 0.28], palm: 'up', shape: 'hold' }, r: { pos: [0.08, -0.08, 0.28], palm: 'down', shape: 'point' } },
      { t0: 340, t1: 700, l: { pos: [-0.10, -0.06, 0.30], palm: 'up', shape: 'hold' }, r: { pos: [0.06, -0.02, 0.30], palm: 'down', shape: 'point' }, head: [0.06, 0, 0] },
      { t0: 700, t1: 1060, l: { pos: [-0.10, -0.06, 0.30], palm: 'up', shape: 'hold' }, r: { pos: [0.06, -0.14, 0.28], palm: 'down', shape: 'point' } },
      { t0: 1060, t1: 1420, l: { pos: [-0.10, -0.08, 0.30], palm: 'up', shape: 'hold' }, r: { pos: [0.06, 0.00, 0.30], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['法院'] = {
    word: '法院', desc: '双手掌心向下在头顶成屋顶（法院），随后右手握拳向下敲击（法槌）', durationMs: 1700, expression: 'serious',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.12, 0.16, 0.16], palm: 'down', shape: 'flat' }, r: { pos: [0.12, 0.16, 0.16], palm: 'down', shape: 'flat' }, head: [-0.04, 0, 0] },
      { t0: 340, t1: 700, l: { pos: [-0.06, 0.22, 0.14], palm: 'down', shape: 'flat' }, r: { pos: [0.06, 0.22, 0.14], palm: 'down', shape: 'flat' }, head: [-0.04, 0, 0] },
      { t0: 700, t1: 1080, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.08, 0.04, 0.28], palm: 'down', shape: 'fist' }, head: [0.02, 0, 0] },
      { t0: 1080, t1: 1400, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.08, -0.16, 0.26], palm: 'down', shape: 'fist' }, head: [0.10, 0, 0] },
      { t0: 1400, t1: 1660, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.08, -0.14, 0.26], palm: 'down', shape: 'fist' }, head: [0.02, 0, 0] }
    ]
  };

  A['律师'] = {
    word: '律师', desc: '右手五指并拢掌心向前推出，随后食指向上举起', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, r: { pos: [0.08, -0.08, 0.24], palm: 'fwd', shape: 'flat' } },
      { t0: 340, t1: 700, r: { pos: [0.08, -0.04, 0.36], palm: 'fwd', shape: 'flat' }, head: [-0.02, 0, 0] },
      { t0: 700, t1: 1040, r: { pos: [0.08, 0.00, 0.28], palm: 'in', shape: 'point' }, head: [-0.04, 0, 0] },
      { t0: 1040, t1: 1360, r: { pos: [0.08, 0.06, 0.24], palm: 'in', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['看守所'] = {
    word: '看守所', desc: '双手握拳（或立掌）在胸前交叉成栏杆状，向前推后拉回', durationMs: 1500, expression: 'serious',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.08, -0.06, 0.26], palm: 'fwd', shape: 'flat' }, r: { pos: [0.08, -0.06, 0.26], palm: 'fwd', shape: 'flat' } },
      { t0: 340, t1: 680, l: { pos: [0.06, -0.06, 0.30], palm: 'fwd', shape: 'flat' }, r: { pos: [-0.06, -0.06, 0.30], palm: 'fwd', shape: 'flat' }, head: [0.04, 0, 0] },
      { t0: 680, t1: 1040, l: { pos: [-0.08, -0.08, 0.24], palm: 'fwd', shape: 'fist' }, r: { pos: [0.08, -0.08, 0.24], palm: 'fwd', shape: 'fist' }, head: [0.02, 0, 0] },
      { t0: 1040, t1: 1460, l: { pos: [-0.10, -0.12, 0.20], palm: 'fwd', shape: 'fist' }, r: { pos: [0.10, -0.12, 0.20], palm: 'fwd', shape: 'fist' }, head: [0, 0, 0] }
    ]
  };

  A['嫌疑'] = {
    word: '嫌疑', desc: '右手食指在头侧画圈并指向对方，头微偏作怀疑状', durationMs: 1550, expression: 'serious',
    steps: [
      { t0: 0, t1: 340, r: { pos: [-0.06, 0.14, 0.22], palm: 'in', shape: 'point' }, head: [0, 0, 0.10] },
      { t0: 340, t1: 660, r: { pos: [0.04, 0.18, 0.22], palm: 'in', shape: 'point' }, head: [0, 0, 0.14] },
      { t0: 660, t1: 1000, r: { pos: [-0.04, 0.20, 0.24], palm: 'in', shape: 'point' }, head: [0, -0.06, 0.08] },
      { t0: 1000, t1: 1300, r: { pos: [0.10, -0.04, 0.34], palm: 'down', shape: 'point' }, head: [0.02, 0, 0] },
      { t0: 1300, t1: 1520, r: { pos: [0.10, -0.02, 0.34], palm: 'down', shape: 'point' }, head: [0, 0, 0.08] }
    ]
  };

  A['受害'] = {
    word: '受害', desc: '左手轻按胸口，右手掌心向外推出作防护状，神情难过', durationMs: 1450, expression: 'sad',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.08, -0.12, 0.20], palm: 'in', shape: 'flat' }, r: { pos: [0.10, -0.04, 0.24], palm: 'fwd', shape: 'open' }, head: [0.08, 0, 0] },
      { t0: 340, t1: 700, l: { pos: [-0.06, -0.14, 0.16], palm: 'in', shape: 'flat' }, r: { pos: [0.10, -0.02, 0.34], palm: 'fwd', shape: 'open' }, head: [0.04, 0, 0] },
      { t0: 700, t1: 1060, l: { pos: [-0.08, -0.12, 0.20], palm: 'in', shape: 'flat' }, r: { pos: [0.10, -0.06, 0.24], palm: 'fwd', shape: 'open' }, head: [0.10, 0, 0] },
      { t0: 1060, t1: 1420, l: { pos: [-0.10, -0.16, 0.18], palm: 'in', shape: 'flat' }, r: { pos: [0.10, -0.10, 0.20], palm: 'fwd', shape: 'open' }, head: [0.04, 0, 0] }
    ]
  };

  A['安全'] = {
    word: '安全', desc: '双手掌心向外在胸前交叉后向两侧展开（保护/安定）', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, l: { pos: [0.04, -0.08, 0.26], palm: 'fwd', shape: 'flat' }, r: { pos: [-0.04, -0.08, 0.26], palm: 'fwd', shape: 'flat' } },
      { t0: 340, t1: 700, l: { pos: [-0.06, -0.06, 0.28], palm: 'fwd', shape: 'flat' }, r: { pos: [0.06, -0.06, 0.28], palm: 'fwd', shape: 'flat' } },
      { t0: 700, t1: 1040, l: { pos: [-0.22, -0.08, 0.20], palm: 'up', shape: 'open' }, r: { pos: [0.22, -0.08, 0.20], palm: 'up', shape: 'open' }, head: [-0.04, 0, 0] },
      { t0: 1040, t1: 1360, l: { pos: [-0.18, -0.12, 0.20], palm: 'up', shape: 'open' }, r: { pos: [0.18, -0.12, 0.20], palm: 'up', shape: 'open' }, head: [0, 0, 0] }
    ]
  };

  A['厕所'] = {
    word: '厕所', desc: '双手拇指与小指伸出（六字形）置于腰侧，向下按一次', durationMs: 1350, expression: 'neutral',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.12, -0.10, 0.18], palm: 'in', shape: 'six' }, r: { pos: [0.12, -0.10, 0.18], palm: 'in', shape: 'six' } },
      { t0: 320, t1: 680, l: { pos: [-0.12, -0.20, 0.18], palm: 'down', shape: 'six' }, r: { pos: [0.12, -0.20, 0.18], palm: 'down', shape: 'six' }, head: [0.06, 0, 0] },
      { t0: 680, t1: 1020, l: { pos: [-0.12, -0.10, 0.18], palm: 'in', shape: 'six' }, r: { pos: [0.12, -0.10, 0.18], palm: 'in', shape: 'six' }, head: [0.02, 0, 0] },
      { t0: 1020, t1: 1320, l: { pos: [-0.12, -0.20, 0.18], palm: 'down', shape: 'six' }, r: { pos: [0.12, -0.20, 0.18], palm: 'down', shape: 'six' }, head: [0, 0, 0] }
    ]
  };

  A['冷'] = {
    word: '冷', desc: '双臂交叉抱于胸前，双手握拳并轻轻颤动（发抖）', durationMs: 1400, expression: 'sad',
    steps: [
      { t0: 0, t1: 340, l: { pos: [0.06, -0.06, 0.22], palm: 'in', shape: 'fist' }, r: { pos: [-0.06, -0.02, 0.24], palm: 'in', shape: 'fist' }, head: [0.06, 0, 0] },
      { t0: 340, t1: 640, l: { pos: [0.10, -0.06, 0.22], palm: 'in', shape: 'fist' }, r: { pos: [-0.10, -0.02, 0.24], palm: 'in', shape: 'fist' }, head: [0.08, 0, 0.04] },
      { t0: 640, t1: 940, l: { pos: [0.06, -0.06, 0.22], palm: 'in', shape: 'fist' }, r: { pos: [-0.06, -0.02, 0.24], palm: 'in', shape: 'fist' }, head: [0.06, 0, -0.04] },
      { t0: 940, t1: 1240, l: { pos: [0.10, -0.06, 0.22], palm: 'in', shape: 'fist' }, r: { pos: [-0.10, -0.02, 0.24], palm: 'in', shape: 'fist' }, head: [0.08, 0, 0.04] },
      { t0: 1240, t1: 1360, l: { pos: [0.08, -0.08, 0.22], palm: 'in', shape: 'fist' }, r: { pos: [-0.08, -0.04, 0.24], palm: 'in', shape: 'fist' }, head: [0.04, 0, 0] }
    ]
  };

  A['热'] = {
    word: '热', desc: '右手张开在脸侧扇风，手掌左右摆动两次', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 300, r: { pos: [-0.08, 0.06, 0.26], palm: 'fwd', shape: 'open' }, head: [0.04, 0, 0] },
      { t0: 300, t1: 640, r: { pos: [-0.20, 0.08, 0.24], palm: 'fwd', shape: 'open' }, head: [0.06, 0, 0] },
      { t0: 640, t1: 980, r: { pos: [-0.02, 0.06, 0.26], palm: 'fwd', shape: 'open' }, head: [0.04, 0, 0] },
      { t0: 980, t1: 1320, r: { pos: [-0.16, 0.08, 0.24], palm: 'fwd', shape: 'open' }, head: [0.02, 0, 0] },
      { t0: 1320, t1: 1360, r: { pos: [-0.08, 0.04, 0.24], palm: 'fwd', shape: 'open' }, head: [0, 0, 0] }
    ]
  };

  A['怎么办'] = {
    word: '怎么办', desc: '双手掌心向上摊开于胸前，微耸肩偏头作询问状', durationMs: 1500, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.12, -0.14, 0.24], palm: 'up', shape: 'open' }, r: { pos: [0.12, -0.14, 0.24], palm: 'up', shape: 'open' } },
      { t0: 340, t1: 700, l: { pos: [-0.18, -0.06, 0.26], palm: 'up', shape: 'open' }, r: { pos: [0.18, -0.06, 0.26], palm: 'up', shape: 'open' }, head: [0, 0, 0.12] },
      { t0: 700, t1: 1040, l: { pos: [-0.18, -0.06, 0.26], palm: 'up', shape: 'open' }, r: { pos: [0.18, -0.06, 0.26], palm: 'up', shape: 'open' }, head: [0, 0, 0.16] },
      { t0: 1040, t1: 1460, l: { pos: [-0.14, -0.12, 0.24], palm: 'up', shape: 'open' }, r: { pos: [0.14, -0.12, 0.24], palm: 'up', shape: 'open' }, head: [0, 0, 0] }
    ]
  };

  A['手机'] = {
    word: '手机', desc: '左手掌心向上托作手机，右手食指在左掌上轻点两次', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.10, -0.12, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.04, -0.02, 0.30], palm: 'down', shape: 'point' } },
      { t0: 320, t1: 660, l: { pos: [-0.10, -0.12, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.10, 0.28], palm: 'down', shape: 'point' }, head: [0.08, 0, 0] },
      { t0: 660, t1: 1000, l: { pos: [-0.10, -0.12, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.04, -0.02, 0.30], palm: 'down', shape: 'point' }, head: [0.04, 0, 0] },
      { t0: 1000, t1: 1360, l: { pos: [-0.10, -0.14, 0.24], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.10, 0.28], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['钱包'] = {
    word: '钱包', desc: '左手平托钱包，右手捏合向前抽出（取钱）', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.10, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.04, -0.06, 0.30], palm: 'down', shape: 'pinch' } },
      { t0: 340, t1: 700, l: { pos: [-0.10, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.04, 0.32], palm: 'down', shape: 'pinch' }, head: [0.06, 0, 0] },
      { t0: 700, t1: 1060, l: { pos: [-0.10, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.04, -0.08, 0.30], palm: 'down', shape: 'pinch' }, head: [0.02, 0, 0] },
      { t0: 1060, t1: 1380, l: { pos: [-0.10, -0.14, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.12, -0.04, 0.30], palm: 'down', shape: 'pinch' }, head: [0, 0, 0] }
    ]
  };

  A['抢'] = {
    word: '抢', desc: '右手成爪抓住左手所托之物，迅速向自己方向拉回', durationMs: 1350, expression: 'serious',
    steps: [
      { t0: 0, t1: 300, l: { pos: [-0.10, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.06, -0.06, 0.30], palm: 'down', shape: 'claw' } },
      { t0: 300, t1: 620, l: { pos: [-0.10, -0.12, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.10, 0.30], palm: 'down', shape: 'fist' }, head: [0.04, 0, 0] },
      { t0: 620, t1: 960, l: { pos: [-0.10, -0.16, 0.24], palm: 'up', shape: 'open' }, r: { pos: [0.12, -0.10, 0.18], palm: 'in', shape: 'fist' }, head: [0, -0.06, 0] },
      { t0: 960, t1: 1300, l: { pos: [-0.12, -0.18, 0.22], palm: 'up', shape: 'open' }, r: { pos: [0.10, -0.16, 0.14], palm: 'in', shape: 'fist' }, head: [0, 0, 0] }
    ]
  };

  A['打架'] = {
    word: '打架', desc: '双拳在胸前相对，连续两次相向碰击', durationMs: 1400, expression: 'serious',
    steps: [
      { t0: 0, t1: 280, l: { pos: [-0.16, -0.04, 0.26], palm: 'in', shape: 'fist' }, r: { pos: [0.16, -0.04, 0.26], palm: 'in', shape: 'fist' }, head: [0.04, 0, 0] },
      { t0: 280, t1: 600, l: { pos: [-0.04, -0.04, 0.28], palm: 'in', shape: 'fist' }, r: { pos: [0.04, -0.04, 0.28], palm: 'in', shape: 'fist' }, head: [0.08, 0, 0] },
      { t0: 600, t1: 900, l: { pos: [-0.16, -0.04, 0.26], palm: 'in', shape: 'fist' }, r: { pos: [0.16, -0.04, 0.26], palm: 'in', shape: 'fist' }, head: [0.04, 0, 0] },
      { t0: 900, t1: 1220, l: { pos: [-0.04, -0.04, 0.28], palm: 'in', shape: 'fist' }, r: { pos: [0.04, -0.04, 0.28], palm: 'in', shape: 'fist' }, head: [0.06, 0, 0] },
      { t0: 1220, t1: 1360, l: { pos: [-0.16, -0.08, 0.24], palm: 'in', shape: 'fist' }, r: { pos: [0.16, -0.08, 0.24], palm: 'in', shape: 'fist' }, head: [0, 0, 0] }
    ]
  };

  A['诈骗'] = {
    word: '诈骗', desc: '右手掌心向外摆动（花言巧语），随后食指指向前方并摇头', durationMs: 1600, expression: 'serious',
    steps: [
      { t0: 0, t1: 320, r: { pos: [0.08, -0.02, 0.28], palm: 'fwd', shape: 'open' }, head: [0, 0, 0] },
      { t0: 320, t1: 640, r: { pos: [0.16, 0.02, 0.28], palm: 'fwd', shape: 'open' }, head: [0, -0.06, 0] },
      { t0: 640, t1: 960, r: { pos: [0.04, -0.02, 0.30], palm: 'fwd', shape: 'open' }, head: [0, 0.06, 0] },
      { t0: 960, t1: 1280, r: { pos: [0.08, -0.04, 0.34], palm: 'down', shape: 'point' }, head: [0, -0.10, 0] },
      { t0: 1280, t1: 1560, r: { pos: [0.08, -0.04, 0.34], palm: 'down', shape: 'point' }, head: [0, 0.10, 0] }
    ]
  };

  A['护照'] = {
    word: '护照', desc: '左手平托证件，右手掌心向下翻开一页', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.06, -0.14, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.06, 0.28], palm: 'down', shape: 'flat' } },
      { t0: 340, t1: 700, l: { pos: [-0.06, -0.14, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.02, -0.02, 0.30], palm: 'down', shape: 'flat' }, head: [0.08, 0, 0] },
      { t0: 700, t1: 1060, l: { pos: [-0.06, -0.14, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.08, 0.28], palm: 'down', shape: 'flat' }, head: [0.04, 0, 0] },
      { t0: 1060, t1: 1370, l: { pos: [-0.08, -0.16, 0.26], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.10, 0.26], palm: 'down', shape: 'flat' }, head: [0, 0, 0] }
    ]
  };

  A['证人'] = {
    word: '证人', desc: '右手食指指向前方（指出证人），随后竖起拇指肯定', durationMs: 1450, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 300, r: { pos: [0.10, -0.08, 0.24], palm: 'in', shape: 'point' }, head: [0, 0, 0] },
      { t0: 300, t1: 640, r: { pos: [0.10, -0.04, 0.36], palm: 'down', shape: 'point' }, head: [-0.02, 0, 0] },
      { t0: 640, t1: 980, r: { pos: [0.08, -0.06, 0.28], palm: 'in', shape: 'thumbUp' }, head: [0, 0, 0] },
      { t0: 980, t1: 1320, r: { pos: [0.08, 0.00, 0.26], palm: 'in', shape: 'thumbUp' }, head: [-0.04, 0, 0] },
      { t0: 1320, t1: 1420, r: { pos: [0.08, -0.06, 0.24], palm: 'in', shape: 'thumbUp' }, head: [0, 0, 0] }
    ]
  };

  A['现场'] = {
    word: '现场', desc: '双手掌心向下在身前扫过一圈（划定现场），再指向前下方', durationMs: 1600, expression: 'serious',
    steps: [
      { t0: 0, t1: 340, l: { pos: [-0.12, -0.04, 0.26], palm: 'down', shape: 'open' }, r: { pos: [0.12, -0.04, 0.26], palm: 'down', shape: 'open' }, head: [0.06, 0, 0] },
      { t0: 340, t1: 700, l: { pos: [-0.20, -0.04, 0.24], palm: 'down', shape: 'open' }, r: { pos: [0.20, -0.04, 0.24], palm: 'down', shape: 'open' }, head: [0.08, 0, 0] },
      { t0: 700, t1: 1060, l: { pos: [-0.12, -0.06, 0.26], palm: 'down', shape: 'open' }, r: { pos: [0.12, -0.06, 0.26], palm: 'down', shape: 'open' }, head: [0.06, 0, 0] },
      { t0: 1060, t1: 1400, l: { pos: [-0.12, -0.18, 0.22], palm: 'down', shape: 'open' }, r: { pos: [0.06, -0.18, 0.30], palm: 'down', shape: 'point' }, head: [0.12, 0, 0] },
      { t0: 1400, t1: 1560, l: { pos: [-0.12, -0.18, 0.22], palm: 'down', shape: 'open' }, r: { pos: [0.06, -0.18, 0.30], palm: 'down', shape: 'point' }, head: [0.06, 0, 0] }
    ]
  };

  var ALIASES = {
    '求救': '救命',
    '住址': '地址',
    '小偷': '偷',
    '嫌疑犯': '嫌疑',
    '受害者': '受害',
    '怎么': '怎么办'
  };

  var API = {
    version: VERSION,
    source: '示意模板扩展（高频刑侦/应急词）',
    disclaimer: DISCLAIMER,
    coordinate: '角色空间 +X=角色左 +Y=上 +Z=前；pos 为相对该侧肩关节的手腕目标（米）',
    actions: A,
    aliases: ALIASES,
    words: Object.keys(A)
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = API;
  if (root) {
    try { root.XZ_SIGN_SENTENCE_EXTRA_ACTIONS = A; } catch (e) {}
    try { root.XZ_SIGN_SENTENCE_EXTRA_ALIASES = ALIASES; } catch (e) {}
    try { root.XZ_SIGN_SENTENCE_EXTRA_VERSION = VERSION; } catch (e) {}
  }
})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this));
