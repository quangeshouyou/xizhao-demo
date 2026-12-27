// 期限事件提醒：把纪要待办的自由文本时间（如“下周三”“月底”“3天后”）解析成具体时刻，
// 用系统提醒（reminderAgentManager）在到点时通知，即使应用已关闭也能提醒。
import { reminderAgentManager } from '@kit.BackgroundTasksKit';
import { ActionItemDraft } from '../data/Models';

const WEEK_MAP: Record<string, number> = {
  '一': 1, '二': 2, '三': 3, '四': 4, '五': 5, '六': 6, '日': 0, '天': 0,
  '1': 1, '2': 2, '3': 3, '4': 4, '5': 5, '6': 6, '7': 0
};

export class ReminderService {
  /** 解析“点/时/分”及上午下午，写入 target 的时分；缺省 09:00 */
  private applyTime(target: Date, t: string): void {
    const hm = t.match(/(\d{1,2})[:：](\d{2})/);
    if (hm !== null) {
      target.setHours(parseInt(hm[1], 10), parseInt(hm[2], 10), 0, 0);
      return;
    }
    const hd = t.match(/(\d{1,2})\s*点/);
    let hour: number = hd !== null ? parseInt(hd[1], 10) : 9;
    if ((t.indexOf('下午') >= 0 || t.indexOf('傍晚') >= 0 || t.indexOf('晚上') >= 0 || t.indexOf('夜间') >= 0) && hour < 12) {
      hour += 12;
    }
    if (t.indexOf('中午') >= 0 && hd === null) {
      hour = 12;
    }
    target.setHours(hour, t.indexOf('半') >= 0 ? 30 : 0, 0, 0);
  }

  /** 把自由文本时间解析为毫秒时间戳；无法解析返回 -1 */
  parseDue(text: string, now: Date = new Date()): number {
    const t: string = (text ?? '').trim();
    if (t.length === 0) {
      return -1;
    }
    // 1) 带年份的绝对日期
    let mt = t.match(/(\d{4})\s*[-/年]\s*(\d{1,2})\s*[-/月]\s*(\d{1,2})/);
    if (mt !== null) {
      const d: Date = new Date(parseInt(mt[1], 10), parseInt(mt[2], 10) - 1, parseInt(mt[3], 10));
      this.applyTime(d, t);
      return d.getTime();
    }
    // 2) 月/日（无年份，已过则顺延到明年）
    mt = t.match(/(\d{1,2})\s*[月/]\s*(\d{1,2})\s*日?/);
    if (mt !== null) {
      const d: Date = new Date(now.getFullYear(), parseInt(mt[1], 10) - 1, parseInt(mt[2], 10));
      if (d.getTime() < now.getTime() - 86400000) {
        d.setFullYear(d.getFullYear() + 1);
      }
      this.applyTime(d, t);
      return d.getTime();
    }
    // 3) 相对天
    const rel: Record<string, number> = { '大后天': 3, '今天': 0, '今日': 0, '明天': 1, '明日': 1, '后天': 2 };
    for (const k of Object.keys(rel)) {
      if (t.indexOf(k) >= 0) {
        const d: Date = new Date(now);
        d.setDate(d.getDate() + rel[k]);
        this.applyTime(d, t);
        return d.getTime();
      }
    }
    // 4) N 天后 / N 日内
    mt = t.match(/(\d{1,2})\s*[天日]\s*(后|内|之后)/);
    if (mt !== null) {
      const d: Date = new Date(now);
      d.setDate(d.getDate() + parseInt(mt[1], 10));
      this.applyTime(d, t);
      return d.getTime();
    }
    // 5) 周几：下周X / 本周X / 周X
    mt = t.match(/(下|本|这)?\s*(?:周|星期|礼拜)\s*([一二三四五六日天1-7])/);
    if (mt !== null) {
      const targetDog: number = WEEK_MAP[mt[2]];
      const d: Date = new Date(now);
      const cur: number = d.getDay();
      let diff: number = (targetDog - cur + 7) % 7;
      if (mt[1] === '下') {
        diff += 7;
      } else if (mt[1] === undefined && diff === 0) {
        diff = 7;
      }
      d.setDate(d.getDate() + diff);
      this.applyTime(d, t);
      return d.getTime();
    }
    // 6) 月底 / 下月初
    if (t.indexOf('下月初') >= 0 || (t.indexOf('下月') >= 0 && t.indexOf('初') >= 0)) {
      const d: Date = new Date(now.getFullYear(), now.getMonth() + 1, 1);
      this.applyTime(d, t);
      return d.getTime();
    }
    if (t.indexOf('月底') >= 0) {
      const d: Date = new Date(now.getFullYear(), now.getMonth() + 1, 0);
      this.applyTime(d, t);
      return d.getTime();
    }
    // 7) 只有时刻：今天该时刻，已过则顺延到明天
    if (/(\d{1,2})\s*点|[:：]\d{2}/.test(t)) {
      const d: Date = new Date(now);
      this.applyTime(d, t);
      if (d.getTime() < now.getTime()) {
        d.setDate(d.getDate() + 1);
      }
      return d.getTime();
    }
    return -1;
  }

  /** 为纪要待办登记系统提醒，返回成功登记的数量 */
  async schedule(items: ActionItemDraft[], meetingTitle: string): Promise<number> {
    const now: number = Date.now();
    let count: number = 0;
    for (const a of items) {
      const desc: string = (a.description ?? '').trim();
      if (desc.length === 0) {
        continue;
      }
      const at: number = this.parseDue(a.dueText ?? '');
      if (at <= now + 60000) {
        continue;
      }
      const owner: string = (a.ownerName.length > 0 && a.ownerName !== '待确认') ? a.ownerName : '未指定负责人';
      const d: Date = new Date(at);
      const req: reminderAgentManager.ReminderRequestCalendar = {
        reminderType: reminderAgentManager.ReminderType.REMINDER_TYPE_CALENDAR,
        dateTime: {
          year: d.getFullYear(), month: d.getMonth() + 1, day: d.getDate(),
          hour: d.getHours(), minute: d.getMinutes()
        },
        title: '会议待办提醒',
        content: `${owner}：${desc}`.substring(0, 120),
        expiredContent: `已到期：${desc}`.substring(0, 120),
        notificationId: 10000 + Math.floor(Math.random() * 80000)
      };
      try {
        await reminderAgentManager.publishReminder(req);
        count++;
      } catch (e) {
        console.error(`[Reminder] publish failed (${meetingTitle}): ${JSON.stringify(e)}`);
      }
    }
    return count;
  }
}

export const reminderService: ReminderService = new ReminderService();
