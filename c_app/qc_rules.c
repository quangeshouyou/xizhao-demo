/* qc_rules.c - 审讯/会议实时质控：确定性规则引擎
 *
 * 实现要点：
 *   - 规则表 <exe>/data/qc_rules.json（不存在时写出内嵌默认规则），cJSON 解析；
 *   - 所有中文文本匹配基于 UTF-8 字节子串（合法 UTF-8 无跨字误匹配），
 *     昵称规则支持轻量通配占位符 [X]（匹配单个汉字），不依赖 PCRE；
 *   - 每次 QcRunMeeting 幂等：删除该会议 source='deterministic' 旧告警后重跑。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "qc_rules.h"
#include "db.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

/* ================================================================== */
/* 内嵌默认规则表（与 data/qc_rules.json 内容一致）                     */
/* ================================================================== */

#if 0 /* 旧桌面规则表（已由与鸿蒙对齐的新内嵌规则取代） */
static const char* QC_DEFAULT_RULES_JSON_OLD =
"{\n"
"  \"version\": 1,\n"
"  \"officerSpeakers\": [0],\n"
"  \"rules\": [\n"
"    {\"id\":\"P01\",\"name\":\"权利义务告知缺失\",\"type\":\"window\",\"role\":\"officer\","
"\"patterns\":[\"权利\",\"义务\",\"如实\",\"回避\",\"辩护\",\"法律援助\"],"
"\"windowMs\":120000,\"threshold\":10,\"cooldownMs\":0,\"severity\":\"critical\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"讯问开始时应当告知犯罪嫌疑人权利义务、如实供述、回避权及委托辩护、申请法律援助的权利。\","
"\"event\":\"rights_notice_missing\"},\n"

"    {\"id\":\"P02\",\"name\":\"未体现双人讯问\",\"type\":\"window\",\"role\":\"officer\","
"\"patterns\":[\"两名\",\"双人\",\"记录人\",\"在场\"],"
"\"windowMs\":180000,\"threshold\":1,\"cooldownMs\":0,\"severity\":\"warn\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"讯问应当由不少于二名侦查人员进行，并在笔录中体现记录人、在场人员。\","
"\"event\":\"single_interrogator\"},\n"

"    {\"id\":\"P03\",\"name\":\"未告知同步录音录像\",\"type\":\"window\",\"role\":\"any\","
"\"patterns\":[\"同步录音录像\",\"录音录像\",\"全程录音\"],"
"\"windowMs\":0,\"threshold\":15,\"cooldownMs\":0,\"severity\":\"warn\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"讯问开始时应当告知对讯问过程进行同步录音录像。\","
"\"event\":\"recording_notice_missing\"},\n"

"    {\"id\":\"P05\",\"name\":\"讯问时长或时段异常\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[],\"windowMs\":0,\"threshold\":4,\"cooldownMs\":0,\"severity\":\"info\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"传唤、拘传讯问持续时间不得超过规定（一般不超过12小时，案情重大复杂不超过24小时，连续讯问超过4小时应休息），并应避免在00:00-06:00时段开始讯问。\","
"\"event\":\"long_or_midnight_interrogation\"},\n"

"    {\"id\":\"D01\",\"name\":\"关联案件期限临近\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[],\"windowMs\":7200000,\"threshold\":1,\"cooldownMs\":0,\"severity\":\"warn\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"关联案件存在2小时内到期（或已超期）的未结法定期限，请及时处置。\","
"\"event\":\"deadline_near\"},\n"

"    {\"id\":\"E01\",\"name\":\"七何要素覆盖不足\",\"type\":\"keywords\",\"role\":\"any\","
"\"patterns\":[],\"windowMs\":0,\"threshold\":0,\"cooldownMs\":0,\"severity\":\"info\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"笔录要素应覆盖时间、地点、人物、经过、结果、动机等关键要素。\","
"\"event\":\"seven_w_missing\","
"\"families\":["
"{\"name\":\"时间\",\"patterns\":[\"年\",\"月\",\"日\",\"点\",\"昨天\",\"今天\",\"前天\",\"凌晨\",\"上午\",\"下午\",\"晚上\",\"昨晚\",\"当晚\",\"当时\",\"那天\",\"时间\",\"几点\"]},"
"{\"name\":\"地点\",\"patterns\":[\"地点\",\"地址\",\"住址\",\"小区\",\"路\",\"街\",\"村\",\"镇\",\"县\",\"市\",\"省\",\"现场\",\"房间\",\"门口\",\"宾馆\",\"酒店\",\"网吧\",\"公司\",\"单位\",\"学校\",\"医院\",\"店\",\"楼\",\"地方\",\"家里\",\"家中\"]},"
"{\"name\":\"人物\",\"patterns\":[\"我\",\"他\",\"她\",\"认识\",\"朋友\",\"同事\",\"老板\",\"老婆\",\"丈夫\",\"妻子\",\"父亲\",\"母亲\",\"哥\",\"姐\",\"弟\",\"妹\",\"叫\",\"姓名\",\"名字\"]},"
"{\"name\":\"经过\",\"patterns\":[\"然后\",\"后来\",\"接着\",\"于是\",\"经过\",\"过程\",\"发生\",\"开始\",\"一起\",\"带着\",\"跟着\",\"开车\",\"离开\",\"前往\",\"来到\",\"拿了\",\"去了\"]},"
"{\"name\":\"结果\",\"patterns\":[\"结果\",\"最后\",\"导致\",\"造成\",\"死亡\",\"受伤\",\"抢走\",\"拿走\",\"损失\",\"花了\",\"卖\",\"还了\",\"丢了\",\"剩下\",\"发现\",\"抓获\"]},"
"{\"name\":\"动机\",\"patterns\":[\"为什么\",\"动机\",\"原因\",\"因为\",\"为了\",\"报复\",\"还债\",\"缺钱\",\"生气\",\"泄愤\",\"打算\",\"准备\",\"目的\",\"想\"]}"
"]},\n"

"    {\"id\":\"E02\",\"name\":\"身份核验缺失\",\"type\":\"window\",\"role\":\"any\","
"\"patterns\":[\"姓名\",\"身份证\",\"户籍\",\"住址\",\"出生\",\"核对身份\"],"
"\"windowMs\":0,\"threshold\":10,\"cooldownMs\":0,\"severity\":\"warn\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"讯问前或笔录开头应核对并记录被讯问人姓名、身份证、户籍、住址、出生等身份信息。\","
"\"event\":\"identity_check_missing\"},\n"

"    {\"id\":\"E03\",\"name\":\"笔录核对确认缺失\",\"type\":\"window\",\"role\":\"any\","
"\"patterns\":[\"核对\",\"确认\",\"签字\",\"捺印\",\"看笔录\",\"记录无误\"],"
"\"windowMs\":0,\"threshold\":10,\"cooldownMs\":0,\"severity\":\"warn\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"讯问结束时应向被讯问人宣读或出示笔录，核对确认并签名、捺印。\","
"\"event\":\"record_confirmation_missing\"},\n"

"    {\"id\":\"C01\",\"name\":\"同被讯问人数值矛盾\",\"type\":\"threshold\",\"role\":\"suspect\","
"\"patterns\":[],\"windowMs\":0,\"threshold\":1,\"cooldownMs\":0,\"severity\":\"warn\","
"\"requiresHumanReview\":true,"
"\"suggestion\":\"同一被讯问人对同一类数值（金额、次数、数量等）陈述不一致，需人工复核并结合其他证据判断。\","
"\"event\":\"numeric_contradiction\"},\n"

"    {\"id\":\"C02\",\"name\":\"陈述时间矛盾\",\"type\":\"threshold\",\"role\":\"suspect\","
"\"patterns\":[],\"windowMs\":0,\"threshold\":1,\"cooldownMs\":0,\"severity\":\"warn\","
"\"requiresHumanReview\":true,"
"\"suggestion\":\"同一被讯问人对日期、时刻、时段的陈述前后不一致，需人工复核。\","
"\"event\":\"time_contradiction\"},\n"

"    {\"id\":\"I01\",\"name\":\"预设是非问句\",\"type\":\"keywords\",\"role\":\"officer\","
"\"patterns\":[\"是不是\",\"对不对\",\"对吧\",\"是吧\",\"不是吗\"],"
"\"windowMs\":0,\"threshold\":0,\"cooldownMs\":30000,\"severity\":\"warn\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"讯问提问应保持中立，避免使用“是不是/对不对/对吧/是吧”等预设性是非问句。\","
"\"event\":\"leading_yes_no_question\"},\n"

"    {\"id\":\"I02\",\"name\":\"指供\",\"type\":\"keywords\",\"role\":\"officer\","
"\"patterns\":[\"大家都知道\",\"肯定是你\",\"不就是你\",\"除了你没别人\",\"你自己心里清楚\"],"
"\"windowMs\":0,\"threshold\":0,\"cooldownMs\":0,\"severity\":\"critical\","
"\"requiresHumanReview\":true,"
"\"suggestion\":\"禁止指供；讯问用语不得包含“肯定是你”等结论性指向表述。\","
"\"event\":\"illegal_pointing\"},\n"

"    {\"id\":\"I03\",\"name\":\"诱供承诺\",\"type\":\"keywords\",\"role\":\"officer\","
"\"patterns\":[\"放你出去\",\"保你没事\",\"帮你减\",\"不追究\",\"从轻处理你\",\"从轻处理\",\"不追究你\"],"
"\"windowMs\":0,\"threshold\":0,\"cooldownMs\":0,\"severity\":\"critical\","
"\"requiresHumanReview\":true,"
"\"suggestion\":\"禁止以释放、从轻、不追究等承诺换取供述。\","
"\"event\":\"illegal_promise\"},\n"

"    {\"id\":\"I04\",\"name\":\"威胁讯问\",\"type\":\"keywords\",\"role\":\"officer\","
"\"patterns\":[\"后果自负\",\"让你好看\",\"不老实就\",\"不承认就\",\"有你受的\",\"有你好受的\",\"收拾你\"],"
"\"windowMs\":0,\"threshold\":0,\"cooldownMs\":0,\"severity\":\"critical\","
"\"requiresHumanReview\":true,"
"\"suggestion\":\"禁止以威胁、恐吓方式讯问。\","
"\"event\":\"illegal_threat\"},\n"

"    {\"id\":\"I05\",\"name\":\"连续逼问\",\"type\":\"window\",\"role\":\"officer\","
"\"patterns\":[],\"windowMs\":20000,\"threshold\":3,\"cooldownMs\":20000,\"severity\":\"warn\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"20秒内连续发问3次以上可能构成连续逼问，应注意讯问节奏并保障被讯问人陈述权。\","
"\"event\":\"rapid_questioning\"},\n"

"    {\"id\":\"I06\",\"name\":\"封闭式问句连发\",\"type\":\"keywords\",\"role\":\"officer\","
"\"patterns\":[\"怎么\",\"为什么\",\"什么\",\"如何\"],"
"\"windowMs\":0,\"threshold\":5,\"cooldownMs\":0,\"severity\":\"info\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"连续使用封闭式问句（以吗/吧/对吗结尾）且缺少开放式提问，建议穿插“为什么/如何”等开放问题。\","
"\"event\":\"closed_question_streak\"},\n"

"    {\"id\":\"R01\",\"name\":\"沉默或拒答\",\"type\":\"keywords\",\"role\":\"suspect\","
"\"patterns\":[\"不知道\",\"记不清\",\"不记得\",\"拒绝回答\",\"沉默\",\"不想说\"],"
"\"windowMs\":0,\"threshold\":3,\"cooldownMs\":0,\"severity\":\"warn\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"被讯问人连续3次以上拒答或称不记得，应如实记录并调整讯问策略或核实原因。\","
"\"event\":\"silence_or_refusal\"},\n"

"    {\"id\":\"N01\",\"name\":\"昵称或代号\",\"type\":\"regex\",\"role\":\"any\","
"\"patterns\":[\"老[X]\",\"阿[X]\",\"[X]哥\",\"[X]姐\",\"外号\",\"绰号\"],"
"\"windowMs\":0,\"threshold\":0,\"cooldownMs\":0,\"severity\":\"info\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"出现昵称、代号，建议首次出现时核实其真实身份并记录对应关系。\","
"\"event\":\"nickname_alias\"},\n"

"    {\"id\":\"A01\",\"name\":\"录音转写质量异常\",\"type\":\"keywords\",\"role\":\"any\","
"\"patterns\":[],\"windowMs\":0,\"threshold\":3,\"cooldownMs\":0,\"severity\":\"info\","
"\"requiresHumanReview\":false,"
"\"suggestion\":\"存在空转写或高度重复文本，请核查录音质量或转写服务。\","
"\"event\":\"transcript_quality_issue\"}\n"
"  ]\n"
"}\n";
#endif

/* ================================================================== */
/* 内嵌默认规则表（与 data/qc_rules.json 内容语义一致；与鸿蒙端对齐）  */
/* ================================================================== */

static const char QC_DEFAULT_RULES_JSON[] =
"{\n"
"  \"version\": \"1.0\",\n"
"  \"officerSpeakers\": [0],\n"
"  \"enabledTemplates\": [\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"],\n"
"  \"rules\": [\n"

"    {\"id\":\"E01\",\"name\":\"七何要素缺失\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[\"何时\",\"何地\",\"何人\",\"何事\",\"如何\",\"为何\",\"何物\"],"
"\"threshold\":7,\"cooldownMs\":0,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"建议围绕何时、何地、何人、何事、如何、为何、何物补充讯问要素。\","
"\"event\":\"seven_w_missing\",\"enabledTemplates\":[\"*\"]},\n"

"    {\"id\":\"E02\",\"name\":\"身份核验缺失\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[\"姓名\",\"身份证\",\"户籍\",\"住址\",\"出生\",\"核对身份\"],"
"\"windowMs\":120000,\"threshold\":10,\"cooldownMs\":0,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"应在笔录开头核对姓名、身份证号、户籍住址等身份信息。\","
"\"event\":\"identity_check_missing\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"E03\",\"name\":\"笔录核对确认缺失\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[\"核对\",\"确认\",\"签字\",\"捺印\",\"看笔录\",\"记录无误\"],"
"\"threshold\":1,\"cooldownMs\":0,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"讯问结束时应请陈述人核对笔录并签字捺印确认。\","
"\"event\":\"record_confirmation_missing\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"I01\",\"name\":\"预设是非问句\",\"type\":\"regex\",\"role\":\"officer\","
"\"patterns\":[\"是不是\",\"对不对\",\"对吧\",\"是吧\",\"不是吗\"],"
"\"cooldownMs\":15000,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"避免使用预设是非问句，改为开放式提问，让陈述人自主陈述。\","
"\"event\":\"leading_yes_no_question\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"I02\",\"name\":\"指供\",\"type\":\"keywords\",\"role\":\"officer\","
"\"patterns\":[\"大家都知道\",\"大家都说\",\"肯定是你\",\"不就是你\",\"除了你没别人\",\"你自己心里清楚\"],"
"\"cooldownMs\":30000,\"severity\":\"critical\",\"requiresHumanReview\":true,"
"\"suggestion\":\"避免指供式表述，应以证据和事实为依据开展讯问。\","
"\"event\":\"illegal_pointing\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"I03\",\"name\":\"诱供承诺\",\"type\":\"keywords\",\"role\":\"officer\","
"\"patterns\":[\"放你出去\",\"保你没事\",\"帮你减\",\"不追究\",\"从轻处理你\"],"
"\"cooldownMs\":30000,\"severity\":\"critical\",\"requiresHumanReview\":true,"
"\"suggestion\":\"不得作出任何承诺或利益交换，应严格依法告知权利义务。\","
"\"event\":\"illegal_promise\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"I04\",\"name\":\"威胁\",\"type\":\"keywords\",\"role\":\"officer\","
"\"patterns\":[\"后果自负\",\"让你好看\",\"不老实就\",\"不承认就\",\"有你受的\"],"
"\"cooldownMs\":30000,\"severity\":\"critical\",\"requiresHumanReview\":true,"
"\"suggestion\":\"严禁威胁、恐吓，应保持客观文明讯问。\","
"\"event\":\"illegal_threat\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"I05\",\"name\":\"连续逼问\",\"type\":\"window\",\"role\":\"officer\","
"\"patterns\":[\"[？?]\\\\s*$\",\"(吗|吧|呢)\\\\s*[？?。!！]?\\\\s*$\"],"
"\"windowMs\":20000,\"threshold\":3,\"cooldownMs\":30000,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"连续高频发问可能构成逼问，建议放慢节奏，给予陈述人充分陈述机会。\","
"\"event\":\"rapid_questioning\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"I06\",\"name\":\"封闭式连发\",\"type\":\"threshold\",\"role\":\"officer\","
"\"patterns\":[\"(吗|吧|对吗)\\\\s*[？?。!！]?\\\\s*$\"],"
"\"threshold\":5,\"cooldownMs\":60000,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"连续封闭式提问不利于查明事实，建议穿插开放式问题。\","
"\"event\":\"closed_question_streak\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"R01\",\"name\":\"沉默拒答\",\"type\":\"threshold\",\"role\":\"suspect\","
"\"patterns\":[\"不知道\",\"记不清\",\"不记得\",\"拒绝回答\",\"沉默\",\"不想说\"],"
"\"threshold\":3,\"cooldownMs\":60000,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"陈述人连续拒答，建议进行法律政策教育，并如实记录其沉默或拒答情况。\","
"\"event\":\"silence_or_refusal\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"P01\",\"name\":\"权利义务告知缺失\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[\"权利\",\"义务\",\"如实\",\"回避\",\"辩护\",\"法律援助\"],"
"\"windowMs\":120000,\"threshold\":10,\"cooldownMs\":0,\"severity\":\"critical\",\"requiresHumanReview\":true,"
"\"suggestion\":\"应在讯问开始时告知陈述人权利义务并记录在案。\","
"\"event\":\"rights_notice_missing\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"P03\",\"name\":\"未告知同步录音录像\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[\"同步录音录像\",\"录音录像\",\"全程录音\"],"
"\"windowMs\":180000,\"threshold\":15,\"cooldownMs\":0,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"应在讯问开始时告知同步录音录像情况。\","
"\"event\":\"recording_notice_missing\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"C01\",\"name\":\"同说话人数值矛盾\",\"type\":\"regex\",\"role\":\"any\","
"\"patterns\":[\"(\\\\d+(?:\\\\.\\\\d+)?|[零一二两三四五六七八九十百千万亿]+)\\\\s*(万元|万块|万|千元|百元|元|块钱|块|个月|年|月|天|日|小时|分钟|秒|周|岁|次|回|遍|趟|公斤|千克|斤|克|吨|人|名|位|个|件|条|支|公里|米|瓶|包)\"],"
"\"cooldownMs\":0,\"severity\":\"critical\",\"requiresHumanReview\":true,"
"\"suggestion\":\"同一陈述人对同一事项的数值陈述前后矛盾，请人工核对原始陈述与证据。\","
"\"event\":\"numeric_contradiction\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"N01\",\"name\":\"昵称代号\",\"type\":\"regex\",\"role\":\"any\","
"\"patterns\":[\"(?:绰号|代号|外号|花名|网名|昵称)[是为叫：:\\\\s]*[\\\\u4e00-\\\\u9fa5A-Za-z0-9]{1,8}\","
"\"(?:老|阿|小)[A-Za-z]\","
"\"(?:老|阿|小)[张王李赵刘陈杨黄周吴徐孙胡朱高林何郭马罗梁宋郑谢韩唐冯于董萧程曹袁邓许傅沈曾彭吕苏卢蒋蔡贾丁魏薛叶阎余潘杜戴夏钟汪田任姜范方石姚谭廖邹熊金陆郝孔白崔康毛邱秦江史顾侯邵孟龙段雷钱汤尹黎易常武乔贺赖龚文]\"],"
"\"cooldownMs\":30000,\"severity\":\"info\",\"requiresHumanReview\":false,"
"\"suggestion\":\"出现昵称/代号，建议核实其对应的真实身份信息。\","
"\"event\":\"nickname_alias\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"P02\",\"name\":\"未体现双人讯问\",\"type\":\"window\",\"role\":\"officer\","
"\"patterns\":[\"两名\",\"双人\",\"记录人\",\"在场\"],"
"\"windowMs\":180000,\"threshold\":1,\"cooldownMs\":0,\"severity\":\"warn\",\"requiresHumanReview\":false,"
"\"suggestion\":\"讯问应当由不少于二名侦查人员进行，并在笔录中体现记录人、在场人员。\","
"\"event\":\"single_interrogator\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"P05\",\"name\":\"讯问时长或时段异常\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[],\"windowMs\":0,\"threshold\":4,\"cooldownMs\":0,\"severity\":\"info\",\"requiresHumanReview\":false,"
"\"suggestion\":\"传唤、拘传讯问持续时间不得超过规定（一般不超过12小时，案情重大复杂不超过24小时，连续讯问超过4小时应休息），并应避免在00:00-06:00时段开始讯问。\","
"\"event\":\"long_or_midnight_interrogation\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"D01\",\"name\":\"关联案件期限临近\",\"type\":\"threshold\",\"role\":\"any\","
"\"patterns\":[],\"windowMs\":7200000,\"threshold\":1,\"cooldownMs\":0,\"severity\":\"warn\",\"requiresHumanReview\":false,"
"\"suggestion\":\"关联案件存在2小时内到期（或已超期）的未结法定期限，请及时处置。\","
"\"event\":\"deadline_near\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"C02\",\"name\":\"陈述时间矛盾\",\"type\":\"threshold\",\"role\":\"suspect\","
"\"patterns\":[],\"windowMs\":0,\"threshold\":1,\"cooldownMs\":0,\"severity\":\"warn\",\"requiresHumanReview\":true,"
"\"suggestion\":\"同一被讯问人对日期、时刻、时段的陈述前后不一致，需人工复核。\","
"\"event\":\"time_contradiction\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]},\n"

"    {\"id\":\"A01\",\"name\":\"录音转写质量异常\",\"type\":\"keywords\",\"role\":\"any\","
"\"patterns\":[],\"windowMs\":0,\"threshold\":3,\"cooldownMs\":0,\"severity\":\"info\",\"requiresHumanReview\":false,"
"\"suggestion\":\"存在空转写或高度重复文本，请核查录音质量或转写服务。\","
"\"event\":\"transcript_quality_issue\","
"\"enabledTemplates\":[\"interrogation\",\"audition\",\"询问记录\",\"审讯记录\"]}\n"
"  ]\n"
"}\n";

/* ================================================================== */
/* 配置结构                                                            */
/* ================================================================== */

#define QC_MAX_RULES      40
#define QC_MAX_PAT        16
#define QC_PAT_CAP        256
#define QC_MAX_SPK        8
#define QC_MAX_FAM        8
#define QC_MAX_FAMPAT     24
#define QC_FAMPAT_CAP     64
#define QC_MAX_TPL        8
#define QC_TPL_CAP        64

typedef struct {
    char id[24];
    char name[160];
    char type[24];
    char role[16];
    char patterns[QC_MAX_PAT][QC_PAT_CAP];
    int  npat;
    int  window_ms;
    int  threshold;
    int  cooldown_ms;
    char severity[16];
    int  requires_review;
    char suggestion[512];
    char event_tag[128];
    char enabled_tpls[QC_MAX_TPL][QC_TPL_CAP];
    int  n_tpls;
} QcRule;

typedef struct {
    char name[24];
    char patterns[QC_MAX_FAMPAT][QC_FAMPAT_CAP];
    int  npat;
} QcFamily;

static QcFamily g_fams[QC_MAX_FAM];
static int g_nfam = 0;

typedef struct {
    QcRule rules[QC_MAX_RULES];
    int nrules;
    int officer_speakers[QC_MAX_SPK];
    int n_officers;
    int roles_configured;
    char default_tpls[QC_MAX_TPL][QC_TPL_CAP];
    int n_default_tpls;
    int loaded;
} QcConfig;

static const char* QcJStr(cJSON* o, const char* k) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}
static int QcJInt(cJSON* o, const char* k, int def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return def;
    if (cJSON_IsNumber(v)) return (int)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    return def;
}
static int QcJBool(cJSON* o, const char* k, int def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0 ? 1 : 0;
    return def;
}
static void QcCopyUtf8(char* dst, int cap, const char* src, int max_bytes) {
    int n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    n = (int)strlen(src);
    if (n > max_bytes) {
        n = max_bytes;
        while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    }
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}

/* ================================================================== */
/* 模板族归一与规则启用判定（与鸿蒙 QcTypes.qcRuleEnabled 一致）       */
/* ================================================================== */

static void QcLowerTrim(const char* s, char* out, int cap) {
    int n = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!s) return;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    while (*s && n < cap - 1) {
        unsigned char c = (unsigned char)*s++;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        out[n++] = (char)c;
    }
    out[n] = 0;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t' || out[n - 1] == '\r' || out[n - 1] == '\n')) {
        out[--n] = 0;
    }
}

static int QcIsInterrogationFamily(const char* norm) {
    if (!norm || !norm[0]) return 0;
    return !strcmp(norm, "interrogation") || !strcmp(norm, "audition") ||
           !strcmp(norm, "讯问") || !strcmp(norm, "审讯") ||
           !strcmp(norm, "审讯记录") || !strcmp(norm, "询问记录") ||
           !strcmp(norm, "询问") || !strcmp(norm, "讯问记录") ||
           !strcmp(norm, "interview");
}

static int QcIsGeneralFamily(const char* norm) {
    if (!norm || !norm[0]) return 0;
    return !strcmp(norm, "general") || !strcmp(norm, "meeting") ||
           !strcmp(norm, "通用") || !strcmp(norm, "会议") ||
           !strcmp(norm, "普通");
}

static int QcTemplateEquals(const char* a, const char* b) {
    char na[QC_TPL_CAP], nb[QC_TPL_CAP];
    QcLowerTrim(a, na, (int)sizeof(na));
    QcLowerTrim(b, nb, (int)sizeof(nb));
    if (!na[0] || !nb[0]) return 0;
    if (!strcmp(na, nb)) return 1;
    if (QcIsInterrogationFamily(na) && QcIsInterrogationFamily(nb)) return 1;
    if (QcIsGeneralFamily(na) && QcIsGeneralFamily(nb)) return 1;
    return 0;
}

/* 规则在给定模板下是否启用：template 为空/"*"/"all" 时全部启用（兼容） */
static int QcRuleEnabled(QcRule* r, const char* template, QcConfig* cfg) {
    char t[QC_TPL_CAP];
    QcLowerTrim(template ? template : "", t, (int)sizeof(t));
    if (!t[0] || !strcmp(t, "*") || !strcmp(t, "all")) return 1;
    const char* items[QC_MAX_TPL];
    int nitems = 0;
    if (r && r->n_tpls > 0) {
        for (int i = 0; i < r->n_tpls && nitems < QC_MAX_TPL; i++) items[nitems++] = r->enabled_tpls[i];
    } else if (cfg && cfg->n_default_tpls > 0) {
        for (int i = 0; i < cfg->n_default_tpls && nitems < QC_MAX_TPL; i++) items[nitems++] = cfg->default_tpls[i];
    } else {
        items[nitems++] = "interrogation";
        items[nitems++] = "audition";
        items[nitems++] = "询问记录";
        items[nitems++] = "审讯记录";
    }
    for (int i = 0; i < nitems; i++) {
        char it[QC_TPL_CAP];
        QcLowerTrim(items[i], it, (int)sizeof(it));
        if (!it[0]) continue;
        if (!strcmp(it, "*") || !strcmp(it, "all")) return 1;
        if (QcTemplateEquals(items[i], template ? template : "")) return 1;
    }
    return 0;
}

const char* QcTemplateModeForKind(const char* kind) {
    char norm[128];
    QcLowerTrim(kind ? kind : "", norm, (int)sizeof(norm));
    if (!norm[0]) return "interrogation_default";
    if (QcIsInterrogationFamily(norm) ||
        strstr(norm, "审讯") || strstr(norm, "讯问") || strstr(norm, "询问")) return "interrogation";
    if (QcIsGeneralFamily(norm) ||
        !strcmp(norm, "police_regular") || !strcmp(norm, "case_analysis") ||
        strstr(norm, "例会") || strstr(norm, "案情")) return "general";
    return "general";
}

/* ================================================================== */
/* UTF-8 工具                                                          */
/* ================================================================== */

static int U8Len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}
static unsigned U8Decode(const char* s, int* len) {
    unsigned char c = (unsigned char)s[0];
    unsigned cp = c;
    int n = 1;
    if ((c & 0xE0) == 0xC0 && s[1]) {
        cp = ((unsigned)(c & 0x1F) << 6) | ((unsigned char)s[1] & 0x3F);
        n = 2;
    } else if ((c & 0xF0) == 0xE0 && s[1] && s[2]) {
        cp = ((unsigned)(c & 0x0F) << 12) | (((unsigned char)s[1] & 0x3F) << 6) | ((unsigned char)s[2] & 0x3F);
        n = 3;
    } else if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        cp = ((unsigned)(c & 0x07) << 18) | (((unsigned char)s[1] & 0x3F) << 12) |
             (((unsigned char)s[2] & 0x3F) << 6) | ((unsigned char)s[3] & 0x3F);
        n = 4;
    }
    if (len) *len = n;
    return cp;
}
static int U8Count(const char* s) {
    int n = 0;
    while (s && *s) { int l = U8Len((unsigned char)*s); s += l; n++; }
    return n;
}
static int U8CountBytes(const char* s, size_t bytes) {
    int n = 0;
    size_t i = 0;
    while (s && i < bytes && s[i]) { i += (size_t)U8Len((unsigned char)s[i]); n++; }
    return n;
}

/* 子串命中（UTF-8 字节序列匹配即字符序列匹配） */
static int QcHas(const char* text, const char* pat) {
    return text && pat && pat[0] && strstr(text, pat) != NULL;
}

/* 在规则配置 patterns 中找命中（配置为空时回退内置默认） */
static const char* QcMatchAny(QcRule* r, const char* text,
                              const char* const* def, int ndef, char* out, int outcap) {
    if (!text) return NULL;
    if (r && r->npat > 0) {
        for (int i = 0; i < r->npat; i++) {
            if (r->patterns[i][0] && strstr(text, r->patterns[i])) {
                if (out && outcap > 0) QcCopyUtf8(out, outcap, r->patterns[i], r->patterns[i][0] ? (int)strlen(r->patterns[i]) : 0);
                return r->patterns[i];
            }
        }
        return NULL;
    }
    for (int i = 0; i < ndef; i++) {
        if (def[i] && def[i][0] && strstr(text, def[i])) {
            if (out && outcap > 0) _snprintf(out, (size_t)outcap, "%s", def[i]);
            return def[i];
        }
    }
    return NULL;
}

/* 含糊/不确定性词邻近判定（“大概/左右”等 -> 忽略该数值/时间抽取） */
static const char* const QC_VAGUE[] = {"大概", "大约", "左右", "差不多", "可能", "也许", "好像", "估计", "似乎", "或许", NULL};

static int QcVagueNear(const char* text, size_t mstart, size_t mend) {
    if (!text) return 0;
    int s_cp = U8CountBytes(text, mstart);
    int e_cp = U8CountBytes(text, mend);
    for (int vi = 0; QC_VAGUE[vi]; vi++) {
        const char* v = QC_VAGUE[vi];
        size_t vl = strlen(v);
        const char* p = text;
        while ((p = strstr(p, v)) != NULL) {
            size_t off = (size_t)(p - text);
            int vcp = U8CountBytes(text, off);
            int vlen_cp = U8Count(v);
            int vend = vcp + vlen_cp;
            if (vend >= s_cp - 6 && vcp <= e_cp + 3) return 1;
            p += vl;
        }
    }
    return 0;
}

/* ================================================================== */
/* 规则表加载 / 写出                                                   */
/* ================================================================== */

static void QcBuildRulesWPath(wchar_t* out, int cap) {
    if (g_dataDir[0]) {
        _snwprintf(out, (size_t)cap, L"%s\\qc_rules.json", g_dataDir);
    } else {
        _snwprintf(out, (size_t)cap, L"data\\qc_rules.json");
    }
    out[cap - 1] = 0;
}

const char* QcRulesPath(void) {
    static char path[1024];
    wchar_t wp[MAX_PATH + 64];
    QcBuildRulesWPath(wp, (int)(sizeof(wp) / sizeof(wp[0])));
    char* u = W2U8_Alloc(wp);
    if (u) {
        _snprintf(path, sizeof(path), "%s", u);
        free(u);
    } else {
        _snprintf(path, sizeof(path), "data/qc_rules.json");
    }
    path[sizeof(path) - 1] = 0;
    return path;
}

static char* QcReadFileText(const wchar_t* wpath) {
    FILE* f = _wfopen(wpath, L"rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    buf[rd] = 0;
    fclose(f);
    return buf;
}

static void QcWriteDefaultRulesFile(const wchar_t* wpath) {
    FILE* f = _wfopen(wpath, L"wb");
    if (!f) return;
    fwrite(QC_DEFAULT_RULES_JSON, 1, strlen(QC_DEFAULT_RULES_JSON), f);
    fclose(f);
}

static void QcParseFamilies(QcRule* r, cJSON* rule_obj) {
    cJSON* fams = cJSON_GetObjectItemCaseSensitive(rule_obj, "families");
    if (!fams || !cJSON_IsArray(fams)) return;
    cJSON* fam = NULL;
    cJSON_ArrayForEach(fam, fams) {
        if (g_nfam >= QC_MAX_FAM) break;
        if (!cJSON_IsObject(fam)) continue;
        QcFamily* F = &g_fams[g_nfam];
        memset(F, 0, sizeof(*F));
        QcCopyUtf8(F->name, sizeof(F->name), QcJStr(fam, "name"), 32);
        cJSON* pats = cJSON_GetObjectItemCaseSensitive(fam, "patterns");
        if (pats && cJSON_IsArray(pats)) {
            cJSON* pi = NULL;
            cJSON_ArrayForEach(pi, pats) {
                if (F->npat >= QC_MAX_FAMPAT) break;
                if (!cJSON_IsString(pi) || !pi->valuestring || !pi->valuestring[0]) continue;
                QcCopyUtf8(F->patterns[F->npat], QC_FAMPAT_CAP, pi->valuestring, QC_FAMPAT_CAP - 1);
                F->npat++;
            }
        }
        if (F->name[0]) g_nfam++;
    }
    (void)r;
}

static int QcParseConfigJson(const char* text, QcConfig* cfg) {
    if (!text || !cfg) return 0;
    cJSON* root = cJSON_Parse(text);
    if (!root || !cJSON_IsObject(root)) { if (root) cJSON_Delete(root); return 0; }
    memset(cfg, 0, sizeof(*cfg));
    g_nfam = 0;
    /* 角色配置：officerSpeakers 缺失或为空 => 默认 [0]（与鸿蒙 DEFAULT_OFFICER_SPEAKERS 一致） */
    cJSON* sp = cJSON_GetObjectItemCaseSensitive(root, "officerSpeakers");
    if (sp && cJSON_IsArray(sp)) {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, sp) {
            if (cfg->n_officers >= QC_MAX_SPK) break;
            if (cJSON_IsNumber(it)) cfg->officer_speakers[cfg->n_officers++] = (int)it->valuedouble;
            else if (cJSON_IsString(it) && it->valuestring) cfg->officer_speakers[cfg->n_officers++] = atoi(it->valuestring);
        }
    } else if (sp && cJSON_IsNumber(sp)) {
        cfg->officer_speakers[cfg->n_officers++] = (int)sp->valuedouble;
    }
    if (cfg->n_officers == 0) cfg->officer_speakers[cfg->n_officers++] = 0;
    cfg->roles_configured = cfg->n_officers > 0 ? 1 : 0;

    /* 顶层 enabledTemplates（缺省回退默认审讯/询问记录模板集合） */
    {
        cJSON* et = cJSON_GetObjectItemCaseSensitive(root, "enabledTemplates");
        if (et && cJSON_IsArray(et)) {
            cJSON* it = NULL;
            cJSON_ArrayForEach(it, et) {
                if (cfg->n_default_tpls >= QC_MAX_TPL) break;
                if (!cJSON_IsString(it) || !it->valuestring || !it->valuestring[0]) continue;
                QcLowerTrim(it->valuestring, cfg->default_tpls[cfg->n_default_tpls], QC_TPL_CAP);
                if (cfg->default_tpls[cfg->n_default_tpls][0]) cfg->n_default_tpls++;
            }
        }
        if (cfg->n_default_tpls == 0) {
            const char* defs[4] = {"interrogation", "audition", "询问记录", "审讯记录"};
            for (int i = 0; i < 4; i++) {
                QcCopyUtf8(cfg->default_tpls[cfg->n_default_tpls], QC_TPL_CAP, defs[i], QC_TPL_CAP - 1);
                cfg->n_default_tpls++;
            }
        }
    }

    cJSON* rules = cJSON_GetObjectItemCaseSensitive(root, "rules");
    if (rules && cJSON_IsArray(rules)) {
        cJSON* ro = NULL;
        cJSON_ArrayForEach(ro, rules) {
            if (cfg->nrules >= QC_MAX_RULES) break;
            if (!cJSON_IsObject(ro)) continue;
            QcRule* r = &cfg->rules[cfg->nrules];
            memset(r, 0, sizeof(*r));
            QcCopyUtf8(r->id, sizeof(r->id), QcJStr(ro, "id"), 20);
            if (!r->id[0]) continue;
            QcCopyUtf8(r->name, sizeof(r->name), QcJStr(ro, "name"), 150);
            if (!r->name[0]) _snprintf(r->name, sizeof(r->name), "%s", r->id);
            QcCopyUtf8(r->type, sizeof(r->type), QcJStr(ro, "type"), 20);
            QcCopyUtf8(r->role, sizeof(r->role), QcJStr(ro, "role"), 12);
            if (!r->role[0]) QcCopyUtf8(r->role, sizeof(r->role), "any", 4);
            cJSON* pats = cJSON_GetObjectItemCaseSensitive(ro, "patterns");
            if (pats && cJSON_IsArray(pats)) {
                cJSON* pi = NULL;
                cJSON_ArrayForEach(pi, pats) {
                    if (r->npat >= QC_MAX_PAT) break;
                    if (!cJSON_IsString(pi) || !pi->valuestring || !pi->valuestring[0]) continue;
                    QcCopyUtf8(r->patterns[r->npat], QC_PAT_CAP, pi->valuestring, QC_PAT_CAP - 1);
                    r->npat++;
                }
            }
            r->window_ms = QcJInt(ro, "windowMs", 0);
            r->threshold = QcJInt(ro, "threshold", 0);
            r->cooldown_ms = QcJInt(ro, "cooldownMs", 0);
            QcCopyUtf8(r->severity, sizeof(r->severity), QcJStr(ro, "severity"), 12);
            if (!r->severity[0]) QcCopyUtf8(r->severity, sizeof(r->severity), "warn", 4);
            r->requires_review = QcJBool(ro, "requiresHumanReview", 0);
            QcCopyUtf8(r->suggestion, sizeof(r->suggestion), QcJStr(ro, "suggestion"), 500);
            QcCopyUtf8(r->event_tag, sizeof(r->event_tag), QcJStr(ro, "event"), 120);
            {
                cJSON* et = cJSON_GetObjectItemCaseSensitive(ro, "enabledTemplates");
                if (et && cJSON_IsArray(et)) {
                    cJSON* ei = NULL;
                    cJSON_ArrayForEach(ei, et) {
                        if (r->n_tpls >= QC_MAX_TPL) break;
                        if (!cJSON_IsString(ei) || !ei->valuestring || !ei->valuestring[0]) continue;
                        QcLowerTrim(ei->valuestring, r->enabled_tpls[r->n_tpls], QC_TPL_CAP);
                        if (r->enabled_tpls[r->n_tpls][0]) r->n_tpls++;
                    }
                }
            }
            if (!strcmp(r->id, "E01")) QcParseFamilies(r, ro);
            cfg->nrules++;
        }
    }
    cJSON_Delete(root);
    cfg->loaded = 1;
    return 1;
}

static int QcLoadConfig(QcConfig* cfg) {
    wchar_t wp[MAX_PATH + 64];
    QcBuildRulesWPath(wp, (int)(sizeof(wp) / sizeof(wp[0])));
    char* txt = QcReadFileText(wp);
    if (txt) {
        int ok = QcParseConfigJson(txt, cfg);
        free(txt);
        if (ok && cfg->nrules > 0) return 1;
    } else {
        /* 规则文件不存在：写出内嵌默认规则 */
        QcWriteDefaultRulesFile(wp);
    }
    if (QcParseConfigJson(QC_DEFAULT_RULES_JSON, cfg) && cfg->nrules > 0) return 1;
    return 0;
}

/* 会议级 officerSpeakers 覆盖：[0,1] 形式的 JSON 数组文本 */
static int QcApplySpeakerOverride(const char* json_arr, QcConfig* cfg) {
    if (!json_arr || !json_arr[0]) return 0;
    cJSON* j = cJSON_Parse(json_arr);
    if (!j) return 0;
    if (cJSON_IsArray(j)) {
        int vals[QC_MAX_SPK];
        int n = 0;
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, j) {
            if (n >= QC_MAX_SPK) break;
            if (cJSON_IsNumber(it)) vals[n++] = (int)it->valuedouble;
            else if (cJSON_IsString(it) && it->valuestring) vals[n++] = atoi(it->valuestring);
        }
        if (n > 0) {
            memcpy(cfg->officer_speakers, vals, sizeof(int) * (size_t)n);
            cfg->n_officers = n;
            cfg->roles_configured = 1;
            cJSON_Delete(j);
            return 1;
        }
    } else if (cJSON_IsNumber(j)) {
        cfg->officer_speakers[0] = (int)j->valuedouble;
        cfg->n_officers = 1;
        cfg->roles_configured = 1;
        cJSON_Delete(j);
        return 1;
    }
    cJSON_Delete(j);
    return 0;
}

/* ================================================================== */
/* 建表                                                                */
/* ================================================================== */

void QcEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS interrogation_qc_alerts("
          "id TEXT PRIMARY KEY, meeting_id TEXT, case_id TEXT, rule_id TEXT, rule_name TEXT, "
          "severity TEXT, time_ms INTEGER, utterance_ids TEXT, title TEXT, detail TEXT, "
          "suggestion TEXT, requires_human_review INTEGER, source TEXT, status TEXT, created_at TEXT)",
          NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_qc_alerts_meeting ON interrogation_qc_alerts(meeting_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_qc_alerts_case ON interrogation_qc_alerts(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_qc_alerts_rule ON interrogation_qc_alerts(rule_id)", NULL, 0);
    /* 会议级角色覆盖（旧库补列，失败表示已存在） */
    DbRun("ALTER TABLE meetings ADD COLUMN officer_speakers TEXT", NULL, 0);
}

/* ================================================================== */
/* 转写与告警上下文                                                    */
/* ================================================================== */

typedef struct {
    char id[256];
    char* text;
    int speaker;
    int ms;
    int officer;
    int suspect;
} QcUtt;

typedef struct {
    const char* meeting_id;
    const char* case_id;
    const char* meeting_created;
    const char* created_at;
    cJSON* alerts;
    int count;
    int mem_only; /* 纯函数评估模式：不写库 */
    int finalize; /* 1=完整会议（执行会末聚合 E01/E03/presence 兜底） */
    char seen[512][80];
    int nseen;
} QcCtx;

static void QcEmit(QcCtx* c, QcRule* r, const char* anchor, int time_ms,
                   const char* const* uids, int nuid,
                   const char* detail, int req_review_override) {
    if (!c || !r) return;
    char canon[1024];
    _snprintf(canon, sizeof(canon), "%s|%s|%s", c->meeting_id ? c->meeting_id : "", r->id, anchor ? anchor : "");
    canon[sizeof(canon) - 1] = 0;
    char h[65] = {0};
    Sha256Hex(canon, h);
    char aid[80];
    _snprintf(aid, sizeof(aid), "qca_%s", h[0] ? h : "nohash");
    aid[sizeof(aid) - 1] = 0;
    for (int i = 0; i < c->nseen; i++) {
        if (!strcmp(c->seen[i], aid)) return; /* 同一轮内同锚点不重复 */
    }
    if (c->nseen < 512) _snprintf(c->seen[c->nseen++], 80, "%s", aid);

    cJSON* uarr = cJSON_CreateArray();
    for (int i = 0; i < nuid; i++) {
        if (uids && uids[i] && uids[i][0]) cJSON_AddItemToArray(uarr, cJSON_CreateString(uids[i]));
    }
    char* uids_json = cJSON_PrintUnformatted(uarr);
    int req = req_review_override >= 0 ? req_review_override : r->requires_review;
    char detail_buf[1800];
    QcCopyUtf8(detail_buf, sizeof(detail_buf), detail ? detail : "", 1700);
    char sug[520];
    QcCopyUtf8(sug, sizeof(sug), r->suggestion, 500);
    char tms[32], rr[4];
    _snprintf(tms, sizeof(tms), "%d", time_ms);
    _snprintf(rr, sizeof(rr), "%d", req ? 1 : 0);
    const char* ps[15] = {
        aid, c->meeting_id ? c->meeting_id : "", c->case_id ? c->case_id : "",
        r->id, r->name, r->severity[0] ? r->severity : "warn", tms,
        uids_json ? uids_json : "[]", r->name, detail_buf, sug, rr,
        "deterministic", "open", c->created_at ? c->created_at : ""
    };
    if (!c->mem_only) {
        DbRun("INSERT OR REPLACE INTO interrogation_qc_alerts(id,meeting_id,case_id,rule_id,rule_name,"
              "severity,time_ms,utterance_ids,title,detail,suggestion,requires_human_review,source,status,created_at) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15);
    }
    if (uids_json) free(uids_json);

    if (c->alerts) {
        cJSON* o = cJSON_CreateObject();
        if (o) {
            cJSON_AddStringToObject(o, "id", aid);
            cJSON_AddStringToObject(o, "meeting_id", c->meeting_id ? c->meeting_id : "");
            cJSON_AddStringToObject(o, "case_id", c->case_id ? c->case_id : "");
            cJSON_AddStringToObject(o, "rule_id", r->id);
            cJSON_AddStringToObject(o, "rule_name", r->name);
            cJSON_AddStringToObject(o, "severity", r->severity[0] ? r->severity : "warn");
            cJSON_AddNumberToObject(o, "time_ms", time_ms);
            cJSON_AddItemToObject(o, "utterance_ids", uarr);
            cJSON_AddStringToObject(o, "title", r->name);
            cJSON_AddStringToObject(o, "detail", detail_buf);
            cJSON_AddStringToObject(o, "suggestion", sug);
            cJSON_AddBoolToObject(o, "requires_human_review", req ? 1 : 0);
            cJSON_AddStringToObject(o, "source", "deterministic");
            cJSON_AddStringToObject(o, "status", "open");
            cJSON_AddStringToObject(o, "created_at", c->created_at ? c->created_at : "");
            cJSON_AddStringToObject(o, "event", r->event_tag);
            cJSON_AddItemToArray(c->alerts, o);
            c->count++;
            uarr = NULL;
        }
    }
    if (uarr) cJSON_Delete(uarr);
}

static int QcRuleMatchesRole(QcRule* r, QcConfig* cfg) {
    if (!r) return 0;
    if (r->type[0] && !strcmp(r->type, "llm")) return 0; /* llm 规则不在确定性引擎执行 */
    if (!r->role[0] || !strcmp(r->role, "any")) return 1;
    return cfg->roles_configured ? 1 : 0;
}

/* 该段文本是否满足规则 role（officer/suspect/any） */
static int QcRoleTextAllowed(QcRule* r, QcUtt* x) {
    if (!r || !x) return 0;
    if (!r->role[0] || !strcmp(r->role, "any")) return 1;
    if (!strcmp(r->role, "officer")) return x->officer;
    if (!strcmp(r->role, "suspect")) return x->suspect;
    return 1;
}

/* 首段窗口类“法定告知/核验”规则（与鸿蒙 QcEngine.updatePresence 语义一致）：
 * 前 threshold 段或 windowMs 时间窗内出现关键词即视为已履行；
 * 到 threshold 段或 windowMs 时仍未出现则告警；会末仍未出现则兜底告警。 */
static void QcRulePresence(QcCtx* c, QcRule* r, QcUtt* u, int n,
                           const char* const* def, int ndef,
                           int dflt_n, int dflt_win,
                           const char* what, const char* desc) {
    if (n <= 0) return;
    int th = r->threshold > 0 ? r->threshold : dflt_n;
    int win = r->window_ms > 0 ? r->window_ms : dflt_win;
    for (int i = 0; i < n; i++) {
        int inwin = ((i + 1) <= th) || (u[i].ms <= win);
        if (inwin && QcRoleTextAllowed(r, &u[i]) &&
            QcMatchAny(r, u[i].text, def, ndef, NULL, 0)) {
            return;
        }
        if ((i + 1) >= th || u[i].ms >= win) {
            char detail[360];
            _snprintf(detail, sizeof(detail),
                      "前 %d 段/%d 秒内未发现%s（%s）。",
                      th, win / 1000, what, desc);
            const char* uids[2] = {u[i].id, NULL};
            QcEmit(c, r, "m", u[i].ms, uids, 1, detail, -1);
            return;
        }
    }
    char detail[360];
    if (!c->finalize) return;
    _snprintf(detail, sizeof(detail), "会末检查：全程未发现%s（%s）。", what, desc);
    const char* uids[2] = {u[n - 1].id, NULL};
    QcEmit(c, r, "m", u[n - 1].ms, uids, 1, detail, -1);
}

static int QcCollectUids(QcUtt* u, int n, const int* idxs, int cnt, const char* out[], int maxout) {
    int m = 0;
    for (int i = 0; i < cnt && m < maxout; i++) {
        if (idxs[i] >= 0 && idxs[i] < n) out[m++] = u[idxs[i]].id;
    }
    return m;
}

/* ================================================================== */
/* P01 权利义务告知缺失                                                */
/* ================================================================== */

static const char* const DEF_P01[] = {"权利", "义务", "如实", "回避", "辩护", "法律援助"};

static void QcRuleP01(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    QcRulePresence(c, r, u, n, DEF_P01, 6, 10, 120000,
                   "权利义务告知", "权利/义务/如实/回避/辩护/法律援助");
}

/* ================================================================== */
/* P02 未体现双人讯问                                                  */
/* ================================================================== */

static const char* const DEF_P02[] = {"两名", "双人", "记录人", "在场"};

static void QcRuleP02(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    int win_ms = r->window_ms > 0 ? r->window_ms : 180000;
    if (n <= 0) return;
    if (u[n - 1].ms <= win_ms) return; /* 讯问时长尚未达到 180s，暂不判定 */
    int spks[16]; int nspk = 0;
    int idxs[8]; int cnt = 0;
    int mention = 0;
    for (int i = 0; i < n; i++) {
        if (u[i].officer) {
            int seen = 0;
            for (int k = 0; k < nspk; k++) if (spks[k] == u[i].speaker) { seen = 1; break; }
            if (!seen && nspk < 16) spks[nspk++] = u[i].speaker;
            if (cnt < 4) idxs[cnt++] = i;
        }
        if (!mention && QcMatchAny(r, u[i].text, DEF_P02, 4, NULL, 0)) mention = 1;
    }
    if (nspk > 1 || mention) return;
    const char* uids[6]; int nu = QcCollectUids(u, n, idxs, cnt, uids, 4);
    char detail[256];
    _snprintf(detail, sizeof(detail),
              "讯问持续超过 %d 秒，但讯问人仅 %d 人且转写中未出现“两名/双人/记录人/在场”等双人讯问表述。",
              win_ms / 1000, nspk);
    QcEmit(c, r, "m", u[n - 1].ms, uids, nu, detail, -1);
}

/* ================================================================== */
/* P03 未告知同步录音录像                                              */
/* ================================================================== */

static const char* const DEF_P03[] = {"同步录音录像", "录音录像", "全程录音"};

static void QcRuleP03(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    QcRulePresence(c, r, u, n, DEF_P03, 3, 15, 180000,
                   "同步录音录像告知", "同步录音录像/录音录像/全程录音");
}

/* ================================================================== */
/* P05 讯问时长 > N 小时 或 00:00-06:00 开始                           */
/* ================================================================== */

static void QcRuleP05(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    if (n <= 0) return;
    int hours = r->threshold > 0 ? r->threshold : 4;
    long long dur = (long long)u[n - 1].ms - (long long)u[0].ms;
    int long_dur = dur > (long long)hours * 3600000LL;
    int night = 0;
    int hour = -1;
    if (c->meeting_created && strlen(c->meeting_created) >= 13) {
        char hh[3] = {c->meeting_created[11], c->meeting_created[12], 0};
        if (hh[0] >= '0' && hh[0] <= '9' && hh[1] >= '0' && hh[1] <= '9') {
            hour = atoi(hh);
            if (hour >= 0 && hour < 6) night = 1;
        }
    }
    if (!long_dur && !night) return;
    char detail[420];
    detail[0] = 0;
    if (long_dur) {
        _snprintf(detail + strlen(detail), sizeof(detail) - strlen(detail),
                  "讯问持续时间约 %.2f 小时，超过 %d 小时阈值。", (double)dur / 3600000.0, hours);
    }
    if (night) {
        _snprintf(detail + strlen(detail), sizeof(detail) - strlen(detail),
                  "%s讯问开始时间 %02d 时位于 00:00-06:00 时段。", detail[0] ? "；" : "", hour);
    }
    const char* uids[2] = {u[n - 1].id, NULL};
    QcEmit(c, r, "m", u[n - 1].ms, uids, 1, detail, -1);
}

/* ================================================================== */
/* D01 期限临近（关联案件 deadlines pending 且 due_at-now < 2h）      */
/* ================================================================== */

static void QcRuleD01(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    (void)u; (void)n;
    if (!c->case_id || !c->case_id[0]) return;
    int win_hours = r->window_ms > 0 ? (int)(r->window_ms / 3600000) : 2;
    if (win_hours < 1) win_hours = 2;
    char mod[64];
    _snprintf(mod, sizeof(mod), "+%d hours", win_hours);
    sqlite3_stmt* st = NULL;
    const char* sql =
        "SELECT id, COALESCE(node_type,''), COALESCE(due_at,''), "
        "ROUND((julianday(due_at)-julianday('now','localtime'))*24,2) "
        "FROM deadlines WHERE case_id=? AND COALESCE(status,'')<>'DONE' "
        "AND COALESCE(due_at,'')<>'' AND due_at <= datetime('now','localtime',?) "
        "ORDER BY due_at ASC LIMIT 10";
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return;
    S.bind_text(st, 1, c->case_id, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, mod, -1, SQLITE_TRANSIENT);
    char detail[900] = "";
    int total = 0;
    while (S.step(st) == SQLITE_ROW) {
        const char* nt = (const char*)S.column_text(st, 1);
        const char* due = (const char*)S.column_text(st, 2);
        const char* hs = (const char*)S.column_text(st, 3);
        double h = hs ? atof(hs) : 0;
        total++;
        if (total <= 5) {
            char line[200];
            if (h < 0)
                _snprintf(line, sizeof(line), "「%s」%s（已超期 %.1f 小时）；", nt ? nt : "", due ? due : "", -h);
            else
                _snprintf(line, sizeof(line), "「%s」%s（约 %.1f 小时后到期）；", nt ? nt : "", due ? due : "", h);
            strncat(detail, line, sizeof(detail) - strlen(detail) - 1);
        }
    }
    S.finalize(st);
    if (total <= 0) return;
    char d2[1100];
    _snprintf(d2, sizeof(d2), "关联案件存在 %d 项未结法定期限在 %d 小时内到期或已超期：%s", total, win_hours, detail);
    QcEmit(c, r, "dl", 0, NULL, 0, d2, -1);
}

/* ================================================================== */
/* E01 七何要素覆盖（会末聚合）                                        */
/* ================================================================== */

static const char* const DEF_FAM_NAMES[] = {"时间", "地点", "人物", "经过", "结果", "动机"};
static const char* const DEF_FAM_TIME[] = {"年", "月", "日", "点", "昨天", "今天", "前天", "凌晨", "上午", "下午", "晚上", "昨晚", "当晚", "当时", "那天", "时间", "几点", NULL};
static const char* const DEF_FAM_PLACE[] = {"地点", "地址", "住址", "小区", "路", "街", "村", "镇", "县", "市", "省", "现场", "房间", "门口", "宾馆", "酒店", "网吧", "公司", "单位", "学校", "医院", "店", "楼", "地方", "家里", "家中", NULL};
static const char* const DEF_FAM_PERSON[] = {"我", "他", "她", "认识", "朋友", "同事", "老板", "老婆", "丈夫", "妻子", "父亲", "母亲", "哥", "姐", "弟", "妹", "叫", "姓名", "名字", NULL};
static const char* const DEF_FAM_PROCESS[] = {"然后", "后来", "接着", "于是", "经过", "过程", "发生", "开始", "一起", "带着", "跟着", "开车", "离开", "前往", "来到", "拿了", "去了", NULL};
static const char* const DEF_FAM_RESULT[] = {"结果", "最后", "导致", "造成", "死亡", "受伤", "抢走", "拿走", "损失", "花了", "卖", "还了", "丢了", "剩下", "发现", "抓获", NULL};
static const char* const DEF_FAM_MOTIVE[] = {"为什么", "动机", "原因", "因为", "为了", "报复", "还债", "缺钱", "生气", "泄愤", "打算", "准备", "目的", "想", NULL};

static const char* const* QcDefFamily(int i) {
    switch (i) {
    case 0: return DEF_FAM_TIME;
    case 1: return DEF_FAM_PLACE;
    case 2: return DEF_FAM_PERSON;
    case 3: return DEF_FAM_PROCESS;
    case 4: return DEF_FAM_RESULT;
    default: return DEF_FAM_MOTIVE;
    }
}

static const char* const DEF_E01[] = {"何时", "何地", "何人", "何事", "如何", "为何", "何物"};

/* E01 七何要素缺失：与鸿蒙规则词表/阈值一致（7 个字面关键词，阈值 7），
 * 全部转写中命中不足 threshold 个要素即告警，并列出缺失要素。 */
static void QcRuleE01(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    if (n <= 0) return;
    const char* pats[QC_MAX_PAT];
    int np = 0;
    if (r && r->npat > 0) {
        for (int k = 0; k < r->npat && np < QC_MAX_PAT; k++) {
            if (r->patterns[k][0]) pats[np++] = r->patterns[k];
        }
    } else {
        for (int k = 0; k < 7; k++) pats[np++] = DEF_E01[k];
    }
    int th = (r && r->threshold > 0) ? r->threshold : 7;
    if (th > np) th = np;
    char missing[400] = "";
    int miss_n = 0, hit_n = 0;
    for (int k = 0; k < np; k++) {
        int hit = 0;
        for (int i = 0; i < n && !hit; i++) {
            if (QcHas(u[i].text, pats[k])) hit = 1;
        }
        if (hit) hit_n++;
        else {
            if (miss_n) strncat(missing, "、", sizeof(missing) - strlen(missing) - 1);
            strncat(missing, pats[k], sizeof(missing) - strlen(missing) - 1);
            miss_n++;
        }
    }
    if (hit_n >= th) return;
    char detail[520];
    _snprintf(detail, sizeof(detail), "会末聚合：七何要素已覆盖 %d/%d，缺少 %d 项：%s。",
              hit_n, np, miss_n, missing[0] ? missing : "无");
    const char* uids[2] = {u[n - 1].id, NULL};
    QcEmit(c, r, "m", u[n - 1].ms, uids, 1, detail, -1);
}

/* ================================================================== */
/* E02 身份核验缺失（前 10 段）                                        */
/* ================================================================== */

static const char* const DEF_E02[] = {"姓名", "身份证", "户籍", "住址", "出生", "核对身份"};

static void QcRuleE02(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    QcRulePresence(c, r, u, n, DEF_E02, 6, 10, 120000,
                   "身份核验信息", "姓名/身份证/户籍/住址/出生/核对身份");
}

/* ================================================================== */
/* E03 笔录核对确认缺失（末 10 段）                                    */
/* ================================================================== */

static const char* const DEF_E03[] = {"核对", "确认", "签字", "捺印", "看笔录", "记录无误"};

static void QcRuleE03(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    if (n <= 0) return;
    int last_n = r->threshold > 0 ? r->threshold : 1;
    int start = n - last_n;
    if (start < 0) start = 0;
    for (int i = start; i < n; i++) {
        if (QcRoleTextAllowed(r, &u[i]) &&
            QcMatchAny(r, u[i].text, DEF_E03, 6, NULL, 0)) return;
    }
    int idxs[4]; int cnt = 0;
    for (int i = start; i < n && cnt < 3; i++) idxs[cnt++] = i;
    const char* uids[4]; int nu = QcCollectUids(u, n, idxs, cnt, uids, 3);
    char detail[256];
    _snprintf(detail, sizeof(detail), "最后 %d 段转写中未发现笔录核对确认表述（核对/确认/签字/捺印/看笔录/记录无误）。", last_n);
    QcEmit(c, r, "m", n > 0 ? u[n - 1].ms : 0, uids, nu, detail, -1);
}

/* ================================================================== */
/* I01/I02/I03/I04 讯问人敏感表述（关键词规则）                        */
/* ================================================================== */

static void QcRuleOfficerKeyword(QcCtx* c, QcRule* r, QcUtt* u, int n,
                                 const char* const* def, int ndef, int is_i01) {
    int cooldown = r->cooldown_ms;
    if (is_i01 && cooldown <= 0) cooldown = 15000;
    int last_ms = 0, has_last = 0;
    for (int i = 0; i < n; i++) {
        if (!u[i].officer) continue;
        char matched[QC_PAT_CAP + 8] = "";
        const char* m = QcMatchAny(r, u[i].text, def, ndef, matched, sizeof(matched));
        if (!m) continue;
        if (cooldown > 0 && has_last && u[i].ms - last_ms < cooldown) continue;
        if (cooldown > 0 && has_last && u[i].ms < last_ms) continue;
        char snip[180];
        QcCopyUtf8(snip, sizeof(snip), u[i].text, 150);
        char detail[420];
        _snprintf(detail, sizeof(detail), "讯问人命中敏感表述「%s」：%s", matched[0] ? matched : m, snip);
        const char* uids[2] = {u[i].id, NULL};
        QcEmit(c, r, u[i].id, u[i].ms, uids, 1, detail, -1);
        last_ms = u[i].ms;
        has_last = 1;
    }
}

/* ================================================================== */
/* I05 连续逼问（窗口内 officer 问句 >= threshold，与鸿蒙判句一致）    */
/* ================================================================== */

static int QcCpIsSpace(unsigned cp) {
    return cp == 0x20 || cp == 0x09 || cp == 0x0A || cp == 0x0D || cp == 0x3000;
}

/* 收集文本末尾最多 max 个码点 */
static int QcTailCps(const char* text, unsigned* cps, int max) {
    int n = 0;
    if (!text || !cps || max <= 0) return 0;
    const char* p = text;
    while (*p) {
        int l = 0;
        unsigned cp = U8Decode(p, &l);
        if (l <= 0) l = 1;
        p += l;
        if (n < max) cps[n++] = cp;
        else {
            for (int i = 1; i < max; i++) cps[i - 1] = cps[i];
            cps[max - 1] = cp;
        }
    }
    return n;
}

/* 与鸿蒙 I05 正则一致：/[？?]\s*$/ 或 /(吗|吧|呢)\s*[？?。!！]?\s*$/ */
static int QcIsQuestion(const char* text) {
    unsigned cps[16];
    int n = QcTailCps(text, cps, 16);
    while (n > 0 && QcCpIsSpace(cps[n - 1])) n--;
    if (n <= 0) return 0;
    if (cps[n - 1] == 0xFF1F || cps[n - 1] == '?') return 1;
    if (cps[n - 1] == 0xFF1F || cps[n - 1] == '?' || cps[n - 1] == 0x3002 ||
        cps[n - 1] == '!' || cps[n - 1] == 0xFF01) n--;
    while (n > 0 && QcCpIsSpace(cps[n - 1])) n--;
    if (n > 0 && (cps[n - 1] == 0x5417 || cps[n - 1] == 0x5427 || cps[n - 1] == 0x5462)) return 1;
    return 0;
}

static void QcRuleI05(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    int win_ms = r->window_ms > 0 ? r->window_ms : 20000;
    int th = r->threshold > 0 ? r->threshold : 3;
    int cooldown = r->cooldown_ms > 0 ? r->cooldown_ms : 30000;
    int* qidx = (int*)malloc(sizeof(int) * (size_t)(n > 0 ? n : 1));
    if (!qidx) return;
    int nq = 0;
    int has_last = 0, last_ms = 0;
    for (int i = 0; i < n; i++) {
        if (!QcRoleTextAllowed(r, &u[i]) || !QcIsQuestion(u[i].text)) continue;
        qidx[nq++] = i;
        /* 保留窗口内命中（含本次）：item.timeMs - hit.timeMs <= windowMs */
        int first = nq - 1;
        while (first > 0 && u[i].ms - u[qidx[first - 1]].ms <= win_ms) first--;
        int cnt = nq - first;
        if (cnt >= th) {
            if (!has_last || u[i].ms - last_ms >= cooldown) {
                int take = cnt < 8 ? cnt : 8;
                const char* uids[9];
                for (int k = 0; k < take; k++) uids[k] = u[qidx[first + k]].id;
                char detail[300];
                _snprintf(detail, sizeof(detail), "%d 秒窗口内讯问人连续发问 %d 次（阈值 %d 次）。",
                          win_ms / 1000, cnt, th);
                QcEmit(c, r, u[i].id, u[i].ms, uids, take, detail, -1);
                last_ms = u[i].ms;
                has_last = 1;
                nq = 0; /* 与鸿蒙一致：触发后清空窗口命中 */
            }
        } else if (first > 0) {
            /* 丢弃窗口外旧命中 */
            memmove(qidx, qidx + first, sizeof(int) * (size_t)(nq - first));
            nq -= first;
        }
    }
    free(qidx);
}

/* ================================================================== */
/* I06 封闭式连发（连续 >= threshold 句以 吗/吧/对吗 结尾且无开放词） */
/* ================================================================== */

static const char* const QC_OPEN_WORDS[] = {"怎么", "为什么", "什么", "如何"};

/* 与鸿蒙 I06 正则一致：/(吗|吧|对吗)\s*[？?。!！]?\s*$/ */
static int QcEndsClosed(const char* text) {
    unsigned cps[16];
    int n = QcTailCps(text, cps, 16);
    while (n > 0 && QcCpIsSpace(cps[n - 1])) n--;
    if (n <= 0) return 0;
    if (cps[n - 1] == 0xFF1F || cps[n - 1] == '?' || cps[n - 1] == 0x3002 ||
        cps[n - 1] == '!' || cps[n - 1] == 0xFF01) n--;
    while (n > 0 && QcCpIsSpace(cps[n - 1])) n--;
    if (n <= 0) return 0;
    if (cps[n - 1] == 0x5417 || cps[n - 1] == 0x5427) return 1; /* 吗 / 吧（含“对吗”） */
    return 0;
}

static void QcRuleI06(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    int th = r->threshold > 0 ? r->threshold : 5;
    int cooldown = r->cooldown_ms > 0 ? r->cooldown_ms : 60000;
    int run_start = -1, run_len = 0;
    int has_last = 0, last_ms = 0;
    for (int i = 0; i < n; i++) {
        if (!QcRoleTextAllowed(r, &u[i])) continue;
        int open = 0;
        for (int k = 0; k < 4; k++) {
            if (QcHas(u[i].text, QC_OPEN_WORDS[k])) { open = 1; break; }
        }
        int qual = !open && QcEndsClosed(u[i].text);
        if (!qual) { run_start = -1; run_len = 0; continue; }
        if (run_len == 0) run_start = i;
        run_len++;
        if (run_len < th) continue;
        if (has_last && u[i].ms - last_ms < cooldown) continue;
        const char* uids[16];
        int cnt = 0;
        for (int k = run_start; k <= i && cnt < 12; k++) {
            if (u[k].officer) uids[cnt++] = u[k].id;
        }
        char detail[300];
        _snprintf(detail, sizeof(detail),
                  "讯问人连续 %d 句封闭式问句（以吗/吧/对吗结尾且无怎么/为什么/什么/如何等开放表述）。", run_len);
        QcEmit(c, r, u[run_start].id, u[i].ms, uids, cnt, detail, -1);
        last_ms = u[i].ms;
        has_last = 1;
        run_start = -1;
        run_len = 0; /* 与鸿蒙一致：触发后重置连击 */
    }
}

/* ================================================================== */
/* R01 沉默/拒答（suspect 连续 >= threshold 段）                       */
/* ================================================================== */

static const char* const DEF_R01[] = {"不知道", "记不清", "不记得", "拒绝回答", "沉默", "不想说"};

static void QcRuleR01(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    int th = r->threshold > 0 ? r->threshold : 3;
    int cooldown = r->cooldown_ms > 0 ? r->cooldown_ms : 60000;
    int run_start = -1, run_len = 0;
    int has_last = 0, last_ms = 0;
    char last_pat[QC_PAT_CAP + 8] = "";
    for (int i = 0; i < n; i++) {
        if (!QcRoleTextAllowed(r, &u[i])) continue;
        char matched[QC_PAT_CAP + 8] = "";
        const char* m = QcMatchAny(r, u[i].text, DEF_R01, 6, matched, sizeof(matched));
        if (!m) { run_start = -1; run_len = 0; continue; }
        if (run_len == 0) run_start = i;
        run_len++;
        _snprintf(last_pat, sizeof(last_pat), "%s", matched);
        if (run_len < th) continue;
        if (has_last && u[i].ms - last_ms < cooldown) continue;
        const char* uids[12];
        int cnt = 0;
        for (int k = run_start; k <= i && cnt < 8; k++) {
            if (QcRoleTextAllowed(r, &u[k])) uids[cnt++] = u[k].id;
        }
        char detail[300];
        _snprintf(detail, sizeof(detail), "被讯问人连续 %d 段拒答/称不记得（末次命中「%s」）。", run_len, last_pat);
        QcEmit(c, r, u[run_start].id, u[i].ms, uids, cnt, detail, -1);
        last_ms = u[i].ms;
        has_last = 1;
        run_start = -1;
        run_len = 0; /* 与鸿蒙一致：触发后重置连击 */
    }
}

/* ================================================================== */
/* N01 昵称/代号（首次出现）                                           */
/* ================================================================== */

static const char* const DEF_N01[] = {
    "(?:绰号|代号|外号|花名|网名|昵称)[是为叫：:\\s]*[\\u4e00-\\u9fa5A-Za-z0-9]{1,8}",
    "(?:老|阿|小)[A-Za-z]",
    "(?:老|阿|小)[张王李赵刘陈杨黄周吴徐孙胡朱高林何郭马罗梁宋郑谢韩唐冯于董萧程曹袁邓许傅沈曾彭吕苏卢蒋蔡贾丁魏薛叶阎余潘杜戴夏钟汪田任姜范方石姚谭廖邹熊金陆郝孔白崔康毛邱秦江史顾侯邵孟龙段雷钱汤尹黎易常武乔贺赖龚文]"
};typedef struct { int placeholder; char bytes[5]; int blen; } QcTok;

static int QcWildMatch(const char* text, const char* pattern, char* out, int outcap) {
    if (!text || !pattern || !pattern[0]) return 0;
    QcTok toks[16];
    int nt = 0;
    const char* p = pattern;
    while (*p && nt < 16) {
        if (p[0] == '[' && p[1] == 'X' && p[2] == ']') {
            toks[nt].placeholder = 1;
            toks[nt].blen = 0;
            nt++;
            p += 3;
            continue;
        }
        int l = 0;
        U8Decode(p, &l);
        if (l <= 0) l = 1;
        if (l > 4) l = 4;
        toks[nt].placeholder = 0;
        memcpy(toks[nt].bytes, p, (size_t)l);
        toks[nt].blen = l;
        nt++;
        p += l;
    }
    if (nt == 0) return 0;
    const char* s = text;
    while (*s) {
        const char* q = s;
        int ok = 1;
        for (int t = 0; t < nt; t++) {
            if (!*q) { ok = 0; break; }
            if (toks[t].placeholder) {
                int l = 0;
                unsigned cp = U8Decode(q, &l);
                if (!(cp >= 0x4E00 && cp <= 0x9FFF)) { ok = 0; break; }
                q += l;
            } else {
                if (strncmp(q, toks[t].bytes, (size_t)toks[t].blen) != 0) { ok = 0; break; }
                q += toks[t].blen;
            }
        }
        if (ok && q > s) {
            if (out && outcap > 0) {
                size_t n = (size_t)(q - s);
                if ((int)n > outcap - 1) n = (size_t)(outcap - 1);
                memcpy(out, s, n);
                out[n] = 0;
            }
            return 1;
        }
        int l = 0;
        U8Decode(s, &l);
        s += l > 0 ? l : 1;
    }
    return 0;
}

static int QcNickBlacklisted(const char* term, const char* pat) {
    static const char* const BL_LAO[] = {"老板", "老师", "老实", "老是", "老家", "老人", "老公", "老婆", "老虎",
        "老鼠", "老早", "老远", "老外", "老乡", "老酒", "老年", "老手", "老总", "老兄", "老哥", "老姐", "老地方", NULL};
    static const char* const BL_A[] = {"阿姨", "阿婆", "阿公", "阿爸", "阿妈", "阿妹", NULL};
    static const char* const BL_GE[] = {"大哥", "小哥", "表哥", "堂哥", "亲哥", "哥哥", "帅哥", "二哥", "三哥", "四哥", "五哥", NULL};
    static const char* const BL_JIE[] = {"大姐", "小姐", "表姐", "堂姐", "亲姐", "姐姐", "嫂子", "师奶", NULL};
    if (!term || !pat) return 0;
    const char* const* list = NULL;
    if (!strncmp(pat, "老", 3)) list = BL_LAO;
    else if (!strncmp(pat, "阿", 3)) list = BL_A;
    else if (strstr(pat, "哥")) list = BL_GE;
    else if (strstr(pat, "姐")) list = BL_JIE;
    if (!list) return 0;
    for (int i = 0; list[i]; i++) {
        if (!strcmp(term, list[i])) return 1;
    }
    return 0;
}

static int QcCpInN01Class(const char* cls, size_t clen, unsigned cp) {
    const char* p = cls;
    const char* end = cls + clen;
    while (p < end) {
        int l1 = 0;
        unsigned c1 = U8Decode(p, &l1);
        if (l1 <= 0) l1 = 1;
        const char* q = p + l1;
        if (q < end && *q == '-') {
            const char* r2 = q + 1;
            if (r2 < end) {
                int l2 = 0;
                unsigned c2 = U8Decode(r2, &l2);
                if (l2 <= 0) l2 = 1;
                if (cp >= c1 && cp <= c2) return 1;
                p = r2 + l2;
                continue;
            }
        }
        if (c1 == cp) return 1;
        p = q;
    }
    return 0;
}

static int QcN01LabelCp(unsigned cp) {
    return cp >= 0x4E00 && cp <= 0x9FFF;
}
static int QcN01AlnumCp(unsigned cp) {
    return QcN01LabelCp(cp) || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9');
}

/* 与鸿蒙 N01 regex 语义一致的匹配（不依赖 PCRE；兼容旧 [X] 通配写法） */
static int QcN01Match(const char* text, const char* pat, char* out, int outcap) {
    if (!text || !pat || !pat[0]) return 0;
    if (strstr(pat, "[X]") != NULL) {
        if (!QcWildMatch(text, pat, out, outcap)) return 0;
        if (QcNickBlacklisted(out, pat)) return 0;
        return 1;
    }
    if (strstr(pat, "(?:绰号") != NULL || strstr(pat, "绰号|代号") != NULL) {
        static const char* const labels[] = {"绰号", "代号", "外号", "花名", "网名", "昵称"};
        const char* p = text;
        while (*p) {
            for (int li = 0; li < 6; li++) {
                size_t ll = strlen(labels[li]);
                if (strncmp(p, labels[li], ll) == 0) {
                    const char* q = p + ll;
                    for (;;) {
                        int l = 0;
                        unsigned cp = U8Decode(q, &l);
                        if (l <= 0) l = 1;
                        if (cp == 0x662F || cp == 0x4E3A || cp == 0x53EB || cp == 0xFF1A ||
                            cp == ':' || QcCpIsSpace(cp)) { q += l; continue; }
                        break;
                    }
                    int cnt = 0;
                    const char* r = q;
                    while (*r && cnt < 8) {
                        int l = 0;
                        unsigned cp = U8Decode(r, &l);
                        if (l <= 0) l = 1;
                        if (!QcN01AlnumCp(cp)) break;
                        r += l;
                        cnt++;
                    }
                    if (cnt >= 1) {
                        size_t n = (size_t)(r - p);
                        if (out && outcap > 0) QcCopyUtf8(out, outcap, p, (int)n);
                        return 1;
                    }
                }
            }
            int l = 0;
            U8Decode(p, &l);
            p += l > 0 ? l : 1;
        }
        return 0;
    }
    if (strstr(pat, "(?:老|阿|小)") != NULL) {
        const char* lb = strchr(pat, '[');
        const char* rb = lb ? strchr(lb + 1, ']') : NULL;
        if (!lb || !rb || rb <= lb + 1) return 0;
        const char* cls = lb + 1;
        size_t clen = (size_t)(rb - cls);
        const char* p = text;
        while (*p) {
            int l1 = 0;
            unsigned cp1 = U8Decode(p, &l1);
            if (l1 <= 0) l1 = 1;
            if (cp1 == 0x8001 || cp1 == 0x963F || cp1 == 0x5C0F) { /* 老 / 阿 / 小 */
                const char* q = p + l1;
                if (*q) {
                    int l2 = 0;
                    unsigned cp2 = U8Decode(q, &l2);
                    if (l2 <= 0) l2 = 1;
                    if (QcCpInN01Class(cls, clen, cp2)) {
                        size_t n = (size_t)(l1 + l2);
                        if (out && outcap > 0) QcCopyUtf8(out, outcap, p, (int)n);
                        return 1;
                    }
                }
            }
            p += l1;
        }
        return 0;
    }
    if (strstr(text, pat)) {
        if (out && outcap > 0) QcCopyUtf8(out, outcap, pat, (int)strlen(pat));
        return 1;
    }
    return 0;
}

static void QcRuleN01(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    int cooldown = r->cooldown_ms > 0 ? r->cooldown_ms : 30000;
    int has_last = 0, last_ms = 0;
    const char* pats[QC_MAX_PAT];
    int np = 0;
    if (r->npat > 0) {
        for (int k = 0; k < r->npat && np < QC_MAX_PAT; k++) {
            if (r->patterns[k][0]) pats[np++] = r->patterns[k];
        }
    } else {
        for (int k = 0; k < 3; k++) pats[np++] = DEF_N01[k];
    }
    for (int i = 0; i < n; i++) {
        if (!QcRoleTextAllowed(r, &u[i])) continue;
        char term[64] = "";
        int matched = 0;
        for (int k = 0; k < np && !matched; k++) {
            if (QcN01Match(u[i].text, pats[k], term, sizeof(term))) matched = 1;
        }
        if (!matched) continue;
        if (has_last && u[i].ms - last_ms < cooldown) continue;
        char snip[160];
        QcCopyUtf8(snip, sizeof(snip), u[i].text, 130);
        char detail[360];
        _snprintf(detail, sizeof(detail), "出现昵称/代号「%s」：%s", term, snip);
        const char* uids[2] = {u[i].id, NULL};
        QcEmit(c, r, u[i].id, u[i].ms, uids, 1, detail, -1);
        last_ms = u[i].ms;
        has_last = 1;
    }
}

/* ================================================================== */
/* A01 录音/转写质量（空文本、重复文本）                               */
/* ================================================================== */

static int QcIsBlankText(const char* t) {
    if (!t) return 1;
    const char* p = t;
    while (*p) {
        int l = 0;
        unsigned cp = U8Decode(p, &l);
        p += l > 0 ? l : 1;
        if (cp == 0x20 || cp == 0x09 || cp == 0x0d || cp == 0x0a ||
            cp == 0x22 || cp == 0x27 || cp == 0x2d || cp == 0x5f || cp == 0x2e ||
            cp == 0x2c || cp == 0x21 || cp == 0x3f ||
            cp == 0x3002 || cp == 0xff0c || cp == 0x3001 || cp == 0xff01 ||
            cp == 0xff1f || cp == 0x2026 || cp == 0x201c || cp == 0x201d) continue;
        return 0;
    }
    return 1;
}

static void QcRuleA01(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    int empty_cnt = 0;
    int first_empty = -1;
    int dup_cnt = 0, dup_i = -1, dup_j = -1;
    int th = r->threshold > 0 ? r->threshold : 3;
    for (int i = 0; i < n; i++) {
        if (QcIsBlankText(u[i].text)) {
            empty_cnt++;
            if (first_empty < 0) first_empty = i;
        }
    }
    for (int i = 0; i < n && dup_cnt == 0; i++) {
        if (QcIsBlankText(u[i].text)) continue;
        if (U8Count(u[i].text) < 2) continue;
        int same = 1;
        for (int j = i + 1; j < n; j++) {
            if (u[j].text && !strcmp(u[j].text, u[i].text)) same++;
        }
        if (same >= th) { dup_cnt = same; dup_i = i; dup_j = i; }
    }
    if (empty_cnt == 0 && dup_cnt == 0) return;
    char detail[420];
    detail[0] = 0;
    if (empty_cnt > 0) {
        _snprintf(detail + strlen(detail), sizeof(detail) - strlen(detail),
                  "发现 %d 段空转写或仅含标点（首段序号 %d）。", empty_cnt, first_empty + 1);
    }
    if (dup_cnt > 0) {
        char snip[120];
        QcCopyUtf8(snip, sizeof(snip), u[dup_i].text, 90);
        _snprintf(detail + strlen(detail), sizeof(detail) - strlen(detail),
                  "%s文本「%s」重复出现 %d 次，疑似转写重复/异常。", detail[0] ? "；" : "", snip, dup_cnt);
    }
    const char* uids[2];
    int nu = 0;
    if (first_empty >= 0) uids[nu++] = u[first_empty].id;
    else if (dup_i >= 0) uids[nu++] = u[dup_i].id;
    int tms = first_empty >= 0 ? u[first_empty].ms : (dup_j >= 0 ? u[dup_j].ms : 0);
    QcEmit(c, r, "m", tms, uids, nu, detail, -1);
}

/* ================================================================== */
/* C01 同被讯问人数值矛盾                                              */
/* ================================================================== */

typedef struct { const char* unit; const char* cat; double mul; } QcUnit;
static const QcUnit QC_UNITS[] = {
    {"万元", "金额", 10000}, {"万块", "金额", 10000}, {"块钱", "金额", 1}, {"元", "金额", 1}, {"块", "金额", 1}, {"万", "金额", 10000},
    {"个人", "人数", 1}, {"人", "人数", 1}, {"名", "人数", 1}, {"位", "人数", 1},
    {"次", "次数", 1}, {"回", "次数", 1}, {"趟", "次数", 1}, {"遍", "次数", 1},
    {"个月", "_skip", 1}, {"小时", "_skip", 1}, {"分钟", "_skip", 1}, {"公里", "_skip", 1},
    {"公斤", "_skip", 1}, {"斤", "_skip", 1}, {"克", "_skip", 1}, {"米", "_skip", 1},
    {"个", "数量", 1}, {"箱", "数量", 1}, {"包", "数量", 1}, {"瓶", "数量", 1}, {"条", "数量", 1},
    {"辆", "数量", 1}, {"台", "数量", 1}, {"件", "数量", 1}, {"只", "数量", 1}, {"本", "数量", 1},
    {"张", "数量", 1}, {"份", "数量", 1}, {"把", "数量", 1}, {"部", "数量", 1}, {"盒", "数量", 1},
    {"袋", "数量", 1}, {"双", "数量", 1}, {"套", "数量", 1}, {"支", "数量", 1}, {"根", "数量", 1},
    {"杯", "数量", 1}, {"碗", "数量", 1}, {"岁", "年龄", 1}
};

static int QcCnDigit(unsigned cp) {
    switch (cp) {
    case 0x96F6: case 0x3007: return 0; /* 零 〇 */
    case 0x4E00: return 1;              /* 一 */
    case 0x4E8C: case 0x4E24: return 2; /* 二 两 */
    case 0x4E09: return 3;              /* 三 */
    case 0x56DB: return 4;              /* 四 */
    case 0x4E94: return 5;              /* 五 */
    case 0x516D: return 6;              /* 六 */
    case 0x4E03: return 7;              /* 七 */
    case 0x516B: return 8;              /* 八 */
    case 0x4E5D: return 9;              /* 九 */
    default: return -1;
    }
}
static int QcCnUnit(unsigned cp, double* unit) {
    switch (cp) {
    case 0x5341: *unit = 10; return 1;        /* 十 */
    case 0x767E: *unit = 100; return 1;       /* 百 */
    case 0x5343: *unit = 1000; return 1;      /* 千 */
    case 0x4E07: *unit = 10000; return 1;     /* 万 */
    case 0x4EBF: *unit = 100000000.0; return 1; /* 亿 */
    default: return 0;
    }
}
static int QcCnNumChar(unsigned cp) {
    double u;
    return QcCnDigit(cp) >= 0 || QcCnUnit(cp, &u);
}
static double QcCnParse(const char* s, int* consumed) {
    double total = 0, section = 0, num = 0;
    int i = 0;
    while (s[i]) {
        int l = 0;
        unsigned cp = U8Decode(s + i, &l);
        if (!QcCnNumChar(cp)) break;
        int d = QcCnDigit(cp);
        if (d >= 0) {
            num = d;
        } else {
            double u = 0;
            QcCnUnit(cp, &u);
            if (u == 10000 || u == 100000000.0) {
                section += num;
                if (section == 0) section = 1;
                total += section * u;
                section = 0;
                num = 0;
            } else {
                if (num == 0) num = 1;
                section += num * u;
                num = 0;
            }
        }
        i += l > 0 ? l : 1;
    }
    total += section + num;
    if (consumed) *consumed = i;
    return total;
}

static int QcNumParseAt(const char* s, double* val, int* consumed, int* is_cn) {
    if (!s || !s[0]) return 0;
    unsigned char c0 = (unsigned char)s[0];
    if (c0 >= '0' && c0 <= '9') {
        double v = 0;
        int i = 0;
        while (s[i] >= '0' && s[i] <= '9') { v = v * 10 + (s[i] - '0'); i++; }
        if (s[i] == '.' && s[i + 1] >= '0' && s[i + 1] <= '9') {
            double frac = 0.1;
            i++;
            while (s[i] >= '0' && s[i] <= '9') { v += (s[i] - '0') * frac; frac *= 0.1; i++; }
        }
        *val = v;
        *consumed = i;
        *is_cn = 0;
        return i > 0;
    }
    {
        int l = 0;
        unsigned cp = U8Decode(s, &l);
        if (QcCnNumChar(cp)) {
            int used = 0;
            double v = QcCnParse(s, &used);
            if (used > 0) {
                *val = v;
                *consumed = used;
                *is_cn = 1;
                return 1;
            }
        }
    }
    return 0;
}

typedef struct {
    int speaker;
    char cat[16];
    double dval;
    char valstr[64];
    char uid[256];
    int ms;
    int idx;
    char snip[120];
    int reported;
} QcFirst;

static void QcFmtNum(double v, char* out, int cap) {
    double r = floor(v + 0.5);
    if (fabs(v - r) < 1e-9) _snprintf(out, (size_t)cap, "%.0f", r);
    else _snprintf(out, (size_t)cap, "%.4g", v);
}

static void QcRuleC01(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    QcFirst* firsts = (QcFirst*)calloc(64, sizeof(QcFirst));
    if (!firsts) return;
    int nfirst = 0;
    for (int i = 0; i < n; i++) {
        if (!QcRoleTextAllowed(r, &u[i])) continue;
        const char* t = u[i].text;
        if (!t) continue;
        char seen_cat[8][16];
        int nseen = 0;
        int pos = 0;
        while (t[pos]) {
            int l = 0;
            U8Decode(t + pos, &l);
            if (l <= 0) l = 1;
            double val = 0;
            int consumed = 0, is_cn = 0;
            int oknum = 0;
            unsigned char ch = (unsigned char)t[pos];
            if ((ch >= '0' && ch <= '9') || QcCnNumChar(U8Decode(t + pos, &l))) {
                oknum = QcNumParseAt(t + pos, &val, &consumed, &is_cn);
                if (l <= 0) l = 1;
            }
            if (!oknum) { pos += l; continue; }
            int p2 = pos + consumed;
            /* 近似数值（30多岁 / 大概3个 / 3个左右）跳过 */
            if ((unsigned char)t[p2] == 0xE5 && (unsigned char)t[p2 + 1] == 0xA4 && (unsigned char)t[p2 + 2] == 0x9A) {
                /* “多” U+591A：E5 A4 9A */
                pos = p2; continue;
            }
            if ((unsigned char)t[p2] == 0xE4 && (unsigned char)t[p2 + 1] == 0xBD && (unsigned char)t[p2 + 2] == 0x99) {
                /* “余” U+4F59 */
                pos = p2; continue;
            }
            const char* cat = NULL;
            int unit_len = 0;
            for (int ui = 0; ui < (int)(sizeof(QC_UNITS) / sizeof(QC_UNITS[0])); ui++) {
                int ul = (int)strlen(QC_UNITS[ui].unit);
                if (strncmp(t + p2, QC_UNITS[ui].unit, (size_t)ul) == 0) {
                    cat = QC_UNITS[ui].cat;
                    unit_len = ul;
                    val *= QC_UNITS[ui].mul;
                    break;
                }
            }
            if (!cat) { pos = p2; continue; }
            if (!strcmp(cat, "_skip")) { pos = p2 + unit_len; continue; }
            if (QcVagueNear(t, (size_t)pos, (size_t)(p2 + unit_len))) { pos = p2 + unit_len; continue; }
            /* 同一段同一类目只取首次 */
            int local_seen = 0;
            for (int k = 0; k < nseen; k++) if (!strcmp(seen_cat[k], cat)) { local_seen = 1; break; }
            if (local_seen) { pos = p2 + unit_len; continue; }
            if (nseen < 8) _snprintf(seen_cat[nseen++], 16, "%s", cat);

            /* 与同一 speaker 该类目首次陈述比较 */
            QcFirst* F = NULL;
            for (int k = 0; k < nfirst; k++) {
                if (firsts[k].speaker == u[i].speaker && !strcmp(firsts[k].cat, cat)) { F = &firsts[k]; break; }
            }
            if (!F) {
                if (nfirst < 64) {
                    F = &firsts[nfirst++];
                    memset(F, 0, sizeof(*F));
                    F->speaker = u[i].speaker;
                    _snprintf(F->cat, sizeof(F->cat), "%s", cat);
                    F->dval = val;
                    QcFmtNum(val, F->valstr, sizeof(F->valstr));
                    _snprintf(F->uid, sizeof(F->uid), "%s", u[i].id);
                    F->ms = u[i].ms;
                    F->idx = i;
                    QcCopyUtf8(F->snip, sizeof(F->snip), t, 90);
                }
            } else if (!F->reported && fabs(F->dval - val) > 1e-9) {
                F->reported = 1;
                char vnow[64];
                QcFmtNum(val, vnow, sizeof(vnow));
                char snip_now[120];
                QcCopyUtf8(snip_now, sizeof(snip_now), t, 90);
                char cur_uid[256];
                _snprintf(cur_uid, sizeof(cur_uid), "%s", u[i].id);
                const char* uids[2] = {F->uid, cur_uid};
                char detail[700];
                _snprintf(detail, sizeof(detail),
                          "同一被讯问人关于「%s」的陈述不一致：第 %d 段“%s”（%s）与第 %d 段“%s”（%s）数值不同。",
                          cat, F->idx + 1, F->snip, F->valstr, i + 1, snip_now, vnow);
                char anchor[320];
                _snprintf(anchor, sizeof(anchor), "%s:%s", F->uid, cat);
                QcEmit(c, r, anchor, u[i].ms, uids, 2, detail, -1);
            }
            pos = p2 + unit_len;
        }
    }
    free(firsts);
}

/* ================================================================== */
/* C02 陈述时间矛盾                                                    */
/* ================================================================== */

static int QcDigitsAt(const char* s, int* val, int* consumed) {
    int v = 0, i = 0;
    while (s[i] >= '0' && s[i] <= '9') {
        if (i >= 4) break;
        v = v * 10 + (s[i] - '0');
        i++;
    }
    if (i == 0) return 0;
    *val = v;
    *consumed = i;
    return 1;
}

static const char* const QC_PERIODS[] = {"凌晨", "早上", "早晨", "上午", "中午", "下午", "傍晚", "晚上", "夜里", "夜晚", "半夜", "深夜", NULL};

static const char* QcPeriodBefore(const char* text, int pos) {
    for (int i = 0; QC_PERIODS[i]; i++) {
        int pl = (int)strlen(QC_PERIODS[i]);
        if (pos >= pl && memcmp(text + pos - pl, QC_PERIODS[i], (size_t)pl) == 0) return QC_PERIODS[i];
        if (pos >= pl + 1 && text[pos - 1] == ' ' && memcmp(text + pos - pl - 1, QC_PERIODS[i], (size_t)pl) == 0) return QC_PERIODS[i];
    }
    return NULL;
}

static const char* QcNormPeriod(const char* pw) {
    if (!pw) return "";
    if (!strcmp(pw, "早晨")) return "早上";
    if (!strcmp(pw, "夜里") || !strcmp(pw, "夜晚")) return "晚上";
    return pw;
}

/* extract date/time/period (first per category) */
static int QcExtractTimes(const char* text, char cats[][16], char vals[][64], int max) {
    int nf = 0;
    char got[3] = {0};
    if (!text || !text[0]) return 0;
    const unsigned char* T = (const unsigned char*)text;
    int len = (int)strlen(text);
    int pos = 0;
    while (pos < len && nf < max) {
        unsigned char c0 = T[pos];
        if (c0 >= '0' && c0 <= '9') {
            int start = pos;
            int a = 0, ca = 0;
            QcDigitsAt(text + pos, &a, &ca);
            int p = pos + ca;
            if (p + 2 < len && T[p] == 0xE5 && T[p + 1] == 0xB9 && T[p + 2] == 0xB4) {
                if (a >= 1900 && a <= 2100) {
                    int p2 = p + 3;
                    int m = 0, cm = 0, d = 0, cd = 0;
                    if (!got[0] && QcDigitsAt(text + p2, &m, &cm)) {
                        int p3 = p2 + cm;
                        if (p3 + 2 < len && T[p3] == 0xE6 && T[p3 + 1] == 0x9C && T[p3 + 2] == 0x88) {
                            int p4 = p3 + 3;
                            if (QcDigitsAt(text + p4, &d, &cd)) {
                                int p5 = p4 + cd;
                                int is_day = (p5 + 2 < len) && (
                                    (T[p5] == 0xE6 && T[p5 + 1] == 0x97 && T[p5 + 2] == 0xA5) ||
                                    (T[p5] == 0xE5 && T[p5 + 1] == 0x8F && T[p5 + 2] == 0xB7));
                                if (is_day && m >= 1 && m <= 12 && d >= 1 && d <= 31 &&
                                    !QcVagueNear(text, (size_t)start, (size_t)(p5 + 3))) {
                                    _snprintf(cats[nf], 16, "%s", "日期");
                                    _snprintf(vals[nf], 64, "%04d-%02d-%02d", a, m, d);
                                    nf++; got[0] = 1;
                                    pos = p5 + 3;
                                    continue;
                                }
                            }
                        }
                    }
                    if (!got[0]) {
                        if (!QcVagueNear(text, (size_t)start, (size_t)(p + 3))) {
                            _snprintf(cats[nf], 16, "%s", "日期");
                            _snprintf(vals[nf], 64, "%04d", a);
                            nf++; got[0] = 1;
                        }
                    }
                    pos = p + 3;
                    continue;
                }
                pos = p + 3;
                continue;
            }
            if (p + 2 < len && T[p] == 0xE6 && T[p + 1] == 0x9C && T[p + 2] == 0x88) {
                int p3 = p + 3;
                int d = 0, cd = 0;
                if (!got[0] && QcDigitsAt(text + p3, &d, &cd)) {
                    int p4 = p3 + cd;
                    int is_day = (p4 + 2 < len) && (
                        (T[p4] == 0xE6 && T[p4 + 1] == 0x97 && T[p4 + 2] == 0xA5) ||
                        (T[p4] == 0xE5 && T[p4 + 1] == 0x8F && T[p4 + 2] == 0xB7));
                    if (is_day && a >= 1 && a <= 12 && d >= 1 && d <= 31 &&
                        !QcVagueNear(text, (size_t)start, (size_t)(p4 + 3))) {
                        _snprintf(cats[nf], 16, "%s", "日期");
                        _snprintf(vals[nf], 64, "%02d-%02d", a, d);
                        nf++; got[0] = 1;
                        pos = p4 + 3;
                        continue;
                    }
                }
                pos = p + 3;
                continue;
            }
            if ((T[p] == '-' || T[p] == '/') && ca <= 4) {
                int b = 0, cb = 0;
                if (QcDigitsAt(text + p + 1, &b, &cb)) {
                    int p3 = p + 1 + cb;
                    if (p3 < len && (T[p3] == '-' || T[p3] == '/')) {
                        int d = 0, cd = 0;
                        if (QcDigitsAt(text + p3 + 1, &d, &cd)) {
                            int pend = p3 + 1 + cd;
                            if (!got[0] && a >= 1 && a <= 12 && b >= 1 && b <= 12 && d >= 1 && d <= 31 &&
                                !QcVagueNear(text, (size_t)start, (size_t)pend)) {
                                if (ca == 4 && a >= 1900 && a <= 2100) {
                                    _snprintf(cats[nf], 16, "%s", "日期");
                                    _snprintf(vals[nf], 64, "%04d-%02d-%02d", a, b, d);
                                } else {
                                    _snprintf(cats[nf], 16, "%s", "日期");
                                    _snprintf(vals[nf], 64, "%02d-%02d", a, d);
                                }
                                nf++; got[0] = 1;
                                pos = pend;
                                continue;
                            }
                        }
                    }
                }
            }
            if (!got[1]) {
                int h = a, m = 0, endp = p;
                int is_time = 0;
                if (p < len && T[p] == ':') {
                    int p2 = p + 1;
                    if (p2 + 1 < len && T[p2] >= '0' && T[p2] <= '9' && T[p2 + 1] >= '0' && T[p2 + 1] <= '9') {
                        int mm = 0, cm = 0;
                        QcDigitsAt(text + p2, &mm, &cm);
                        if (cm == 2) { m = mm; endp = p2 + cm; is_time = 1; }
                    }
                } else if (p + 2 < len && T[p] == 0xE7 && T[p + 1] == 0x82 && T[p + 2] == 0xB9) {
                    int after = p + 3;
                    is_time = 1;
                    endp = after;
                    if (after + 2 < len && T[after] == 0xE5 && T[after + 1] == 0x8D && T[after + 2] == 0x8A) {
                        m = 30; endp = after + 3;
                    } else {
                        int mm = 0, cm = 0;
                        if (QcDigitsAt(text + after, &mm, &cm) && mm < 60) {
                            int p2 = after + cm;
                            if (p2 + 2 < len && T[p2] == 0xE5 && T[p2 + 1] == 0x88 && T[p2 + 2] == 0x86) p2 += 3;
                            m = mm; endp = p2;
                        }
                    }
                }
                if (is_time && h >= 0 && h <= 24 && m >= 0 && m < 60) {
                    const char* pw = QcPeriodBefore(text, start);
                    int hh = h;
                    if (hh == 24) hh = 0;
                    if (pw) {
                        if (!strcmp(pw, "下午") || !strcmp(pw, "傍晚") || !strcmp(pw, "晚上") ||
                            !strcmp(pw, "夜里") || !strcmp(pw, "夜晚")) {
                            if (hh < 12) hh += 12;
                        } else if (!strcmp(pw, "中午")) {
                            if (hh < 11) hh += 12;
                        } else if (!strcmp(pw, "凌晨")) {
                            if (hh == 12) hh = 0;
                        }
                    }
                    if (hh == 24) hh = 0;
                    if (!QcVagueNear(text, (size_t)start, (size_t)endp)) {
                        _snprintf(cats[nf], 16, "%s", "时刻");
                        _snprintf(vals[nf], 64, "%02d:%02d", hh, m);
                        nf++; got[1] = 1;
                    }
                    pos = endp;
                    continue;
                }
            }
            pos = p;
            continue;
        }
        pos += U8Len(c0);
    }
    if (!got[2]) {
        for (int i = 0; QC_PERIODS[i]; i++) {
            const char* pw = QC_PERIODS[i];
            const char* hit = strstr(text, pw);
            if (hit) {
                size_t off = (size_t)(hit - text);
                if (QcVagueNear(text, off, off + strlen(pw))) continue;
                _snprintf(cats[nf], 16, "%s", "时段");
                _snprintf(vals[nf], 64, "%s", QcNormPeriod(pw));
                nf++; got[2] = 1;
                break;
            }
        }
    }
    (void)max;
    return nf;
}

static void QcRuleC02(QcCtx* c, QcRule* r, QcUtt* u, int n) {
    QcFirst* firsts = (QcFirst*)calloc(64, sizeof(QcFirst));
    if (!firsts) return;
    int nfirst = 0;
    for (int i = 0; i < n; i++) {
        if (!QcRoleTextAllowed(r, &u[i])) continue;
        char cats[8][16];
        char vals[8][64];
        int nf = QcExtractTimes(u[i].text, cats, vals, 8);
        for (int f = 0; f < nf; f++) {
            QcFirst* F = NULL;
            for (int k = 0; k < nfirst; k++) {
                if (firsts[k].speaker == u[i].speaker && !strcmp(firsts[k].cat, cats[f])) { F = &firsts[k]; break; }
            }
            if (!F) {
                if (nfirst < 64) {
                    F = &firsts[nfirst++];
                    memset(F, 0, sizeof(*F));
                    F->speaker = u[i].speaker;
                    _snprintf(F->cat, sizeof(F->cat), "%s", cats[f]);
                    _snprintf(F->valstr, sizeof(F->valstr), "%s", vals[f]);
                    _snprintf(F->uid, sizeof(F->uid), "%s", u[i].id);
                    F->ms = u[i].ms;
                    F->idx = i;
                    QcCopyUtf8(F->snip, sizeof(F->snip), u[i].text, 90);
                }
            } else if (!F->reported && strcmp(F->valstr, vals[f]) != 0) {
                F->reported = 1;
                char snip_now[120];
                QcCopyUtf8(snip_now, sizeof(snip_now), u[i].text, 90);
                char cur_uid[256];
                _snprintf(cur_uid, sizeof(cur_uid), "%s", u[i].id);
                const char* uids[2] = {F->uid, cur_uid};
                char detail[760];
                _snprintf(detail, sizeof(detail),
                          "同一被讯问人关于「%s」的陈述不一致：第 %d 段“%s”（%s）与第 %d 段“%s”（%s）不同。",
                          cats[f], F->idx + 1, F->snip, F->valstr, i + 1, snip_now, vals[f]);
                char anchor[320];
                _snprintf(anchor, sizeof(anchor), "%s:%s", F->uid, cats[f]);
                QcEmit(c, r, anchor, u[i].ms, uids, 2, detail, -1);
            }
        }
    }
    free(firsts);
}

/* ================================================================== */
/* 规则执行调度（DB 路径与纯函数路径共用）                             */
/* ================================================================== */

static void QcRunRules(QcConfig* cfg, QcCtx* ctx, QcUtt* utts, int nutt, const char* template, int finalize) {
    if (!cfg || !ctx || nutt <= 0) return;
    ctx->finalize = finalize ? 1 : 0;
    for (int ri = 0; ri < cfg->nrules; ri++) {
        QcRule* r = &cfg->rules[ri];
        if (!QcRuleMatchesRole(r, cfg)) continue;
        if (!QcRuleEnabled(r, template, cfg)) continue;
        const char* id = r->id;
        if (!strcmp(id, "P01")) QcRuleP01(ctx, r, utts, nutt);
        else if (!strcmp(id, "P02")) QcRuleP02(ctx, r, utts, nutt);
        else if (!strcmp(id, "P03")) QcRuleP03(ctx, r, utts, nutt);
        else if (!strcmp(id, "P05")) QcRuleP05(ctx, r, utts, nutt);
        else if (!strcmp(id, "D01")) QcRuleD01(ctx, r, utts, nutt);
        else if (!strcmp(id, "E01")) { if (ctx->finalize) QcRuleE01(ctx, r, utts, nutt); }
        else if (!strcmp(id, "E02")) QcRuleE02(ctx, r, utts, nutt);
        else if (!strcmp(id, "E03")) { if (ctx->finalize) QcRuleE03(ctx, r, utts, nutt); }
        else if (!strcmp(id, "C01")) QcRuleC01(ctx, r, utts, nutt);
        else if (!strcmp(id, "C02")) QcRuleC02(ctx, r, utts, nutt);
        else if (!strcmp(id, "I01")) {
            static const char* const D[] = {"是不是", "对不对", "对吧", "是吧", "不是吗"};
            QcRuleOfficerKeyword(ctx, r, utts, nutt, D, 5, 1);
        } else if (!strcmp(id, "I02")) {
            static const char* const D[] = {"大家都知道", "大家都说", "肯定是你", "不就是你", "除了你没别人", "你自己心里清楚"};
            QcRuleOfficerKeyword(ctx, r, utts, nutt, D, 6, 0);
        } else if (!strcmp(id, "I03")) {
            static const char* const D[] = {"放你出去", "保你没事", "帮你减", "不追究", "从轻处理你"};
            QcRuleOfficerKeyword(ctx, r, utts, nutt, D, 5, 0);
        } else if (!strcmp(id, "I04")) {
            static const char* const D[] = {"后果自负", "让你好看", "不老实就", "不承认就", "有你受的"};
            QcRuleOfficerKeyword(ctx, r, utts, nutt, D, 5, 0);
        } else if (!strcmp(id, "I05")) QcRuleI05(ctx, r, utts, nutt);
        else if (!strcmp(id, "I06")) QcRuleI06(ctx, r, utts, nutt);
        else if (!strcmp(id, "R01")) QcRuleR01(ctx, r, utts, nutt);
        else if (!strcmp(id, "N01")) QcRuleN01(ctx, r, utts, nutt);
        else if (!strcmp(id, "A01")) QcRuleA01(ctx, r, utts, nutt);
        /* 其它未知规则 id：忽略（不伪造结果） */
    }
}

static cJSON* QcEnabledRulesJson(QcConfig* cfg, const char* template) {
    cJSON* arr = cJSON_CreateArray();
    if (!cfg || !arr) return arr;
    for (int ri = 0; ri < cfg->nrules; ri++) {
        QcRule* r = &cfg->rules[ri];
        if (!QcRuleMatchesRole(r, cfg)) continue;
        if (!QcRuleEnabled(r, template, cfg)) continue;
        cJSON_AddItemToArray(arr, cJSON_CreateString(r->id));
    }
    return arr;
}

/* ================================================================== */
/* 统计与报告                                                          */
/* ================================================================== */

static cJSON* QcMakeStats(cJSON* alerts) {
    cJSON* stats = cJSON_CreateObject();
    int total = 0, crit = 0, warn = 0, info = 0, review = 0;
    cJSON* by_rule = cJSON_CreateObject();
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, alerts) {
        if (!cJSON_IsObject(it)) continue;
        total++;
        const char* sev = QcJStr(it, "severity");
        if (!strcmp(sev, "critical")) crit++;
        else if (!strcmp(sev, "warn")) warn++;
        else info++;
        cJSON* rr = cJSON_GetObjectItemCaseSensitive(it, "requires_human_review");
        if (rr && cJSON_IsTrue(rr)) review++;
        const char* rid = QcJStr(it, "rule_id");
        if (rid[0]) {
            cJSON* cur = cJSON_GetObjectItemCaseSensitive(by_rule, rid);
            if (cur && cJSON_IsNumber(cur)) cJSON_SetNumberValue(cur, cur->valuedouble + 1);
            else cJSON_AddNumberToObject(by_rule, rid, 1);
        }
    }
    cJSON_AddNumberToObject(stats, "total", total);
    cJSON_AddNumberToObject(stats, "critical", crit);
    cJSON_AddNumberToObject(stats, "warn", warn);
    cJSON_AddNumberToObject(stats, "info", info);
    cJSON_AddNumberToObject(stats, "requires_review", review);
    cJSON_AddItemToObject(stats, "by_rule", by_rule);
    return stats;
}

static void QcSetFail(char** out, const char* msg, const char* meeting_id) {
    if (!out) return;
    cJSON* o = cJSON_CreateObject();
    if (!o) { *out = NULL; return; }
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", msg ? msg : "质控执行失败");
    if (meeting_id) cJSON_AddStringToObject(o, "meeting_id", meeting_id);
    *out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
}

/* ================================================================== */
/* QcRunMeeting                                                        */
/* ================================================================== */

static void QcFreeUtts(QcUtt* u, int n) {
    if (!u) return;
    for (int i = 0; i < n; i++) free(u[i].text);
    free(u);
}

static int QcLoadUtts(const char* meeting_id, QcUtt** out, int* out_n) {
    *out = NULL;
    *out_n = 0;
    int cnt = DbInt("SELECT COUNT(*) FROM utterances WHERE meeting_id=?", (const char*[]){meeting_id}, 1);
    if (cnt <= 0) return 1;
    if (cnt > 5000) cnt = 5000;
    QcUtt* arr = (QcUtt*)calloc((size_t)cnt, sizeof(QcUtt));
    if (!arr) return 0;
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, "SELECT id,COALESCE(speaker,0),COALESCE(text,''),COALESCE(ms,0) FROM utterances "
                          "WHERE meeting_id=? ORDER BY COALESCE(ms,0) ASC, rowid ASC LIMIT ?", -1, &st, NULL) != SQLITE_OK) {
        free(arr);
        return 0;
    }
    S.bind_text(st, 1, meeting_id, -1, SQLITE_TRANSIENT);
    S.bind_int64(st, 2, cnt);
    int n = 0;
    while (n < cnt && S.step(st) == SQLITE_ROW) {
        const char* id = (const char*)S.column_text(st, 0);
        const char* txt = (const char*)S.column_text(st, 2);
        QcCopyUtf8(arr[n].id, sizeof(arr[n].id), id ? id : "", 200);
        arr[n].speaker = S.column_int(st, 1);
        arr[n].ms = S.column_int(st, 3);
        arr[n].text = _strdup(txt ? txt : "");
        if (!arr[n].text) arr[n].text = _strdup("");
        n++;
    }
    S.finalize(st);
    *out = arr;
    *out_n = n;
    return 1;
}

int QcRunMeeting(const char* meeting_id, char** report_json_out) {
    if (report_json_out) *report_json_out = NULL;
    if (!g_db) { QcSetFail(report_json_out, "数据库未打开", meeting_id); return -1; }
    if (!meeting_id || !meeting_id[0]) { QcSetFail(report_json_out, "缺少 meeting_id", meeting_id); return -1; }

    DbLock();
    QcEnsureTables();

    /* 读取会议信息 */
    char* title = DbScalar("SELECT COALESCE(title,'') FROM meetings WHERE id=?", (const char*[]){meeting_id}, 1);
    if (!title) {
        DbUnlock();
        QcSetFail(report_json_out, "会议不存在", meeting_id);
        return -1;
    }
    char* case_id = DbScalar("SELECT COALESCE(case_id,'') FROM meetings WHERE id=?", (const char*[]){meeting_id}, 1);
    char* created = DbScalar("SELECT COALESCE(created_at,'') FROM meetings WHERE id=?", (const char*[]){meeting_id}, 1);
    char* kind = DbScalar("SELECT COALESCE(kind,'') FROM meetings WHERE id=?", (const char*[]){meeting_id}, 1);
    char* spk_override = NULL;
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(officer_speakers,'') FROM meetings WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, meeting_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* v = (const char*)S.column_text(st, 0);
                if (v && v[0]) spk_override = _strdup(v);
            }
            S.finalize(st);
        }
    }

    char at[32];
    NowStr(at, sizeof(at));

    /* 加载规则表 */
    QcConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    QcLoadConfig(&cfg);
    if (spk_override) QcApplySpeakerOverride(spk_override, &cfg);

    /* 模板门控：依据 meetings.kind（无 template 列；HandleMeetingSync 将审讯类
     * 归一化为“审讯”，其余保存 kind 原值如 meeting；桌面主程序为 INTERVIEW/MEETING）。
     * kind 为空的历史案件默认按审讯处理（保留旧行为）。 */
    const char* template_mode = QcTemplateModeForKind(kind ? kind : "");
    const char* template = strncmp(template_mode, "interrogation", 13) == 0 ? "interrogation" : "general";

    QcUtt* utts = NULL;
    int nutt = 0;
    int okload = QcLoadUtts(meeting_id, &utts, &nutt);
    if (!okload) {
        free(title); free(case_id); free(created); free(kind); free(spk_override);
        DbUnlock();
        QcSetFail(report_json_out, "读取转写失败", meeting_id);
        return -1;
    }

    /* 事务化：先加载转写成功后再在同一事务中删除旧确定性告警并写入新告警，
     * 任一步失败回滚，保留旧告警不丢失 */
    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        QcFreeUtts(utts, nutt);
        free(title); free(case_id); free(created); free(kind); free(spk_override);
        DbUnlock();
        QcSetFail(report_json_out, "数据库忙，请稍后重试", meeting_id);
        return -1;
    }
    DbRun("DELETE FROM interrogation_qc_alerts WHERE meeting_id=? AND source='deterministic'",
          (const char*[]){meeting_id}, 1);

    /* 角色判定：speaker ∈ officerSpeakers => officer；其余 => suspect（配置为空则未知） */
    for (int i = 0; i < nutt; i++) {
        int is_off = 0;
        if (cfg.roles_configured) {
            for (int k = 0; k < cfg.n_officers; k++) {
                if (utts[i].speaker == cfg.officer_speakers[k]) { is_off = 1; break; }
            }
        }
        utts[i].officer = is_off;
        utts[i].suspect = cfg.roles_configured && !is_off ? 1 : 0;
    }

    QcCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.meeting_id = meeting_id;
    ctx.case_id = case_id ? case_id : "";
    ctx.meeting_created = created ? created : "";
    ctx.created_at = at;
    ctx.alerts = cJSON_CreateArray();
    ctx.count = 0;

    QcRunRules(&cfg, &ctx, utts, nutt, template, 1);

    int count = ctx.count;
    if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        if (ctx.alerts) cJSON_Delete(ctx.alerts);
        QcFreeUtts(utts, nutt);
        free(title); free(case_id); free(created); free(kind); free(spk_override);
        DbUnlock();
        QcSetFail(report_json_out, "告警写入提交失败", meeting_id);
        return -1;
    }
    if (report_json_out) {
        cJSON* rep = cJSON_CreateObject();
        cJSON_AddBoolToObject(rep, "ok", 1);
        cJSON_AddStringToObject(rep, "meeting_id", meeting_id);
        cJSON_AddStringToObject(rep, "title", title ? title : "");
        cJSON_AddStringToObject(rep, "case_id", case_id ? case_id : "");
        cJSON_AddNumberToObject(rep, "utterances", nutt);
        cJSON_AddNumberToObject(rep, "rules_loaded", cfg.nrules);
        cJSON_AddBoolToObject(rep, "roles_configured", cfg.roles_configured);
        cJSON_AddStringToObject(rep, "meeting_kind", kind ? kind : "");
        cJSON_AddStringToObject(rep, "template_mode", template_mode);
        cJSON* enr = QcEnabledRulesJson(&cfg, template);
        cJSON_AddItemToObject(rep, "enabled_rules", enr);
        cJSON_AddItemToObject(rep, "alerts", ctx.alerts ? ctx.alerts : cJSON_CreateArray());
        ctx.alerts = NULL;
        cJSON* stats = QcMakeStats(cJSON_GetObjectItemCaseSensitive(rep, "alerts"));
        cJSON_AddStringToObject(stats, "template_mode", template_mode);
        cJSON_AddItemToObject(stats, "enabled_rules", cJSON_Duplicate(enr, 1));
        cJSON_AddItemToObject(rep, "stats", stats);
        cJSON_AddStringToObject(rep, "generated_at", at);
        cJSON_AddStringToObject(rep, "source", "deterministic");
        cJSON_AddStringToObject(rep, "rules_path", QcRulesPath());
        *report_json_out = cJSON_PrintUnformatted(rep);
        cJSON_Delete(rep);
    }
    if (ctx.alerts) cJSON_Delete(ctx.alerts);
    QcFreeUtts(utts, nutt);
    free(title);
    free(case_id);
    free(created);
    free(kind);
    free(spk_override);
    DbUnlock();
    return count;
}

/* ================================================================== */
/* 纯函数评估接口（不访问数据库，供双端对照夹具测试）                  */
/* ================================================================== */

char* QcEvaluateUtterances(const char* rules_json,
                           const QcEvalUtterance* utts, int nutt,
                           const char* template, int finalize) {
    QcConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    int ok = (rules_json && rules_json[0])
        ? QcParseConfigJson(rules_json, &cfg)
        : QcParseConfigJson(QC_DEFAULT_RULES_JSON, &cfg);
    if (!ok || cfg.nrules <= 0) {
        return _strdup("{\"ok\":false,\"message\":\"规则解析失败\"}");
    }
    if (nutt < 0) nutt = 0;
    QcUtt* arr = nutt > 0 ? (QcUtt*)calloc((size_t)nutt, sizeof(QcUtt)) : NULL;
    if (nutt > 0 && !arr) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    for (int i = 0; i < nutt; i++) {
        char idbuf[32];
        const char* uid = (utts && utts[i].id && utts[i].id[0]) ? utts[i].id : NULL;
        if (!uid) {
            _snprintf(idbuf, sizeof(idbuf), "u%d", i + 1);
            uid = idbuf;
        }
        QcCopyUtf8(arr[i].id, sizeof(arr[i].id), uid, 200);
        arr[i].text = _strdup((utts && utts[i].text) ? utts[i].text : "");
        if (!arr[i].text) arr[i].text = _strdup("");
        arr[i].speaker = utts ? utts[i].speaker : 0;
        arr[i].ms = utts ? utts[i].ms : 0;
        int is_off = 0;
        for (int k = 0; k < cfg.n_officers; k++) {
            if (arr[i].speaker == cfg.officer_speakers[k]) { is_off = 1; break; }
        }
        arr[i].officer = is_off;
        arr[i].suspect = is_off ? 0 : 1;
    }
    char tpl_mode[QC_TPL_CAP];
    QcLowerTrim(template ? template : "", tpl_mode, (int)sizeof(tpl_mode));
    const char* filter = tpl_mode;
    if (!strcmp(tpl_mode, "interrogation_default")) filter = "interrogation";

    QcCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.meeting_id = "eval";
    ctx.case_id = "";
    ctx.meeting_created = "";
    ctx.created_at = "";
    ctx.mem_only = 1;
    ctx.finalize = finalize ? 1 : 0;
    ctx.alerts = cJSON_CreateArray();
    QcRunRules(&cfg, &ctx, arr, nutt, filter, finalize);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "template_mode", tpl_mode[0] ? tpl_mode : "all");
    cJSON* enr = QcEnabledRulesJson(&cfg, filter);
    cJSON_AddItemToObject(root, "enabled_rules", enr);
    cJSON* alerts = ctx.alerts ? ctx.alerts : cJSON_CreateArray();
    ctx.alerts = NULL;
    cJSON_AddItemToObject(root, "alerts", alerts);
    cJSON* stats = QcMakeStats(alerts);
    cJSON_AddStringToObject(stats, "template_mode", tpl_mode[0] ? tpl_mode : "all");
    cJSON_AddItemToObject(stats, "enabled_rules", cJSON_Duplicate(enr, 1));
    cJSON_AddItemToObject(root, "stats", stats);
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (ctx.alerts) cJSON_Delete(ctx.alerts);
    if (arr) {
        for (int i = 0; i < nutt; i++) free(arr[i].text);
        free(arr);
    }
    return out ? out : _strdup("{\"ok\":false,\"message\":\"输出失败\"}");
}

/* ================================================================== */
/* QcRunAll                                                            */
/* ================================================================== */

int QcRunAll(int limit, char** report_json_out) {
    if (report_json_out) *report_json_out = NULL;
    if (!g_db) { QcSetFail(report_json_out, "数据库未打开", NULL); return -1; }
    DbLock();
    QcEnsureTables();
    /* 读出会议 id 列表后释放锁再逐个执行（DbLock 可重入，但避免长持有） */
    int maxn = limit > 0 ? limit : 10000;
    if (maxn > 10000) maxn = 10000;
    char** mids = (char**)calloc((size_t)maxn, sizeof(char*));
    int nm = 0;
    sqlite3_stmt* st = NULL;
    if (mids && S.prepare_v2(g_db, "SELECT id FROM meetings ORDER BY created_at DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_int64(st, 1, maxn);
        while (nm < maxn && S.step(st) == SQLITE_ROW) {
            const char* id = (const char*)S.column_text(st, 0);
            mids[nm] = _strdup(id ? id : "");
            if (mids[nm]) nm++;
        }
        S.finalize(st);
    }
    DbUnlock();

    cJSON* rep = cJSON_CreateObject();
    cJSON* results = cJSON_CreateArray();
    cJSON* all_alerts = cJSON_CreateArray();
    int processed = 0;
    for (int i = 0; i < nm; i++) {
        char* js = NULL;
        int r = QcRunMeeting(mids[i], &js);
        cJSON* res = cJSON_CreateObject();
        cJSON_AddStringToObject(res, "meeting_id", mids[i]);
        cJSON_AddNumberToObject(res, "alerts", r >= 0 ? r : 0);
        if (js) {
            cJSON* pj = cJSON_Parse(js);
            if (pj) {
                cJSON* arr = cJSON_GetObjectItemCaseSensitive(pj, "alerts");
                if (arr && cJSON_IsArray(arr)) {
                    cJSON* it = NULL;
                    cJSON_ArrayForEach(it, arr) {
                        cJSON* dup = cJSON_Duplicate(it, 1);
                        if (dup) cJSON_AddItemToArray(all_alerts, dup);
                    }
                }
                cJSON* tm = cJSON_GetObjectItemCaseSensitive(pj, "template_mode");
                if (tm && cJSON_IsString(tm) && tm->valuestring)
                    cJSON_AddStringToObject(res, "template_mode", tm->valuestring);
                cJSON* er = cJSON_GetObjectItemCaseSensitive(pj, "enabled_rules");
                if (er && cJSON_IsArray(er)) {
                    cJSON* erd = cJSON_Duplicate(er, 1);
                    if (erd) cJSON_AddItemToObject(res, "enabled_rules", erd);
                }
                cJSON_Delete(pj);
            }
            free(js);
        }
        cJSON_AddItemToArray(results, res);
        processed++;
        free(mids[i]);
    }
    free(mids);

    if (report_json_out) {
        cJSON_AddBoolToObject(rep, "ok", 1);
        cJSON_AddNumberToObject(rep, "processed", processed);
        cJSON_AddItemToObject(rep, "results", results);
        cJSON_AddItemToObject(rep, "alerts", all_alerts);
        cJSON_AddItemToObject(rep, "stats", QcMakeStats(all_alerts));
        *report_json_out = cJSON_PrintUnformatted(rep);
    }
    cJSON_Delete(rep);
    return processed;
}

/* ================================================================== */
/* QcAlertsJson                                                        */
/* ================================================================== */

static void QcAddAlertRowJson(cJSON* arr, sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "id", (const char*)S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
    cJSON_AddStringToObject(o, "meeting_id", (const char*)S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
    cJSON_AddStringToObject(o, "case_id", (const char*)S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
    cJSON_AddStringToObject(o, "rule_id", (const char*)S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
    cJSON_AddStringToObject(o, "rule_name", (const char*)S.column_text(st, 4) ? (const char*)S.column_text(st, 4) : "");
    cJSON_AddStringToObject(o, "severity", (const char*)S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "info");
    cJSON_AddNumberToObject(o, "time_ms", (double)S.column_int64(st, 6));
    const char* uj = (const char*)S.column_text(st, 7);
    cJSON* uarr = NULL;
    if (uj && uj[0]) {
        cJSON* p = cJSON_Parse(uj);
        if (p && cJSON_IsArray(p)) uarr = p;
        else if (p) cJSON_Delete(p);
    }
    if (!uarr) uarr = cJSON_CreateArray();
    cJSON_AddItemToObject(o, "utterance_ids", uarr);
    cJSON_AddStringToObject(o, "title", (const char*)S.column_text(st, 8) ? (const char*)S.column_text(st, 8) : "");
    cJSON_AddStringToObject(o, "detail", (const char*)S.column_text(st, 9) ? (const char*)S.column_text(st, 9) : "");
    cJSON_AddStringToObject(o, "suggestion", (const char*)S.column_text(st, 10) ? (const char*)S.column_text(st, 10) : "");
    cJSON_AddBoolToObject(o, "requires_human_review", S.column_int(st, 11) ? 1 : 0);
    cJSON_AddStringToObject(o, "source", (const char*)S.column_text(st, 12) ? (const char*)S.column_text(st, 12) : "");
    cJSON_AddStringToObject(o, "status", (const char*)S.column_text(st, 13) ? (const char*)S.column_text(st, 13) : "open");
    cJSON_AddStringToObject(o, "created_at", (const char*)S.column_text(st, 14) ? (const char*)S.column_text(st, 14) : "");
    cJSON_AddItemToArray(arr, o);
}

char* QcAlertsJson(const char* meeting_id, const char* case_id) {
    if (!g_db) return _strdup("{\"ok\":false,\"message\":\"数据库未打开\"}");
    if (!meeting_id) meeting_id = "";
    if (!case_id) case_id = "";
    DbLock();
    QcEnsureTables();
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    const char* sql =
        "SELECT id,COALESCE(meeting_id,''),COALESCE(case_id,''),COALESCE(rule_id,''),COALESCE(rule_name,''),"
        "COALESCE(severity,'info'),COALESCE(time_ms,0),COALESCE(utterance_ids,'[]'),COALESCE(title,''),"
        "COALESCE(detail,''),COALESCE(suggestion,''),COALESCE(requires_human_review,0),COALESCE(source,''),"
        "COALESCE(status,'open'),COALESCE(created_at,'') "
        "FROM interrogation_qc_alerts WHERE (?='' OR meeting_id=?) AND (?='' OR case_id=?) "
        "ORDER BY time_ms ASC, rule_id ASC, created_at ASC LIMIT 1000";
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, meeting_id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, meeting_id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, case_id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 4, case_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) QcAddAlertRowJson(arr, st);
        S.finalize(st);
    }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "meeting_id", meeting_id);
    cJSON_AddStringToObject(root, "case_id", case_id);
    cJSON_AddItemToObject(root, "alerts", arr);
    cJSON_AddItemToObject(root, "stats", QcMakeStats(arr));
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    DbUnlock();
    return out;
}
