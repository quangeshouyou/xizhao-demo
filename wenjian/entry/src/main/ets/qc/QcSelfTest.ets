// 质控规则纯逻辑自测：启动时运行，hilog tag XZQC 输出 PASS/FAIL。
// 使用独立引擎实例，不污染正式会话状态，也不向 eventBus 发告警。
import { hilog } from '@kit.PerformanceAnalysisKit';
import { qcEngine, QcEngine } from './QcEngine';
import { QcAlert, QcFinalUtterance, QcSelfTestCase } from './QcTypes';

const TAG: string = 'XZQC';
const LOG_DOMAIN: number = 0xD000;

function u(utteranceId: string, speakerIndex: number, text: string, startTimeMs: number): QcFinalUtterance {
  return { utteranceId: utteranceId, text: text, speakerIndex: speakerIndex, startTimeMs: startTimeMs };
}

function makeCase(name: string, utterances: QcFinalUtterance[],
  expectRuleIds: string[], forbidRuleIds: string[], finalize: boolean,
  template?: string): QcSelfTestCase {
  return {
    name: name, utterances: utterances, expectRuleIds: expectRuleIds,
    forbidRuleIds: forbidRuleIds, finalize: finalize, template: template
  };
}

export function buildQcSelfTestCases(): QcSelfTestCase[] {
  return [
    makeCase('I01-preset-yesno', [
      u('t1_1', 0, '你知道为什么找你吗？是不是你干的？', 1000)
    ], ['I01'], [], false),
    makeCase('I02-pointing', [
      u('t2_1', 0, '大家都说是你拿的，你承认吧。', 1000)
    ], ['I02'], [], false),
    makeCase('I03-promise', [
      u('t3_1', 0, '你现在说清楚就放你出去。', 1000)
    ], ['I03'], [], false),
    makeCase('I04-threat', [
      u('t4_1', 0, '不老实就让你好看。', 1000)
    ], ['I04'], [], false),
    makeCase('P01-told-no-alert', [
      u('t5_1', 0, '依法告知你权利义务，你有权申请回避和辩护，如实供述。', 1000),
      u('t5_2', 0, '你叫什么名字？', 3000)
    ], [], ['P01'], true),
    makeCase('P01-missing-alert', [
      u('t6_1', 0, '今天谈一下那天的事。', 1000)
    ], ['P01'], [], true),
    makeCase('C01-number-conflict', [
      u('t7_1', 1, '我拿了3万元。', 1000),
      u('t7_2', 1, '其实是5万。', 3000)
    ], ['C01'], [], false),
    makeCase('I05-rapid-question', [
      u('t8_1', 0, '你几点到现场？', 1000),
      u('t8_2', 0, '你和谁一起？', 4000),
      u('t8_3', 0, '你做了什么？', 9000),
      u('t8_4', 0, '你怎么去的？', 15000)
    ], ['I05'], [], false),
    makeCase('R01-silence', [
      u('t9_1', 1, '我不知道。', 1000),
      u('t9_2', 1, '记不清了。', 2000),
      u('t9_3', 1, '不记得。', 3000)
    ], ['R01'], [], false),
    makeCase('N01-nickname', [
      u('t10_1', 0, '老K那天在哪', 1000)
    ], ['N01'], [], false),
    makeCase('I06-closed-streak', [
      u('t11_1', 0, '你拿了吗？', 1000),
      u('t11_2', 0, '你去了吧？', 3000),
      u('t11_3', 0, '你认识他吧？', 5000),
      u('t11_4', 0, '你拿走了吗？', 7000),
      u('t11_5', 0, '你承认吧？', 9000)
    ], ['I06'], [], false),
    makeCase('E03-final-check-missing', [
      u('t12_1', 0, '你还有什么要说的吗？', 1000),
      u('t12_2', 0, '以上就是今天的情况。', 3000)
    ], ['E03'], [], true),
    makeCase('E01-seven-how-missing', [
      u('t13_1', 0, '今天上午在公司发生了事情。', 1000)
    ], ['E01'], [], true),
    // E01 双端统一语义：宽泛同义词（谁/时间/地点等）但不含七个字面模式词 → 仍告警
    makeCase('E01-broad-synonyms-no-literal-alert', [
      u('t20_1', 0, '谁在什么时间去了哪个地点？具体经过和原因我都记不清。', 1000)
    ], ['E01'], [], true, 'general'),
    // E01 双端统一语义：全部转写包含七个字面模式词 → 不告警
    makeCase('E01-all-seven-literal-no-alert', [
      u('t21_1', 0, '何时何地何人何事，如何为何何物，请逐一说明。', 1000)
    ], [], ['E01'], true, 'general'),
    makeCase('general-template-only-E01', [
      u('t14_1', 0, '是不是你干的，大家都说是你拿的。', 1000)
    ], ['E01'], ['I01', 'I02', 'P01', 'E03'], true, 'general'),
    makeCase('audition-template-interrogation-rules', [
      u('t15_1', 0, '是不是你干的，大家都说是你拿的。', 1000)
    ], ['I01', 'I02'], ['E01'], false, 'audition'),
    makeCase('empty-template-enables-all', [
      u('t16_1', 0, '是不是你干的，大家都说是你拿的。', 1000)
    ], ['I01', 'I02'], ['E01'], false, ''),
    makeCase('unknown-template-enables-all', [
      u('t17_1', 0, '是不是你干的，大家都说是你拿的。', 1000)
    ], ['I01', 'I02'], ['E01'], false, 'legacy_custom_template'),
    makeCase('police_regular-template-only-E01', [
      u('t18_1', 0, '是不是你干的，大家都说是你拿的。', 1000)
    ], ['E01'], ['I01', 'I02', 'P01', 'E03'], true, 'police_regular'),
    makeCase('chinese-label-query-record-interrogation-rules', [
      u('t19_1', 0, '是不是你干的，大家都说是你拿的。', 1000)
    ], ['I01', 'I02'], ['E01'], false, '询问记录')
  ];
}

export class QcSelfTest {
  static run(): boolean {
    try {
      const engine: QcEngine = qcEngine.createDetached();
      const cases: QcSelfTestCase[] = buildQcSelfTestCases();
      let passed: number = 0;
      for (const c of cases) {
        engine.setTemplate(c.template !== undefined ? c.template : 'interrogation');
        engine.reset();
        for (const item of c.utterances) {
          engine.onFinal(item);
        }
        if (c.finalize) {
          engine.evaluateFinal();
        }
        const alerts: QcAlert[] = engine.alerts();
        const ids: string[] = [];
        for (const a of alerts) {
          if (ids.indexOf(a.ruleId) < 0) {
            ids.push(a.ruleId);
          }
        }
        let ok: boolean = true;
        for (const exp of c.expectRuleIds) {
          if (ids.indexOf(exp) < 0) {
            ok = false;
          }
        }
        for (const forbid of c.forbidRuleIds) {
          if (ids.indexOf(forbid) >= 0) {
            ok = false;
          }
        }
        if (ok) {
          passed++;
          hilog.info(LOG_DOMAIN, TAG, 'SELFTEST PASS %{public}s alerts=%{public}s', c.name, ids.join(','));
        } else {
          hilog.error(LOG_DOMAIN, TAG,
            'SELFTEST FAIL %{public}s expect=%{public}s forbid=%{public}s actual=%{public}s',
            c.name, c.expectRuleIds.join(','), c.forbidRuleIds.join(','), ids.join(','));
        }
      }
      const allPass: boolean = passed === cases.length;
      hilog.info(LOG_DOMAIN, TAG, 'SELFTEST %{public}s passed=%{public}d/%{public}d rules=%{public}d',
        allPass ? 'PASS' : 'FAIL', passed, cases.length, engine.getRules().length);
      return allPass;
    } catch (e) {
      hilog.error(LOG_DOMAIN, TAG, 'SELFTEST FAIL exception=%{public}s', JSON.stringify(e));
      return false;
    }
  }
}
