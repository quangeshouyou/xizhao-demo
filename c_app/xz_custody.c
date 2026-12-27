/* xz_custody.c - 犀照「证据保管链 / 哈希链可视化审计」模块（C99 / 只读 SQLite + cJSON）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /custody/audit -> XzCustodyAudit
 * 请求：{"case_id":"必填（案件 id 或案号）","evidence_id":"可选：只看单条证据"}
 *
 * 只读查询：
 *   cases(id, case_no, ...)
 *   evidence(id, case_id, code, type, status, source, hash, description, collected_at)
 *   evidence_custody(id, evidence_id, action, from_party, to_party, at, signature, hash, prev_hash)
 *   audit_events(seq, actor, action, resource, resource_id, at, prev_hash, hash, detail)
 * 表不存在（evidence_custody / audit_events）时安全跳过并在 notes 中如实记录。
 *
 * 哈希链校验（只读，复用 db.c 的 Sha256Hex）：
 *   - audit_events 全链：与 db.c Audit()/AuditVerify() 完全相同的 canonical 格式
 *       prev_hash|seq|actor|action|resource|resource_id|at|detail
 *     按 seq 升序逐行重算 SHA-256 并比对 prev_hash/hash（初始 prev=GENESIS）。
 *   - evidence_custody 每证链：按 rowid 升序，canonical 格式
 *       prev_hash|evidence_id|action|from_party|to_party|at
 *     逐条重算 SHA-256 并比对 prev_hash/hash（初始 prev=GENESIS）。
 *
 * 约束：不写 DB、不写文件、不访问网络；不编造任何哈希/事件；SQL 全部参数绑定；
 *       仅在内存中构建结果；无多字节字符常量（中文均为 UTF-8 字符串字面量）。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "db.h"
#include "cJSON.h"
#include "xz_custody.h"

#define CU_CASE_MAX     128
#define CU_EID_MAX      160
#define CU_MAX_ITEMS    500
#define CU_MAX_TIMELINE 50
#define CU_MAX_CUSTODY  50
#define CU_DETAIL_MAX   200
#define CU_PREFIX_LEN   12

typedef struct {
    char id[160];
    char code[160];
    char type[128];
    char status[64];
    char source[256];
    char hash[256];
    char desc[1024];
    char collected_at[64];
} CuEv;

typedef struct {
    int evidence_count;
    int with_hash;
    int missing_hash;
    int missing_source;
    int missing_time;
    int no_custody;
    int chain_fail;
    long long custody_total;
    long long audit_sum;
    int anomalies_count;
} CuStats;

static char* CuPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"tool\":\"custody_audit\",\"code\":\"DB_UNAVAILABLE\",\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"tool\":\"custody_audit\",\"code\":\"DB_UNAVAILABLE\",\"message\":\"结果序列化失败\"}");
}

/* 失败：写 err 并返回 ok:false JSON（绝不返回 NULL） */
static char* CuFail(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* o;
    const char* m = (msg && msg[0]) ? msg : "审计失败";
    if (err && err_cap > 0) {
        _snprintf(err, (size_t)err_cap, "%s", m);
        err[err_cap - 1] = 0;
    }
    o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"tool\":\"custody_audit\",\"code\":\"DB_UNAVAILABLE\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "tool", "custody_audit");
    cJSON_AddStringToObject(o, "code", code ? code : "DB_UNAVAILABLE");
    cJSON_AddStringToObject(o, "message", m);
    return CuPrint(o);
}

static int CuIsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* 去首尾空白 + 按 UTF-8 字符边界截断到 maxBytes 字节；成功（非空）返回 1 */
static int CuTrimClip(char* dst, int cap, const char* src, int maxBytes) {
    size_t i = 0, j, slen, maxb, n;
    if (!dst || cap <= 0) return 0;
    dst[0] = 0;
    if (!src) return 0;
    while (src[i] && CuIsSpace(src[i])) i++;
    j = strlen(src);
    while (j > i && CuIsSpace(src[j - 1])) j--;
    slen = j - i;
    if (slen == 0) return 0;
    maxb = (size_t)(maxBytes > 0 ? maxBytes : 0);
    n = slen < maxb ? slen : maxb;
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[i + n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src + i, n);
    dst[n] = 0;
    return 1;
}

/* 仅按 UTF-8 边界截断（保留原文本，不裁剪空白） */
static void CuClip(char* dst, int cap, const char* src, int maxBytes) {
    size_t slen, maxb, n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    slen = strlen(src);
    maxb = (size_t)(maxBytes > 0 ? maxBytes : 0);
    n = slen < maxb ? slen : maxb;
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src, n);
    dst[n] = 0;
}

static const char* CuCol(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

/* 前缀拷贝（最多 n 字节，保证不切坏 UTF-8；哈希为 ASCII 直接拷贝） */
static void CuPrefix(char* dst, int cap, const char* src, int n) {
    size_t len;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    len = strlen(src);
    if ((size_t)n < len) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
        len = (size_t)n;
    }
    if (len >= (size_t)cap) len = (size_t)cap - 1;
    if (len > 0) memcpy(dst, src, len);
    dst[len] = 0;
}

static int CuTableExists(const char* name) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) found = 1;
        S.finalize(st);
    }
    return found;
}

static void CuAddNote(cJSON* notes, const char* s) {
    cJSON* it = cJSON_CreateString(s ? s : "");
    if (it) cJSON_AddItemToArray(notes, it);
}

static void CuAddAnomaly(cJSON* arr, const char* type, const char* detail) {
    cJSON* o;
    if (!arr) return;
    o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "type", type ? type : "");
    cJSON_AddStringToObject(o, "detail", detail ? detail : "");
    cJSON_AddItemToArray(arr, o);
}

/* 逐证处理：custody / audit timeline / anomalies，追加到 item。 */
static void CuAuditOne(const CuEv* e, int has_custody, int has_audit, cJSON* item, CuStats* st) {
    int hash_present = e->hash[0] != 0;
    int source_present = e->source[0] != 0;
    int time_present = e->collected_at[0] != 0;
    int audit_matched = 0;
    int custody_count = 0;
    int custody_chain_ok = -1; /* -1 = 无记录/无法校验 */
    int do_custody = has_custody;
    cJSON* ev = NULL;
    cJSON* checks = NULL;
    cJSON* anomalies = NULL;
    cJSON* timeline = NULL;
    cJSON* custody_arr = NULL;
    int timeline_trunc = 0;
    int custody_trunc = 0;
    char hbuf[300];
    char dbuf[1100];
    const char* label = e->code[0] ? e->code : e->id;

    if (hash_present) st->with_hash++;
    else st->missing_hash++;
    if (!source_present) st->missing_source++;
    if (!time_present) st->missing_time++;

    ev = cJSON_CreateObject();
    anomalies = cJSON_CreateArray();
    timeline = cJSON_CreateArray();
    if (!ev) ev = cJSON_CreateObject();
    if (!ev) return;
    if (!anomalies) anomalies = cJSON_CreateArray();
    if (!timeline) timeline = cJSON_CreateArray();

    CuClip(hbuf, sizeof(hbuf), e->hash, 256);
    CuClip(dbuf, sizeof(dbuf), e->desc, 1000);
    cJSON_AddStringToObject(ev, "id", e->id);
    cJSON_AddStringToObject(ev, "name", label);
    cJSON_AddStringToObject(ev, "code", e->code);
    cJSON_AddStringToObject(ev, "type", e->type);
    cJSON_AddStringToObject(ev, "status", e->status);
    cJSON_AddStringToObject(ev, "hash", hbuf);
    cJSON_AddBoolToObject(ev, "hash_present", hash_present ? 1 : 0);
    cJSON_AddNumberToObject(ev, "hash_length", (double)strlen(e->hash));
    cJSON_AddStringToObject(ev, "source", e->source);
    cJSON_AddStringToObject(ev, "collected_at", e->collected_at);
    cJSON_AddStringToObject(ev, "description", dbuf);

    if (!hash_present) {
        char d[320];
        _snprintf(d, sizeof(d), "证据 %s 缺少哈希值（evidence.hash 为空）", label);
        d[sizeof(d) - 1] = 0;
        CuAddAnomaly(anomalies, "missing_hash", d);
    }
    if (!source_present) {
        char d[320];
        _snprintf(d, sizeof(d), "证据 %s 缺少来源（evidence.source 为空）", label);
        d[sizeof(d) - 1] = 0;
        CuAddAnomaly(anomalies, "missing_source", d);
    }
    if (!time_present) {
        char d[320];
        _snprintf(d, sizeof(d), "证据 %s 缺少采集时间（evidence.collected_at 为空）", label);
        d[sizeof(d) - 1] = 0;
        CuAddAnomaly(anomalies, "missing_time", d);
    }

    /* ---- 保管记录与保管链校验 ---- */
    if (do_custody) {
        sqlite3_stmt* q = NULL;
        custody_arr = cJSON_CreateArray();
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(action,''),COALESCE(from_party,''),COALESCE(to_party,''),"
                "COALESCE(at,''),COALESCE(hash,''),COALESCE(prev_hash,'') "
                "FROM evidence_custody WHERE evidence_id=? ORDER BY rowid", -1, &q, NULL) == SQLITE_OK) {
            char prev[80] = "GENESIS";
            int any_fail = 0;
            int one_fail_reported = 0;
            S.bind_text(q, 1, e->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                const char* cid = CuCol(q, 0);
                const char* act = CuCol(q, 1);
                const char* fromp = CuCol(q, 2);
                const char* top = CuCol(q, 3);
                const char* at = CuCol(q, 4);
                const char* ch = CuCol(q, 5);
                const char* ph = CuCol(q, 6);
                char canon[1024];
                char calc[65];
                int row_ok;
                _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s|%s", prev, e->id, act, fromp, top, at);
                canon[sizeof(canon) - 1] = 0;
                Sha256Hex(canon, calc);
                row_ok = (ch[0] && ph[0] && _stricmp(ph, prev) == 0 && _stricmp(ch, calc) == 0);
                if (!row_ok) {
                    any_fail = 1;
                    if (!one_fail_reported) {
                        char d[640], phs[24], hs[24], cps[24], pvs[24];
                        one_fail_reported = 1;
                        CuPrefix(phs, sizeof(phs), ph, CU_PREFIX_LEN);
                        CuPrefix(hs, sizeof(hs), ch, CU_PREFIX_LEN);
                        CuPrefix(cps, sizeof(cps), calc, CU_PREFIX_LEN);
                        CuPrefix(pvs, sizeof(pvs), prev, CU_PREFIX_LEN);
                        _snprintf(d, sizeof(d),
                                  "证据 %s 保管记录 %s（%s）哈希链不符：存储 prev_hash=%s/hash=%s，重算 hash=%s，期望 prev_hash=%s",
                                  label, cid, act, phs, hs, cps, pvs);
                        d[sizeof(d) - 1] = 0;
                        CuAddAnomaly(anomalies, "custody_chain_broken", d);
                    }
                }
                if (custody_count < CU_MAX_CUSTODY && custody_arr) {
                    cJSON* r = cJSON_CreateObject();
                    char phs[24], hs[24];
                    if (r) {
                        CuPrefix(phs, sizeof(phs), ph, CU_PREFIX_LEN);
                        CuPrefix(hs, sizeof(hs), ch, CU_PREFIX_LEN);
                        cJSON_AddStringToObject(r, "id", cid);
                        cJSON_AddStringToObject(r, "action", act);
                        cJSON_AddStringToObject(r, "from_party", fromp);
                        cJSON_AddStringToObject(r, "to_party", top);
                        cJSON_AddStringToObject(r, "at", at);
                        cJSON_AddBoolToObject(r, "verify_ok", row_ok ? 1 : 0);
                        cJSON_AddStringToObject(r, "hash_prefix", hs);
                        cJSON_AddStringToObject(r, "prev_hash_prefix", phs);
                        cJSON_AddItemToArray(custody_arr, r);
                    }
                } else custody_trunc = 1;
                custody_count++;
                if (ch[0]) {
                    _snprintf(prev, sizeof(prev), "%s", ch);
                    prev[sizeof(prev) - 1] = 0;
                } else prev[0] = 0;
            }
            S.finalize(q);
            custody_chain_ok = (custody_count > 0) ? (any_fail ? 0 : 1) : -1;
        } else {
            do_custody = 0; /* 表存在但查询失败：按无表处理 */
            if (custody_arr) { cJSON_Delete(custody_arr); custody_arr = NULL; }
        }
    }
    if (do_custody) {
        if (custody_count == 0) {
            char d[320];
            st->no_custody++;
            _snprintf(d, sizeof(d), "证据 %s 无任何保管/流转记录（evidence_custody 为空）", label);
            d[sizeof(d) - 1] = 0;
            CuAddAnomaly(anomalies, "no_custody_record", d);
        }
        if (custody_chain_ok == 0) st->chain_fail++;
        st->custody_total += custody_count;
    }

    /* ---- 审计事件时间线（仅匹配与该证据相关的事件） ---- */
    if (has_audit) {
        sqlite3_stmt* q = NULL;
        const char* cnt_sql =
            "SELECT COUNT(*) FROM audit_events WHERE resource_id=? OR (?<>'' AND resource_id=?) "
            "OR instr(COALESCE(detail,''),?)>0";
        if (S.prepare_v2(g_db, cnt_sql, -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, e->id, -1, SQLITE_TRANSIENT);
            S.bind_text(q, 2, e->code, -1, SQLITE_TRANSIENT);
            S.bind_text(q, 3, e->code, -1, SQLITE_TRANSIENT);
            S.bind_text(q, 4, e->id, -1, SQLITE_TRANSIENT);
            if (S.step(q) == SQLITE_ROW) audit_matched = S.column_int(q, 0);
            S.finalize(q);
        }
        q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT seq,COALESCE(actor,''),COALESCE(action,''),COALESCE(resource,''),"
                "COALESCE(resource_id,''),COALESCE(at,''),COALESCE(detail,''),"
                "COALESCE(hash,''),COALESCE(prev_hash,'') FROM audit_events "
                "WHERE resource_id=? OR (?<>'' AND resource_id=?) OR instr(COALESCE(detail,''),?)>0 "
                "ORDER BY seq LIMIT ?", -1, &q, NULL) == SQLITE_OK) {
            int n = 0;
            S.bind_text(q, 1, e->id, -1, SQLITE_TRANSIENT);
            S.bind_text(q, 2, e->code, -1, SQLITE_TRANSIENT);
            S.bind_text(q, 3, e->code, -1, SQLITE_TRANSIENT);
            S.bind_text(q, 4, e->id, -1, SQLITE_TRANSIENT);
            S.bind_int64(q, 5, (long long)(CU_MAX_TIMELINE + 1));
            while (S.step(q) == SQLITE_ROW) {
                if (n >= CU_MAX_TIMELINE) { timeline_trunc = 1; break; }
                if (timeline) {
                    cJSON* t = cJSON_CreateObject();
                    char dtail[280], tgt[300], hps[24], pps[24];
                    const char* res = CuCol(q, 3);
                    const char* rid = CuCol(q, 4);
                    if (t) {
                        CuClip(dtail, sizeof(dtail), CuCol(q, 6), CU_DETAIL_MAX);
                        if (rid[0]) _snprintf(tgt, sizeof(tgt), "%s:%s", res, rid);
                        else _snprintf(tgt, sizeof(tgt), "%s", res);
                        tgt[sizeof(tgt) - 1] = 0;
                        CuPrefix(hps, sizeof(hps), CuCol(q, 7), CU_PREFIX_LEN);
                        CuPrefix(pps, sizeof(pps), CuCol(q, 8), CU_PREFIX_LEN);
                        cJSON_AddNumberToObject(t, "seq", (double)S.column_int64(q, 0));
                        cJSON_AddStringToObject(t, "ts", CuCol(q, 5));
                        cJSON_AddStringToObject(t, "actor", CuCol(q, 1));
                        cJSON_AddStringToObject(t, "action", CuCol(q, 2));
                        cJSON_AddStringToObject(t, "target", tgt);
                        cJSON_AddStringToObject(t, "detail", dtail);
                        cJSON_AddStringToObject(t, "hash_prefix", hps);
                        cJSON_AddStringToObject(t, "prev_hash_prefix", pps);
                        cJSON_AddItemToArray(timeline, t);
                    }
                }
                n++;
            }
            S.finalize(q);
        }
        if (audit_matched == 0) {
            char d[320];
            _snprintf(d, sizeof(d), "证据 %s 未匹配到任何审计事件", label);
            d[sizeof(d) - 1] = 0;
            CuAddAnomaly(anomalies, "no_audit_event", d);
        }
        st->audit_sum += audit_matched;
    }

    checks = cJSON_CreateObject();
    if (checks) {
        cJSON_AddBoolToObject(checks, "hash_present", hash_present ? 1 : 0);
        cJSON_AddBoolToObject(checks, "source_present", source_present ? 1 : 0);
        cJSON_AddBoolToObject(checks, "time_present", time_present ? 1 : 0);
        cJSON_AddNumberToObject(checks, "audit_event_count", (double)audit_matched);
        if (do_custody) cJSON_AddNumberToObject(checks, "custody_record_count", (double)custody_count);
        else cJSON_AddNullToObject(checks, "custody_record_count");
        if (custody_chain_ok < 0) cJSON_AddNullToObject(checks, "custody_chain_ok");
        else cJSON_AddBoolToObject(checks, "custody_chain_ok", custody_chain_ok ? 1 : 0);
    }

    cJSON_AddItemToObject(item, "evidence", ev);
    if (checks) cJSON_AddItemToObject(item, "checks", checks);
    if (anomalies) {
        cJSON_AddItemToObject(item, "anomalies", anomalies);
        st->anomalies_count += cJSON_GetArraySize(anomalies);
    }
    if (timeline) cJSON_AddItemToObject(item, "timeline", timeline);
    cJSON_AddNumberToObject(item, "timeline_total", (double)audit_matched);
    cJSON_AddBoolToObject(item, "timeline_truncated", timeline_trunc ? 1 : 0);
    if (custody_arr) {
        cJSON_AddItemToObject(item, "custody_records", custody_arr);
        cJSON_AddNumberToObject(item, "custody_total", (double)custody_count);
        cJSON_AddBoolToObject(item, "custody_truncated", custody_trunc ? 1 : 0);
        if (custody_chain_ok < 0) cJSON_AddNullToObject(item, "custody_chain_ok");
        else cJSON_AddBoolToObject(item, "custody_chain_ok", custody_chain_ok ? 1 : 0);
    }
}

/* ================= 入口 ================= */
char* XzCustodyAudit(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jev = NULL;
    cJSON* out = NULL;
    char case_in[CU_CASE_MAX + 8] = "";
    char ev_filter[CU_EID_MAX + 8] = "";
    char actual_case[CU_CASE_MAX + 8] = "";
    char msg[CU_CASE_MAX + 160];
    char chain_broken[640] = "";
    int has_audit = 0, has_custody = 0;
    int chain_ok = -1; /* -1 = 未校验（表缺失） */
    const char* fail_code = NULL;
    char fail_msg[240] = "";
    int ev_truncated = 0;
    long long audit_total_events = 0;
    CuStats stt;
    cJSON* items = NULL;
    cJSON* global_anoms = NULL;
    cJSON* notes = NULL;

    memset(&stt, 0, sizeof(stt));
    if (err && err_cap > 0) err[0] = 0;

    if (!req_json || !req_json[0])
        return CuFail("BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return CuFail("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jcase = cJSON_GetObjectItemCaseSensitive(root, "case_id");
    if (!jcase || !cJSON_IsString(jcase) || !jcase->valuestring ||
        !CuTrimClip(case_in, sizeof(case_in), jcase->valuestring, CU_CASE_MAX)) {
        cJSON_Delete(root);
        return CuFail("BAD_REQUEST", "缺少 case_id 字段或内容为空", err, err_cap);
    }
    jev = cJSON_GetObjectItemCaseSensitive(root, "evidence_id");
    if (jev && !cJSON_IsNull(jev)) {
        if (cJSON_IsString(jev) && jev->valuestring) {
            CuTrimClip(ev_filter, sizeof(ev_filter), jev->valuestring, CU_EID_MAX);
        } else if (!cJSON_IsString(jev)) {
            cJSON_Delete(root);
            return CuFail("BAD_REQUEST", "evidence_id 必须是字符串", err, err_cap);
        }
    }

    if (!g_db) {
        cJSON_Delete(root);
        return CuFail("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }

    DbLock();

    /* 1) 基础表存在性 */
    if (!CuTableExists("cases") || !CuTableExists("evidence")) {
        DbUnlock();
        cJSON_Delete(root);
        return CuFail("DB_UNAVAILABLE", "数据库缺少 cases 或 evidence 表，无法审计", err, err_cap);
    }
    has_custody = CuTableExists("evidence_custody");
    has_audit = CuTableExists("audit_events");

    /* 2) 数据库空检查 */
    {
        sqlite3_stmt* q = NULL;
        int cnt = 0;
        if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM cases", -1, &q, NULL) == SQLITE_OK) {
            if (S.step(q) == SQLITE_ROW) cnt = S.column_int(q, 0);
            S.finalize(q);
        }
        if (cnt == 0) {
            DbUnlock();
            cJSON_Delete(root);
            return CuFail("DB_EMPTY", "数据库为空：未找到任何案件数据", err, err_cap);
        }
    }

    /* 3) 案件定位（先按 id，再按案号 case_no） */
    {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, case_in, -1, SQLITE_TRANSIENT);
            if (S.step(q) == SQLITE_ROW) CuClip(actual_case, sizeof(actual_case), CuCol(q, 0), CU_CASE_MAX);
            S.finalize(q);
        }
        if (!actual_case[0]) {
            q = NULL;
            if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE case_no=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
                S.bind_text(q, 1, case_in, -1, SQLITE_TRANSIENT);
                if (S.step(q) == SQLITE_ROW) CuClip(actual_case, sizeof(actual_case), CuCol(q, 0), CU_CASE_MAX);
                S.finalize(q);
            }
        }
        if (!actual_case[0]) {
            DbUnlock();
            cJSON_Delete(root);
            _snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
            msg[sizeof(msg) - 1] = 0;
            return CuFail("CASE_NOT_FOUND", msg, err, err_cap);
        }
    }

    /* 4) 读取该案件证据行（可选按 evidence_id 过滤） */
    {
        CuEv* evs = NULL;
        int ev_n = 0, ev_cap = 0;
        sqlite3_stmt* q = NULL;
        const char* sql_all =
            "SELECT id,COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),COALESCE(source,''),"
            "COALESCE(hash,''),COALESCE(description,''),COALESCE(collected_at,'') "
            "FROM evidence WHERE case_id=? ORDER BY COALESCE(collected_at,''), id";
        const char* sql_one =
            "SELECT id,COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),COALESCE(source,''),"
            "COALESCE(hash,''),COALESCE(description,''),COALESCE(collected_at,'') "
            "FROM evidence WHERE case_id=? AND id=? ORDER BY COALESCE(collected_at,''), id";
        if (S.prepare_v2(g_db, ev_filter[0] ? sql_one : sql_all, -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, actual_case, -1, SQLITE_TRANSIENT);
            if (ev_filter[0]) S.bind_text(q, 2, ev_filter, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                if (ev_n >= CU_MAX_ITEMS) { ev_truncated = 1; break; }
                if (ev_n >= ev_cap) {
                    int ncap = ev_cap ? ev_cap * 2 : 16;
                    CuEv* ne = (CuEv*)realloc(evs, (size_t)ncap * sizeof(CuEv));
                    if (!ne) { fail_code = "DB_UNAVAILABLE"; _snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法读取证据列表"); break; }
                    evs = ne; ev_cap = ncap;
                }
                {
                    CuEv* e = &evs[ev_n];
                    memset(e, 0, sizeof(*e));
                    CuClip(e->id, sizeof(e->id), CuCol(q, 0), 159);
                    CuClip(e->code, sizeof(e->code), CuCol(q, 1), 159);
                    CuClip(e->type, sizeof(e->type), CuCol(q, 2), 127);
                    CuClip(e->status, sizeof(e->status), CuCol(q, 3), 63);
                    CuTrimClip(e->source, sizeof(e->source), CuCol(q, 4), 255);
                    CuTrimClip(e->hash, sizeof(e->hash), CuCol(q, 5), 255);
                    CuClip(e->desc, sizeof(e->desc), CuCol(q, 6), 1023);
                    CuTrimClip(e->collected_at, sizeof(e->collected_at), CuCol(q, 7), 63);
                    ev_n++;
                }
            }
            S.finalize(q);
        } else {
            fail_code = "DB_UNAVAILABLE";
            _snprintf(fail_msg, sizeof(fail_msg), "evidence 表查询失败");
        }

        if (!fail_code && has_audit) {
            /* 5) 全链审计哈希重算（只读；与 db.c AuditVerify 相同 canonical 格式） */
            sqlite3_stmt* ast = NULL;
            chain_ok = 1;
            if (S.prepare_v2(g_db,
                    "SELECT seq,COALESCE(actor,''),COALESCE(action,''),COALESCE(resource,''),"
                    "COALESCE(resource_id,''),COALESCE(at,''),COALESCE(prev_hash,''),COALESCE(hash,''),"
                    "COALESCE(detail,'') FROM audit_events ORDER BY seq", -1, &ast, NULL) == SQLITE_OK) {
                char prev[80] = "GENESIS";
                while (S.step(ast) == SQLITE_ROW) {
                    int seq = S.column_int(ast, 0);
                    const char* actor = CuCol(ast, 1);
                    const char* action = CuCol(ast, 2);
                    const char* res = CuCol(ast, 3);
                    const char* rid = CuCol(ast, 4);
                    const char* at = CuCol(ast, 5);
                    const char* ph = CuCol(ast, 6);
                    const char* h = CuCol(ast, 7);
                    const char* detail = CuCol(ast, 8);
                    char canon[4096];
                    char calc[65];
                    audit_total_events++;
                    _snprintf(canon, sizeof(canon), "%s|%d|%s|%s|%s|%s|%s|%s",
                              prev, seq, actor, action, res, rid, at, detail);
                    canon[sizeof(canon) - 1] = 0;
                    Sha256Hex(canon, calc);
                    if (!ph[0] || !h[0] || _stricmp(ph, prev) != 0 || _stricmp(h, calc) != 0) {
                        char phs[24], hs[24], cps[24], pvs[24];
                        chain_ok = 0;
                        CuPrefix(phs, sizeof(phs), ph, CU_PREFIX_LEN);
                        CuPrefix(hs, sizeof(hs), h, CU_PREFIX_LEN);
                        CuPrefix(cps, sizeof(cps), calc, CU_PREFIX_LEN);
                        CuPrefix(pvs, sizeof(pvs), prev, CU_PREFIX_LEN);
                        _snprintf(chain_broken, sizeof(chain_broken),
                                  "审计哈希链断裂于 seq %d：存储 prev_hash=%s/hash=%s，重算 hash=%s，期望 prev_hash=%s",
                                  seq, phs, hs, cps, pvs);
                        chain_broken[sizeof(chain_broken) - 1] = 0;
                        break;
                    }
                    _snprintf(prev, sizeof(prev), "%s", h);
                    prev[sizeof(prev) - 1] = 0;
                }
                S.finalize(ast);
            } else {
                chain_ok = -1;
                has_audit = 0;
            }
        }

        if (!fail_code) {
            /* 6) 构建输出 JSON */
            out = cJSON_CreateObject();
            items = cJSON_CreateArray();
            global_anoms = cJSON_CreateArray();
            notes = cJSON_CreateArray();
            if (!out || !items || !global_anoms || !notes || !items) {
                fail_code = "DB_UNAVAILABLE";
                _snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法构建审计结果");
            } else {
                int i;
                for (i = 0; i < ev_n; i++) {
                    cJSON* item = cJSON_CreateObject();
                    if (!item) continue;
                    CuAuditOne(&evs[i], has_custody, has_audit, item, &stt);
                    cJSON_AddItemToArray(items, item);
                    stt.evidence_count++;
                }

                /* 全局异常 */
                if (stt.evidence_count == 0) {
                    if (ev_filter[0]) {
                        char d[360];
                        _snprintf(d, sizeof(d), "案件 %s 中未找到证据 id=%s", actual_case, ev_filter);
                        d[sizeof(d) - 1] = 0;
                        CuAddAnomaly(global_anoms, "evidence_not_found", d);
                    } else {
                        CuAddAnomaly(global_anoms, "no_evidence", "该案件在 evidence 表中没有任何证据记录");
                    }
                    stt.anomalies_count++;
                }
                if (ev_truncated) {
                    char d[200];
                    _snprintf(d, sizeof(d), "证据数量超过上限 %d，仅审计前 %d 条", CU_MAX_ITEMS, CU_MAX_ITEMS);
                    d[sizeof(d) - 1] = 0;
                    CuAddAnomaly(global_anoms, "evidence_truncated", d);
                    stt.anomalies_count++;
                }
                if (has_audit && chain_ok == 0) {
                    CuAddAnomaly(global_anoms, "audit_chain_broken", chain_broken);
                    stt.anomalies_count++;
                }

                /* notes：数据来源 / 匹配规则 / 校验方式 / 限制 */
                CuAddNote(notes, "数据来源：本地 SQLite 只读查询 cases / evidence / evidence_custody / audit_events 表；未写库、未写文件、未访问网络，未编造任何哈希或事件。");
                CuAddNote(notes, "evidence 表实际列：id/case_id/code/type/status/source/hash/description/collected_at；该表无 name/created_at 列，name 取 code（空则取 id），时间取 collected_at。");
                if (has_custody) CuAddNote(notes, "保管记录：evidence_custody 按 rowid 升序读取；保管链校验 canonical=prev_hash|evidence_id|action|from_party|to_party|at，逐条重算 SHA-256 比对 prev_hash/hash（初始 prev_hash=GENESIS）。");
                else CuAddNote(notes, "数据库不存在 evidence_custody 表：已跳过保管记录与保管链校验，custody_record_count/custody_chain_ok 为 null。");
                if (has_audit) {
                    CuAddNote(notes, "审计事件匹配规则：audit_events.resource_id = 证据 id，或 resource_id = 证据编号 code，或 detail 包含证据 id；按 seq 升序，每证最多输出 50 条，detail 截断为 200 字节。");
                    CuAddNote(notes, "审计哈希链校验：与 Audit()/AuditVerify() 相同的 canonical=prev_hash|seq|actor|action|resource|resource_id|at|detail，按 seq 升序逐行重算 SHA-256 并比对 prev_hash/hash（只读全链重算，遇首个断点即停止）。");
                } else {
                    CuAddNote(notes, "数据库不存在 audit_events 表（或查询失败）：已跳过审计事件匹配与全链哈希校验，chain_ok=null。");
                }
                CuAddNote(notes, "summary.audit_event_count 为各证据匹配到的审计事件数之和（同一事件可能同时匹配多条证据）；audit_total_events 为 audit_events 表总行数；anomalies_count 含全局异常。");
                CuAddNote(notes, "文本匹配为启发式关联，可能漏掉或误收事件；custody 链校验仅验证库内记录自洽，不能证明线下实物保管真实；结果仅供人工复核（requires_human_review=true）。");

                cJSON_AddBoolToObject(out, "ok", 1);
                cJSON_AddStringToObject(out, "tool", "custody_audit");
                cJSON_AddStringToObject(out, "case_id", actual_case);
                if (ev_filter[0]) cJSON_AddStringToObject(out, "evidence_id", ev_filter);

                /* summary */
                {
                    cJSON* sm = cJSON_CreateObject();
                    if (sm) {
                        cJSON_AddNumberToObject(sm, "evidence_count", stt.evidence_count);
                        cJSON_AddNumberToObject(sm, "with_hash", stt.with_hash);
                        cJSON_AddNumberToObject(sm, "missing_hash", stt.missing_hash);
                        cJSON_AddNumberToObject(sm, "missing_source", stt.missing_source);
                        cJSON_AddNumberToObject(sm, "missing_time", stt.missing_time);
                        cJSON_AddNumberToObject(sm, "no_custody_count", stt.no_custody);
                        cJSON_AddNumberToObject(sm, "custody_records", (double)stt.custody_total);
                        cJSON_AddNumberToObject(sm, "custody_chain_fail_count", stt.chain_fail);
                        cJSON_AddNumberToObject(sm, "audit_event_count", (double)stt.audit_sum);
                        cJSON_AddNumberToObject(sm, "audit_total_events", (double)audit_total_events);
                        if (chain_ok < 0) cJSON_AddNullToObject(sm, "chain_ok");
                        else cJSON_AddBoolToObject(sm, "chain_ok", chain_ok ? 1 : 0);
                        cJSON_AddNumberToObject(sm, "anomalies_count", stt.anomalies_count);
                        cJSON_AddItemToObject(out, "summary", sm);
                    }
                }
                cJSON_AddItemToObject(out, "items", items);
                cJSON_AddItemToObject(out, "global_anomalies", global_anoms);
                cJSON_AddItemToObject(out, "notes", notes);
                cJSON_AddBoolToObject(out, "requires_human_review", 1);
                items = NULL; global_anoms = NULL; notes = NULL;
            }
        }
        free(evs);
    }

    DbUnlock();
    cJSON_Delete(root);

    if (fail_code) {
        if (out) { cJSON_Delete(out); out = NULL; }
        return CuFail(fail_code, fail_msg[0] ? fail_msg : "审计失败", err, err_cap);
    }
    if (!out) return CuFail("DB_UNAVAILABLE", "内存不足，无法构建审计结果", err, err_cap);
    return CuPrint(out);
}
