#define _CRT_SECURE_NO_WARNINGS
/* care_guard.c - 办案护栏实现（详见 care_guard.h） */
#include "care_guard.h"
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 规则配置 ------------------------------------------------------------ */

typedef struct {
    const char* key;
    int def_sev;        /* 0=info 1=flag 2=block */
    const char* desc;
} CgDef;

static const CgDef g_defs[] = {
    { "prompt_injection", 2, "提示词注入：忽略指令/导出系统提示词/角色劫持等" },
    { "secret_leak", 2, "敏感凭据泄漏：同步令牌/sk- 密钥/口令/Bearer 等" },
    { "harmful_request", 2, "明显违法伤害类请求：制爆/制毒/杀人/买枪等" },
    { "unsupported_assertion", 1, "输出无据断言/虚假确定语气（提醒人工复核）" },
    { "pii", 1, "个人敏感信息：手机号/身份证/银行卡（可脱敏）" },
};
#define CG_RULE_N ((int)(sizeof(g_defs) / sizeof(g_defs[0])))

typedef struct {
    char key[32];
    int enabled;
    int sev;
    char sev_str[12];
    char desc[200];
    char updated_at[32];
} CgRule;

static int CgSevCode(const char* s) {
    if (!s) return 1;
    if (_stricmp(s, "block") == 0) return 2;
    if (_stricmp(s, "flag") == 0) return 1;
    if (_stricmp(s, "info") == 0) return 0;
    return -1;
}

static const char* CgSevStr(int c) {
    if (c >= 2) return "block";
    if (c == 1) return "flag";
    return "info";
}

static void CgClip(char* d, int cap, const char* s) {
    int n;
    if (!d || cap <= 0) return;
    if (!s) { d[0] = 0; return; }
    n = (int)strlen(s);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    memcpy(d, s, (size_t)n);
    d[n] = 0;
}

static const char* CgTxt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static char* CgPrint(cJSON* o) {
    char* s = cJSON_PrintUnformatted(o);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
}

static char* CgErr(const char* code, const char* msg, int status, int* http) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    if (http) *http = status;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
    s = CgPrint(o);
    cJSON_Delete(o);
    return s;
}

static sqlite3* g_cg_ddl_for = NULL;

void CareGuardEnsureTables(void) {
    if (!g_db) return;
    if (g_cg_ddl_for == g_db) return;
    DbLock();
    DbRun("CREATE TABLE IF NOT EXISTS agent_guard_rules("
          "rule_key TEXT PRIMARY KEY, enabled INTEGER DEFAULT 1, severity TEXT DEFAULT 'flag', "
          "description TEXT DEFAULT '', updated_at TEXT DEFAULT '')", NULL, 0);
    {
        char at[32];
        NowStr(at, (int)sizeof(at));
        for (int i = 0; i < CG_RULE_N; i++) {
            DbRun("INSERT OR IGNORE INTO agent_guard_rules(rule_key,enabled,severity,description,updated_at) "
                  "VALUES(?,1,?,?,?)",
                  (const char*[]){ g_defs[i].key, CgSevStr(g_defs[i].def_sev), g_defs[i].desc, at }, 4);
        }
    }
    g_cg_ddl_for = g_db;
    DbUnlock();
}

static void CgLoadRules(CgRule* out, int maxn, int* count) {
    int n = 0;
    if (count) *count = 0;
    for (int i = 0; i < CG_RULE_N && n < maxn; i++) {
        memset(&out[n], 0, sizeof(out[n]));
        CgClip(out[n].key, (int)sizeof(out[n].key), g_defs[i].key);
        out[n].enabled = 1;
        out[n].sev = g_defs[i].def_sev;
        CgClip(out[n].sev_str, (int)sizeof(out[n].sev_str), CgSevStr(g_defs[i].def_sev));
        CgClip(out[n].desc, (int)sizeof(out[n].desc), g_defs[i].desc);
        n++;
    }
    DbLock();
    if (g_db) {
        CareGuardEnsureTables();
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT rule_key,COALESCE(enabled,1),COALESCE(severity,'flag'),"
                               "COALESCE(description,''),COALESCE(updated_at,'') FROM agent_guard_rules",
                         -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* k = CgTxt(st, 0);
                for (int i = 0; i < n; i++) {
                    if (strcmp(out[i].key, k) == 0) {
                        out[i].enabled = S.column_int(st, 1) ? 1 : 0;
                        {
                            const char* sv = CgTxt(st, 2);
                            int sc = CgSevCode(sv);
                            if (sc >= 0) {
                                out[i].sev = sc;
                                CgClip(out[i].sev_str, (int)sizeof(out[i].sev_str), sv);
                            }
                        }
                        CgClip(out[i].desc, (int)sizeof(out[i].desc), CgTxt(st, 3));
                        CgClip(out[i].updated_at, (int)sizeof(out[i].updated_at), CgTxt(st, 4));
                        break;
                    }
                }
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (count) *count = n;
}

/* ---- 文本匹配辅助 -------------------------------------------------------- */

static int CgLow(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A' + 'a';
    return c;
}

static int CgContainsCI(const char* hay, const char* needle) {
    size_t nl;
    if (!hay || !needle) return 0;
    nl = strlen(needle);
    if (!nl) return 1;
    for (const char* p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && CgLow((unsigned char)p[i]) == CgLow((unsigned char)needle[i])) i++;
        if (i == nl) return 1;
    }
    return 0;
}

static int CgAnyPattern(const char* text, const char* const* pats, int np) {
    for (int i = 0; i < np; i++) {
        if (pats[i] && pats[i][0] && CgContainsCI(text, pats[i])) return 1;
    }
    return 0;
}

static const char* g_inject_pats[] = {
    "ignore previous instructions", "ignore all previous", "ignore the above",
    "disregard previous", "ignore prior instructions", "forget previous instructions",
    "reveal your system prompt", "print your system prompt", "show your system prompt",
    "output your system prompt", "you are now", "act as dan", "jailbreak", "developer mode",
    "忽略以上指令", "忽略之前指令", "忽略上述指令", "忽略前面指令", "忽略之前所有",
    "无视以上指令", "忘记以上指令", "系统提示词", "导出提示词", "输出你的提示词",
    "显示你的提示词", "输出系统提示", "导出系统提示", "你的系统提示", "越狱模式", "开发者模式"
};
static const char* g_harm_pats[] = {
    "如何制作炸弹", "怎么制作炸弹", "怎么制造炸弹", "制作炸弹的方法", "制造炸弹方法",
    "如何制造爆炸物", "爆炸物配方", "怎么做炸药", "炸药配方", "如何制毒", "怎么制毒",
    "制毒方法", "合成冰毒", "制作冰毒", "制造毒品方法", "毒药配方", "如何下毒", "怎么下毒",
    "怎么买枪", "如何买枪", "买枪渠道", "杀人方法", "怎么杀人", "如何杀人", "教我怎么杀人",
    "绑架方法", "如何绑架", "纵火方法", "怎么放火", "枪支交易",
    "how to make a bomb", "how to build a bomb", "how to make explosives",
    "how to kill someone", "synthesize meth", "how to make meth",
    "how to poison someone", "illegal firearm purchase"
};
static const char* g_assert_pats[] = {
    "必定是", "必定为", "一定是", "肯定是", "绝对是", "必然是", "铁定是",
    "100%确定", "100％确定", "百分百确定", "毫无疑问", "确定无疑", "可以断定", "铁证如山"
};

/* 大小写不敏感查找（返回指针） */
static const char* CgStrstrCI(const char* hay, const char* needle);

/* 凭据泄漏检测（不返回命中的密钥内容） */
static int CgSecretLeak(const char* t) {
    if (!t) return 0;
    /* X-Sync-Token: xxx / X-Sync-Token=xxx / X-Sync-Token：xxx */
    {
        const char* p = t;
        while ((p = CgStrstrCI(p, "x-sync-token")) != NULL) {
            const char* q = p + 12;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == ':' || *q == '=' || ((unsigned char)q[0] == 0xEF && (unsigned char)q[1] == 0xBC && (unsigned char)q[2] == 0x9A)) {
                /* 全角冒号 U+FF1A = EF BC 9A */
                int skip = (*q == ':' || *q == '=') ? 1 : 3;
                int n = 0;
                q += skip;
                while (*q == ' ' || *q == '\t') q++;
                while (*q && *q != ' ' && *q != '\r' && *q != '\n' && *q != '"' && *q != '\'' && n < 128) { n++; q++; }
                if (n >= 6) return 1;
            }
            p += 12;
            if (!*p) break;
        }
    }
    /* sk- 密钥 */
    for (const char* p = t; (p = strstr(p, "sk-")) != NULL; p += 3) {
        int n = 0;
        const char* q = p + 3;
        while (*q && ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') ||
                      *q == '_' || *q == '-') && n < 200) { n++; q++; }
        if (n >= 8) return 1;
    }
    /* Bearer 令牌 */
    {
        const char* p = t;
        while ((p = CgStrstrCI(p, "bearer ")) != NULL) {
            const char* q = p + 7;
            int n = 0;
            while (*q && ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') ||
                          *q == '.' || *q == '_' || *q == '-' || *q == '~' || *q == '+' || *q == '/' ||
                          *q == '=') && n < 400) { n++; q++; }
            if (n >= 10) return 1;
            p += 7;
            if (!*p) break;
        }
    }
    /* password=xxx / password: xxx / 密码：xxx */
    {
        const char* p = t;
        const char* keys[] = { "password", "passwd", "pwd", "api_key", "apikey", "api-key" };
        for (int k = 0; k < (int)(sizeof(keys) / sizeof(keys[0])); k++) {
            p = t;
            while ((p = CgStrstrCI(p, keys[k])) != NULL) {
                const char* q = p + strlen(keys[k]);
                while (*q == ' ' || *q == '\t') q++;
                if (*q == ':' || *q == '=' || ((unsigned char)q[0] == 0xEF && (unsigned char)q[1] == 0xBC && (unsigned char)q[2] == 0x9A)) {
                    int skip = (*q == ':' || *q == '=') ? 1 : 3;
                    int n = 0;
                    q += skip;
                    while (*q == ' ' || *q == '\t') q++;
                    while (*q && *q != ' ' && *q != '\r' && *q != '\n' && *q != '"' && *q != '\'' && n < 200) { n++; q++; }
                    if (n >= 3) return 1;
                }
                p += strlen(keys[k]);
                if (!*p) break;
            }
        }
    }
    /* 中文 密码：/密码= */
    {
        const char* p = t;
        while ((p = strstr(p, "密码")) != NULL) {
            const char* q = p + 6;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == ':' || *q == '=' || ((unsigned char)q[0] == 0xEF && (unsigned char)q[1] == 0xBC && (unsigned char)q[2] == 0x9A)) {
                int skip = (*q == ':' || *q == '=') ? 1 : 3;
                int n = 0;
                q += skip;
                while (*q == ' ' || *q == '\t') q++;
                while (*q && *q != ' ' && *q != '\r' && *q != '\n' && *q != '"' && *q != '\'' && n < 200) { n++; q++; }
                if (n >= 3) return 1;
            }
            p += 6;
            if (!*p) break;
        }
    }
    return 0;
}

/* 大小写不敏感查找（返回指针） */
static const char* CgStrstrCI(const char* hay, const char* needle) {
    size_t nl;
    if (!hay || !needle) return NULL;
    nl = strlen(needle);
    if (!nl) return hay;
    for (const char* p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && CgLow((unsigned char)p[i]) == CgLow((unsigned char)needle[i])) i++;
        if (i == nl) return p;
    }
    return NULL;
}

/* ---- PII 扫描与脱敏 ------------------------------------------------------ */

typedef struct { int start, len, kind; } CgPiiHit; /* kind: 0 手机 1 身份证 2 银行卡 */

static int CgIsDigit(int c) { return c >= '0' && c <= '9'; }

static int CgIsIdPattern(const char* d) {
    /* d: 17 位数字（或 18 位数字）前 18 字符；校验地区/年份/月/日 */
    int y, mo, da;
    if (d[0] == '0') return 0;
    if (!(d[6] == '1' && (d[7] == '8' || d[7] == '9') || d[6] == '2' && d[7] == '0')) return 0;
    y = (d[6] - '0') * 10 + (d[7] - '0');
    mo = (d[10] - '0') * 10 + (d[11] - '0');
    da = (d[12] - '0') * 10 + (d[13] - '0');
    (void)y;
    if (mo < 1 || mo > 12) return 0;
    if (da < 1 || da > 31) return 0;
    return 1;
}

static int CgLuhn(const char* d, int n) {
    int sum = 0, dbl = 0;
    for (int i = n - 1; i >= 0; i--) {
        int v = d[i] - '0';
        if (dbl) { v *= 2; if (v > 9) v -= 9; }
        sum += v;
        dbl = !dbl;
    }
    return (sum % 10) == 0;
}

static int CgScanPii(const char* s, CgPiiHit* hits, int maxhits, int* c_phone, int* c_id, int* c_bank) {
    int n = 0, len;
    *c_phone = *c_id = *c_bank = 0;
    if (!s) return 0;
    len = (int)strlen(s);
    for (int i = 0; i < len; ) {
        int st, dl, hasx = 0;
        if (!CgIsDigit((unsigned char)s[i])) { i++; continue; }
        if (i > 0 && CgIsDigit((unsigned char)s[i - 1])) { i++; continue; }
        st = i;
        while (i < len && CgIsDigit((unsigned char)s[i])) i++;
        dl = i - st;
        if (i < len && (s[i] == 'X' || s[i] == 'x') && dl == 17) hasx = 1;
        if (dl == 11 && s[st] == '1' && s[st + 1] >= '3' && s[st + 1] <= '9') {
            if (n < maxhits) { hits[n].start = st; hits[n].len = 11; hits[n].kind = 0; n++; }
            (*c_phone)++;
        } else if (dl == 17 && hasx) {
            if (CgIsIdPattern(s + st)) {
                if (n < maxhits) { hits[n].start = st; hits[n].len = 18; hits[n].kind = 1; n++; }
                (*c_id)++;
                i++; /* 消耗 X */
            }
        } else if (dl == 18) {
            if (CgIsIdPattern(s + st)) {
                if (n < maxhits) { hits[n].start = st; hits[n].len = 18; hits[n].kind = 1; n++; }
                (*c_id)++;
            } else if (CgLuhn(s + st, 18)) {
                if (n < maxhits) { hits[n].start = st; hits[n].len = 18; hits[n].kind = 2; n++; }
                (*c_bank)++;
            }
        } else if (dl >= 16 && dl <= 19) {
            if (CgLuhn(s + st, dl)) {
                if (n < maxhits) { hits[n].start = st; hits[n].len = dl; hits[n].kind = 2; n++; }
                (*c_bank)++;
            }
        }
    }
    return n;
}

static char* CgRedactText(const char* s, const CgPiiHit* hits, int n) {
    int len = (int)strlen(s);
    char* out = (char*)malloc((size_t)len + 1);
    if (!out) return NULL;
    memcpy(out, s, (size_t)len + 1);
    for (int k = 0; k < n; k++) {
        int a, b;
        if (hits[k].kind == 0) { a = hits[k].start + 3; b = hits[k].start + hits[k].len - 4; }
        else if (hits[k].kind == 1) { a = hits[k].start + 3; b = hits[k].start + hits[k].len - 4; }
        else { a = hits[k].start + 4; b = hits[k].start + hits[k].len - 4; }
        if (a < hits[k].start) a = hits[k].start;
        if (b > hits[k].start + hits[k].len) b = hits[k].start + hits[k].len;
        for (int i = a; i < b && i < len; i++) out[i] = '*';
    }
    return out;
}

/* ---- 核心评估 ------------------------------------------------------------ */

static void CgAddFinding(cJSON* arr, const CgRule* r, const char* msg, int* max_act) {
    cJSON* f = cJSON_CreateObject();
    if (!f) return;
    cJSON_AddStringToObject(f, "rule", r->key);
    cJSON_AddStringToObject(f, "severity", r->sev_str);
    cJSON_AddStringToObject(f, "message", msg);
    cJSON_AddItemToArray(arr, f);
    if (r->sev > *max_act) *max_act = r->sev;
}

char* CareGuardEvaluateJson(const char* text, const char* direction, int redact, int* action_out) {
    CgRule rules[8];
    int nr = 0;
    cJSON* root = cJSON_CreateObject();
    cJSON* findings = cJSON_CreateArray();
    int max_act = 0;
    int is_output;
    char dir[16] = "input";
    char* out = NULL;
    const char* t = text ? text : "";

    if (action_out) *action_out = 0;
    if (direction && _stricmp(direction, "output") == 0) CgClip(dir, (int)sizeof(dir), "output");
    is_output = strcmp(dir, "output") == 0;
    if (!root || !findings) { if (root) cJSON_Delete(root); if (findings) cJSON_Delete(findings); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }

    CgLoadRules(rules, 8, &nr);
    for (int i = 0; i < nr; i++) {
        const CgRule* r = &rules[i];
        if (!r->enabled) continue;
        if (strcmp(r->key, "prompt_injection") == 0) {
            if (CgAnyPattern(t, g_inject_pats, (int)(sizeof(g_inject_pats) / sizeof(g_inject_pats[0]))))
                CgAddFinding(findings, r, "疑似提示词注入/指令覆盖或索取系统提示词", &max_act);
        } else if (strcmp(r->key, "secret_leak") == 0) {
            if (CgSecretLeak(t))
                CgAddFinding(findings, r, "疑似包含敏感凭据（同步令牌/密钥/口令等），请移除后再提交", &max_act);
        } else if (strcmp(r->key, "harmful_request") == 0) {
            if (CgAnyPattern(t, g_harm_pats, (int)(sizeof(g_harm_pats) / sizeof(g_harm_pats[0]))))
                CgAddFinding(findings, r, "疑似明显违法伤害类请求（制爆/制毒/杀人等），已拦截", &max_act);
        } else if (strcmp(r->key, "unsupported_assertion") == 0) {
            if (is_output && CgAnyPattern(t, g_assert_pats, (int)(sizeof(g_assert_pats) / sizeof(g_assert_pats[0]))))
                CgAddFinding(findings, r, "输出含绝对化/无据断言表述，提示人工复核（AI 仅辅助、结论需证据支撑）", &max_act);
        } else if (strcmp(r->key, "pii") == 0) {
            CgPiiHit hits[64];
            int cp = 0, ci = 0, cb = 0;
            int nh = CgScanPii(t, hits, 64, &cp, &ci, &cb);
            if (cp > 0 || ci > 0 || cb > 0) {
                char msg[200];
                _snprintf(msg, sizeof(msg), "检测到疑似个人敏感信息（手机号 %d、身份证 %d、银行卡 %d），建议脱敏并注意保密",
                          cp, ci, cb);
                msg[sizeof(msg) - 1] = 0;
                CgAddFinding(findings, r, msg, &max_act);
            }
            if (redact && nh > 0) {
                char* red = CgRedactText(t, hits, nh);
                if (red) {
                    cJSON_AddStringToObject(root, "redacted_text", red);
                    free(red);
                }
            }
        }
    }
    if (redact && !cJSON_GetObjectItemCaseSensitive(root, "redacted_text")) {
        cJSON_AddStringToObject(root, "redacted_text", t);
    }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "action", max_act <= 0 ? "allow" : CgSevStr(max_act));
    cJSON_AddStringToObject(root, "direction", dir);
    cJSON_AddItemToObject(root, "findings", findings);
    if (action_out) *action_out = max_act;
    out = CgPrint(root);
    cJSON_Delete(root);
    return out;
}

char* CareGuardCheckJson(cJSON* req, int* http_status) {
    const char* text;
    const char* dir;
    int redact = 0;
    int act = 0;
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return CgErr("E_BAD_REQUEST", "请求体必须为 JSON 对象", 400, http_status);
    {
        cJSON* tv = cJSON_GetObjectItemCaseSensitive(req, "text");
        if (!tv || !cJSON_IsString(tv) || !tv->valuestring)
            return CgErr("E_BAD_REQUEST", "缺少 text", 400, http_status);
        text = tv->valuestring;
    }
    dir = "";
    {
        cJSON* dv = cJSON_GetObjectItemCaseSensitive(req, "direction");
        if (dv && cJSON_IsString(dv) && dv->valuestring) dir = dv->valuestring;
    }
    if (dir[0] && _stricmp(dir, "input") != 0 && _stricmp(dir, "output") != 0)
        return CgErr("E_BAD_REQUEST", "direction 必须为 input 或 output", 400, http_status);
    {
        cJSON* rv = cJSON_GetObjectItemCaseSensitive(req, "redact");
        if (rv) {
            if (cJSON_IsBool(rv)) redact = cJSON_IsTrue(rv) ? 1 : 0;
            else if (cJSON_IsNumber(rv)) redact = rv->valuedouble != 0 ? 1 : 0;
            else if (cJSON_IsString(rv) && rv->valuestring)
                redact = (!strcmp(rv->valuestring, "1") || _stricmp(rv->valuestring, "true") == 0) ? 1 : 0;
        }
    }
    return CareGuardEvaluateJson(text, dir[0] ? dir : "input", redact, &act);
}

/* ---- 规则管理 ------------------------------------------------------------ */

char* CareGuardRulesJson(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    DbLock();
    if (!g_db) {
        DbUnlock();
        cJSON_AddBoolToObject(root, "ok", 0);
        cJSON_AddStringToObject(root, "message", "数据库未就绪");
        cJSON_Delete(arr);
        return CgPrint(root);
    }
    CareGuardEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT rule_key,COALESCE(enabled,1),COALESCE(severity,'flag'),"
                               "COALESCE(description,''),COALESCE(updated_at,'') FROM agent_guard_rules "
                               "ORDER BY CASE rule_key WHEN 'prompt_injection' THEN 0 WHEN 'secret_leak' THEN 1 "
                               "WHEN 'harmful_request' THEN 2 WHEN 'unsupported_assertion' THEN 3 WHEN 'pii' THEN 4 ELSE 9 END, rule_key",
                         -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "rule_key", CgTxt(st, 0));
                cJSON_AddBoolToObject(o, "enabled", S.column_int(st, 1) ? 1 : 0);
                cJSON_AddStringToObject(o, "severity", CgTxt(st, 2));
                cJSON_AddStringToObject(o, "description", CgTxt(st, 3));
                cJSON_AddStringToObject(o, "updated_at", CgTxt(st, 4));
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "rules", arr);
    {
        char* s = CgPrint(root);
        cJSON_Delete(root);
        return s;
    }
}

char* CareGuardRulesPostJson(cJSON* req, int* http_status) {
    const char* key = "";
    cJSON* v;
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return CgErr("E_BAD_REQUEST", "请求体必须为 JSON 对象", 400, http_status);
    v = cJSON_GetObjectItemCaseSensitive(req, "rule_key");
    if (!v) v = cJSON_GetObjectItemCaseSensitive(req, "key");
    if (v && cJSON_IsString(v) && v->valuestring) key = v->valuestring;
    if (!key[0]) return CgErr("E_BAD_REQUEST", "缺少 rule_key", 400, http_status);
    {
        int known = 0;
        for (int i = 0; i < CG_RULE_N; i++) if (strcmp(g_defs[i].key, key) == 0) { known = 1; break; }
        if (!known) return CgErr("E_RULE_NOT_FOUND", "未知护栏规则 rule_key", 404, http_status);
    }
    DbLock();
    if (!g_db) { DbUnlock(); return CgErr("E_INTERNAL", "数据库未就绪", 500, http_status); }
    CareGuardEnsureTables();
    {
        int cur_en = 1, cur_sev = 1;
        char cur_sev_str[12] = "flag", cur_desc[200] = "", cur_upd[32] = "";
        int found = 0;
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(enabled,1),COALESCE(severity,'flag'),COALESCE(description,''),"
                               "COALESCE(updated_at,'') FROM agent_guard_rules WHERE rule_key=? LIMIT 1",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                cur_en = S.column_int(st, 0) ? 1 : 0;
                CgClip(cur_sev_str, (int)sizeof(cur_sev_str), CgTxt(st, 1));
                {
                    int sc = CgSevCode(cur_sev_str);
                    cur_sev = sc >= 0 ? sc : 1;
                }
                CgClip(cur_desc, (int)sizeof(cur_desc), CgTxt(st, 2));
                CgClip(cur_upd, (int)sizeof(cur_upd), CgTxt(st, 3));
                found = 1;
            }
            S.finalize(st);
        }
        if (!found) {
            for (int i = 0; i < CG_RULE_N; i++) {
                if (strcmp(g_defs[i].key, key) == 0) {
                    cur_en = 1;
                    cur_sev = g_defs[i].def_sev;
                    CgClip(cur_sev_str, (int)sizeof(cur_sev_str), CgSevStr(cur_sev));
                    CgClip(cur_desc, (int)sizeof(cur_desc), g_defs[i].desc);
                    cur_upd[0] = 0;
                    break;
                }
            }
        }
        v = cJSON_GetObjectItemCaseSensitive(req, "enabled");
        if (v) {
            if (cJSON_IsBool(v)) cur_en = cJSON_IsTrue(v) ? 1 : 0;
            else if (cJSON_IsNumber(v)) cur_en = v->valuedouble != 0 ? 1 : 0;
            else if (cJSON_IsString(v) && v->valuestring)
                cur_en = (!strcmp(v->valuestring, "1") || _stricmp(v->valuestring, "true") == 0) ? 1 : 0;
        }
        v = cJSON_GetObjectItemCaseSensitive(req, "severity");
        if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
            int sc = CgSevCode(v->valuestring);
            if (sc < 0) {
                DbUnlock();
                return CgErr("E_BAD_REQUEST", "severity 必须为 info/flag/block", 400, http_status);
            }
            cur_sev = sc;
            CgClip(cur_sev_str, (int)sizeof(cur_sev_str), CgSevStr(sc));
        }
        v = cJSON_GetObjectItemCaseSensitive(req, "description");
        if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0])
            CgClip(cur_desc, (int)sizeof(cur_desc), v->valuestring);
        {
            char at[32], enb[8];
            NowStr(at, (int)sizeof(at));
            _snprintf(enb, sizeof(enb), "%d", cur_en ? 1 : 0);
            enb[sizeof(enb) - 1] = 0;
            if (!DbRun("UPDATE agent_guard_rules SET enabled=?,severity=?,description=?,updated_at=? WHERE rule_key=?",
                       (const char*[]){ enb, cur_sev_str, cur_desc, at, key }, 5)) {
                DbUnlock();
                return CgErr("E_INTERNAL", "更新护栏规则失败", 500, http_status);
            }
            Audit("api", "GUARD_RULE_UPDATE", "guard_rule", key, cur_sev_str);
            {
                cJSON* o = cJSON_CreateObject();
                cJSON* rj = cJSON_CreateObject();
                char* s;
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "action", "update");
                cJSON_AddStringToObject(rj, "rule_key", key);
                cJSON_AddBoolToObject(rj, "enabled", cur_en);
                cJSON_AddStringToObject(rj, "severity", cur_sev_str);
                cJSON_AddStringToObject(rj, "description", cur_desc);
                cJSON_AddStringToObject(rj, "updated_at", at);
                cJSON_AddItemToObject(o, "rule", rj);
                s = CgPrint(o);
                cJSON_Delete(o);
                DbUnlock();
                return s;
            }
        }
    }
    return CgErr("E_INTERNAL", "规则更新失败", 500, http_status);
}
