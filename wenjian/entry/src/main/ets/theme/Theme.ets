// 设计系统：浅色毛玻璃（白底 + 柔和渐变 + 玻璃卡片 + 光晕 + 大圆角）。
// 所有页面统一从这里取色与动效参数，避免各屏风格割裂。
export class Theme {
  // 背景
  static readonly BG_DEEP: string = '#F5F7FB';
  static readonly BG_GRADIENT: string = '#FFFFFF';
  static readonly BG_SOFT: string = '#EEF3FB';

  // 主色
  static readonly QUANTUM_BLUE: string = '#2F6BFF';
  static readonly ENERGY_CYAN: string = '#06B6D4';
  static readonly ACCENT_PURPLE: string = '#7C5CFF';
  static readonly SUCCESS: string = '#10B981';
  static readonly WARNING: string = '#F59E0B';
  static readonly ERROR: string = '#EF4444';

  // 文本
  static readonly TEXT_PRIMARY: string = '#0B1220';
  static readonly TEXT_SECONDARY: string = '#5B6B82';
  static readonly TEXT_TERTIARY: string = '#94A3B8';

  // 玻璃拟态
  static readonly GLASS_CARD: string = 'rgba(255,255,255,0.62)';
  static readonly GLASS_STRONG: string = 'rgba(255,255,255,0.84)';
  static readonly GLASS_BORDER: string = 'rgba(15,23,42,0.08)';
  static readonly GLASS_HIGHLIGHT: string = 'rgba(255,255,255,0.85)';

  // 阴影 / 光晕
  static readonly SHADOW: string = 'rgba(15,23,42,0.10)';
  static readonly SHADOW_STRONG: string = 'rgba(47,107,255,0.22)';
  static readonly HALO_BLUE: string = 'rgba(47,107,255,0.16)';
  static readonly HALO_PURPLE: string = 'rgba(124,92,255,0.16)';
  static readonly HALO_CYAN: string = 'rgba(6,182,212,0.16)';

  static speakerColor(index: number): string {
    const colors: string[] = [
      '#2F6BFF', '#06B6D4', '#7C5CFF', '#10B981',
      '#F59E0B', '#EC4899', '#0EA5E9', '#84CC16'
    ];
    return colors[index % colors.length];
  }
}

export class AnimConfig {
  static readonly pressDuration: number = 140;
  static readonly enterDuration: number = 280;
  static readonly pageDuration: number = 320;
  static readonly cardDuration: number = 420;
  static readonly pressScale: number = 0.97;
  static readonly springDamping: number = 0.72;
  static readonly springStiffness: number = 0.4;
  static readonly breathDuration: number = 1600;
  static readonly graphGrowDuration: number = 520;
  static readonly staggerDelay: number = 45;
  static readonly partialThrottle: number = 150;
}
