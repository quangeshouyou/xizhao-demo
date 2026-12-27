// 内置质控规则兜底常量：内容与 resources/rawfile/qc_rules.json 完全一致。
// rawfile 读取失败时使用本常量，保证规则判定行为一致。
import { QcRulesConfig, QcRule } from './QcTypes';

export const DEFAULT_OFFICER_SPEAKERS: number[] = [0];

export const DEFAULT_QC_ENABLED_TEMPLATES: string[] = ['interrogation', 'audition', '询问记录', '审讯记录'];

export const DEFAULT_QC_RULES: QcRule[] = [
  {
    id: 'E01',
    name: '七何要素缺失',
    type: 'threshold',
    role: 'any',
    patterns: [
      '何时',
      '何地',
      '何人',
      '何事',
      '如何',
      '为何',
      '何物'
    ],
    threshold: 7,
    cooldownMs: 0,
    severity: 'warn',
    requiresHumanReview: true,
    suggestion: '建议围绕何时、何地、何人、何事、如何、为何、何物补充讯问要素。',
    enabledTemplates: ['*']
  },
  {
    id: 'E02',
    name: '身份核验缺失',
    type: 'threshold',
    role: 'any',
    patterns: [
      '姓名',
      '身份证',
      '户籍',
      '住址',
      '出生',
      '核对身份'
    ],
    windowMs: 120000,
    threshold: 10,
    cooldownMs: 0,
    severity: 'warn',
    requiresHumanReview: true,
    suggestion: '应在笔录开头核对姓名、身份证号、户籍住址等身份信息。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'E03',
    name: '笔录核对确认缺失',
    type: 'threshold',
    role: 'any',
    patterns: [
      '核对',
      '确认',
      '签字',
      '捺印',
      '看笔录',
      '记录无误'
    ],
    threshold: 1,
    cooldownMs: 0,
    severity: 'warn',
    requiresHumanReview: true,
    suggestion: '讯问结束时应请陈述人核对笔录并签字捺印确认。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'I01',
    name: '预设是非问句',
    type: 'regex',
    role: 'officer',
    patterns: [
      '是不是',
      '对不对',
      '对吧',
      '是吧',
      '不是吗'
    ],
    cooldownMs: 15000,
    severity: 'warn',
    requiresHumanReview: true,
    suggestion: '避免使用预设是非问句，改为开放式提问，让陈述人自主陈述。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'I02',
    name: '指供',
    type: 'keywords',
    role: 'officer',
    patterns: [
      '大家都知道',
      '大家都说',
      '肯定是你',
      '不就是你',
      '除了你没别人',
      '你自己心里清楚'
    ],
    cooldownMs: 30000,
    severity: 'critical',
    requiresHumanReview: true,
    suggestion: '避免指供式表述，应以证据和事实为依据开展讯问。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'I03',
    name: '诱供承诺',
    type: 'keywords',
    role: 'officer',
    patterns: [
      '放你出去',
      '保你没事',
      '帮你减',
      '不追究',
      '从轻处理你'
    ],
    cooldownMs: 30000,
    severity: 'critical',
    requiresHumanReview: true,
    suggestion: '不得作出任何承诺或利益交换，应严格依法告知权利义务。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'I04',
    name: '威胁',
    type: 'keywords',
    role: 'officer',
    patterns: [
      '后果自负',
      '让你好看',
      '不老实就',
      '不承认就',
      '有你受的'
    ],
    cooldownMs: 30000,
    severity: 'critical',
    requiresHumanReview: true,
    suggestion: '严禁威胁、恐吓，应保持客观文明讯问。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'I05',
    name: '连续逼问',
    type: 'window',
    role: 'officer',
    patterns: ['[？?]\\s*$', '(吗|吧|呢)\\s*[？?。!！]?\\s*$'],
    windowMs: 20000,
    threshold: 3,
    cooldownMs: 30000,
    severity: 'warn',
    requiresHumanReview: true,
    suggestion: '连续高频发问可能构成逼问，建议放慢节奏，给予陈述人充分陈述机会。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'I06',
    name: '封闭式连发',
    type: 'threshold',
    role: 'officer',
    patterns: ['(吗|吧|对吗)\\s*[？?。!！]?\\s*$'],
    threshold: 5,
    cooldownMs: 60000,
    severity: 'warn',
    requiresHumanReview: true,
    suggestion: '连续封闭式提问不利于查明事实，建议穿插开放式问题。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'R01',
    name: '沉默拒答',
    type: 'threshold',
    role: 'suspect',
    patterns: [
      '不知道',
      '记不清',
      '不记得',
      '拒绝回答',
      '沉默',
      '不想说'
    ],
    threshold: 3,
    cooldownMs: 60000,
    severity: 'warn',
    requiresHumanReview: true,
    suggestion: '陈述人连续拒答，建议进行法律政策教育，并如实记录其沉默或拒答情况。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'P01',
    name: '权利义务告知缺失',
    type: 'threshold',
    role: 'any',
    patterns: [
      '权利',
      '义务',
      '如实',
      '回避',
      '辩护',
      '法律援助'
    ],
    windowMs: 120000,
    threshold: 10,
    cooldownMs: 0,
    severity: 'critical',
    requiresHumanReview: true,
    suggestion: '应在讯问开始时告知陈述人权利义务并记录在案。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'P03',
    name: '未告知同步录音录像',
    type: 'threshold',
    role: 'any',
    patterns: ['同步录音录像', '录音录像', '全程录音'],
    windowMs: 180000,
    threshold: 15,
    cooldownMs: 0,
    severity: 'warn',
    requiresHumanReview: true,
    suggestion: '应在讯问开始时告知同步录音录像情况。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'C01',
    name: '同说话人数值矛盾',
    type: 'regex',
    role: 'any',
    patterns: ['(\\d+(?:\\.\\d+)?|[零一二两三四五六七八九十百千万亿]+)\\s*(万元|万块|万|千元|百元|元|块钱|块|个月|年|月|天|日|小时|分钟|秒|周|岁|次|回|遍|趟|公斤|千克|斤|克|吨|人|名|位|个|件|条|支|公里|米|瓶|包)'],
    cooldownMs: 0,
    severity: 'critical',
    requiresHumanReview: true,
    suggestion: '同一陈述人对同一事项的数值陈述前后矛盾，请人工核对原始陈述与证据。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  },
  {
    id: 'N01',
    name: '昵称代号',
    type: 'regex',
    role: 'any',
    patterns: ['(?:绰号|代号|外号|花名|网名|昵称)[是为叫：:\\s]*[\\u4e00-\\u9fa5A-Za-z0-9]{1,8}', '(?:老|阿|小)[A-Za-z]', '(?:老|阿|小)[张王李赵刘陈杨黄周吴徐孙胡朱高林何郭马罗梁宋郑谢韩唐冯于董萧程曹袁邓许傅沈曾彭吕苏卢蒋蔡贾丁魏薛叶阎余潘杜戴夏钟汪田任姜范方石姚谭廖邹熊金陆郝孔白崔康毛邱秦江史顾侯邵孟龙段雷钱汤尹黎易常武乔贺赖龚文]'],
    cooldownMs: 30000,
    severity: 'info',
    requiresHumanReview: false,
    suggestion: '出现昵称/代号，建议核实其对应的真实身份信息。',
    enabledTemplates: ['interrogation', 'audition', '询问记录', '审讯记录']
  }
];

export const DEFAULT_QC_RULES_CONFIG: QcRulesConfig = {
  version: '1.0',
  officerSpeakers: DEFAULT_OFFICER_SPEAKERS,
  enabledTemplates: DEFAULT_QC_ENABLED_TEMPLATES,
  rules: DEFAULT_QC_RULES
};
