// 会议模板与导出命名工具：通用/公安例会/案情分析会/询问记录/审讯记录。
// 模板字段写入 meetingContext.meetingTemplate（容错访问，兼容尚未声明该字段的上下文）。
import { meetingContext } from '../agents/MeetingContext';

export interface MeetingTemplateOption {
  id: string;
  label: string;
  subtitle: string;
}

export const MEETING_TEMPLATES: MeetingTemplateOption[] = [
  { id: 'general', label: '通用', subtitle: '会议总结报告' },
  { id: 'police_regular', label: '公安例会', subtitle: '公安例会纪要' },
  { id: 'case_analysis', label: '案情分析会', subtitle: '案情分析纪要' },
  { id: 'interrogation', label: '询问记录', subtitle: '询问记录纪要' },
  { id: 'audition', label: '审讯记录', subtitle: '审讯记录纪要' }
];

export function getMeetingTemplate(): string {
  try {
    const s: string = meetingContext.meetingTemplate;
    if (typeof s === 'string' && s.length > 0) {
      return s;
    }
  } catch (e) {
    // 忽略：访问失败时回退通用模板
  }
  return 'general';
}

export function setMeetingTemplate(id: string): void {
  try {
    meetingContext.meetingTemplate = id.length > 0 ? id : 'general';
  } catch (e) {
    console.error(`[Template] set failed: ${JSON.stringify(e)}`);
  }
}

export function templateOf(id: string): MeetingTemplateOption {
  for (const t of MEETING_TEMPLATES) {
    if (t.id === id) {
      return t;
    }
  }
  return MEETING_TEMPLATES[0];
}

export function templateLabel(id: string): string {
  return templateOf(id).label;
}

export function templateSubtitle(id: string): string {
  return templateOf(id).subtitle;
}

/** 是否为审讯/询问记录模板（同步 payload kind=interrogation、启用审讯类质控规则的统一判断） */
export function isInterrogationTemplate(id: string): boolean {
  const t: string = (id ?? '').trim().toLowerCase();
  if (t.length === 0) {
    return false;
  }
  return t === 'interrogation' || t === 'audition' || t === '审讯' || t === '审讯记录' ||
    t === '询问记录' || t === '讯问' || t === '讯问记录';
}

export function dateStamp(): string {
  const d: Date = new Date();
  const p2 = (n: number): string => n < 10 ? `0${n}` : `${n}`;
  return `${d.getFullYear()}${p2(d.getMonth() + 1)}${p2(d.getDate())}_${p2(d.getHours())}${p2(d.getMinutes())}`;
}

/** 导出文件名：模板名 + 日期时间，保证不同模板导出可辨识 */
export function exportFileName(ext: string): string {
  const label: string = templateLabel(getMeetingTemplate());
  return `闻简${label}纪要_${dateStamp()}.${ext}`;
}
