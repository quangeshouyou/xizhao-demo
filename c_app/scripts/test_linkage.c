/* scripts/test_linkage.c - 跨案串并 / 时空轨迹 / 通信资金异常分析 自测
 *
 * 5 组用例（对应需求 4 组 + SummaryText 简报组）：
 *   1. 两案共享身份证/手机/银行账号/车牌/VIN → cross_case_links 命中并规范化；
 *      suspect_case_clusters 合并两案；同案共享仅 cross_case=false；不同人无误报。
 *   2. 时空冲突：同一人 8 分钟内两地 → conflict 命中；40 分钟以上不报；
 *      同地点大小写/空白规范化不报；无法解析时间跳过；config 覆盖时间窗生效。
 *   3. 资金：6 笔 24h 高频 + A→B→C→A 循环 + 同日拆分成多个收款方 + 关键账户关联；
 *      链式无环不误报；不足阈值的最小数据集不产生任何 finance/comm 信号。
 *   4. 空 / 单案 / 非法 JSON / 非对象顶层 / NULL 输入行为。
 *   5. SummaryText 包含真实 case_no / 交易 ID / disclaimer。
 * 此外对全部输出做递归校验：refs / source_id / ref_id / case_id / entity_id 均来自输入。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "linkage.h"
#include "cJSON.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

/* ---------- 简易字符串集合 ---------- */
typedef struct {
    char** v;
    int n, cap;
} Set;

static void SetInit(Set* s) { s->v = NULL; s->n = 0; s->cap = 0; }
static void SetFree(Set* s) {
    int i;
    for (i = 0; i < s->n; i++) free(s->v[i]);
    free(s->v);
    s->v = NULL; s->n = 0; s->cap = 0;
}
static int SetHas(const Set* s, const char* x) {
    int i;
    if (!x) return 0;
    for (i = 0; i < s->n; i++) if (strcmp(s->v[i], x) == 0) return 1;
    return 0;
}
static void SetAdd(Set* s, const char* x) {
    if (!x || !x[0] || SetHas(s, x)) return;
    if (s->n >= s->cap) {
        int nc = s->cap ? s->cap * 2 : 32;
        char** nv = (char**)realloc(s->v, (size_t)nc * sizeof(char*));
        if (!nv) return;
        s->v = nv; s->cap = nc;
    }
    s->v[s->n] = (char*)malloc(strlen(x) + 1);
    if (s->v[s->n]) { strcpy(s->v[s->n], x); s->n++; }
}

static char* DupStr(const char* s) {
    size_t n = strlen(s) + 1;
    char* p = (char*)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void NormKey(const char* s, char* out, size_t n) {
    size_t j = 0;
    if (!s) { out[0] = 0; return; }
    while (*s && j + 1 < n) {
        unsigned char c = (unsigned char)*s++;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '-') continue;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        out[j++] = (char)c;
    }
    out[j] = 0;
}

/* ---------- 运行 / 字段访问 ---------- */
static cJSON* RunAnalyze(const char* input, char** err) {
    char* raw;
    cJSON* res;
    if (err) *err = NULL;
    raw = LinkageAnalyze(input, err);
    if (!raw) return NULL;
    res = cJSON_Parse(raw);
    LinkageFree(raw);
    return res;
}

static const char* StrOf(cJSON* o, const char* key) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, key) : NULL;
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : NULL;
}

static int NumOf(cJSON* o, const char* key, int defv) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, key) : NULL;
    return (it && cJSON_IsNumber(it)) ? (int)it->valuedouble : defv;
}

static cJSON* ArrOf(cJSON* o, const char* key) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, key) : NULL;
    return (it && cJSON_IsArray(it)) ? it : NULL;
}

static int ArrSize(cJSON* o, const char* key) {
    cJSON* a = ArrOf(o, key);
    return a ? cJSON_GetArraySize(a) : 0;
}

static int JsonHasStr(cJSON* arr, const char* s) {
    cJSON* it;
    if (!arr || !s) return 0;
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, s) == 0) return 1;
    }
    return 0;
}

static int JsonHasSubstr(cJSON* arr, const char* sub) {
    cJSON* it;
    if (!arr || !sub) return 0;
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring && strstr(it->valuestring, sub)) return 1;
    }
    return 0;
}

static cJSON* FindLink(cJSON* res, const char* key_type, const char* norm_key) {
    cJSON* links = ArrOf(res, "cross_case_links");
    cJSON* lk;
    if (!links) return NULL;
    cJSON_ArrayForEach(lk, links) {
        const char* kt = StrOf(lk, "key_type");
        const char* k = StrOf(lk, "key");
        if (kt && k && strcmp(kt, key_type) == 0 && strcmp(k, norm_key) == 0) return lk;
    }
    return NULL;
}

static int LinkNodeCount(cJSON* link) { return link ? ArrSize(link, "nodes") : 0; }

static int LinkHasNode(cJSON* link, const char* ref_id, const char* case_id) {
    cJSON* nodes = ArrOf(link, "nodes");
    cJSON* nd;
    if (!nodes) return 0;
    cJSON_ArrayForEach(nd, nodes) {
        const char* rid = StrOf(nd, "ref_id");
        const char* cid = StrOf(nd, "case_id");
        if (rid && cid && strcmp(rid, ref_id) == 0 &&
            (!case_id || strcmp(cid, case_id) == 0)) return 1;
    }
    return 0;
}

static cJSON* FindConflictEntity(cJSON* res, const char* entity_id) {
    cJSON* arr = ArrOf(res, "time_location_conflicts");
    cJSON* en;
    if (!arr) return NULL;
    cJSON_ArrayForEach(en, arr) {
        const char* eid = StrOf(en, "entity_id");
        if (eid && strcmp(eid, entity_id) == 0) return en;
    }
    return NULL;
}

static cJSON* FindSigByRef(cJSON* res, const char* arr_key, const char* type, const char* ref) {
    cJSON* arr = ArrOf(res, arr_key);
    cJSON* sig;
    if (!arr) return NULL;
    cJSON_ArrayForEach(sig, arr) {
        const char* t = StrOf(sig, "type");
        if (type && (!t || strcmp(t, type) != 0)) continue;
        if (!ref || JsonHasStr(ArrOf(sig, "refs"), ref)) return sig;
    }
    return NULL;
}

/* ---------- 输入 ID / 主体值收集与输出引用真实性校验 ---------- */
static void CollectInputIdsAndParties(cJSON* in, Set* ids, Set* parties) {
    static const char* arrKeys[] = { "cases", "persons", "vehicles", "evidences", "events", "transactions", "communications" };
    int k;
    if (!in || !cJSON_IsObject(in)) return;
    /* case_id 也可作为 cases.id 的别名（本模块输入约定 cases.id） */
    for (k = 0; k < 7; k++) {
        cJSON* arr = ArrOf(in, arrKeys[k]);
        cJSON* it;
        if (!arr) continue;
        cJSON_ArrayForEach(it, arr) {
            const char* id;
            if (!cJSON_IsObject(it)) continue;
            id = StrOf(it, "id");
            if (!id) id = StrOf(it, "case_id");
            if (id) SetAdd(ids, id);
            if (strcmp(arrKeys[k], "transactions") == 0 || strcmp(arrKeys[k], "communications") == 0) {
                const char* fr = StrOf(it, "from");
                const char* to = StrOf(it, "to");
                char nb[256];
                if (fr) { SetAdd(parties, fr); NormKey(fr, nb, sizeof(nb)); SetAdd(parties, nb); }
                if (to) { SetAdd(parties, to); NormKey(to, nb, sizeof(nb)); SetAdd(parties, nb); }
            }
        }
    }
}

static int ValidateRefsWalk(cJSON* node, const Set* ids, const Set* parties, char* errbuf, size_t errn) {
    cJSON* ch;
    if (!node) return 1;
    if (cJSON_IsObject(node)) {
        cJSON_ArrayForEach(ch, node) {
            const char* key = ch->string;
            if (!key) continue;
            if (strcmp(key, "refs") == 0 && cJSON_IsArray(ch)) {
                cJSON* it;
                cJSON_ArrayForEach(it, ch) {
                    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                        if (!SetHas(ids, it->valuestring)) {
                            snprintf(errbuf, errn, "refs 中 id 不在输入中: %s", it->valuestring);
                            return 0;
                        }
                    }
                }
            } else if (strcmp(key, "entities") == 0 && cJSON_IsArray(ch)) {
                cJSON* it;
                cJSON_ArrayForEach(it, ch) {
                    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                        if (!SetHas(ids, it->valuestring) && !SetHas(parties, it->valuestring)) {
                            snprintf(errbuf, errn, "entities 中主体不在输入中: %s", it->valuestring);
                            return 0;
                        }
                    }
                }
            } else if (strcmp(key, "cases") == 0 && cJSON_IsArray(ch)) {
                cJSON* it;
                cJSON_ArrayForEach(it, ch) {
                    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                        if (!SetHas(ids, it->valuestring)) {
                            snprintf(errbuf, errn, "cases 中 case id 不在输入中: %s", it->valuestring);
                            return 0;
                        }
                    }
                }
            } else if ((strcmp(key, "source_id") == 0 || strcmp(key, "ref_id") == 0 ||
                        strcmp(key, "case_id") == 0 || strcmp(key, "entity_id") == 0) &&
                       cJSON_IsString(ch) && ch->valuestring && ch->valuestring[0]) {
                if (!SetHas(ids, ch->valuestring)) {
                    snprintf(errbuf, errn, "%s 不在输入中: %s", key, ch->valuestring);
                    return 0;
                }
            }
            if (!ValidateRefsWalk(ch, ids, parties, errbuf, errn)) return 0;
        }
    } else if (cJSON_IsArray(node)) {
        cJSON_ArrayForEach(ch, node) {
            if (!ValidateRefsWalk(ch, ids, parties, errbuf, errn)) return 0;
        }
    }
    return 1;
}

static int ValidateAllRefs(cJSON* out, cJSON* in, const char* tag) {
    Set ids, parties;
    char errbuf[512];
    int ok;
    SetInit(&ids);
    SetInit(&parties);
    CollectInputIdsAndParties(in, &ids, &parties);
    errbuf[0] = 0;
    ok = ValidateRefsWalk(out, &ids, &parties, errbuf, sizeof(errbuf));
    if (!ok) printf("    校验失败[%s]: %s\n", tag, errbuf);
    SetFree(&ids);
    SetFree(&parties);
    return ok;
}

/* ================================================================== */
/* 用例 1：跨案共享标识规范化与串并聚类                                */
/* ================================================================== */
static const char* kJsonCase1 =
    "{"
    "\"cases\":["
    "{\"id\":\"C1\",\"case_no\":\"XZ-2026-001\",\"title\":\"入室盗窃案\",\"type\":\"盗窃\",\"status\":\"侦查中\",\"occurred_at\":\"2026-01-05\"},"
    "{\"id\":\"C2\",\"case_no\":\"XZ-2026-002\",\"title\":\"电信诈骗案\",\"type\":\"诈骗\",\"status\":\"侦查中\",\"occurred_at\":\"2026-01-06\"},"
    "{\"id\":\"C3\",\"case_no\":\"XZ-2026-003\",\"title\":\"交通事故案\",\"type\":\"交通\",\"status\":\"已结\",\"occurred_at\":\"2026-01-07\"}"
    "],"
    "\"persons\":["
    "{\"id\":\"P1\",\"name\":\"张三\",\"id_no\":\"110101199001011234\",\"phone\":\"138-0013-8000\",\"bank_account\":\"6222 0001 1111 2222\",\"case_ids\":[\"C1\"]},"
    "{\"id\":\"P2\",\"name\":\"张三\",\"id_no\":\" 1101011990-0101-1234 \",\"phone\":\"138 0013 8000\",\"bank_account\":\"6222000111112222\",\"case_ids\":[\"C2\"]},"
    "{\"id\":\"P3\",\"name\":\"李四\",\"id_no\":\"110101199202022345\",\"phone\":\"139-0013-9000\",\"case_ids\":[\"C1\"]},"
    "{\"id\":\"P4\",\"name\":\"王五\",\"id_no\":\"110101199303033456\",\"phone\":\"13700137000\",\"case_ids\":[\"C1\"]},"
    "{\"id\":\"P5\",\"name\":\"赵六\",\"id_no\":\"110101199404044567\",\"phone\":\"139 0013 9000\",\"case_ids\":[\"C1\"]}"
    "],"
    "\"vehicles\":["
    "{\"id\":\"V1\",\"plate\":\"京A 12345\",\"vin\":\"LSVAA4187E2123456\",\"color\":\"黑\",\"case_ids\":[\"C1\"]},"
    "{\"id\":\"V2\",\"plate\":\"京a-12345\",\"vin\":\"lsvaa4187e2123456\",\"color\":\"黑\",\"case_ids\":[\"C2\"]},"
    "{\"id\":\"V3\",\"plate\":\"沪B 99999\",\"vin\":\"LSVBB000000000001\",\"case_ids\":[\"C3\"]}"
    "]"
    "}";

static void Test1_CrossCaseLinks(void) {
    char* err = NULL;
    cJSON* res;
    cJSON* in;
    cJSON* lk;
    cJSON* clusters;
    printf("\n[用例1] 跨案共享标识 / 规范化 / 串并聚类\n");
    res = RunAnalyze(kJsonCase1, &err);
    CHECK(res != NULL && err == NULL, "分析成功返回合法 JSON");
    if (!res) { free(err); return; }
    in = cJSON_Parse(kJsonCase1);

    /* id_no */
    lk = FindLink(res, "id_no", "110101199001011234");
    CHECK(lk != NULL, "命中 id_no 链接（规范化空白/连字符）");
    if (lk) {
        CHECK(strcmp(StrOf(lk, "type") ? StrOf(lk, "type") : "", "person") == 0, "id_no 链接 type=person");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(lk, "cross_case")), "id_no 链接 cross_case=true");
        CHECK(LinkNodeCount(lk) == 2, "id_no 链接 nodes=2");
        CHECK(LinkHasNode(lk, "P1", "C1") && LinkHasNode(lk, "P2", "C2"), "id_no 链接引用 P1/C1 与 P2/C2");
    }
    lk = FindLink(res, "phone", "13800138000");
    CHECK(lk != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(lk, "cross_case")),
          "手机号去空白/连字符命中跨案 phone 链接");
    if (lk) {
        CHECK(LinkHasNode(lk, "P1", "C1") && LinkHasNode(lk, "P2", "C2"), "phone 链接引用 P1/P2");
    }
    lk = FindLink(res, "bank_account", "6222000111112222");
    CHECK(lk != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(lk, "cross_case")),
          "银行账号去空格命中跨案 bank_account 链接");

    lk = FindLink(res, "plate", "京A12345");
    CHECK(lk != NULL, "车牌去空格转大写命中 plate 链接");
    if (lk) {
        CHECK(strcmp(StrOf(lk, "type") ? StrOf(lk, "type") : "", "vehicle") == 0, "plate 链接 type=vehicle");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(lk, "cross_case")), "plate 链接 cross_case=true");
        CHECK(LinkHasNode(lk, "V1", "C1") && LinkHasNode(lk, "V2", "C2"), "plate 链接引用 V1/C1 与 V2/C2");
    }
    lk = FindLink(res, "vin", "LSVAA4187E2123456");
    CHECK(lk != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(lk, "cross_case")),
          "VIN 转大写命中小写输入跨案 vin 链接");

    /* 同案内共享（P3/P5 同为 C1）也列出但 cross_case=false */
    lk = FindLink(res, "phone", "13900139000");
    CHECK(lk != NULL, "同案共享手机号也列出");
    if (lk) {
        CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(lk, "cross_case")), "同案共享 cross_case=false");
        CHECK(LinkNodeCount(lk) == 2, "同案共享 nodes=2");
    }

    /* 不同人无误报：任何链接均不包含 P4 / V3 节点 */
    {
        cJSON* links = ArrOf(res, "cross_case_links");
        cJSON* it;
        int badP4 = 0, badV3 = 0;
        cJSON_ArrayForEach(it, links) {
            if (LinkHasNode(it, "P4", NULL)) badP4 = 1;
            if (LinkHasNode(it, "V3", NULL)) badV3 = 1;
        }
        CHECK(!badP4, "无共享标识的 P4 未被误并入任何链接");
        CHECK(!badV3, "单独车辆 V3 未生成链接");
        CHECK(cJSON_GetArraySize(links) == 6, "链接总数=6（id_no/phone138/bank/phon139同案/plate/vin）");
    }

    clusters = ArrOf(res, "suspect_case_clusters");
    CHECK(clusters && cJSON_GetArraySize(clusters) == 1, "suspect_case_clusters 恰有 1 个簇");
    if (clusters && cJSON_GetArraySize(clusters) >= 1) {
        cJSON* cl = cJSON_GetArrayItem(clusters, 0);
        cJSON* cases = ArrOf(cl, "cases");
        cJSON* sk = ArrOf(cl, "shared_keys");
        double strength = 0;
        cJSON* st = cJSON_GetObjectItemCaseSensitive(cl, "strength");
        if (st && cJSON_IsNumber(st)) strength = st->valuedouble;
        CHECK(cases && cJSON_GetArraySize(cases) == 2 &&
              JsonHasStr(cases, "C1") && JsonHasStr(cases, "C2"), "案件簇合并 C1 与 C2");
        CHECK(!JsonHasStr(cases, "C3"), "案件簇不包含未关联的 C3");
        CHECK(sk && JsonHasStr(sk, "id_no:110101199001011234") &&
              JsonHasStr(sk, "phone:13800138000") &&
              JsonHasStr(sk, "bank_account:6222000111112222") &&
              JsonHasStr(sk, "plate:京A12345") &&
              JsonHasStr(sk, "vin:LSVAA4187E2123456"), "案件簇 shared_keys 覆盖全部 5 类共享键");
        CHECK(strength > 0.5 && strength <= 1.0, "案件簇 strength 在合理区间");
    }
    CHECK(NumOf(cJSON_GetObjectItemCaseSensitive(res, "stats"), "clusters", -1) == 1, "stats.clusters=1");
    CHECK(ValidateAllRefs(res, in, "case1"), "用例1 全部输出引用 ID 均可追溯至输入");
    CHECK(strcmp(StrOf(res, "version") ? StrOf(res, "version") : "", "linkage-1") == 0, "version=linkage-1");
    CHECK(ArrSize(res, "disclaimers") >= 1, "包含免责声明");

    cJSON_Delete(in);
    cJSON_Delete(res);
    free(err);
}

/* ================================================================== */
/* 用例 2：时空轨迹与冲突                                              */
/* ================================================================== */
static const char* kJsonCase2 =
    "{"
    "\"cases\":["
    "{\"id\":\"C1\",\"case_no\":\"XZ-2026-101\",\"title\":\"盗窃案\",\"occurred_at\":\"2026-01-05\"},"
    "{\"id\":\"C2\",\"case_no\":\"XZ-2026-102\",\"title\":\"诈骗案\",\"occurred_at\":\"2026-01-05\"}"
    "],"
    "\"persons\":["
    "{\"id\":\"P1\",\"name\":\"张三\",\"phone\":\"13800138000\",\"case_ids\":[\"C1\"]},"
    "{\"id\":\"P2\",\"name\":\"李四\",\"phone\":\"13900139000\",\"case_ids\":[\"C1\"]}"
    "],"
    "\"events\":["
    "{\"id\":\"E1\",\"case_id\":\"C1\",\"seq\":1,\"kind\":\"appearance\",\"detail\":\"站内监控拍到张三\",\"at\":\"2026-01-05 10:00:00\",\"location\":\"北京西站\",\"persons\":[\"P1\"]},"
    "{\"id\":\"E2\",\"case_id\":\"C2\",\"seq\":2,\"kind\":\"appearance\",\"detail\":\"实名购票记录\",\"at\":\"2026-01-05T10:08:00\",\"location\":\"上海虹桥站\",\"persons\":[\"P1\"]},"
    "{\"id\":\"E3\",\"case_id\":\"C1\",\"seq\":3,\"kind\":\"appearance\",\"detail\":\"二次出现\",\"at\":\"2026-01-05 11:00:00\",\"location\":\"北京西站\",\"persons\":[\"P1\"]},"
    "{\"id\":\"E4\",\"case_id\":\"C1\",\"seq\":4,\"kind\":\"appearance\",\"detail\":\"天津出现\",\"at\":\"2026-01-05 11:40:00\",\"location\":\"天津站\",\"persons\":[\"P1\"]},"
    "{\"id\":\"E5\",\"case_id\":\"C1\",\"seq\":5,\"kind\":\"appearance\",\"detail\":\"房间记录\",\"at\":\"2026-01-05 12:00:00\",\"location\":\"Room A\",\"persons\":[\"P2\"]},"
    "{\"id\":\"E6\",\"case_id\":\"C1\",\"seq\":6,\"kind\":\"appearance\",\"detail\":\"同一地点写法不同\",\"at\":\"2026-01-05 12:05:00\",\"location\":\" room a \",\"persons\":[\"P2\"]},"
    "{\"id\":\"E7\",\"case_id\":\"C1\",\"seq\":7,\"kind\":\"appearance\",\"detail\":\"时间不可解析\",\"at\":\"unknown-time\",\"location\":\"某地\",\"persons\":[\"P2\"]}"
    "]"
    "}";

static int TrajectoryPointCount(cJSON* res, const char* entity_id) {
    cJSON* arr = ArrOf(res, "trajectories");
    cJSON* tr;
    if (!arr) return -1;
    cJSON_ArrayForEach(tr, arr) {
        const char* eid = StrOf(tr, "entity_id");
        if (eid && strcmp(eid, entity_id) == 0) return ArrSize(tr, "points");
    }
    return -1;
}

static cJSON* FindTrajectory(cJSON* res, const char* entity_id) {
    cJSON* arr = ArrOf(res, "trajectories");
    cJSON* tr;
    if (!arr) return NULL;
    cJSON_ArrayForEach(tr, arr) {
        const char* eid = StrOf(tr, "entity_id");
        if (eid && strcmp(eid, entity_id) == 0) return tr;
    }
    return NULL;
}

static void Test2_TrajectoryConflicts(void) {
    char* err = NULL;
    cJSON* res;
    cJSON* in;
    cJSON* ent;
    printf("\n[用例2] 时空轨迹与冲突\n");
    res = RunAnalyze(kJsonCase2, &err);
    CHECK(res != NULL && err == NULL, "分析成功返回合法 JSON");
    if (!res) { free(err); return; }
    in = cJSON_Parse(kJsonCase2);

    ent = FindConflictEntity(res, "P1");
    CHECK(ent != NULL, "P1 产生 time_location_conflicts 条目");
    if (ent) {
        cJSON* cs = ArrOf(ent, "conflicts");
        int cn = cs ? cJSON_GetArraySize(cs) : 0;
        CHECK(cn == 1, "P1 恰有 1 个冲突（8 分钟两地命中；40 分钟以上不报）");
        if (cn >= 1) {
            cJSON* c0 = cJSON_GetArrayItem(cs, 0);
            cJSON* a = cJSON_GetObjectItemCaseSensitive(c0, "a");
            cJSON* b = cJSON_GetObjectItemCaseSensitive(c0, "b");
            double delta = 0;
            cJSON* dit = cJSON_GetObjectItemCaseSensitive(c0, "delta_minutes");
            const char* aid = StrOf(a, "source_id");
            const char* bid = StrOf(b, "source_id");
            if (dit && cJSON_IsNumber(dit)) delta = dit->valuedouble;
            CHECK(delta >= 7.9 && delta <= 8.1, "冲突时间差 delta_minutes=8");
            CHECK(aid && bid && ((strcmp(aid, "E1") == 0 && strcmp(bid, "E2") == 0) ||
                                 (strcmp(aid, "E2") == 0 && strcmp(bid, "E1") == 0)),
                  "冲突引用真实事件 E1 与 E2");
            CHECK(StrOf(a, "location") && StrOf(b, "location") &&
                  strcmp(StrOf(a, "location"), StrOf(b, "location")) != 0, "冲突两地名不同");
            CHECK(StrOf(c0, "reason") && strlen(StrOf(c0, "reason")) > 0, "冲突包含 reason 说明");
        }
    }
    CHECK(FindConflictEntity(res, "P2") == NULL, "P2 同地点（大小写/空白不同）及不可解析时间不产生冲突");
    CHECK(NumOf(cJSON_GetObjectItemCaseSensitive(res, "stats"), "conflicts", -1) == 1, "stats.conflicts=1");

    {
        cJSON* tr = FindTrajectory(res, "P1");
        CHECK(tr != NULL && TrajectoryPointCount(res, "P1") == 4, "P1 轨迹含 4 个时空点");
        if (tr) {
            cJSON* pts = ArrOf(tr, "points");
            cJSON* p0 = cJSON_GetArrayItem(pts, 0);
            cJSON* p3 = cJSON_GetArrayItem(pts, 3);
            cJSON* span = cJSON_GetObjectItemCaseSensitive(tr, "span");
            CHECK(StrOf(p0, "source_id") && strcmp(StrOf(p0, "source_id"), "E1") == 0, "轨迹按时间升序（首点 E1）");
            CHECK(StrOf(p3, "source_id") && strcmp(StrOf(p3, "source_id"), "E4") == 0, "轨迹末点 E4");
            CHECK(NumOf(tr, "case_count", -1) == 2, "P1 轨迹 case_count=2");
            if (span && cJSON_IsObject(span)) {
                cJSON* mi = cJSON_GetObjectItemCaseSensitive(span, "minutes");
                CHECK(mi && cJSON_IsNumber(mi) && mi->valuedouble >= 99.9 && mi->valuedouble <= 100.1,
                      "轨迹 span.minutes=100");
            } else {
                CHECK(0, "轨迹包含 span 对象");
            }
        }
    }
    CHECK(TrajectoryPointCount(res, "P2") == 3, "P2 轨迹含 3 个点（含不可解析时间点，排在末尾）");
    CHECK(ValidateAllRefs(res, in, "case2"), "用例2 全部输出引用 ID 均可追溯至输入");

    cJSON_Delete(in);
    cJSON_Delete(res);

    /* config 覆盖 window_minutes=5 → 8 分钟两地不再报冲突 */
    {
        const char* body = kJsonCase2 + 1; /* 去掉开头 '{' */
        size_t n = strlen(body) + 64;
        char* mod = (char*)malloc(n);
        if (mod) {
            cJSON* res2;
            char* err2 = NULL;
            snprintf(mod, n, "{\"config\":{\"window_minutes\":5},%s", body);
            res2 = RunAnalyze(mod, &err2);
            CHECK(res2 != NULL && err2 == NULL, "config.window_minutes=5 分析成功");
            if (res2) {
                CHECK(ArrSize(res2, "time_location_conflicts") == 0,
                      "window_minutes=5 时 8 分钟两地点不再报冲突");
                cJSON_Delete(res2);
            }
            free(err2);
            free(mod);
        } else {
            CHECK(0, "分配 config 覆盖 JSON");
        }
    }
    free(err);
}

/* ================================================================== */
/* 用例 3：资金异常（高频 / 循环 / 拆分 / 关键账户）与误报控制          */
/* ================================================================== */
static const char* kJsonCase3 =
    "{"
    "\"cases\":[{\"id\":\"C1\",\"case_no\":\"XZ-2026-201\",\"title\":\"非法集资案\",\"occurred_at\":\"2026-01-05\"}],"
    "\"persons\":["
    "{\"id\":\"P1\",\"name\":\"甲\",\"phone\":\"13800138000\",\"bank_account\":\"6222000000000001\",\"case_ids\":[\"C1\"]}"
    "],"
    "\"config\":{\"txn_amount_threshold\":50000,\"txn_count_threshold\":5},"
    "\"transactions\":["
    "{\"id\":\"T1\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000001\",\"amount\":500,\"at\":\"2026-01-05 09:00:00\",\"source\":\"bank\"},"
    "{\"id\":\"T2\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000001\",\"amount\":500,\"at\":\"2026-01-05 09:30:00\",\"source\":\"bank\"},"
    "{\"id\":\"T3\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000001\",\"amount\":500,\"at\":\"2026-01-05 10:00:00\",\"source\":\"bank\"},"
    "{\"id\":\"T4\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000001\",\"amount\":500,\"at\":\"2026-01-05 10:30:00\",\"source\":\"bank\"},"
    "{\"id\":\"T5\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000001\",\"amount\":500,\"at\":\"2026-01-05 11:00:00\",\"source\":\"bank\"},"
    "{\"id\":\"T6\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000001\",\"amount\":500,\"at\":\"2026-01-05 11:30:00\",\"source\":\"bank\"},"
    "{\"id\":\"CY1\",\"case_id\":\"C1\",\"from\":\"ACC-A\",\"to\":\"ACC-B\",\"amount\":10000,\"at\":\"2026-01-06 10:00:00\",\"source\":\"bank\"},"
    "{\"id\":\"CY2\",\"case_id\":\"C1\",\"from\":\"ACC-B\",\"to\":\"ACC-C\",\"amount\":10000,\"at\":\"2026-01-06 10:30:00\",\"source\":\"bank\"},"
    "{\"id\":\"CY3\",\"case_id\":\"C1\",\"from\":\"ACC-C\",\"to\":\"ACC-A\",\"amount\":10000,\"at\":\"2026-01-06 11:00:00\",\"source\":\"bank\"},"
    "{\"id\":\"CH1\",\"case_id\":\"C1\",\"from\":\"ACC-X\",\"to\":\"ACC-Y\",\"amount\":8000,\"at\":\"2026-01-06 12:00:00\",\"source\":\"bank\"},"
    "{\"id\":\"CH2\",\"case_id\":\"C1\",\"from\":\"ACC-Y\",\"to\":\"ACC-Z\",\"amount\":8000,\"at\":\"2026-01-06 12:30:00\",\"source\":\"bank\"},"
    "{\"id\":\"S1\",\"case_id\":\"C1\",\"from\":\"PAYER-S\",\"to\":\"R1\",\"amount\":13000,\"at\":\"2026-01-07 09:00:00\",\"source\":\"bank\"},"
    "{\"id\":\"S2\",\"case_id\":\"C1\",\"from\":\"PAYER-S\",\"to\":\"R2\",\"amount\":13000,\"at\":\"2026-01-07 09:10:00\",\"source\":\"bank\"},"
    "{\"id\":\"S3\",\"case_id\":\"C1\",\"from\":\"PAYER-S\",\"to\":\"R3\",\"amount\":13000,\"at\":\"2026-01-07 09:20:00\",\"source\":\"bank\"},"
    "{\"id\":\"S4\",\"case_id\":\"C1\",\"from\":\"PAYER-S\",\"to\":\"R4\",\"amount\":13000,\"at\":\"2026-01-07 09:30:00\",\"source\":\"bank\"}"
    "]"
    "}";

static const char* kJsonCase3Quiet =
    "{"
    "\"cases\":[{\"id\":\"C1\",\"case_no\":\"XZ-2026-299\"}],"
    "\"persons\":[{\"id\":\"P1\",\"name\":\"甲\",\"phone\":\"13800138000\",\"case_ids\":[\"C1\"]}],"
    "\"transactions\":["
    "{\"id\":\"F1\",\"case_id\":\"C1\",\"from\":\"OTHER1\",\"to\":\"OTHER2\",\"amount\":100,\"at\":\"2026-02-01 10:00:00\",\"source\":\"bank\"},"
    "{\"id\":\"F2\",\"case_id\":\"C1\",\"from\":\"OTHER1\",\"to\":\"OTHER3\",\"amount\":200,\"at\":\"2026-02-01 10:10:00\",\"source\":\"bank\"},"
    "{\"id\":\"F3\",\"case_id\":\"C1\",\"from\":\"OTHER4\",\"to\":\"OTHER5\",\"amount\":300,\"at\":\"2026-02-01 10:20:00\",\"source\":\"bank\"}"
    "]"
    "}";

static void Test3_FinanceSignals(void) {
    char* err = NULL;
    cJSON* res;
    cJSON* in;
    cJSON* sig;
    printf("\n[用例3] 资金异常：高频 / 循环 / 拆分 / 关键账户\n");
    res = RunAnalyze(kJsonCase3, &err);
    CHECK(res != NULL && err == NULL, "分析成功返回合法 JSON");
    if (!res) { free(err); return; }
    in = cJSON_Parse(kJsonCase3);

    /* 高频交易群：T1..T6 */
    sig = FindSigByRef(res, "finance_signals", "high_frequency", "T1");
    CHECK(sig != NULL, "命中 24h 高频交易群信号");
    if (sig) {
        cJSON* refs = ArrOf(sig, "refs");
        int i, all = 1;
        for (i = 1; i <= 6; i++) {
            char id[8];
            snprintf(id, sizeof(id), "T%d", i);
            if (!JsonHasStr(refs, id)) all = 0;
        }
        CHECK(all, "高频信号 refs 覆盖真实交易 T1..T6");
        CHECK(JsonHasStr(ArrOf(sig, "entities"), "P1"), "高频信号关联到人员 P1（手机号匹配）");
    }

    /* 循环转账：A→B→C→A */
    sig = FindSigByRef(res, "finance_signals", "cycle", "CY1");
    CHECK(sig != NULL, "命中 A→B→C→A 循环转账信号");
    if (sig) {
        cJSON* refs = ArrOf(sig, "refs");
        cJSON* ents = ArrOf(sig, "entities");
        cJSON* amt = cJSON_GetObjectItemCaseSensitive(sig, "amount_total");
        CHECK(refs && cJSON_GetArraySize(refs) == 3 &&
              JsonHasStr(refs, "CY1") && JsonHasStr(refs, "CY2") && JsonHasStr(refs, "CY3"),
              "循环信号 refs 恰为 CY1/CY2/CY3");
        CHECK(ents && JsonHasStr(ents, "ACC-A") && JsonHasStr(ents, "ACC-B") && JsonHasStr(ents, "ACC-C"),
              "循环信号 entities 含 ACC-A/B/C");
        CHECK(amt && cJSON_IsNumber(amt) && amt->valuedouble >= 29999.9 && amt->valuedouble <= 30000.1,
              "循环信号 amount_total=30000");
    }
    /* 链式 X→Y→Z 无环不误报 */
    {
        cJSON* arr = ArrOf(res, "finance_signals");
        cJSON* sg;
        int badCycle = 0;
        cJSON_ArrayForEach(sg, arr) {
            if (strcmp(StrOf(sg, "type") ? StrOf(sg, "type") : "", "cycle") == 0) {
                if (JsonHasStr(ArrOf(sg, "refs"), "CH1") || JsonHasStr(ArrOf(sg, "refs"), "CH2"))
                    badCycle = 1;
            }
        }
        CHECK(!badCycle, "无环链式转账 CH1/CH2 未误报为循环");
    }

    /* 拆分转账：PAYER-S 同日 4 笔 13000 → R1..R4 */
    sig = FindSigByRef(res, "finance_signals", "structuring", "S1");
    CHECK(sig != NULL, "命中同日拆分转账信号");
    if (sig) {
        cJSON* refs = ArrOf(sig, "refs");
        cJSON* ents = ArrOf(sig, "entities");
        cJSON* amt = cJSON_GetObjectItemCaseSensitive(sig, "amount_total");
        CHECK(refs && cJSON_GetArraySize(refs) == 4 &&
              JsonHasStr(refs, "S1") && JsonHasStr(refs, "S2") &&
              JsonHasStr(refs, "S3") && JsonHasStr(refs, "S4"),
              "拆分信号 refs 恰为 S1..S4");
        CHECK(ents && JsonHasStr(ents, "PAYER-S") && JsonHasStr(ents, "R1") && JsonHasStr(ents, "R4"),
              "拆分信号 entities 含付款方与收款方");
        CHECK(amt && cJSON_IsNumber(amt) && amt->valuedouble >= 51999.9 && amt->valuedouble <= 52000.1,
              "拆分信号 amount_total=52000");
    }

    /* 关键账户关联：P1 手机号匹配 T1..T6 */
    {
        cJSON* arr = ArrOf(res, "finance_signals");
        cJSON* sg;
        cJSON* ka = NULL;
        cJSON_ArrayForEach(sg, arr) {
            const char* t = StrOf(sg, "type");
            if (t && strcmp(t, "key_account") == 0 && JsonHasStr(ArrOf(sg, "entities"), "P1")) {
                cJSON* refs = ArrOf(sg, "refs");
                if (refs && cJSON_GetArraySize(refs) == 6 && JsonHasStr(refs, "T1") && JsonHasStr(refs, "T6")) {
                    ka = sg;
                    break;
                }
            }
        }
        CHECK(ka != NULL, "命中与案件人员 P1 关联的 key_account 信号（refs=T1..T6）");
    }
    CHECK(NumOf(cJSON_GetObjectItemCaseSensitive(res, "stats"), "finance_signals", 0) >= 4,
          "stats.finance_signals 统计与数组一致（>=4）");
    CHECK(ArrSize(res, "comm_signals") == 0, "无 communications 时 comm_signals 为空数组");
    CHECK(ValidateAllRefs(res, in, "case3"), "用例3 全部输出引用 ID/主体均可追溯至输入");

    cJSON_Delete(in);
    cJSON_Delete(res);
    free(err);

    /* 不足阈值不误报 */
    err = NULL;
    res = RunAnalyze(kJsonCase3Quiet, &err);
    CHECK(res != NULL && err == NULL, "不足阈值数据集分析成功");
    if (res) {
        cJSON* in2 = cJSON_Parse(kJsonCase3Quiet);
        CHECK(ArrSize(res, "finance_signals") == 0, "未达阈值时 finance_signals 为空（无高频/循环/拆分/关键账户误报）");
        CHECK(ArrSize(res, "comm_signals") == 0, "无通信数据时 comm_signals 为空");
        CHECK(ValidateAllRefs(res, in2, "case3-quiet"), "安静数据集引用校验通过");
        cJSON_Delete(in2);
        cJSON_Delete(res);
    }
    free(err);
}

static const char* kJsonComm =
    "{"
    "\"cases\":[{\"id\":\"C1\",\"case_no\":\"XZ-2026-301\",\"title\":\"通信异常测试案\"}],"
    "\"persons\":[{\"id\":\"P1\",\"name\":\"甲\",\"phone\":\"13800138000\",\"case_ids\":[\"C1\"]}],"
    "\"communications\":["
    "{\"id\":\"K1\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000009\",\"type\":\"call\",\"at\":\"2026-03-01 23:30:00\",\"duration\":60,\"summary\":\"深夜通话\"},"
    "{\"id\":\"K2\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000009\",\"type\":\"call\",\"at\":\"2026-03-02 00:15:00\",\"duration\":90},"
    "{\"id\":\"K3\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000009\",\"type\":\"sms\",\"at\":\"2026-03-02 01:05:00\",\"duration\":0},"
    "{\"id\":\"K4\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000009\",\"type\":\"call\",\"at\":\"2026-03-02 10:00:00\",\"duration\":30},"
    "{\"id\":\"K5\",\"case_id\":\"C1\",\"from\":\"13800138000\",\"to\":\"13900000009\",\"type\":\"call\",\"at\":\"2026-03-02 12:00:00\",\"duration\":45}"
    "]"
    "}";

static void Test3b_CommSignals(void) {
    char* err = NULL;
    cJSON* res;
    cJSON* in;
    cJSON* sig;
    printf("\n[用例3b] 通信异常：高频联系 / 深夜占比 / 案件人员关联\n");
    res = RunAnalyze(kJsonComm, &err);
    CHECK(res != NULL && err == NULL, "通信数据集分析成功");
    if (!res) { free(err); return; }
    in = cJSON_Parse(kJsonComm);

    sig = FindSigByRef(res, "comm_signals", "high_frequency", "K1");
    CHECK(sig != NULL, "命中高频联系对信号（5 条 >= 阈值 5）");
    if (sig) {
        cJSON* refs = ArrOf(sig, "refs");
        CHECK(refs && cJSON_GetArraySize(refs) == 5 && JsonHasStr(refs, "K5"), "高频联系 refs 为 K1..K5");
    }
    sig = FindSigByRef(res, "comm_signals", "night_high_ratio", "K1");
    CHECK(sig != NULL, "命中深夜时段占比高信号");
    if (sig) {
        cJSON* refs = ArrOf(sig, "refs");
        cJSON* ratio = cJSON_GetObjectItemCaseSensitive(sig, "ratio");
        CHECK(refs && cJSON_GetArraySize(refs) == 3 && JsonHasStr(refs, "K3"), "深夜信号 refs 为深夜通信 K1..K3");
        CHECK(ratio && cJSON_IsNumber(ratio) && ratio->valuedouble >= 0.59 && ratio->valuedouble <= 0.61,
              "深夜信号 ratio=0.6");
    }
    sig = FindSigByRef(res, "comm_signals", "core_person_link", "K1");
    CHECK(sig != NULL && JsonHasStr(ArrOf(sig, "entities"), "P1"),
          "命中与案件人员 P1 关联的通信信号");
    CHECK(ValidateAllRefs(res, in, "comm"), "通信信号全部引用 ID 可追溯至输入");

    cJSON_Delete(in);
    cJSON_Delete(res);
    free(err);
}

/* ================================================================== */
/* 用例 4：空 / 单案 / 非法 JSON                                       */
/* ================================================================== */
static void Test4_EmptySingleInvalid(void) {
    char* err = NULL;
    cJSON* res;
    printf("\n[用例4] 空输入 / 单案 / 非法 JSON / 顶层非对象\n");

    err = NULL;
    res = RunAnalyze("{}", &err);
    CHECK(res != NULL && err == NULL, "空对象 {} 分析成功");
    if (res) {
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(res, "ok")), "空对象 ok=true");
        CHECK(ArrSize(res, "cross_case_links") == 0, "空对象 cross_case_links=[]");
        CHECK(ArrSize(res, "suspect_case_clusters") == 0, "空对象 suspect_case_clusters=[]");
        CHECK(ArrSize(res, "trajectories") == 0, "空对象 trajectories=[]");
        CHECK(ArrSize(res, "time_location_conflicts") == 0, "空对象 time_location_conflicts=[]");
        CHECK(ArrSize(res, "finance_signals") == 0, "空对象 finance_signals=[]");
        CHECK(ArrSize(res, "comm_signals") == 0, "空对象 comm_signals=[]");
        CHECK(ArrSize(res, "disclaimers") >= 2, "空对象仍含 disclaimers");
        cJSON_Delete(res);
    }
    free(err);

    err = NULL;
    res = RunAnalyze(
        "{\"cases\":[{\"id\":\"C1\",\"case_no\":\"XZ-SINGLE-1\"}],"
        "\"persons\":[{\"id\":\"P1\",\"name\":\"甲\",\"phone\":\"13800138000\",\"case_ids\":[\"C1\"]}],"
        "\"vehicles\":[{\"id\":\"V1\",\"plate\":\"京A00001\",\"case_ids\":[\"C1\"]}]}",
        &err);
    CHECK(res != NULL && err == NULL, "单案数据含缺失字段容错成功");
    if (res) {
        CHECK(NumOf(res, "case_count", -1) == 1, "单案 case_count=1");
        CHECK(ArrSize(res, "cross_case_links") == 0, "单案无跨案链接且单实体不成链");
        CHECK(ArrSize(res, "suspect_case_clusters") == 0, "单案无案件簇");
        CHECK(ArrSize(res, "finance_signals") == 0, "单案无交易时 finance_signals=[]");
        CHECK(ArrSize(res, "comm_signals") == 0, "单案无通信时 comm_signals=[]");
        cJSON_Delete(res);
    }
    free(err);

    err = NULL;
    res = RunAnalyze("{not valid json", &err);
    CHECK(res == NULL && err != NULL, "非法 JSON 返回 NULL 且 err_out 非空");
    free(err);

    err = NULL;
    res = RunAnalyze("[]", &err);
    CHECK(res == NULL && err != NULL, "顶层数组返回错误");
    free(err);

    err = NULL;
    res = RunAnalyze(NULL, &err);
    CHECK(res == NULL && err != NULL, "NULL 输入返回错误");
    free(err);

    err = NULL;
    {
        char* txt = LinkageSummaryText("{bad", &err);
        CHECK(txt == NULL && err != NULL, "SummaryText 非法 JSON 返回错误");
        free(txt);
        free(err);
    }
    err = NULL;
    {
        char* txt = LinkageSummaryText("{}", &err);
        CHECK(txt != NULL && err == NULL, "SummaryText 空对象仍返回文本");
        if (txt) {
            CHECK(strstr(txt, "不构成事实认定") != NULL && strstr(txt, "须人工核实") != NULL,
                  "SummaryText 空对象仍包含免责声明");
            LinkageFree(txt);
        }
        free(err);
    }
}

/* ================================================================== */
/* 用例 5：中文简报 SummaryText                                        */
/* ================================================================== */
static void Test5_SummaryText(void) {
    char* err = NULL;
    char* txt;
    printf("\n[用例5] SummaryText 中文简报\n");

    err = NULL;
    txt = LinkageSummaryText(kJsonCase1, &err);
    CHECK(txt != NULL && err == NULL, "用例1 数据生成简报成功");
    if (txt) {
        CHECK(strstr(txt, "XZ-2026-001") != NULL && strstr(txt, "XZ-2026-002") != NULL,
              "简报包含串并案件的真实 case_no");
        CHECK(strstr(txt, "身份证号") != NULL && strstr(txt, "110101199001011234") != NULL,
              "简报包含共享键类型与规范化键值");
        CHECK(strstr(txt, "P1") != NULL && strstr(txt, "P2") != NULL, "简报引用真实人员 ID");
        CHECK(strstr(txt, "不构成事实认定") != NULL && strstr(txt, "须人工核实") != NULL &&
              strstr(txt, "configuration") != NULL, "简报包含免责声明与配置提示");
        LinkageFree(txt);
    }
    free(err);

    err = NULL;
    txt = LinkageSummaryText(kJsonCase3, &err);
    CHECK(txt != NULL && err == NULL, "用例3 数据生成简报成功");
    if (txt) {
        CHECK(strstr(txt, "XZ-2026-201") != NULL, "资金简报包含 case_no");
        CHECK(strstr(txt, "循环转账") != NULL && strstr(txt, "CY1") != NULL,
              "资金简报包含循环转账类型与真实交易 CY1");
        CHECK(strstr(txt, "拆分转账") != NULL && strstr(txt, "PAYER-S") != NULL,
              "资金简报包含拆分转账与付款方");
        CHECK(strstr(txt, "关键账户关联") != NULL && strstr(txt, "P1") != NULL,
              "资金简报包含关键账户关联与人员 P1");
        CHECK(strstr(txt, "高频交易") != NULL, "资金简报包含高频交易");
        LinkageFree(txt);
    }
    free(err);

    err = NULL;
    txt = LinkageSummaryText(kJsonCase2, &err);
    CHECK(txt != NULL && err == NULL, "用例2 数据生成简报成功");
    if (txt) {
        CHECK(strstr(txt, "时空冲突") != NULL && strstr(txt, "北京西站") != NULL &&
              strstr(txt, "E1") != NULL && strstr(txt, "E2") != NULL,
              "时空简报包含冲突地点与真实事件 ID");
        CHECK(strstr(txt, "不构成事实认定") != NULL, "时空简报包含免责声明");
        LinkageFree(txt);
    }
    free(err);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 犀照 跨案串并 / 时空轨迹 / 通信资金异常分析 测试 ===\n");
    Test1_CrossCaseLinks();
    Test2_TrajectoryConflicts();
    Test3_FinanceSignals();
    Test3b_CommSignals();
    Test4_EmptySingleInvalid();
    Test5_SummaryText();
    printf("\n=== 结果：PASS %d FAIL %d ===\n", g_pass, g_fail);
    if (g_fail == 0) printf("PASS %d FAIL 0\n", g_pass);
    return g_fail == 0 ? 0 : 1;
}
