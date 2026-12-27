// 一多适配：断点计算与设备角色判断。
export type Breakpoint = 'xs' | 'sm' | 'md' | 'lg';

export class BreakpointUtil {
  static readonly SM = 600;
  static readonly MD = 800;
  static readonly LG = 1000;

  static of(widthVp: number): Breakpoint {
    if (widthVp < BreakpointUtil.SM) {
      return 'xs';
    }
    if (widthVp < BreakpointUtil.MD) {
      return 'sm';
    }
    if (widthVp < BreakpointUtil.LG) {
      return 'md';
    }
    return 'lg';
  }

  static isPhone(bp: Breakpoint): boolean {
    return bp === 'xs' || bp === 'sm';
  }

  static isTablet(bp: Breakpoint): boolean {
    return bp === 'md';
  }

  static isPC(bp: Breakpoint): boolean {
    return bp === 'lg';
  }

  static columns(bp: Breakpoint): number {
    if (bp === 'lg') {
      return 12;
    }
    if (bp === 'md') {
      return 8;
    }
    return 4;
  }

  /** 录音控制区栅格占比：手机占满，平板半屏，PC 单列侧栏 */
  static controlSpan(bp: Breakpoint): number {
    if (bp === 'lg') {
      return 3;
    }
    if (bp === 'md') {
      return 4;
    }
    return 4;
  }

  /** 字幕区栅格占比 */
  static transcriptSpan(bp: Breakpoint): number {
    if (bp === 'lg') {
      return 9;
    }
    if (bp === 'md') {
      return 4;
    }
    return 4;
  }
}
