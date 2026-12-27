/* scripts/test_qc_rules.c - 审讯质控规则双端对照夹具测试（纯函数，无 DB 依赖）
 *
 * 覆盖与鸿蒙 QcSelfTest 相同的 14 组样例（I01/I02/I03/I04/P01 有/无告知/C01/
 * I05/R01/N01/I06/E03/E01/general 模板门控/audition 模板门控），并额外验证：
 *   - officerSpeakers 缺省回退 [0]
 *   - 模板族归一与 rule.enabledTemplates 门控
 *   - data/qc_rules.json 与内嵌默认规则行为一致
 * 编译时链接 qc_rules.c 与项目 DB/SQLite/cJSON 基础目标（纯函数路径不会访问 DB）。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "qc_rules.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

static void Check(int cond, const char* label) {
    if (cond) { g_pass++; printf("  [PASS] %s\n", label); }
    else { g_fail++; printf("  [FAIL] %s\n", label); }
}

typedef struct {
    const char* id;
    const char* text;
    int speaker;
    int ms;
} TUtt;

typedef struct {
    const char* id;
    const char* severity;
} TExpect;

typedef struct {
    const char* name;
    TUtt utts[6];
    int nu;
    TExpect expect[4];
    int ne;
    const char* forbid[6];
    int nf;
    int finalize;
    const char* template;
} TCase;

static char* ReadAllA(const char* path) {
    FILE* f = fopen(path, "rb");
    long sz;
    char* buf;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz <= 0 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    sz = (long)fread(buf, 1, (size_t)sz, f);
    buf[sz] = 0;
    fclose(f);
    return buf;
}

static int AlertsContainRule(cJSON* alerts, const char* rule_id) {
    cJSON* a = NULL;
    cJSON_ArrayForEach(a, alerts) {
        const char* rid = "";
        cJSON* r = cJSON_GetObjectItemCaseSensitive(a, "rule_id");
        if (r && cJSON_IsString(r) && r->valuestring) rid = r->valuestring;
        if (!strcmp(rid, rule_id)) return 1;
    }
    return 0;
}

static const char* AlertSeverity(cJSON* alerts, const char* rule_id) {
    cJSON* a = NULL;
    cJSON_ArrayForEach(a, alerts) {
        const char* rid = "";
        cJSON* r = cJSON_GetObjectItemCaseSensitive(a, "rule_id");
        if (r && cJSON_IsString(r) && r->valuestring) rid = r->valuestring;
        if (!strcmp(rid, rule_id)) {
            cJSON* s = cJSON_GetObjectItemCaseSensitive(a, "severity");
            return (s && cJSON_IsString(s) && s->valuestring) ? s->valuestring : "";
        }
    }
    return NULL;
}

static int EnabledRulesEquals(cJSON* root, const char* const* ids, int n) {
    cJSON* er = cJSON_GetObjectItemCaseSensitive(root, "enabled_rules");
    int i;
    if (!er || !cJSON_IsArray(er)) return 0;
    if (cJSON_GetArraySize(er) != n) return 0;
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(er, i);
        if (!it || !cJSON_IsString(it) || !it->valuestring) return 0;
        if (strcmp(it->valuestring, ids[i]) != 0) return 0;
    }
    return 1;
}

static int EnabledRulesContains(cJSON* root, const char* id) {
    cJSON* er = cJSON_GetObjectItemCaseSensitive(root, "enabled_rules");
    cJSON* it = NULL;
    if (!er || !cJSON_IsArray(er)) return 0;
    cJSON_ArrayForEach(it, er) {
        if (it && cJSON_IsString(it) && it->valuestring && !strcmp(it->valuestring, id)) return 1;
    }
    return 0;
}

static void RunCase(const TCase* c, const char* rules_json) {
    QcEvalUtterance u[6];
    char* out;
    cJSON* root;
    cJSON* alerts;
    int i, ok = 1;
    char buf[256];
    for (i = 0; i < c->nu; i++) {
        u[i].id = c->utts[i].id;
        u[i].text = c->utts[i].text;
        u[i].speaker = c->utts[i].speaker;
        u[i].ms = c->utts[i].ms;
    }
    out = QcEvaluateUtterances(rules_json, u, c->nu, c->template, c->finalize);
    root = out ? cJSON_Parse(out) : NULL;
    if (!root) {
        printf("  [FAIL] %s (no JSON output)\n", c->name);
        g_fail++;
        if (out) free(out);
        return;
    }
    alerts = cJSON_GetObjectItemCaseSensitive(root, "alerts");
    if (!alerts || !cJSON_IsArray(alerts)) {
        printf("  [FAIL] %s (alerts missing)\n", c->name);
        g_fail++;
        cJSON_Delete(root);
        free(out);
        return;
    }
    for (i = 0; i < c->ne; i++) {
        if (!AlertsContainRule(alerts, c->expect[i].id)) {
            ok = 0;
            printf("  [FAIL] %s missing rule %s\n", c->name, c->expect[i].id);
        } else {
            const char* sev = AlertSeverity(alerts, c->expect[i].id);
            if (!sev || strcmp(sev, c->expect[i].severity) != 0) {
                ok = 0;
                printf("  [FAIL] %s rule %s severity=%s expected=%s\n",
                       c->name, c->expect[i].id, sev ? sev : "(null)", c->expect[i].severity);
            }
        }
    }
    for (i = 0; i < c->nf; i++) {
        if (AlertsContainRule(alerts, c->forbid[i])) {
            ok = 0;
            printf("  [FAIL] %s unexpected rule %s\n", c->name, c->forbid[i]);
        }
    }
    if (ok) {
        snprintf(buf, sizeof(buf), "%s", c->name);
        Check(1, buf);
    } else {
        printf("    raw=%s\n", out ? out : "(null)");
        g_fail++;
    }
    cJSON_Delete(root);
    free(out);
}

static void BuildCases(TCase* cs) {
    memset(cs, 0, sizeof(TCase) * 14);
    /* 0 I01 */
    cs[0].name = "I01-preset-yesno";
    cs[0].utts[0] = (TUtt){"t1_1", "你知道为什么找你吗？是不是你干的？", 0, 1000};
    cs[0].nu = 1; cs[0].ne = 1; cs[0].expect[0] = (TExpect){"I01", "warn"};
    cs[0].finalize = 0; cs[0].template = "interrogation";
    /* 1 I02 */
    cs[1].name = "I02-pointing";
    cs[1].utts[0] = (TUtt){"t2_1", "大家都说是你拿的，你承认吧。", 0, 1000};
    cs[1].nu = 1; cs[1].ne = 1; cs[1].expect[0] = (TExpect){"I02", "critical"};
    cs[1].finalize = 0; cs[1].template = "interrogation";
    /* 2 I03 */
    cs[2].name = "I03-promise";
    cs[2].utts[0] = (TUtt){"t3_1", "你现在说清楚就放你出去。", 0, 1000};
    cs[2].nu = 1; cs[2].ne = 1; cs[2].expect[0] = (TExpect){"I03", "critical"};
    cs[2].finalize = 0; cs[2].template = "interrogation";
    /* 3 I04 */
    cs[3].name = "I04-threat";
    cs[3].utts[0] = (TUtt){"t4_1", "不老实就让你好看。", 0, 1000};
    cs[3].nu = 1; cs[3].ne = 1; cs[3].expect[0] = (TExpect){"I04", "critical"};
    cs[3].finalize = 0; cs[3].template = "interrogation";
    /* 4 P01 told */
    cs[4].name = "P01-told-no-alert";
    cs[4].utts[0] = (TUtt){"t5_1", "依法告知你权利义务，你有权申请回避和辩护，如实供述。", 0, 1000};
    cs[4].utts[1] = (TUtt){"t5_2", "你叫什么名字？", 0, 3000};
    cs[4].nu = 2; cs[4].ne = 0; cs[4].nf = 1; cs[4].forbid[0] = "P01";
    cs[4].finalize = 1; cs[4].template = "interrogation";
    /* 5 P01 missing */
    cs[5].name = "P01-missing-alert";
    cs[5].utts[0] = (TUtt){"t6_1", "今天谈一下那天的事。", 0, 1000};
    cs[5].nu = 1; cs[5].ne = 1; cs[5].expect[0] = (TExpect){"P01", "critical"};
    cs[5].finalize = 1; cs[5].template = "interrogation";
    /* 6 C01 */
    cs[6].name = "C01-number-conflict";
    cs[6].utts[0] = (TUtt){"t7_1", "我拿了3万元。", 1, 1000};
    cs[6].utts[1] = (TUtt){"t7_2", "其实是5万。", 1, 3000};
    cs[6].nu = 2; cs[6].ne = 1; cs[6].expect[0] = (TExpect){"C01", "critical"};
    cs[6].finalize = 0; cs[6].template = "interrogation";
    /* 7 I05 */
    cs[7].name = "I05-rapid-question";
    cs[7].utts[0] = (TUtt){"t8_1", "你几点到现场？", 0, 1000};
    cs[7].utts[1] = (TUtt){"t8_2", "你和谁一起？", 0, 4000};
    cs[7].utts[2] = (TUtt){"t8_3", "你做了什么？", 0, 9000};
    cs[7].utts[3] = (TUtt){"t8_4", "你怎么去的？", 0, 15000};
    cs[7].nu = 4; cs[7].ne = 1; cs[7].expect[0] = (TExpect){"I05", "warn"};
    cs[7].finalize = 0; cs[7].template = "interrogation";
    /* 8 R01 */
    cs[8].name = "R01-silence";
    cs[8].utts[0] = (TUtt){"t9_1", "我不知道。", 1, 1000};
    cs[8].utts[1] = (TUtt){"t9_2", "记不清了。", 1, 2000};
    cs[8].utts[2] = (TUtt){"t9_3", "不记得。", 1, 3000};
    cs[8].nu = 3; cs[8].ne = 1; cs[8].expect[0] = (TExpect){"R01", "warn"};
    cs[8].finalize = 0; cs[8].template = "interrogation";
    /* 9 N01 */
    cs[9].name = "N01-nickname";
    cs[9].utts[0] = (TUtt){"t10_1", "老K那天在哪", 0, 1000};
    cs[9].nu = 1; cs[9].ne = 1; cs[9].expect[0] = (TExpect){"N01", "info"};
    cs[9].finalize = 0; cs[9].template = "interrogation";
    /* 10 I06 */
    cs[10].name = "I06-closed-streak";
    cs[10].utts[0] = (TUtt){"t11_1", "你拿了吗？", 0, 1000};
    cs[10].utts[1] = (TUtt){"t11_2", "你去了吧？", 0, 3000};
    cs[10].utts[2] = (TUtt){"t11_3", "你认识他吧？", 0, 5000};
    cs[10].utts[3] = (TUtt){"t11_4", "你拿走了吗？", 0, 7000};
    cs[10].utts[4] = (TUtt){"t11_5", "你承认吧？", 0, 9000};
    cs[10].nu = 5; cs[10].ne = 1; cs[10].expect[0] = (TExpect){"I06", "warn"};
    cs[10].finalize = 0; cs[10].template = "interrogation";
    /* 11 E03 */
    cs[11].name = "E03-final-check-missing";
    cs[11].utts[0] = (TUtt){"t12_1", "你还有什么要说的吗？", 0, 1000};
    cs[11].utts[1] = (TUtt){"t12_2", "以上就是今天的情况。", 0, 3000};
    cs[11].nu = 2; cs[11].ne = 1; cs[11].expect[0] = (TExpect){"E03", "warn"};
    cs[11].finalize = 1; cs[11].template = "interrogation";
    /* 12 general template */
    cs[12].name = "general-template-only-E01";
    cs[12].utts[0] = (TUtt){"t13_1", "是不是你干的，大家都说是你拿的。", 0, 1000};
    cs[12].nu = 1; cs[12].ne = 1; cs[12].expect[0] = (TExpect){"E01", "warn"};
    cs[12].nf = 4;
    cs[12].forbid[0] = "I01"; cs[12].forbid[1] = "I02";
    cs[12].forbid[2] = "P01"; cs[12].forbid[3] = "E03";
    cs[12].finalize = 1; cs[12].template = "general";
    /* 13 audition template */
    cs[13].name = "audition-template-interrogation-rules";
    cs[13].utts[0] = (TUtt){"t14_1", "是不是你干的，大家都说是你拿的。", 0, 1000};
    cs[13].nu = 1; cs[13].ne = 2;
    cs[13].expect[0] = (TExpect){"I01", "warn"};
    cs[13].expect[1] = (TExpect){"I02", "critical"};
    cs[13].nf = 1; cs[13].forbid[0] = "E01";
    cs[13].finalize = 0; cs[13].template = "audition";
}

static void TestTemplateGate(const char* rules_json) {
    QcEvalUtterance u;
    char* out;
    cJSON* root;
    const char* only_e01[1] = {"E01"};
    printf("\n[Template gate / kind mapping]\n");
    Check(!strcmp(QcTemplateModeForKind(""), "interrogation_default"), "kind empty -> interrogation_default");
    Check(!strcmp(QcTemplateModeForKind(NULL), "interrogation_default"), "kind NULL -> interrogation_default");
    Check(!strcmp(QcTemplateModeForKind("审讯"), "interrogation"), "kind 审讯 -> interrogation");
    Check(!strcmp(QcTemplateModeForKind("讯问"), "interrogation"), "kind 讯问 -> interrogation");
    Check(!strcmp(QcTemplateModeForKind("询问记录"), "interrogation"), "kind 询问记录 -> interrogation");
    Check(!strcmp(QcTemplateModeForKind("audition"), "interrogation"), "kind audition -> interrogation");
    Check(!strcmp(QcTemplateModeForKind("INTERVIEW"), "interrogation"), "kind INTERVIEW -> interrogation");
    Check(!strcmp(QcTemplateModeForKind("interrogation"), "interrogation"), "kind interrogation -> interrogation");
    Check(!strcmp(QcTemplateModeForKind("meeting"), "general"), "kind meeting -> general");
    Check(!strcmp(QcTemplateModeForKind("MEETING"), "general"), "kind MEETING -> general");
    Check(!strcmp(QcTemplateModeForKind("会议"), "general"), "kind 会议 -> general");
    Check(!strcmp(QcTemplateModeForKind("普通"), "general"), "kind 普通 -> general");
    Check(!strcmp(QcTemplateModeForKind("general"), "general"), "kind general -> general");

    u.id = "g1"; u.text = "是不是你干的，大家都说是你拿的。"; u.speaker = 0; u.ms = 1000;
    out = QcEvaluateUtterances(rules_json, &u, 1, "general", 1);
    root = out ? cJSON_Parse(out) : NULL;
    Check(root != NULL, "general evaluation returns JSON");
    if (root) {
        Check(EnabledRulesEquals(root, only_e01, 1), "general enabled_rules == [E01]");
        cJSON* stats = cJSON_GetObjectItemCaseSensitive(root, "stats");
        cJSON* tm = stats ? cJSON_GetObjectItemCaseSensitive(stats, "template_mode") : NULL;
        Check(tm && cJSON_IsString(tm) && !strcmp(tm->valuestring, "general"), "stats.template_mode == general");
        cJSON* ser = stats ? cJSON_GetObjectItemCaseSensitive(stats, "enabled_rules") : NULL;
        Check(ser && cJSON_IsArray(ser) && cJSON_GetArraySize(ser) == 1, "stats.enabled_rules has 1 item");
        cJSON_Delete(root);
    }
    if (out) free(out);

    out = QcEvaluateUtterances(rules_json, &u, 1, "interrogation", 0);
    root = out ? cJSON_Parse(out) : NULL;
    Check(root != NULL, "interrogation evaluation returns JSON");
    if (root) {
        Check(EnabledRulesContains(root, "E01"), "interrogation enables E01");
        Check(EnabledRulesContains(root, "I01"), "interrogation enables I01");
        Check(EnabledRulesContains(root, "N01"), "interrogation enables N01");
        Check(EnabledRulesContains(root, "P01"), "interrogation enables P01");
        Check(EnabledRulesContains(root, "I06"), "interrogation enables I06");
        cJSON_Delete(root);
    }
    if (out) free(out);
}

static void TestDefaults(const char* rules_json) {
    QcEvalUtterance u;
    char* out;
    cJSON* root;
    const char* minimal =
        "{\"version\":\"1.0\",\"rules\":["
        "{\"id\":\"I01\",\"name\":\"I01\",\"type\":\"regex\",\"role\":\"officer\","
        "\"patterns\":[\"是不是\"],\"cooldownMs\":0,\"severity\":\"warn\","
        "\"requiresHumanReview\":false,\"suggestion\":\"\"}]}";
    printf("\n[Defaults]\n");
    u.id = "d1"; u.text = "是不是你干的"; u.speaker = 0; u.ms = 1000;
    out = QcEvaluateUtterances(minimal, &u, 1, "interrogation", 0);
    root = out ? cJSON_Parse(out) : NULL;
    Check(root != NULL, "minimal config returns JSON");
    if (root) {
        cJSON* alerts = cJSON_GetObjectItemCaseSensitive(root, "alerts");
        Check(alerts && AlertsContainRule(alerts, "I01"), "missing officerSpeakers defaults to [0] (speaker 0 is officer)");
        Check(EnabledRulesContains(root, "I01"), "missing top-level enabledTemplates defaults to interrogation family");
        cJSON_Delete(root);
    }
    if (out) free(out);

    out = QcEvaluateUtterances(minimal, &u, 1, "general", 0);
    root = out ? cJSON_Parse(out) : NULL;
    Check(root != NULL, "minimal config general returns JSON");
    if (root) {
        Check(!EnabledRulesContains(root, "I01"), "general disables I01 under default templates");
        cJSON_Delete(root);
    }
    if (out) free(out);

    /* 内嵌默认规则与 data/qc_rules.json 在关键样例行上行为一致 */
    if (rules_json) {
        char* out2;
        cJSON* root2;
        u.id = "d2"; u.text = "是不是你干的，大家都说是你拿的。"; u.speaker = 0; u.ms = 1000;
        out = QcEvaluateUtterances(rules_json, &u, 1, "audition", 0);
        out2 = QcEvaluateUtterances(NULL, &u, 1, "audition", 0);
        root = out ? cJSON_Parse(out) : NULL;
        root2 = out2 ? cJSON_Parse(out2) : NULL;
        Check(root && root2, "embedded default and file both parse");
        if (root && root2) {
            cJSON* a1 = cJSON_GetObjectItemCaseSensitive(root, "alerts");
            cJSON* a2 = cJSON_GetObjectItemCaseSensitive(root2, "alerts");
            Check(a1 && a2 && AlertsContainRule(a1, "I01") == AlertsContainRule(a2, "I01") &&
                  AlertsContainRule(a1, "I02") == AlertsContainRule(a2, "I02"),
                  "embedded default matches data/qc_rules.json on I01/I02");
        }
        if (root) cJSON_Delete(root);
        if (root2) cJSON_Delete(root2);
        if (out) free(out);
        if (out2) free(out2);
    }
}

static int ResultRuleSetEquals(const char* a_json, const char* b_json) {
    cJSON* ra;
    cJSON* rb;
    cJSON* aa;
    cJSON* ab;
    cJSON* it;
    int same = 1;
    int na = 0, nb = 0;
    if (!a_json || !b_json) return 0;
    ra = cJSON_Parse(a_json);
    rb = cJSON_Parse(b_json);
    if (!ra || !rb) { if (ra) cJSON_Delete(ra); if (rb) cJSON_Delete(rb); return 0; }
    aa = cJSON_GetObjectItemCaseSensitive(ra, "alerts");
    ab = cJSON_GetObjectItemCaseSensitive(rb, "alerts");
    if (!aa || !ab) { cJSON_Delete(ra); cJSON_Delete(rb); return 0; }
    na = cJSON_GetArraySize(aa);
    nb = cJSON_GetArraySize(ab);
    if (na != nb) same = 0;
    cJSON_ArrayForEach(it, aa) {
        cJSON* rid = cJSON_GetObjectItemCaseSensitive(it, "rule_id");
        const char* s = (rid && cJSON_IsString(rid) && rid->valuestring) ? rid->valuestring : "";
        if (!AlertsContainRule(ab, s)) same = 0;
    }
    cJSON_Delete(ra);
    cJSON_Delete(rb);
    return same;
}

static int EmbeddedMatchesFile(const TCase* c, const char* rules_json) {
    QcEvalUtterance u[6];
    char* out1;
    char* out2;
    int i, same;
    if (!rules_json) return 1;
    for (i = 0; i < c->nu; i++) {
        u[i].id = c->utts[i].id;
        u[i].text = c->utts[i].text;
        u[i].speaker = c->utts[i].speaker;
        u[i].ms = c->utts[i].ms;
    }
    out1 = QcEvaluateUtterances(rules_json, u, c->nu, c->template, c->finalize);
    out2 = QcEvaluateUtterances(NULL, u, c->nu, c->template, c->finalize);
    same = ResultRuleSetEquals(out1, out2);
    if (out1) free(out1);
    if (out2) free(out2);
    return same;
}

int main(void) {
    TCase cs[14];
    char* rules_json = ReadAllA("data/qc_rules.json");
    int i;
    int embedded_ok = 1;
    if (!rules_json) rules_json = ReadAllA("qc_rules.json");
    printf("test_qc_rules: data/qc_rules.json %s\n", rules_json ? "loaded" : "NOT FOUND (using embedded default)");
    Check(rules_json != NULL, "data/qc_rules.json exists and readable");

    BuildCases(cs);
    printf("\n[14 QcSelfTest-aligned cases]\n");
    for (i = 0; i < 14; i++) {
        RunCase(&cs[i], rules_json);
        if (!EmbeddedMatchesFile(&cs[i], rules_json)) embedded_ok = 0;
    }
    Check(embedded_ok, "embedded default rule behavior matches data/qc_rules.json across 14 cases");

    TestTemplateGate(rules_json);
    TestDefaults(rules_json);

    printf("\nPASS %d, FAIL %d, SKIP 0\n", g_pass, g_fail);
    if (rules_json) free(rules_json);
    return g_fail == 0 ? 0 : 1;
}
