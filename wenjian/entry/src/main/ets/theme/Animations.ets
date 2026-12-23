// 集中动效工具：统一节奏、曲线与常用组合动效。
// 页面与组件只调用这里，保证全应用动效语言一致（玻璃拟态呼吸 / 图谱生长 / 交错入场）。
import { AnimConfig } from './Theme';

/** 动效参数工厂：所有时长与曲线来自 Theme.AnimConfig，便于统一调优 */
export class Motion {
  /** 按压反馈：极短，立即响应 */
  static press(): AnimateParam {
    return { duration: AnimConfig.pressDuration, curve: Curve.EaseInOut };
  }

  /** 普通入场：淡入 + 位移 */
  static enter(delay: number = 0): AnimateParam {
    return { duration: AnimConfig.enterDuration, curve: Curve.EaseOut, delay: delay };
  }

  /** 页面切换 */
  static page(): AnimateParam {
    return { duration: AnimConfig.pageDuration, curve: Curve.EaseInOut };
  }

  /** 思维图节点生长 */
  static graphGrow(delay: number = 0): AnimateParam {
    return { duration: AnimConfig.graphGrowDuration, curve: Curve.EaseOut, delay: delay };
  }

  /** 呼吸循环：无限交替 */
  static breath(): AnimateParam {
    return {
      duration: AnimConfig.breathDuration,
      curve: Curve.EaseInOut,
      iterations: -1,
      playMode: PlayMode.Alternate
    };
  }

  /** 列表交错入场 */
  static stagger(index: number): AnimateParam {
    const delay: number = Math.min(index, 12) * AnimConfig.staggerDelay;
    return { duration: AnimConfig.enterDuration, curve: Curve.EaseOut, delay: delay };
  }
}

/** 常用动效封装 */
export class Animations {
  static press(update: () => void): void {
    animateTo(Motion.press(), update);
  }

  static enter(update: () => void, delay: number = 0): void {
    animateTo(Motion.enter(delay), update);
  }

  static page(update: () => void): void {
    animateTo(Motion.page(), update);
  }

  static graphGrow(update: () => void, delay: number = 0): void {
    animateTo(Motion.graphGrow(delay), update);
  }

  static breath(update: () => void): void {
    animateTo(Motion.breath(), update);
  }

  static stagger(index: number, update: () => void): void {
    animateTo(Motion.stagger(index), update);
  }
}
