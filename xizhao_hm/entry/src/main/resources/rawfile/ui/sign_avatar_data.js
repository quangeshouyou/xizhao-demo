/* sign_avatar_data.js - 犀照「3D 数字人 · 手语示意动作模板」（数据驱动）
 * 导出：浏览器 window.XZ_SIGN_AVATAR_ACTIONS；Node module.exports（可 require 测试）
 *
 * 说明：以下为基于中文通用手语常见词形的「3D 示意动画」艺术化示意，非官方标准动作库，
 * 仅用于让数字人配合手语词做可理解的手部/手臂/头部示意；可按校准数据重录/覆盖
 * （XZSignAvatar.saveCustomAction / bindKeypointsToWord，本地保存不上传）。
 *
 * 姿态约定（由 sign_avatar.js 解析、avatar3d.js 受控骨骼接口执行）：
 *   角色空间：+X = 角色左侧，+Y = 上，+Z = 朝向镜头（前）；
 *   l / r = 左/右手：{ pos:[x,y,z] 相对该侧肩关节的手腕目标位置（米）,
 *                     palm: 'up'|'down'|'fwd'|'back'|'in'|'out' 掌心朝向,
 *                     shape: 手形名（见 sign_avatar.js SHAPES） }
 *   head:[x,y,z] 头部俯仰/偏转/侧倾（弧度，+x 低头）；
 *   expression: 表情名（happy/sad/serious/surprised/relaxed/neutral）。
 * steps：每步表示「从上一姿态过渡到本步姿态」的区间 [t0,t1]，之后保持到下一步 t0；
 *   未列出的手默认回到自然垂手站姿；durationMs 为整词时长。
 */
(function (root) {
  'use strict';
  var DISCLAIMER = '3D 示意动画（基于通用手语词形的艺术化示意），非官方标准动作库；可由校准数据重录/覆盖，仅供辅助沟通参考。';
  var A = {};

  A['你好'] = {
    word: '你好', desc: '右手抬至头侧，五指张开左右挥动，微笑致意（挥手）', durationMs: 1500, expression: 'happy',
    steps: [
      { t0: 0, t1: 320, r: { pos: [-0.10, 0.12, 0.16], palm: 'fwd', shape: 'open' }, head: [-0.04, 0, 0] },
      { t0: 320, t1: 580, r: { pos: [-0.20, 0.14, 0.16], palm: 'fwd', shape: 'open' } },
      { t0: 580, t1: 840, r: { pos: [-0.04, 0.12, 0.16], palm: 'fwd', shape: 'open' } },
      { t0: 840, t1: 1100, r: { pos: [-0.20, 0.14, 0.16], palm: 'fwd', shape: 'open' } },
      { t0: 1100, t1: 1400, r: { pos: [-0.10, 0.12, 0.16], palm: 'fwd', shape: 'open' } }
    ]
  };

  A['谢谢'] = {
    word: '谢谢', desc: '一手掌心向上置于胸前，向前轻送并点头致意', durationMs: 1450, expression: 'happy',
    steps: [
      { t0: 0, t1: 350, r: { pos: [0.10, -0.16, 0.20], palm: 'up', shape: 'open' }, head: [0.05, 0, 0] },
      { t0: 350, t1: 750, r: { pos: [0.10, -0.10, 0.33], palm: 'up', shape: 'open' }, head: [0.16, 0, 0] },
      { t0: 750, t1: 1050, r: { pos: [0.10, -0.10, 0.33], palm: 'up', shape: 'open' }, head: [0.02, 0, 0] },
      { t0: 1050, t1: 1400, r: { pos: [0.10, -0.16, 0.20], palm: 'up', shape: 'open' }, head: [0, 0, 0] }
    ]
  };

  A['请'] = {
    word: '请', desc: '右手掌心向上由胸前向前外方伸出，微躬身示意', durationMs: 1250, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 350, r: { pos: [0.10, -0.18, 0.20], palm: 'up', shape: 'flat' } },
      { t0: 350, t1: 800, r: { pos: [0.12, -0.10, 0.34], palm: 'up', shape: 'open' }, head: [0.10, 0, 0] },
      { t0: 800, t1: 1200, r: { pos: [0.12, -0.10, 0.34], palm: 'up', shape: 'open' }, head: [0.04, 0, 0] }
    ]
  };

  A['对不起'] = {
    word: '对不起', desc: '右手握拳置于胸前，低头致歉', durationMs: 1150, expression: 'sad',
    steps: [
      { t0: 0, t1: 320, r: { pos: [0.10, -0.14, 0.20], palm: 'in', shape: 'fist' }, head: [0.18, 0, 0] },
      { t0: 320, t1: 650, r: { pos: [0.10, -0.12, 0.22], palm: 'in', shape: 'fist' }, head: [0.28, 0, 0] },
      { t0: 650, t1: 1080, r: { pos: [0.10, -0.18, 0.18], palm: 'in', shape: 'fist' }, head: [0.10, 0, 0] }
    ]
  };

  A['再见'] = {
    word: '再见', desc: '右手抬至头侧，手掌张开左右挥动两次', durationMs: 1700, expression: 'happy',
    steps: [
      { t0: 0, t1: 300, r: { pos: [-0.10, 0.18, 0.14], palm: 'fwd', shape: 'open' }, head: [-0.03, 0, 0] },
      { t0: 300, t1: 650, r: { pos: [-0.22, 0.20, 0.14], palm: 'fwd', shape: 'open' } },
      { t0: 650, t1: 1000, r: { pos: [-0.04, 0.18, 0.14], palm: 'fwd', shape: 'open' } },
      { t0: 1000, t1: 1350, r: { pos: [-0.22, 0.20, 0.14], palm: 'fwd', shape: 'open' } },
      { t0: 1350, t1: 1650, r: { pos: [-0.10, 0.16, 0.14], palm: 'fwd', shape: 'open' } }
    ]
  };

  A['是'] = {
    word: '是', desc: '右手食指伸出，向前点两下并点头', durationMs: 1350, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 280, r: { pos: [0.10, -0.06, 0.26], palm: 'down', shape: 'point' }, head: [0.02, 0, 0] },
      { t0: 280, t1: 520, r: { pos: [0.10, -0.02, 0.32], palm: 'down', shape: 'point' }, head: [0.14, 0, 0] },
      { t0: 520, t1: 760, r: { pos: [0.10, -0.06, 0.26], palm: 'down', shape: 'point' }, head: [0.02, 0, 0] },
      { t0: 760, t1: 1000, r: { pos: [0.10, -0.02, 0.32], palm: 'down', shape: 'point' }, head: [0.14, 0, 0] },
      { t0: 1000, t1: 1300, r: { pos: [0.10, -0.06, 0.26], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['不是'] = {
    word: '不是', desc: '右手食指伸出，左右摆动并摇头否定', durationMs: 1350, expression: 'serious',
    steps: [
      { t0: 0, t1: 280, r: { pos: [0.10, -0.04, 0.30], palm: 'down', shape: 'point' }, head: [0, 0, 0] },
      { t0: 280, t1: 520, r: { pos: [0.02, -0.04, 0.30], palm: 'down', shape: 'point' }, head: [0, -0.16, 0] },
      { t0: 520, t1: 760, r: { pos: [0.18, -0.04, 0.30], palm: 'down', shape: 'point' }, head: [0, 0.16, 0] },
      { t0: 760, t1: 1000, r: { pos: [0.02, -0.04, 0.30], palm: 'down', shape: 'point' }, head: [0, -0.16, 0] },
      { t0: 1000, t1: 1300, r: { pos: [0.10, -0.04, 0.30], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['帮助'] = {
    word: '帮助', desc: '左手握拳竖拇指于胸前，右手张开掌心向上托住并向上抬', durationMs: 1450, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 330, l: { pos: [-0.10, -0.10, 0.22], palm: 'in', shape: 'thumbUp' }, r: { pos: [0.10, -0.22, 0.24], palm: 'up', shape: 'open' } },
      { t0: 330, t1: 720, l: { pos: [-0.10, 0.02, 0.24], palm: 'in', shape: 'thumbUp' }, r: { pos: [0.10, -0.10, 0.26], palm: 'up', shape: 'open' } },
      { t0: 720, t1: 1080, l: { pos: [-0.10, 0.06, 0.24], palm: 'in', shape: 'thumbUp' }, r: { pos: [0.10, -0.06, 0.26], palm: 'up', shape: 'open' } },
      { t0: 1080, t1: 1380, l: { pos: [-0.10, 0.00, 0.24], palm: 'in', shape: 'thumbUp' }, r: { pos: [0.10, -0.12, 0.25], palm: 'up', shape: 'open' } }
    ]
  };

  A['我'] = {
    word: '我', desc: '右手食指指向自己胸口，轻点两下', durationMs: 1200, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, r: { pos: [0.08, -0.12, 0.20], palm: 'in', shape: 'point' }, head: [0.03, 0, 0] },
      { t0: 320, t1: 600, r: { pos: [0.10, -0.14, 0.14], palm: 'in', shape: 'point' }, head: [0.05, 0, 0] },
      { t0: 600, t1: 880, r: { pos: [0.08, -0.12, 0.20], palm: 'in', shape: 'point' }, head: [0.02, 0, 0] },
      { t0: 880, t1: 1150, r: { pos: [0.10, -0.14, 0.14], palm: 'in', shape: 'point' }, head: [0.03, 0, 0] }
    ]
  };

  A['你'] = {
    word: '你', desc: '右手食指伸出，指向对方（前伸）', durationMs: 1200, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, r: { pos: [0.10, -0.10, 0.24], palm: 'in', shape: 'point' } },
      { t0: 320, t1: 700, r: { pos: [0.12, -0.06, 0.36], palm: 'down', shape: 'point' }, head: [-0.02, 0, 0] },
      { t0: 700, t1: 1150, r: { pos: [0.12, -0.07, 0.34], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['要'] = {
    word: '要', desc: '右手张开掌心向上，由前方收向胸前（索取/需要）', durationMs: 1000, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 330, r: { pos: [0.12, -0.14, 0.34], palm: 'up', shape: 'open' } },
      { t0: 330, t1: 720, r: { pos: [0.08, -0.16, 0.16], palm: 'up', shape: 'hold' }, head: [0.04, 0, 0] },
      { t0: 720, t1: 960, r: { pos: [0.08, -0.16, 0.16], palm: 'up', shape: 'hold' }, head: [0.02, 0, 0] }
    ]
  };

  A['不要'] = {
    word: '不要', desc: '右手张开手掌掌心向前，左右摆动拒绝并摇头', durationMs: 1300, expression: 'serious',
    steps: [
      { t0: 0, t1: 280, r: { pos: [0.10, -0.06, 0.28], palm: 'fwd', shape: 'open' }, head: [0, 0, 0] },
      { t0: 280, t1: 520, r: { pos: [0.00, -0.06, 0.28], palm: 'fwd', shape: 'open' }, head: [0, -0.12, 0] },
      { t0: 520, t1: 760, r: { pos: [0.18, -0.06, 0.28], palm: 'fwd', shape: 'open' }, head: [0, 0.12, 0] },
      { t0: 760, t1: 1000, r: { pos: [0.00, -0.06, 0.28], palm: 'fwd', shape: 'open' }, head: [0, -0.12, 0] },
      { t0: 1000, t1: 1280, r: { pos: [0.10, -0.06, 0.28], palm: 'fwd', shape: 'open' }, head: [0, 0, 0] }
    ]
  };

  A['可以'] = {
    word: '可以', desc: '右手 OK 手形于胸前，向前轻送并点头微笑', durationMs: 1000, expression: 'happy',
    steps: [
      { t0: 0, t1: 330, r: { pos: [0.10, -0.14, 0.20], palm: 'in', shape: 'ok' }, head: [0.02, 0, 0] },
      { t0: 330, t1: 680, r: { pos: [0.12, -0.10, 0.32], palm: 'down', shape: 'ok' }, head: [0.14, 0, 0] },
      { t0: 680, t1: 960, r: { pos: [0.10, -0.14, 0.20], palm: 'in', shape: 'ok' }, head: [0.05, 0, 0] }
    ]
  };

  A['不可以'] = {
    word: '不可以', desc: '右手张开手掌掌心向前，左右摆动拒绝并摇头', durationMs: 1350, expression: 'serious',
    steps: [
      { t0: 0, t1: 280, r: { pos: [0.10, -0.04, 0.26], palm: 'fwd', shape: 'flat' }, head: [0, 0, 0] },
      { t0: 280, t1: 520, r: { pos: [0.00, -0.04, 0.26], palm: 'fwd', shape: 'open' }, head: [0, -0.14, 0] },
      { t0: 520, t1: 760, r: { pos: [0.18, -0.04, 0.26], palm: 'fwd', shape: 'open' }, head: [0, 0.14, 0] },
      { t0: 760, t1: 1000, r: { pos: [0.00, -0.04, 0.26], palm: 'fwd', shape: 'open' }, head: [0, -0.14, 0] },
      { t0: 1000, t1: 1320, r: { pos: [0.10, -0.06, 0.26], palm: 'fwd', shape: 'flat' }, head: [0, 0, 0] }
    ]
  };

  A['水'] = {
    word: '水', desc: '右手成杯状举至嘴边，头微仰（饮水）', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 330, r: { pos: [0.06, -0.18, 0.20], palm: 'in', shape: 'cup' } },
      { t0: 330, t1: 720, r: { pos: [0.11, 0.12, 0.16], palm: 'in', shape: 'cup' }, head: [-0.10, 0, 0] },
      { t0: 720, t1: 1020, r: { pos: [0.11, 0.14, 0.15], palm: 'in', shape: 'cup' }, head: [-0.14, 0, 0] },
      { t0: 1020, t1: 1350, r: { pos: [0.06, -0.18, 0.20], palm: 'in', shape: 'cup' }, head: [0, 0, 0] }
    ]
  };

  A['吃饭'] = {
    word: '吃饭', desc: '右手半握（筷子状）举至嘴边两次，模拟进食', durationMs: 1700, expression: 'happy',
    steps: [
      { t0: 0, t1: 280, r: { pos: [0.06, -0.18, 0.20], palm: 'in', shape: 'hold' } },
      { t0: 280, t1: 580, r: { pos: [0.11, 0.11, 0.16], palm: 'in', shape: 'hold' }, head: [-0.05, 0, 0] },
      { t0: 580, t1: 830, r: { pos: [0.11, 0.12, 0.15], palm: 'in', shape: 'hold' }, head: [0.02, 0, 0] },
      { t0: 830, t1: 1080, r: { pos: [0.06, -0.15, 0.20], palm: 'in', shape: 'hold' }, head: [0, 0, 0] },
      { t0: 1080, t1: 1350, r: { pos: [0.11, 0.11, 0.16], palm: 'in', shape: 'hold' }, head: [-0.05, 0, 0] },
      { t0: 1350, t1: 1650, r: { pos: [0.06, -0.18, 0.20], palm: 'in', shape: 'hold' }, head: [0, 0, 0] }
    ]
  };

  A['疼'] = {
    word: '疼', desc: '左手前伸摊开，右手食指指向左手掌心轻点两下，表情难受', durationMs: 1400, expression: 'sad',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.10, -0.12, 0.24], palm: 'in', shape: 'open' }, r: { pos: [0.10, -0.10, 0.26], palm: 'down', shape: 'point' } },
      { t0: 320, t1: 560, l: { pos: [-0.10, -0.12, 0.24], palm: 'in', shape: 'open' }, r: { pos: [0.10, -0.12, 0.23], palm: 'down', shape: 'point' }, head: [0.06, 0, 0] },
      { t0: 560, t1: 800, l: { pos: [-0.10, -0.12, 0.24], palm: 'in', shape: 'open' }, r: { pos: [0.10, -0.08, 0.26], palm: 'down', shape: 'point' } },
      { t0: 800, t1: 1060, l: { pos: [-0.10, -0.12, 0.24], palm: 'in', shape: 'open' }, r: { pos: [0.10, -0.12, 0.23], palm: 'down', shape: 'point' }, head: [0.06, 0, 0] },
      { t0: 1060, t1: 1360, l: { pos: [-0.10, -0.12, 0.24], palm: 'in', shape: 'open' }, r: { pos: [0.10, -0.10, 0.26], palm: 'down', shape: 'point' }, head: [0.04, 0, 0] }
    ]
  };

  A['痛'] = {
    word: '痛', desc: '左手前伸摊平，右手半握覆住左前臂并轻颤，表情难受', durationMs: 1400, expression: 'sad',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.10, -0.10, 0.26], palm: 'down', shape: 'flat' }, r: { pos: [0.10, -0.10, 0.26], palm: 'down', shape: 'claw' } },
      { t0: 320, t1: 560, l: { pos: [-0.10, -0.10, 0.26], palm: 'down', shape: 'flat' }, r: { pos: [0.09, -0.08, 0.26], palm: 'down', shape: 'claw' }, head: [0.06, 0.06, 0] },
      { t0: 560, t1: 800, l: { pos: [-0.10, -0.10, 0.26], palm: 'down', shape: 'flat' }, r: { pos: [0.11, -0.10, 0.25], palm: 'down', shape: 'claw' }, head: [0.08, -0.06, 0] },
      { t0: 800, t1: 1060, l: { pos: [-0.10, -0.10, 0.26], palm: 'down', shape: 'flat' }, r: { pos: [0.09, -0.09, 0.26], palm: 'down', shape: 'claw' }, head: [0.06, 0.06, 0] },
      { t0: 1060, t1: 1360, l: { pos: [-0.10, -0.10, 0.26], palm: 'down', shape: 'flat' }, r: { pos: [0.10, -0.10, 0.26], palm: 'down', shape: 'claw' }, head: [0.04, 0, 0] }
    ]
  };

  A['医院'] = {
    word: '医院', desc: '左手掌心向上前伸，右手食指在左手腕处轻点两下（把脉）', durationMs: 1400, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.10, -0.10, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.08, 0.28], palm: 'down', shape: 'point' } },
      { t0: 320, t1: 540, l: { pos: [-0.10, -0.10, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.11, 0.27], palm: 'down', shape: 'point' }, head: [0.04, 0, 0] },
      { t0: 540, t1: 780, l: { pos: [-0.10, -0.10, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.07, 0.28], palm: 'down', shape: 'point' } },
      { t0: 780, t1: 1000, l: { pos: [-0.10, -0.10, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.11, 0.27], palm: 'down', shape: 'point' }, head: [0.04, 0, 0] },
      { t0: 1000, t1: 1360, l: { pos: [-0.10, -0.10, 0.28], palm: 'up', shape: 'flat' }, r: { pos: [0.10, -0.08, 0.28], palm: 'down', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['报警'] = {
    word: '报警', desc: '右手拇指与小指伸出（电话手形）举至耳侧，轻点示意拨打电话', durationMs: 1500, expression: 'serious',
    steps: [
      { t0: 0, t1: 380, r: { pos: [-0.08, 0.10, 0.12], palm: 'in', shape: 'six' } },
      { t0: 380, t1: 720, r: { pos: [-0.02, 0.16, 0.08], palm: 'in', shape: 'six' }, head: [0, 0, 0.08] },
      { t0: 720, t1: 1060, r: { pos: [-0.04, 0.15, 0.10], palm: 'in', shape: 'six' }, head: [0.04, 0, 0.06] },
      { t0: 1060, t1: 1450, r: { pos: [-0.02, 0.16, 0.08], palm: 'in', shape: 'six' }, head: [0, 0, 0.08] }
    ]
  };

  A['警察'] = {
    word: '警察', desc: '右手五指并拢平掌抬至额前做敬礼状，神情严肃', durationMs: 1200, expression: 'serious',
    steps: [
      { t0: 0, t1: 330, r: { pos: [0.10, -0.10, 0.20], palm: 'down', shape: 'flat' } },
      { t0: 330, t1: 720, r: { pos: [0.03, 0.18, 0.12], palm: 'down', shape: 'flat' }, head: [0.02, 0, 0] },
      { t0: 720, t1: 1120, r: { pos: [0.03, 0.18, 0.12], palm: 'down', shape: 'flat' }, head: [0, 0, 0] }
    ]
  };

  A['名字'] = {
    word: '名字', desc: '右手食指在左胸前书空/轻点两下，再指向对方', durationMs: 1350, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 280, r: { pos: [0.10, -0.12, 0.22], palm: 'in', shape: 'point' } },
      { t0: 280, t1: 520, r: { pos: [0.06, -0.16, 0.18], palm: 'in', shape: 'point' } },
      { t0: 520, t1: 760, r: { pos: [0.14, -0.12, 0.18], palm: 'in', shape: 'point' } },
      { t0: 760, t1: 1000, r: { pos: [0.06, -0.16, 0.18], palm: 'in', shape: 'point' } },
      { t0: 1000, t1: 1300, r: { pos: [0.10, -0.04, 0.32], palm: 'down', shape: 'point' }, head: [-0.02, 0, 0] }
    ]
  };

  A['多少'] = {
    word: '多少', desc: '右手五指张开，掌心上下翻转摆动（询问数量）', durationMs: 1350, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 330, r: { pos: [0.10, -0.12, 0.28], palm: 'up', shape: 'five' } },
      { t0: 330, t1: 580, r: { pos: [0.10, -0.12, 0.28], palm: 'down', shape: 'five' } },
      { t0: 580, t1: 830, r: { pos: [0.10, -0.12, 0.28], palm: 'up', shape: 'five' } },
      { t0: 830, t1: 1080, r: { pos: [0.10, -0.12, 0.28], palm: 'down', shape: 'five' } },
      { t0: 1080, t1: 1320, r: { pos: [0.10, -0.12, 0.28], palm: 'up', shape: 'five' } }
    ]
  };

  A['哪里'] = {
    word: '哪里', desc: '右手食指伸出掌心向上，左右摆动并环顾', durationMs: 1300, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 280, r: { pos: [0.10, -0.08, 0.28], palm: 'up', shape: 'point' }, head: [0, 0, 0] },
      { t0: 280, t1: 520, r: { pos: [0.02, -0.08, 0.28], palm: 'up', shape: 'point' }, head: [0, 0.10, 0] },
      { t0: 520, t1: 760, r: { pos: [0.18, -0.08, 0.28], palm: 'up', shape: 'point' }, head: [0, -0.10, 0] },
      { t0: 760, t1: 1000, r: { pos: [0.04, -0.08, 0.28], palm: 'up', shape: 'point' }, head: [0, 0.08, 0] },
      { t0: 1000, t1: 1280, r: { pos: [0.10, -0.08, 0.28], palm: 'up', shape: 'point' }, head: [0, 0, 0] }
    ]
  };

  A['请慢一点'] = {
    word: '请慢一点', desc: '左手平放前伸，右手掌心向下覆于上方，缓缓向下平移', durationMs: 1500, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 330, l: { pos: [-0.10, -0.12, 0.26], palm: 'down', shape: 'flat' }, r: { pos: [0.10, -0.08, 0.28], palm: 'down', shape: 'open' } },
      { t0: 330, t1: 900, l: { pos: [-0.10, -0.12, 0.26], palm: 'down', shape: 'flat' }, r: { pos: [0.14, -0.14, 0.26], palm: 'down', shape: 'open' }, head: [0.04, 0, 0] },
      { t0: 900, t1: 1450, l: { pos: [-0.10, -0.12, 0.26], palm: 'down', shape: 'flat' }, r: { pos: [0.02, -0.18, 0.24], palm: 'down', shape: 'open' }, head: [0.04, 0, 0] }
    ]
  };

  A['手语翻译'] = {
    word: '手语翻译', desc: '双手在胸前掌心相对，交替前后移动，示意双向翻译', durationMs: 1600, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.12, -0.10, 0.24], palm: 'in', shape: 'open' }, r: { pos: [0.12, -0.10, 0.24], palm: 'in', shape: 'open' } },
      { t0: 320, t1: 640, l: { pos: [-0.08, -0.08, 0.32], palm: 'in', shape: 'open' }, r: { pos: [0.14, -0.12, 0.18], palm: 'in', shape: 'open' }, head: [0, -0.06, 0] },
      { t0: 640, t1: 960, l: { pos: [-0.14, -0.12, 0.18], palm: 'in', shape: 'open' }, r: { pos: [0.08, -0.08, 0.32], palm: 'in', shape: 'open' }, head: [0, 0.06, 0] },
      { t0: 960, t1: 1260, l: { pos: [-0.08, -0.08, 0.32], palm: 'in', shape: 'open' }, r: { pos: [0.14, -0.12, 0.18], palm: 'in', shape: 'open' }, head: [0, -0.06, 0] },
      { t0: 1260, t1: 1550, l: { pos: [-0.12, -0.10, 0.24], palm: 'in', shape: 'open' }, r: { pos: [0.12, -0.10, 0.24], palm: 'in', shape: 'open' }, head: [0, 0, 0] }
    ]
  };

  A['没事'] = {
    word: '没事', desc: '双手掌心向下在胸前向两侧摊开，微笑示意无碍', durationMs: 1300, expression: 'happy',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.08, -0.12, 0.26], palm: 'down', shape: 'open' }, r: { pos: [0.08, -0.12, 0.26], palm: 'down', shape: 'open' } },
      { t0: 320, t1: 620, l: { pos: [-0.16, -0.12, 0.26], palm: 'down', shape: 'open' }, r: { pos: [0.16, -0.12, 0.26], palm: 'down', shape: 'open' } },
      { t0: 620, t1: 920, l: { pos: [-0.20, -0.14, 0.22], palm: 'down', shape: 'open' }, r: { pos: [0.20, -0.14, 0.22], palm: 'down', shape: 'open' } },
      { t0: 920, t1: 1250, l: { pos: [-0.10, -0.16, 0.24], palm: 'down', shape: 'relax' }, r: { pos: [0.10, -0.16, 0.24], palm: 'down', shape: 'relax' } }
    ]
  };

  A['早上好'] = {
    word: '早上好', desc: '右手掌心向上由低处缓缓升起（日出），微笑问候', durationMs: 1250, expression: 'happy',
    steps: [
      { t0: 0, t1: 320, r: { pos: [0.10, -0.20, 0.26], palm: 'up', shape: 'open' } },
      { t0: 320, t1: 760, r: { pos: [0.10, -0.02, 0.28], palm: 'up', shape: 'open' } },
      { t0: 760, t1: 1180, r: { pos: [0.06, 0.14, 0.26], palm: 'up', shape: 'open' }, head: [-0.04, 0, 0] }
    ]
  };

  A['需要'] = {
    word: '需要', desc: '双手掌心向上于胸前微弯，轻轻上抬示意需要', durationMs: 1100, expression: 'relaxed',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.12, -0.16, 0.24], palm: 'up', shape: 'bend' }, r: { pos: [0.12, -0.16, 0.24], palm: 'up', shape: 'bend' } },
      { t0: 320, t1: 720, l: { pos: [-0.12, -0.08, 0.28], palm: 'up', shape: 'bend' }, r: { pos: [0.12, -0.08, 0.28], palm: 'up', shape: 'bend' } },
      { t0: 720, t1: 1060, l: { pos: [-0.12, -0.09, 0.28], palm: 'up', shape: 'bend' }, r: { pos: [0.12, -0.09, 0.28], palm: 'up', shape: 'bend' } }
    ]
  };

  A['不明白'] = {
    word: '不明白', desc: '右手在头侧摆手，随后双手摊开摇头（不懂）', durationMs: 1400, expression: 'sad',
    steps: [
      { t0: 0, t1: 280, r: { pos: [-0.04, 0.12, 0.24], palm: 'up', shape: 'open' }, head: [0, 0, 0] },
      { t0: 280, t1: 520, r: { pos: [-0.20, 0.12, 0.24], palm: 'up', shape: 'open' }, head: [0, -0.12, 0.06] },
      { t0: 520, t1: 760, r: { pos: [-0.04, 0.12, 0.24], palm: 'up', shape: 'open' }, head: [0, 0.12, -0.06] },
      { t0: 760, t1: 1080, l: { pos: [-0.16, -0.16, 0.26], palm: 'up', shape: 'open' }, r: { pos: [0.16, -0.16, 0.26], palm: 'up', shape: 'open' }, head: [0.04, 0, 0] },
      { t0: 1080, t1: 1360, l: { pos: [-0.16, -0.17, 0.26], palm: 'up', shape: 'open' }, r: { pos: [0.16, -0.17, 0.26], palm: 'up', shape: 'open' }, head: [0.04, 0, 0] }
    ]
  };

  A['欢迎'] = {
    word: '欢迎', desc: '双手掌心向上由胸前向两侧展开，微笑欢迎', durationMs: 1150, expression: 'happy',
    steps: [
      { t0: 0, t1: 320, l: { pos: [-0.10, -0.12, 0.26], palm: 'up', shape: 'open' }, r: { pos: [0.10, -0.12, 0.26], palm: 'up', shape: 'open' } },
      { t0: 320, t1: 720, l: { pos: [-0.22, -0.06, 0.20], palm: 'up', shape: 'open' }, r: { pos: [0.22, -0.06, 0.20], palm: 'up', shape: 'open' } },
      { t0: 720, t1: 1100, l: { pos: [-0.26, -0.02, 0.16], palm: 'up', shape: 'open' }, r: { pos: [0.26, -0.02, 0.16], palm: 'up', shape: 'open' }, head: [-0.04, 0, 0] }
    ]
  };

  var ALIASES = { '疼痛': '疼', '姓名': '名字', '早安': '早上好', '手语': '手语翻译', '电话': '报警' };

  var API = {
    version: '1.0',
    source: '示意模板',
    disclaimer: DISCLAIMER,
    coordinate: '角色空间 +X=角色左 +Y=上 +Z=前；pos 为相对该侧肩关节的手腕目标（米）',
    actions: A,
    aliases: ALIASES,
    words: Object.keys(A)
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = API;
  if (root) { try { root.XZ_SIGN_AVATAR_ACTIONS = API; } catch (e) {} }
})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this));
