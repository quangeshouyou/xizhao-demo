/*
 * 犀照 · 法定期限 / 工作日 / 节假日规则模块
 * ============================================================================
 * 本模块只做“可审计的规则计算”，不猜测、不编造法律：
 *
 * 1) 数据表（幂等创建，首次调用自动建表）：
 *      legal_holidays(day TEXT PRIMARY KEY, name TEXT)  法定节假日（不计工作日）
 *      legal_workdays(day TEXT PRIMARY KEY, name TEXT)  调休上班日（即使周末也计工作日）
 *
 * 2) 工作日口径：
 *      - 默认周一至周五为工作日，周六、周日不是工作日；
 *      - legal_holidays 中的日期不算工作日；
 *      - legal_workdays 中的日期即使周末也算工作日；
 *      - 若同一日期同时出现在两张表中（数据冲突），按 legal_workdays 优先处理，
 *        即“调休上班”为显式覆盖。该优先级在代码中固定并在此声明，便于审计。
 *      - 工作日累计从 start 的“次日”开始（起算日不计入），与《刑事诉讼法》
 *        “期间开始的时和日不计算在内”的口径一致；
 *      - 输出保留 start 的时、分、秒；start 为空时取当前本地时间；
 *      - 最多循环 3650 次，超过则返回失败，防止死循环。
 *
 * 3) 期限计算口径（2018 年修正《刑事诉讼法》及《治安管理处罚法》）：
 *      - 传唤 / 拘传：12 小时（刑诉法第 119 条；特殊情形 24 小时，基线按 12 小时）；
 *      - 刑事拘留 / 拘留：基线 30 日（刑诉法第 91 条：一般 3 日，可延长 1-4 日；
 *        流窜、多次、结伙作案可延长至 30 日；本系统按 30 日基线给出）；
 *      - 逮捕：2 个月（刑诉法第 156 条，侦查羁押期限）；
 *      - 取保候审：12 个月（刑诉法第 79 条）；
 *      - 监视居住：6 个月（刑诉法第 79 条）；
 *      - 行政拘留：15 日（《治安管理处罚法》，单处期限上限 15 日）。
 *
 * 4) 月份口径：
 *      - 期限计算中的“月”按自然月推进；目标月份没有对应日时取该月最后一日
 *        （例如 1 月 31 日加 1 个月 = 2 月 28/29 日），保留时分秒；
 *      - LegalCanExtend 的入参是“自然日”，其三个月上限按每月 30 日折算为 90 日，
 *        仅用于自然日上限校验，并在提示中明确说明。
 *
 * 5) 延期上限（LegalCanExtend）：
 *      - 传唤 / 拘传：不得延期；
 *      - 刑事拘留 / 拘留：current + add <= 30 日；
 *      - 逮捕：current + add <= 90 日（基础 2 个月 + 延长 1 个月，按 90 日近似）；
 *        超过 60 日时在 msg 中提示须经上一级人民检察院批准；超过 90 日时提示
 *        特殊情形再延长 2 个月须依法报批，本系统暂按 3 个月硬上限拒绝；
 *      - 取保候审：<= 365 日；
 *      - 监视居住：<= 180 日；
 *      - 行政拘留：<= 15 日。
 *
 * 6) 节假日导入文件格式（UTF-8，允许 BOM；空行与 # 开头的注释行忽略）：
 *        2026-02-17 春节              法定节假日
 *        work 2026-02-14 调休上班     调休工作日
 *      日期必须为严格的 YYYY-MM-DD；整文件在单一事务中导入，任一错误全部回滚。
 * ============================================================================
 */
#define _CRT_SECURE_NO_WARNINGS
#include "legal_rules.h"
#include "db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>
#include <stdarg.h>

/* ------------------------------------------------------------------------- */
/* 基础日期工具                                                              */
/* ------------------------------------------------------------------------- */

static int IsLeapYear(int y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static int DaysInMonth(int y, int m) {
    static const int d[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 0;
    if (m == 2 && IsLeapYear(y)) return 29;
    return d[m - 1];
}

/* mktime + localtime_s 归一化，同时得到正确的星期；保持本地墙钟时分秒 */
static int NormalizeTm(struct tm* t) {
    time_t tt;
    struct tm n;
    if (!t) return 0;
    t->tm_isdst = -1;
    tt = mktime(t);
    if (tt == (time_t)-1) return 0;
    if (localtime_s(&n, &tt) != 0) return 0;
    *t = n;
    return 1;
}

/* 解析 "YYYY-MM-DD" 或 "YYYY-MM-DD HH:MM:SS"；日期部分必须存在。 */
static int ParseDateTime(const char* s, struct tm* out) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    int n;
    if (!s || !out) return 0;
    n = sscanf(s, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se);
    if (n < 3) return 0;
    if (y < 1900 || y > 2999) return 0;
    if (mo < 1 || mo > 12) return 0;
    if (d < 1 || d > DaysInMonth(y, mo)) return 0;
    if (n >= 4 && (h < 0 || h > 23)) return 0;
    if (n >= 5 && (mi < 0 || mi > 59)) return 0;
    if (n >= 6 && (se < 0 || se > 61)) return 0;
    memset(out, 0, sizeof(*out));
    out->tm_year = y - 1900;
    out->tm_mon = mo - 1;
    out->tm_mday = d;
    out->tm_hour = h;
    out->tm_min = mi;
    out->tm_sec = se;
    return NormalizeTm(out);
}

static void FormatTm(const struct tm* t, char* out, int cap) {
    if (!out || cap <= 0) return;
    _snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d",
              t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
              t->tm_hour, t->tm_min, t->tm_sec);
    out[cap - 1] = 0;
}

static void DayKey(const struct tm* t, char* out, int cap) {
    if (!out || cap <= 0) return;
    _snprintf(out, cap, "%04d-%02d-%02d",
              t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
    out[cap - 1] = 0;
}

/* 自然月推进：目标月无对应日则钳到月末（1-31 + 1 月 => 2-28/29） */
static int AddMonths(struct tm* t, int months) {
    int y, mo, day, dim;
    struct tm x;
    if (!t) return 0;
    y = t->tm_year + 1900;
    mo = t->tm_mon + months;          /* 0 基月份，可为负 */
    y += mo / 12;
    mo %= 12;
    if (mo < 0) { mo += 12; y -= 1; }
    day = t->tm_mday;
    dim = DaysInMonth(y, mo + 1);
    if (day > dim) day = dim;
    x = *t;
    x.tm_year = y - 1900;
    x.tm_mon = mo;
    x.tm_mday = day;
    return NormalizeTm(&x) ? (*t = x, 1) : 0;
}

static void CopyStr(char* dst, int cap, const char* src) {
    if (!dst || cap <= 0) return;
    if (!src) src = "";
    _snprintf(dst, cap, "%s", src);
    dst[cap - 1] = 0;
}

static void SetErr(char* err, int cap, const char* fmt, ...) {
    va_list ap;
    if (!err || cap <= 0) return;
    va_start(ap, fmt);
    _vsnprintf(err, cap, fmt, ap);
    va_end(ap);
    err[cap - 1] = 0;
}

/* ------------------------------------------------------------------------- */
/* 建表与工作日判定                                                          */
/* ------------------------------------------------------------------------- */

static sqlite3* g_legal_db = NULL;

/* 幂等建表；用 g_db 指针缓存：数据库重开后会自动重建检查 */
static int EnsureTables(void) {
    if (!g_db) return 0;
    if (g_legal_db == g_db) return 1;
    if (!DbRun("CREATE TABLE IF NOT EXISTS legal_holidays(day TEXT PRIMARY KEY, name TEXT)", NULL, 0))
        return 0;
    if (!DbRun("CREATE TABLE IF NOT EXISTS legal_workdays(day TEXT PRIMARY KEY, name TEXT)", NULL, 0))
        return 0;
    g_legal_db = g_db;
    return 1;
}

/* 调休上班优先；其次周末；再次法定节假日 */
static int IsWorkday(const struct tm* t) {
    char key[16];
    const char* ps[1];
    DayKey(t, key, sizeof(key));
    ps[0] = key;
    if (DbInt("SELECT COUNT(*) FROM legal_workdays WHERE day=?", ps, 1) > 0) return 1;
    if (t->tm_wday == 0 || t->tm_wday == 6) return 0;
    if (DbInt("SELECT COUNT(*) FROM legal_holidays WHERE day=?", ps, 1) > 0) return 0;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 措施类型归类                                                              */
/* ------------------------------------------------------------------------- */

typedef enum {
    LR_NONE = 0,
    LR_SUMMON,          /* 传唤 / 拘传 */
    LR_CRIM_DETENTION,  /* 刑事拘留 / 拘留 */
    LR_ARREST,          /* 逮捕 */
    LR_BAIL,            /* 取保候审 */
    LR_RESIDENCE,       /* 监视居住 */
    LR_ADMIN_DETENTION  /* 行政拘留 */
} LegalType;

static LegalType ClassifyType(const char* type) {
    if (!type || !type[0]) return LR_NONE;
    if (strstr(type, "传唤") || strstr(type, "拘传")) return LR_SUMMON;
    if (strstr(type, "行政拘留")) return LR_ADMIN_DETENTION;
    if (strstr(type, "刑事拘留")) return LR_CRIM_DETENTION;
    if (strstr(type, "拘留")) return LR_CRIM_DETENTION;
    if (strstr(type, "逮捕")) return LR_ARREST;
    if (strstr(type, "取保")) return LR_BAIL;
    if (strstr(type, "监视居住") || strstr(type, "监居")) return LR_RESIDENCE;
    return LR_NONE;
}

/* ------------------------------------------------------------------------- */
/* 对外接口                                                                  */
/* ------------------------------------------------------------------------- */

int LegalAddWorkdays(const char* start, int workdays, char* out, int cap) {
    struct tm tm;
    long long remain;
    int dir;
    int guard = 0;

    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!EnsureTables()) return 0;

    if (start && start[0]) {
        if (!ParseDateTime(start, &tm)) return 0;
    } else {
        char now[32];
        NowStr(now, sizeof(now));
        if (!ParseDateTime(now, &tm)) return 0;
    }

    remain = workdays;
    dir = (remain >= 0) ? 1 : -1;
    while (remain != 0 && guard < 3650) {
        tm.tm_mday += dir;
        if (!NormalizeTm(&tm)) return 0;
        if (IsWorkday(&tm)) remain -= dir;
        guard++;
    }
    if (remain != 0) return 0;   /* 超过 3650 天保护 */

    FormatTm(&tm, out, cap);
    return 1;
}

int LegalMeasureDeadline(const char* type, const char* start, char* due, int cap,
                         char* basis, int bcap) {
    struct tm tm;
    LegalType t;

    if (!due || cap <= 0 || !basis || bcap <= 0) return 0;
    due[0] = 0;
    basis[0] = 0;

    t = ClassifyType(type);
    if (t == LR_NONE) {
        CopyStr(basis, bcap, "不支持的措施类型");
        return 0;
    }

    if (start && start[0]) {
        if (!ParseDateTime(start, &tm)) return 0;
    } else {
        char now[32];
        NowStr(now, sizeof(now));
        if (!ParseDateTime(now, &tm)) return 0;
    }

    switch (t) {
    case LR_SUMMON:
        tm.tm_hour += 12;
        if (!NormalizeTm(&tm)) return 0;
        CopyStr(basis, bcap,
            "《刑事诉讼法》第一百一十九条：传唤、拘传持续的时间不得超过十二小时"
            "（案情特别重大、复杂，需要采取拘留、逮捕措施的，不得超过二十四小时）");
        break;

    case LR_CRIM_DETENTION:
        tm.tm_mday += 30;   /* 基线按 30 日 */
        if (!NormalizeTm(&tm)) return 0;
        CopyStr(basis, bcap,
            "《刑事诉讼法》第九十一条：拘留后一般应于三日以内提请批准逮捕，"
            "特殊情况可延长一至四日；流窜作案、多次作案、结伙作案的重大嫌疑分子"
            "可延长至三十日（本系统按三十日基线计算）");
        break;

    case LR_ARREST:
        if (!AddMonths(&tm, 2)) return 0;
        CopyStr(basis, bcap,
            "《刑事诉讼法》第一百五十六条：对犯罪嫌疑人逮捕后的侦查羁押期限"
            "不得超过二个月；案情复杂、期限届满不能终结的，经上一级人民检察院批准"
            "可以延长一个月");
        break;

    case LR_BAIL:
        if (!AddMonths(&tm, 12)) return 0;
        CopyStr(basis, bcap,
            "《刑事诉讼法》第七十九条：人民法院、人民检察院和公安机关对犯罪嫌疑人、"
            "被告人取保候审最长不得超过十二个月");
        break;

    case LR_RESIDENCE:
        if (!AddMonths(&tm, 6)) return 0;
        CopyStr(basis, bcap,
            "《刑事诉讼法》第七十九条：人民法院、人民检察院和公安机关对犯罪嫌疑人、"
            "被告人监视居住最长不得超过六个月");
        break;

    case LR_ADMIN_DETENTION:
        tm.tm_mday += 15;
        if (!NormalizeTm(&tm)) return 0;
        CopyStr(basis, bcap,
            "《治安管理处罚法》：行政拘留单处期限最长十五日"
            "（两种以上违反治安管理行为合并执行的，最长不超过二十日）");
        break;

    default:
        return 0;
    }

    FormatTm(&tm, due, cap);
    return 1;
}

int LegalCanExtend(const char* type, int current_days, int add_days, char* msg, int cap) {
    LegalType t;
    long long total;

    if (msg && cap > 0) msg[0] = 0;

    t = ClassifyType(type);
    if (t == LR_NONE) {
        SetErr(msg, cap, "不支持的措施类型：%s", type ? type : "");
        return 0;
    }
    if (current_days < 0 || add_days < 0) {
        SetErr(msg, cap, "当前期限与拟延长期限均不得为负数");
        return 0;
    }
    total = (long long)current_days + (long long)add_days;

    switch (t) {
    case LR_SUMMON:
        SetErr(msg, cap, "传唤、拘传不得延期（《刑事诉讼法》第一百一十九条）");
        return 0;

    case LR_CRIM_DETENTION:
        if (total > 30) {
            SetErr(msg, cap,
                "刑事拘留期限上限为三十日：当前 %d 日 + 拟延长 %d 日 = %lld 日，超出上限",
                current_days, add_days, total);
            return 0;
        }
        return 1;

    case LR_ARREST:
        if (total > 90) {
            SetErr(msg, cap,
                "逮捕后侦查羁押期限基础二个月、经批准可延长一个月，合计上限三个月"
                "（按九十日计）；特殊情形再延长二个月须依法报批，本系统暂按三个月硬上限："
                "当前 %d 日 + 拟延长 %d 日 = %lld 日，超出上限",
                current_days, add_days, total);
            return 0;
        }
        if (total > 60) {
            SetErr(msg, cap,
                "当前累计 %lld 日已超过二个月基础期限，须经上一级人民检察院批准延长一个月"
                "（合计不超过三个月）", total);
        }
        return 1;

    case LR_BAIL:
        if (total > 365) {
            SetErr(msg, cap,
                "取保候审最长不得超过十二个月（365日）：当前 %d 日 + 拟延长 %d 日 = %lld 日，超出上限",
                current_days, add_days, total);
            return 0;
        }
        return 1;

    case LR_RESIDENCE:
        if (total > 180) {
            SetErr(msg, cap,
                "监视居住最长不得超过六个月（180日）：当前 %d 日 + 拟延长 %d 日 = %lld 日，超出上限",
                current_days, add_days, total);
            return 0;
        }
        return 1;

    case LR_ADMIN_DETENTION:
        if (total > 15) {
            SetErr(msg, cap,
                "行政拘留单处期限最长十五日：当前 %d 日 + 拟延长 %d 日 = %lld 日，超出上限",
                current_days, add_days, total);
            return 0;
        }
        return 1;

    default:
        return 0;
    }
}

/* ------------------------------------------------------------------------- */
/* 节假日文件导入                                                            */
/* ------------------------------------------------------------------------- */

static char* TrimSpace(char* s) {
    char* e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) {
        *--e = 0;
    }
    return s;
}

/* 严格校验 YYYY-MM-DD 并检查真实日期范围 */
static int ValidDayStr(const char* s) {
    int i, y, m, d;
    if (!s || strlen(s) != 10) return 0;
    for (i = 0; i < 10; i++) {
        if (i == 4 || i == 7) {
            if (s[i] != '-') return 0;
        } else if (!isdigit((unsigned char)s[i])) {
            return 0;
        }
    }
    y = atoi(s);
    m = atoi(s + 5);
    d = atoi(s + 8);
    if (y < 1900 || y > 2999) return 0;
    if (m < 1 || m > 12) return 0;
    if (d < 1 || d > DaysInMonth(y, m)) return 0;
    return 1;
}

int LegalHolidayImport(const char* file_path, char* err, int ecap) {
    FILE* f = NULL;
    wchar_t wpath[1024];
    char line[2048];
    int lineNo = 0;
    int imported = 0;

    if (err && ecap > 0) err[0] = 0;
    if (!file_path || !file_path[0]) {
        SetErr(err, ecap, "文件路径为空");
        return 0;
    }
    if (!EnsureTables()) {
        SetErr(err, ecap, "数据库未就绪，无法导入");
        return 0;
    }

    /* 路径按 UTF-8 优先、系统 ANSI 兜底打开，兼容中文路径 */
    if (MultiByteToWideChar(CP_UTF8, 0, file_path, -1, wpath, 1024) > 0)
        f = _wfopen(wpath, L"rb");
    if (!f && MultiByteToWideChar(CP_ACP, 0, file_path, -1, wpath, 1024) > 0)
        f = _wfopen(wpath, L"rb");
    if (!f) {
        SetErr(err, ecap, "无法打开文件：%s", file_path);
        return 0;
    }

    if (!DbRun("BEGIN", NULL, 0)) {
        fclose(f);
        SetErr(err, ecap, "无法开启数据库事务");
        return 0;
    }

    while (fgets(line, sizeof(line), f)) {
        char* p;
        char* day;
        char* name;
        char* sp;
        int isWork = 0;
        size_t len;

        lineNo++;
        len = strlen(line);

        /* UTF-8 BOM */
        if (lineNo == 1 && len >= 3 &&
            (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB &&
            (unsigned char)line[2] == 0xBF) {
            memmove(line, line + 3, len - 3 + 1);
        }

        /* 未读到换行且缓冲区已满，说明该行过长 */
        if (!strchr(line, '\n') && !feof(f) && strlen(line) >= sizeof(line) - 1) {
            SetErr(err, ecap, "第 %d 行过长", lineNo);
            goto fail;
        }

        p = TrimSpace(line);
        if (!*p || *p == '#') continue;   /* 空行 / 注释 */

        if (strncmp(p, "work", 4) == 0 && (p[4] == ' ' || p[4] == '\t')) {
            isWork = 1;
            p = TrimSpace(p + 4);
            if (!*p) {
                SetErr(err, ecap, "第 %d 行：work 后缺少日期", lineNo);
                goto fail;
            }
        }

        day = p;
        sp = day;
        while (*sp && !isspace((unsigned char)*sp)) sp++;
        if (*sp) {
            *sp = 0;
            name = TrimSpace(sp + 1);
        } else {
            name = "";
        }

        if (!ValidDayStr(day)) {
            SetErr(err, ecap, "第 %d 行：日期必须为 YYYY-MM-DD 且真实有效", lineNo);
            goto fail;
        }
        if (!*name) {
            SetErr(err, ecap, "第 %d 行：缺少节假日/调休名称", lineNo);
            goto fail;
        }

        {
            const char* ps[2];
            ps[0] = day;
            ps[1] = name;
            if (!DbRun(isWork
                    ? "INSERT OR REPLACE INTO legal_workdays(day,name) VALUES(?,?)"
                    : "INSERT OR REPLACE INTO legal_holidays(day,name) VALUES(?,?)",
                    ps, 2)) {
                SetErr(err, ecap, "第 %d 行：写入数据库失败", lineNo);
                goto fail;
            }
        }
        imported++;
    }

    if (ferror(f)) {
        SetErr(err, ecap, "读取文件失败（第 %d 行附近）", lineNo + 1);
        goto fail;
    }

    fclose(f);
    f = NULL;

    if (!DbRun("COMMIT", NULL, 0)) {
        SetErr(err, ecap, "提交数据库事务失败");
        DbRun("ROLLBACK", NULL, 0);
        return 0;
    }

    (void)imported;
    return 1;

fail:
    if (f) fclose(f);
    DbRun("ROLLBACK", NULL, 0);
    return 0;
}
