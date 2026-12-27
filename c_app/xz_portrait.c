/* xz_portrait.c - 犀照「模拟画像室」（嫌疑人 / 物证物体 / 车辆交通工具 / 现场瞬间还原；详见 xz_portrait.h 契约） */
#define _CRT_SECURE_NO_WARNINGS
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "httpjson.h"
#include "xz_innov_util.h"
#include "xz_portrait.h"
#ifndef _WIN32
#include <unistd.h>
#endif

#define PT_PNG_B64_MAX      (8 * 1024 * 1024)   /* 保存画像 base64 上限（约 6MB PNG） */
#define PT_IMG_RESP_MAX     (12 * 1024 * 1024)  /* 图像生成 API 响应缓冲 */
#define PT_REF_ONE_MAX      (4 * 1024 * 1024)   /* 单张参考图（dataurl 字符串）上限 */
#define PT_REF_TOTAL_MAX    (12 * 1024 * 1024)  /* 全部参考图合计上限 */

#define PT_IMG_MODEL_DEF      "doubao-seedream-3-0-t2i-250415"
#define PT_IMG_EDIT_MODEL_DEF "doubao-seedream-4-0-250828"   /* 支持 image 参考图（图生图） */
#define PT_IMG_BASE_DEF       "https://ark.cn-beijing.volces.com/api/v3/images/generations"
#define PT_LOCAL_URL_DEF      "http://127.0.0.1:8779"
#define PT_NEG_DEFAULT        "cartoon, illustration, painting, sketch, anime, 3d render, cgi, doll, plastic, deformed, disfigured, bad anatomy, extra fingers, mutated hands, text, letters, signs, watermark, border, frame, blurry, lowres, child"

/* ---------------------------------------------------------------- 基础工具 */
static int pt_b64val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}
static int pt_b64_decode(const char* s, unsigned char* out, int outCap) {
    int v = 0, bits = 0, n = 0;
    if (!s) return 0;
    for (; *s; s++) {
        int c = (unsigned char)*s;
        if (c == '=') break;
        c = pt_b64val(c);
        if (c < 0) continue;
        v = (v << 6) | c;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n < outCap) out[n++] = (unsigned char)((v >> bits) & 0xFF);
        }
    }
    return n;
}
static const char* pt_strip_dataurl(const char* b64) {
    if (!b64) return "";
    if (!strncmp(b64, "data:", 5)) {
        const char* comma = strchr(b64, ',');
        if (comma) return comma + 1;
    }
    return b64;
}
static void pt_norm_target(const char* in, char* out, int cap) {
    if (!in) { XuCopy(out, (size_t)cap, "suspect"); return; }
    if (!_stricmp(in, "suspect") || !strcmp(in, "嫌疑人") || !strcmp(in, "人像") || !strcmp(in, "person") || !strcmp(in, "portrait")) XuCopy(out, (size_t)cap, "suspect");
    else if (!_stricmp(in, "vehicle") || !strcmp(in, "车辆") || !strcmp(in, "交通工具") || !strcmp(in, "car")) XuCopy(out, (size_t)cap, "vehicle");
    else if (!_stricmp(in, "evidence") || !strcmp(in, "物证") || !strcmp(in, "证物")) XuCopy(out, (size_t)cap, "evidence");
    else if (!_stricmp(in, "object") || !strcmp(in, "物体") || !strcmp(in, "物品")) XuCopy(out, (size_t)cap, "object");
    else if (!_stricmp(in, "scene") || !strcmp(in, "现场") || !strcmp(in, "现场还原") || !strcmp(in, "现场还原图") || !strcmp(in, "还原")) XuCopy(out, (size_t)cap, "scene");
    else XuCopy(out, (size_t)cap, "suspect");
}
static const char* pt_type_label(const char* t) {
    if (!strcmp(t, "suspect")) return "画像（嫌疑人/人员）";
    if (!strcmp(t, "vehicle")) return "画像（车辆/交通工具）";
    if (!strcmp(t, "scene")) return "还原图（现场瞬间）";
    return "画像（物证/物体）";
}
static const char* pt_default_name(const char* t) {
    if (!strcmp(t, "suspect")) return "未命名嫌疑人画像";
    if (!strcmp(t, "vehicle")) return "未命名车辆画像";
    if (!strcmp(t, "scene")) return "未命名现场还原图";
    return "未命名物证画像";
}

/* 按 id 读取已保存画像的列（实现见下方 pt_rec_field） */
static char* pt_rec_field(const char* id, const char* col);

/* 追加式字符串拼接（自动截断、保证 \0 结尾） */
static void pt_app(char* buf, int cap, const char* s) {
    size_t l;
    if (!buf || cap <= 0 || !s || !s[0]) return;
    l = strlen(buf);
    if (l >= (size_t)cap - 1) return;
    _snprintf(buf + l, (size_t)cap - l, "%s", s);
    buf[cap - 1] = 0;
}
static void pt_appf(char* buf, int cap, const char* fmt, ...) {
    size_t l;
    va_list ap;
    if (!buf || cap <= 0 || !fmt) return;
    l = strlen(buf);
    if (l >= (size_t)cap - 1) return;
    va_start(ap, fmt);
    _vsnprintf(buf + l, (size_t)cap - l, fmt, ap);
    va_end(ap);
    buf[cap - 1] = 0;
}

/* ---------------------------------------------------------------- 建表 */
static int pt_ensured = 0;
static void pt_ensure_table(void) {
    if (pt_ensured) return;
    DbLock();
    DbRun("CREATE TABLE IF NOT EXISTS portrait_sketches("
          "id TEXT PRIMARY KEY, case_id TEXT, target_type TEXT, name TEXT, "
          "features TEXT, note TEXT, png_b64 TEXT, sha256 TEXT, source TEXT, "
          "ai_generated INTEGER DEFAULT 0, evidence_id TEXT, created_by TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_portrait_case ON portrait_sketches(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_portrait_updated ON portrait_sketches(updated_at)", NULL, 0);
    DbUnlock();
    pt_ensured = 1;
}

static void pt_bind(sqlite3_stmt* st, int i, const char* v) {
    S.bind_text(st, i, v ? v : "", -1, SQLITE_TRANSIENT);
}
static const char* pt_col(sqlite3_stmt* st, int i) {
    const unsigned char* p = S.column_text(st, i);
    return p ? (const char*)p : "";
}

/* 特征 JSON 文本 → cJSON 对象（解析失败返回空对象） */
static cJSON* pt_features_obj(const char* text) {
    cJSON* o = NULL;
    if (text && text[0]) o = cJSON_Parse(text);
    if (!o || !cJSON_IsObject(o)) { if (o) cJSON_Delete(o); return cJSON_CreateObject(); }
    return o;
}

/* 存入案件证据 + 保管链首条（复用 equipment 同一证据/保管链结构，from_party="portrait"） */
static int pt_add_evidence(const char* case_id, const char* target_type, const char* name,
                           const char* desc, const char* hash_seed, char* out_id, int idcap, char* out_code, int ccap) {
    char id[64], now[32], code[128], hash[65], canon[2048], prev[80] = "GENESIS";
    sqlite3_stmt* st = NULL;
    int ok = 0;
    (void)name;
    if (!case_id || !case_id[0]) return 0;
    NewId("ev", id, (int)sizeof(id));
    NowStr(now, (int)sizeof(now));
    _snprintf(code, sizeof(code), "PT-%s", id + (strlen(id) > 8 ? strlen(id) - 8 : 0));
    code[sizeof(code) - 1] = 0;
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", code, desc ? desc : "", pt_type_label(target_type), now, hash_seed ? hash_seed : "");
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, hash);
    DbLock();
    if (S.prepare_v2(g_db, "INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) VALUES(?,?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
        pt_bind(st, 1, id); pt_bind(st, 2, case_id); pt_bind(st, 3, code);
        pt_bind(st, 4, pt_type_label(target_type));
        pt_bind(st, 5, "DISCOVERED"); pt_bind(st, 6, "portrait");
        pt_bind(st, 7, hash); pt_bind(st, 8, desc ? desc : ""); pt_bind(st, 9, now);
        if (S.step(st) == SQLITE_DONE) ok = 1;
        S.finalize(st);
    }
    if (ok) {
        char cid[64], chash[65], prevbuf[80], canon2[512];
        sqlite3_stmt* s2 = NULL;
        if (S.prepare_v2(g_db, "SELECT hash FROM evidence_custody WHERE evidence_id=? ORDER BY rowid DESC LIMIT 1", -1, &s2, NULL) == SQLITE_OK) {
            pt_bind(s2, 1, id);
            if (S.step(s2) == SQLITE_ROW) XuCopy(prevbuf, sizeof(prevbuf), pt_col(s2, 0));
            else prevbuf[0] = 0;
            S.finalize(s2);
            if (prevbuf[0]) XuCopy(prev, sizeof(prev), prevbuf);
        }
        /* canonical 必须与入库列 from_party="portrait"、to_party="" 一致，保管链校验才通过 */
        _snprintf(canon2, sizeof(canon2), "%s|%s|DISCOVERED|portrait||%s", prev, id, now);
        canon2[sizeof(canon2) - 1] = 0;
        Sha256Hex(canon2, chash);
        NewId("cust", cid, (int)sizeof(cid));
        if (S.prepare_v2(g_db, "INSERT INTO evidence_custody(id,evidence_id,action,from_party,to_party,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?,?)", -1, &s2, NULL) == SQLITE_OK) {
            pt_bind(s2, 1, cid); pt_bind(s2, 2, id); pt_bind(s2, 3, "DISCOVERED");
            pt_bind(s2, 4, "portrait"); pt_bind(s2, 5, "");
            pt_bind(s2, 6, now); pt_bind(s2, 7, prev); pt_bind(s2, 8, chash);
            S.step(s2); S.finalize(s2);
        }
    }
    DbUnlock();
    if (ok) {
        Audit("api", "EVIDENCE_CREATED", "evidence", id, code);
        if (out_id && idcap > 0) XuCopy(out_id, (size_t)idcap, id);
        if (out_code && ccap > 0) XuCopy(out_code, (size_t)ccap, code);
    }
    return ok;
}

/* ---------------------------------------------------------------- save */
static char* pt_save(cJSON* root) {
    const char* id_in = XuJStr(root, "id");
    const char* case_in = XuJStr(root, "case_id");
    const char* name_in = XuJStr(root, "name");
    const char* note_in = XuJStr(root, "note");
    const char* src_in = XuJStr(root, "source");
    const char* by_in = XuJStr(root, "by");
    char ttype[24], name[160], cid[128], id[64], now[32], sha[65], code[64] = "";
    char* resolved = NULL;
    char* feat_txt = NULL;
    char* png_inherit = NULL;
    const char* png_raw = XuJStr(root, "png_b64");
    const char* png = pt_strip_dataurl(png_raw);
    size_t png_len;
    int ai_gen = XuJBool(root, "ai_generated", 0);
    int as_ev = XuJBool(root, "as_evidence", 0);
    cJSON* fobj = NULL;
    cJSON* out = cJSON_CreateObject();
    char* outtxt;

    pt_ensure_table();
    pt_norm_target(XuJStr(root, "target_type"), ttype, (int)sizeof(ttype));
    XuCopy(name, sizeof(name), (name_in && name_in[0]) ? name_in : pt_default_name(ttype));
    /* 按已有 id 更新记录且未重新上传 PNG 时，沿用该记录已保存的 PNG（便于语义/编排更新名称、备注、特征或存入证据链） */
    if ((!png || strlen(png) < 16) && id_in && id_in[0]) {
        png_inherit = pt_rec_field(id_in, "png_b64");
        if (png_inherit && png_inherit[0]) png = pt_strip_dataurl(png_inherit);
        else if (png_inherit) { free(png_inherit); png_inherit = NULL; }
    }
    png_len = png ? strlen(png) : 0;
    if (png_len < 16) { if (png_inherit) free(png_inherit); cJSON_Delete(out); return XuFail("缺少 png_b64（画像需要由本地拼图或 AI 生成后保存）"); }
    if (png_len > PT_PNG_B64_MAX) { if (png_inherit) free(png_inherit); cJSON_Delete(out); return XuFail("画像图片过大（请缩小画布或降低分辨率）"); }
    /* 校验 base64 可解码（不落库损坏数据） */
    {
        unsigned char head[16];
        int hn = pt_b64_decode(png, head, (int)sizeof(head));
        if (hn < 4) { if (png_inherit) free(png_inherit); cJSON_Delete(out); return XuFail("png_b64 不是有效的 Base64 图片数据"); }
    }
    if (case_in && case_in[0]) {
        resolved = XuResolveCaseId(case_in);
        if (!resolved) { if (png_inherit) free(png_inherit); cJSON_Delete(out); return XuFail("案件不存在（case_id 需为案件 ID 或案号）"); }
        XuCopy(cid, sizeof(cid), resolved);
        free(resolved);
    } else cid[0] = 0;

    {
        cJSON* f = cJSON_GetObjectItemCaseSensitive(root, "features");
        if (f && cJSON_IsObject(f)) fobj = cJSON_Duplicate(f, 1);
        else if (f && cJSON_IsString(f) && f->valuestring && f->valuestring[0]) {
            cJSON* p = cJSON_Parse(f->valuestring);
            fobj = (p && cJSON_IsObject(p)) ? p : NULL;
            if (!fobj && p) cJSON_Delete(p);
        }
        if (!fobj) fobj = cJSON_CreateObject();
        feat_txt = cJSON_PrintUnformatted(fobj);
        cJSON_Delete(fobj);
    }
    Sha256Hex(png, sha);
    NowStr(now, (int)sizeof(now));

    XuCopy(id, sizeof(id), id_in && id_in[0] ? id_in : "");
    if (id[0]) {
        char* exist = DbScalar("SELECT id FROM portrait_sketches WHERE id=? LIMIT 1", (const char*[]){ id }, 1);
        if (!exist) { id[0] = 0; } else free(exist);
    }
    if (!id[0]) NewId("pt", id, (int)sizeof(id));

    {
        const char* ps[13];
        int ok;
        ps[0] = cid; ps[1] = ttype; ps[2] = name; ps[3] = feat_txt ? feat_txt : "{}";
        ps[4] = note_in ? note_in : ""; ps[5] = png; ps[6] = sha;
        ps[7] = src_in && src_in[0] ? src_in : "desktop";
        ps[8] = ai_gen ? "1" : "0"; ps[9] = by_in && by_in[0] ? by_in : "admin";
        ps[10] = now; ps[11] = now; ps[12] = id;
        DbLock();
        ok = DbRun("INSERT INTO portrait_sketches(case_id,target_type,name,features,note,png_b64,sha256,source,ai_generated,created_by,created_at,updated_at,id) "
                   "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?) "
                   "ON CONFLICT(id) DO UPDATE SET case_id=excluded.case_id,target_type=excluded.target_type,name=excluded.name,features=excluded.features,"
                   "note=excluded.note,png_b64=excluded.png_b64,sha256=excluded.sha256,source=excluded.source,ai_generated=excluded.ai_generated,updated_at=excluded.updated_at",
                   ps, 13);
        DbUnlock();
        if (!ok) { free(feat_txt); if (png_inherit) free(png_inherit); cJSON_Delete(out); return XuFail("画像保存失败（数据库写入错误）"); }
    }

    /* 可选：存入案件证据（SHA-256 + 保管链首条 + 审计） */
    {
        char* ev_exist = DbScalar("SELECT COALESCE(evidence_id,'') FROM portrait_sketches WHERE id=?", (const char*[]){ id }, 1);
        if (as_ev && cid[0] && (!ev_exist || !ev_exist[0])) {
            char evid[64], evcode[64], desc[1024];
            _snprintf(desc, sizeof(desc), "%s（%s%s）：%s", name, pt_type_label(ttype), ai_gen ? "·AI 生成（仅辅助）" : "·本地拼图", note_in ? note_in : "");
            desc[sizeof(desc) - 1] = 0;
            if (pt_add_evidence(cid, ttype, name, desc, sha, evid, (int)sizeof(evid), evcode, (int)sizeof(evcode))) {
                DbRun("UPDATE portrait_sketches SET evidence_id=? WHERE id=?", (const char*[]){ evid, id }, 2);
                XuCopy(code, sizeof(code), evcode);
            }
        }
        if (ev_exist) free(ev_exist);
    }

    /* 审计 + 案件时间线（不写图片/特征全文） */
    {
        char det[320];
        _snprintf(det, sizeof(det), "%s:%s sha256=%s%s", ttype, name, sha, code[0] ? " +evidence" : "");
        det[sizeof(det) - 1] = 0;
        Audit((src_in && !_stricmp(src_in, "wenjian")) ? "闻简" : "桌面", "PORTRAIT_SAVE", "portrait", id, det);
        if (cid[0]) {
            char evdet[360];
            _snprintf(evdet, sizeof(evdet), "模拟画像-%s：%s（sha256 %.12s%s）", ttype, name, sha, code[0] ? "，已存证据" : "");
            evdet[sizeof(evdet) - 1] = 0;
            XuCaseEvent(cid, (src_in && !_stricmp(src_in, "wenjian")) ? "闻简" : "admin", "portrait", evdet);
        }
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "id", id);
    cJSON_AddStringToObject(out, "case_id", cid);
    cJSON_AddStringToObject(out, "target_type", ttype);
    cJSON_AddStringToObject(out, "name", name);
    cJSON_AddStringToObject(out, "sha256", sha);
    cJSON_AddBoolToObject(out, "ai_generated", ai_gen);
    {
        char* evid = DbScalar("SELECT COALESCE(evidence_id,'') FROM portrait_sketches WHERE id=?", (const char*[]){ id }, 1);
        cJSON_AddStringToObject(out, "evidence_id", (evid && evid[0]) ? evid : "");
        if (evid) free(evid);
    }
    if (code[0]) cJSON_AddStringToObject(out, "evidence_code", code);
    free(feat_txt);
    if (png_inherit) free(png_inherit);
    outtxt = XuPrint(out);
    return outtxt;
}

/* ---------------------------------------------------------------- list / get */
static void pt_fill_meta(cJSON* o, sqlite3_stmt* st, int with_png) {
    cJSON_AddStringToObject(o, "id", pt_col(st, 0));
    cJSON_AddStringToObject(o, "case_id", pt_col(st, 1));
    cJSON_AddStringToObject(o, "target_type", pt_col(st, 2));
    cJSON_AddStringToObject(o, "name", pt_col(st, 3));
    cJSON_AddItemToObject(o, "features", pt_features_obj(pt_col(st, 4)));
    cJSON_AddStringToObject(o, "note", pt_col(st, 5));
    if (with_png) {
        cJSON_AddStringToObject(o, "png_b64", pt_col(st, 6));
        cJSON_AddBoolToObject(o, "has_png", pt_col(st, 6)[0] != 0);
    } else cJSON_AddBoolToObject(o, "has_png", pt_col(st, 6)[0] != 0);
    cJSON_AddStringToObject(o, "sha256", pt_col(st, 7));
    cJSON_AddStringToObject(o, "source", pt_col(st, 8));
    cJSON_AddBoolToObject(o, "ai_generated", atoi(pt_col(st, 9)) != 0);
    cJSON_AddStringToObject(o, "evidence_id", pt_col(st, 10));
    cJSON_AddStringToObject(o, "created_by", pt_col(st, 11));
    cJSON_AddStringToObject(o, "created_at", pt_col(st, 12));
    cJSON_AddStringToObject(o, "updated_at", pt_col(st, 13));
}

static char* pt_list(cJSON* root) {
    char cid[128] = "", ttype[24] = "";
    char* resolved = NULL;
    const char* case_in = XuJStr(root, "case_id");
    const char* tt_in = XuJStr(root, "target_type");
    int limit = XuJInt(root, "limit", 60);
    int with_png = XuJBool(root, "with_png", 0);
    cJSON* arr = cJSON_CreateArray();
    cJSON* out = cJSON_CreateObject();
    sqlite3_stmt* st = NULL;
    char sql[512];

    pt_ensure_table();
    if (limit < 1) limit = 1;
    if (limit > 200) limit = 200;
    if (case_in && case_in[0]) {
        resolved = XuResolveCaseId(case_in);
        if (!resolved) { cJSON_Delete(arr); cJSON_Delete(out); return XuFail("案件不存在"); }
        XuCopy(cid, sizeof(cid), resolved);
        free(resolved);
    }
    if (tt_in && tt_in[0]) pt_norm_target(tt_in, ttype, (int)sizeof(ttype));
    _snprintf(sql, sizeof(sql),
              "SELECT id,case_id,target_type,name,features,note,png_b64,sha256,source,ai_generated,evidence_id,created_by,created_at,updated_at "
              "FROM portrait_sketches WHERE (?='' OR case_id=?) AND (?='' OR target_type=?) ORDER BY updated_at DESC, rowid DESC LIMIT %d", limit);
    sql[sizeof(sql) - 1] = 0;
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        pt_bind(st, 1, cid); pt_bind(st, 2, cid); pt_bind(st, 3, ttype); pt_bind(st, 4, ttype);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            pt_fill_meta(o, st, with_png);
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddItemToObject(out, "portraits", arr);
    cJSON_AddNumberToObject(out, "count", cJSON_GetArraySize(arr));
    return XuPrint(out);
}

static char* pt_get(cJSON* root) {
    const char* id = XuJStr(root, "id");
    cJSON* out = cJSON_CreateObject();
    cJSON* po = cJSON_CreateObject();
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!id || !id[0]) { cJSON_Delete(out); return XuFail("缺少 id"); }
    pt_ensure_table();
    DbLock();
    if (S.prepare_v2(g_db, "SELECT id,case_id,target_type,name,features,note,png_b64,sha256,source,ai_generated,evidence_id,created_by,created_at,updated_at "
                          "FROM portrait_sketches WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        pt_bind(st, 1, id);
        if (S.step(st) == SQLITE_ROW) { pt_fill_meta(po, st, 1); found = 1; }
        S.finalize(st);
    }
    DbUnlock();
    if (!found) { cJSON_Delete(po); cJSON_Delete(out); return XuFail("画像不存在"); }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddItemToObject(out, "portrait", po);
    return XuPrint(out);
}

static char* pt_delete(cJSON* root) {
    const char* id = XuJStr(root, "id");
    cJSON* out = cJSON_CreateObject();
    int ch = 0;
    if (!id || !id[0]) { cJSON_Delete(out); return XuFail("缺少 id"); }
    pt_ensure_table();
    DbLock();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "DELETE FROM portrait_sketches WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            pt_bind(st, 1, id);
            if (S.step(st) == SQLITE_DONE) ch = S.changes ? S.changes(g_db) : 1;
            S.finalize(st);
        }
    }
    DbUnlock();
    if (ch <= 0) { cJSON_Delete(out); return XuFail("画像不存在或已删除"); }
    Audit("api", "PORTRAIT_DEL", "portrait", id, "画像删除");
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "id", id);
    return XuPrint(out);
}

/* ---------------------------------------------------------------- 全量特征字段表（与前端 FIELDS 一致，用于提示词编译） */
typedef struct { const char* k; const char* lab; } PtFieldLab;
static const PtFieldLab PT_SUSPECT_FIELDS[] = {
    {"gender", "性别"}, {"age_range", "年龄段"}, {"face_shape", "脸型"}, {"skin_tone", "肤色"},
    {"forehead", "额头"}, {"hair_style", "发型"}, {"hair_color", "发色"}, {"hairline", "发际线"},
    {"eyebrows", "眉毛"}, {"eyes", "眼睛"}, {"eye_color", "眼色"}, {"eyelids", "眼皮"},
    {"nose", "鼻子"}, {"mouth", "嘴型"}, {"lips", "嘴唇"}, {"ears", "耳朵"}, {"teeth", "牙齿"},
    {"beard", "胡须"}, {"mustache", "唇须"}, {"glasses", "眼镜"}, {"hat", "帽子"}, {"mask", "口罩面罩"},
    {"build", "体型"}, {"height", "身高"}, {"posture", "体态步态"},
    {"clothing_top", "上衣"}, {"clothing_outer", "外套"}, {"clothing_style", "上衣款式"}, {"clothing_pattern", "衣着花纹"},
    {"clothing_bottom", "下装"}, {"shoes", "鞋"}, {"shoes_type", "鞋类"}, {"bag", "背包携带物"}, {"bag_style", "包袋款式"},
    {"accessories", "饰品配件"}, {"scar_mark", "疤痕痣胎记纹身"},
    {"expression", "表情"}, {"voice", "口音声音"}, {"other_notes", "其他细节"}, {"summary", "摘要"}
};
#define PT_SUSPECT_N ((int)(sizeof(PT_SUSPECT_FIELDS) / sizeof(PT_SUSPECT_FIELDS[0])))
static const PtFieldLab PT_VEHICLE_FIELDS[] = {
    {"vehicle_type", "车辆类型"}, {"color", "主色"}, {"color2", "副色"}, {"pattern", "涂装样式"},
    {"body_style", "车身形式"}, {"windows", "车窗"}, {"wheels", "车轮轮毂"}, {"lights", "车灯"},
    {"plate", "车牌"}, {"brand_mark", "车标品牌"}, {"text_mark", "车身文字标识"}, {"roof_sign", "车顶标识灯牌"},
    {"cargo", "载物"}, {"damage", "破损"}, {"modification", "改装"}, {"direction", "行驶方向"},
    {"size", "尺寸"}, {"occupants", "车内人员"}, {"other_notes", "其他细节"}, {"summary", "摘要"}
};
#define PT_VEHICLE_N ((int)(sizeof(PT_VEHICLE_FIELDS) / sizeof(PT_VEHICLE_FIELDS[0])))
static const PtFieldLab PT_EVIDENCE_FIELDS[] = {
    {"category", "物品类别"}, {"shape", "形状"}, {"color", "主色"}, {"color2", "副色"},
    {"material", "材质"}, {"size", "尺寸"}, {"brand", "品牌型号"}, {"text_mark", "文字标识"},
    {"damage", "破损"}, {"features", "明显特征"}, {"quantity", "数量"}, {"stains", "污渍残留"},
    {"other_notes", "其他细节"}, {"summary", "摘要"}
};
#define PT_EVIDENCE_N ((int)(sizeof(PT_EVIDENCE_FIELDS) / sizeof(PT_EVIDENCE_FIELDS[0])))
static const PtFieldLab PT_ENV_FIELDS[] = {
    {"env_type", "场景类型"}, {"moment", "时间时刻"}, {"time_of_day", "时段"}, {"weather", "天气"},
    {"lighting", "光线"}, {"ground", "地面"}, {"environment", "环境"}, {"atmosphere", "氛围"},
    {"other_notes", "场景补充"}
};
#define PT_ENV_N ((int)(sizeof(PT_ENV_FIELDS) / sizeof(PT_ENV_FIELDS[0])))

static void pt_fields_for(const char* ttype, const PtFieldLab** list, int* n) {
    if (!strcmp(ttype, "vehicle")) { *list = PT_VEHICLE_FIELDS; *n = PT_VEHICLE_N; }
    else if (!strcmp(ttype, "evidence") || !strcmp(ttype, "object")) { *list = PT_EVIDENCE_FIELDS; *n = PT_EVIDENCE_N; }
    else { *list = PT_SUSPECT_FIELDS; *n = PT_SUSPECT_N; }
}

/* 读取 JSON 值为展示文本（字符串/数字/布尔/字符串数组） */
static void pt_json_text(cJSON* v, char* out, int cap) {
    out[0] = 0;
    if (!v || cap <= 1) return;
    if (cJSON_IsString(v) && v->valuestring) XuClipUtf8(out, (size_t)cap, v->valuestring, (size_t)cap - 1);
    else if (cJSON_IsNumber(v)) { _snprintf(out, (size_t)cap, "%g", v->valuedouble); out[cap - 1] = 0; }
    else if (cJSON_IsBool(v)) XuCopy(out, (size_t)cap, cJSON_IsTrue(v) ? "是" : "否");
    else if (cJSON_IsArray(v)) {
        int i, n = cJSON_GetArraySize(v);
        char piece[160];
        for (i = 0; i < n; i++) {
            cJSON* it = cJSON_GetArrayItem(v, i);
            char one[160];
            if (cJSON_IsString(it) && it->valuestring) XuCopy(one, sizeof(one), it->valuestring);
            else if (cJSON_IsNumber(it)) { _snprintf(one, sizeof(one), "%g", it->valuedouble); one[sizeof(one) - 1] = 0; }
            else continue;
            if (!one[0]) continue;
            _snprintf(piece, sizeof(piece), "%s%s", out[0] ? "、" : "", one);
            piece[sizeof(piece) - 1] = 0;
            pt_app(out, cap, piece);
        }
    }
}

static int pt_val_skip(const char* v) {
    if (!v || !v[0]) return 1;
    if (!strcmp(v, "未知") || !strcmp(v, "不确定") || !strcmp(v, "不详") || !strcmp(v, "无") || !strcmp(v, "（未选）") || !strcmp(v, "-") || !strcmp(v, "未知/不详")) return 1;
    return 0;
}

static void pt_kv_append(char* buf, int cap, const char* label, const char* val) {
    if (pt_val_skip(val)) return;
    pt_appf(buf, cap, "%s：%s；", label, val);
}

/* 把特征对象按字段表拼成 "标签：值；…"，并附带字段表之外的额外键 */
static void pt_kv_fields(cJSON* f, const PtFieldLab* list, int nlist, char* buf, int cap) {
    int i;
    if (!f || !cJSON_IsObject(f) || !buf || cap <= 0) return;
    buf[0] = 0;
    for (i = 0; i < nlist; i++) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(f, list[i].k);
        char val[300];
        if (!v) continue;
        pt_json_text(v, val, (int)sizeof(val));
        pt_kv_append(buf, cap, list[i].lab, val);
    }
    {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, f) {
            const char* k = it->string;
            int known = 0, j;
            char val[300];
            if (!k || !k[0] || k[0] == '_' || !strcmp(k, "entities")) continue;
            for (j = 0; j < nlist; j++) if (!strcmp(k, list[j].k)) { known = 1; break; }
            if (known) continue;
            if (!cJSON_IsString(it) && !cJSON_IsNumber(it) && !cJSON_IsBool(it) && !cJSON_IsArray(it)) continue;
            pt_json_text(it, val, (int)sizeof(val));
            pt_kv_append(buf, cap, k, val);
        }
    }
}

/* ---------------------------------------------------------------- 提示词编译（单人像/车辆/物证） */
static void pt_build_prompt(const char* ttype, const char* name, const char* desc, cJSON* f, char* out, int cap) {
    char kv[1800] = "";
    char nm[200], ds[700];
    const PtFieldLab* list = NULL;
    int nlist = 0;
    const char* dn = (name && name[0]) ? name : pt_default_name(ttype);
    XuClipUtf8(nm, sizeof(nm), dn, 140);
    XuClipUtf8(ds, sizeof(ds), desc ? desc : "", 600);
    out[0] = 0;
    pt_fields_for(ttype, &list, &nlist);
    pt_kv_fields(f, list, nlist, kv, (int)sizeof(kv));

    if (!strcmp(ttype, "suspect")) {
        pt_appf(out, cap, "照片级写实刑事案件模拟画像（警方画像合成参考图，Raw photo 质感）。目标：%s。画面：人物正面半身像，纯色浅灰背景，柔和均匀影棚布光，面部五官清晰自然、表情自然，真实皮肤纹理与毛孔细节、自然眼神光、细密发丝，85mm 人像镜头，高清细节锐利，写实摄影质感，不得是特定真实公众人物形象。", nm);
        if (kv[0]) pt_appf(out, cap, "结构化特征：%s", kv);
        if (ds[0]) pt_appf(out, cap, "口述补充：%s。", ds);
        pt_app(out, cap, "不要出现任何文字、水印、边框或拼图痕迹。");
    } else if (!strcmp(ttype, "vehicle")) {
        pt_appf(out, cap, "照片级写实刑事案件车辆/交通工具模拟画像（警方协查参考图，Raw photo 质感）。目标：%s。画面：车辆侧前方 3/4 视角，完整车身，纯色浅灰背景，柔和棚拍光，真实车漆反光、车窗倒影与金属细节，85mm 镜头，高清锐利，写实摄影质感，清晰呈现车身颜色、车型、车窗、车灯、号牌、文字标识、载物、破损与改装细节；号牌仅呈现已知内容，未提供则留空或模糊处理。", nm);
        if (kv[0]) pt_appf(out, cap, "结构化特征：%s", kv);
        if (ds[0]) pt_appf(out, cap, "口述补充：%s。", ds);
        pt_app(out, cap, "不要出现任何文字水印、边框、拼图痕迹。");
    } else {
        pt_appf(out, cap, "照片级写实刑事案件物证/物品模拟画像（警方物证参考图，Raw photo 质感）。目标：%s。画面：单件物品居中特写，纯色浅灰背景，柔和棚拍光，真实材质纹理与反光、清晰呈现颜色、标识文字、破损与特征细节，微距质感，高清锐利。", nm);
        if (kv[0]) pt_appf(out, cap, "结构化特征：%s", kv);
        if (ds[0]) pt_appf(out, cap, "口述补充：%s。", ds);
        pt_app(out, cap, "不要出现任何文字水印、边框、拼图痕迹。");
    }
    out[cap - 1] = 0;
}

/* ---------------------------------------------------------------- 提示词编译（现场瞬间还原：环境 + 多实体） */
static void pt_entity_desc(cJSON* ent, int idx, char* out, int cap) {
    char role[80], kind[24], name[90], pos[70], facing[50], action[110], cloth[170], kv[760];
    cJSON* kd = cJSON_GetObjectItemCaseSensitive(ent, "kind");
    cJSON* fe = cJSON_GetObjectItemCaseSensitive(ent, "features");
    const PtFieldLab* list = NULL;
    int nlist = 0;
    out[0] = 0;
    if (!ent || !cJSON_IsObject(ent)) return;
    if (!cJSON_IsString(kd) || !kd->valuestring || !kd->valuestring[0]) kd = cJSON_GetObjectItemCaseSensitive(ent, "target_type");
    pt_norm_target((kd && cJSON_IsString(kd)) ? kd->valuestring : "", kind, (int)sizeof(kind));
    if (!strcmp(kind, "scene")) XuCopy(kind, sizeof(kind), "suspect");
    {
        char tmp[200];
        cJSON* v = cJSON_GetObjectItemCaseSensitive(ent, "role");
        pt_json_text(v, tmp, (int)sizeof(tmp));
        if (tmp[0]) XuCopy(role, sizeof(role), tmp);
        else XuCopy(role, sizeof(role), !strcmp(kind, "vehicle") ? "车辆" : (!strcmp(kind, "evidence") ? "物证" : "人员"));
        pt_json_text(cJSON_GetObjectItemCaseSensitive(ent, "name"), tmp, (int)sizeof(tmp));
        XuCopy(name, sizeof(name), tmp);
        pt_json_text(cJSON_GetObjectItemCaseSensitive(ent, "position"), tmp, (int)sizeof(tmp));
        XuCopy(pos, sizeof(pos), tmp);
        pt_json_text(cJSON_GetObjectItemCaseSensitive(ent, "facing"), tmp, (int)sizeof(tmp));
        XuCopy(facing, sizeof(facing), tmp);
        pt_json_text(cJSON_GetObjectItemCaseSensitive(ent, "action"), tmp, (int)sizeof(tmp));
        XuCopy(action, sizeof(action), tmp);
        pt_json_text(cJSON_GetObjectItemCaseSensitive(ent, "clothing"), tmp, (int)sizeof(tmp));
        XuCopy(cloth, sizeof(cloth), tmp);
    }
    pt_fields_for(kind, &list, &nlist);
    pt_kv_fields(fe, list, nlist, kv, (int)sizeof(kv));
    pt_appf(out, cap, "%d. %s%s", idx, role, name[0] ? name : "");
    pt_appf(out, cap, "（%s）", !strcmp(kind, "vehicle") ? "车辆/交通工具" : (!strcmp(kind, "evidence") ? "物证/物品" : "人物"));
    if (pos[0]) pt_appf(out, cap, "，位于%s", pos);
    if (facing[0]) pt_appf(out, cap, "，朝向%s", facing);
    if (action[0]) pt_appf(out, cap, "，动作/状态：%s", action);
    if (cloth[0]) pt_appf(out, cap, "，衣着：%s", cloth);
    if (kv[0]) pt_appf(out, cap, "；外观特征：%s", kv);
    pt_app(out, cap, "。");
}

static void pt_scene_env_line(cJSON* spec, char* out, int cap) {
    char kv[900] = "";
    cJSON* env = cJSON_GetObjectItemCaseSensitive(spec, "environment");
    if (env && cJSON_IsObject(env)) {
        pt_kv_fields(env, PT_ENV_FIELDS, PT_ENV_N, kv, (int)sizeof(kv));
    } else if (env && cJSON_IsString(env) && env->valuestring && env->valuestring[0]) {
        pt_appf(kv, (int)sizeof(kv), "环境：%s；", env->valuestring);
    }
    {
        int i;
        for (i = 0; i < PT_ENV_N; i++) {
            const char* k = PT_ENV_FIELDS[i].k;
            cJSON* v;
            char val[300];
            if (!strcmp(k, "environment")) continue; /* 字符串形式已处理，对象形式已处理 */
            v = cJSON_GetObjectItemCaseSensitive(spec, k);
            if (!v) continue;
            pt_json_text(v, val, (int)sizeof(val));
            pt_kv_append(kv, (int)sizeof(kv), PT_ENV_FIELDS[i].lab, val);
        }
    }
    XuCopy(out, (size_t)cap, kv);
}

static void pt_build_scene_prompt(cJSON* spec, const char* title, const char* desc, int with_refs, char* out, int cap) {
    char envkv[900] = "", ents[1900] = "", ds[800], tt[160], one[800];
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(spec, "entities");
    int i, n;
    out[0] = 0;
    XuClipUtf8(tt, sizeof(tt), (title && title[0]) ? title : "案发瞬间现场还原", 120);
    XuClipUtf8(ds, sizeof(ds), desc ? desc : "", 700);
    pt_scene_env_line(spec, envkv, (int)sizeof(envkv));
    n = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
    if (n > 10) n = 10;
    for (i = 0; i < n; i++) {
        cJSON* ent = cJSON_GetArrayItem(arr, i);
        one[0] = 0;
        pt_entity_desc(ent, i + 1, one, (int)sizeof(one));
        pt_app(ents, (int)sizeof(ents), one);
    }
    pt_appf(out, cap, "真实感刑事案件现场还原图（根据群众/目击者口述与分层拼图合成，还原案发瞬间的场景，仅作侦查辅助参考，非真实照片，不指向特定真实个人）。标题：%s。", tt);
    if (envkv[0]) pt_appf(out, cap, "场景环境：%s", envkv);
    if (ents[0]) pt_appf(out, cap, "画面人物/车辆/物证（共%d项）：%s", n, ents);
    if (with_refs) pt_app(out, cap, "请参考所附的现场拼图（以及现场事后补拍照片）：保持拼图中各主体（人物/车辆/物证）的关键特征、相对位置与动作关系，事后照片仅用于环境、衣着等细节参考，还原案发当时的瞬间，不要照搬事后照片中的状态。");
    if (ds[0]) pt_appf(out, cap, "口述补充：%s。", ds);
    pt_app(out, cap, "要求：电影级写实摄影风格（Raw photo 质感），自然景深与光影，人物动作、位置关系和穿着符合描述，真实环境细节与天气光影连贯，高清细节锐利；不要添加原文未提及的文字、水印、边框、字幕。");
    out[cap - 1] = 0;
}

/* 从请求根对象提取/合并现场结构化信息（features 对象 + 根字段覆盖） */
static cJSON* pt_scene_spec(cJSON* root) {
    cJSON* spec = cJSON_CreateObject();
    cJSON* f = cJSON_GetObjectItemCaseSensitive(root, "features");
    static const char* const keys[] = { "title", "name", "description", "moment", "time_of_day", "weather", "lighting", "ground", "environment", "atmosphere", "other_notes", "entities", "summary" };
    int i;
    if (f && cJSON_IsObject(f)) {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, f) {
            if (it && it->string) cJSON_AddItemToObject(spec, it->string, cJSON_Duplicate(it, 1));
        }
    } else if (f && cJSON_IsString(f) && f->valuestring && f->valuestring[0]) {
        cJSON* p = cJSON_Parse(f->valuestring);
        if (p && cJSON_IsObject(p)) { cJSON_Delete(spec); spec = p; }
        else if (p) cJSON_Delete(p);
    }
    for (i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(root, keys[i]);
        if (!v) continue;
        if (v->string) cJSON_DeleteItemFromObjectCaseSensitive(spec, keys[i]);
        cJSON_AddItemToObject(spec, keys[i], cJSON_Duplicate(v, 1));
    }
    /* 顶层的环境相关字段（env_type 等）若存在于根对象也并入 */
    if (cJSON_GetObjectItemCaseSensitive(root, "env_type")) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "env_type");
        cJSON_DeleteItemFromObjectCaseSensitive(spec, "env_type");
        cJSON_AddItemToObject(spec, "env_type", cJSON_Duplicate(v, 1));
    }
    return spec;
}

/* 大模型润色现场提示词（失败返回 0，由调用方用确定性提示词兜底） */
static int pt_scene_llm_prompt(cJSON* spec, const char* desc, const char* case_id, char* out, int cap, char* summary, int scap) {
    char sys[3200];
    char* spec_txt = NULL;
    char* user = NULL;
    char lerr[240] = "";
    char* model_out = NULL;
    int rc, ok = 0;
    if (!AiHasDeepSeek()) return 0;
    _snprintf(sys, sizeof(sys),
        "你是刑侦现场还原图的提示词编译专家。根据给定的结构化现场信息和目击者口述，编写一段用于写实图像生成模型的中文提示词，用于还原案发瞬间："
        "必须忠实于已提供的场景环境、人物/车辆/物证的衣着、动作、位置关系与特征，不得虚构未提供的关键事实（如完整车牌、真实姓名、具体身份）；"
        "提示词不超过 500 个汉字，突出画面构图、景深、光影、写实风格；只输出严格 JSON：{\"prompt\":\"...\",\"summary\":\"...\"}，不要 markdown、不要解释。");
    sys[sizeof(sys) - 1] = 0;
    spec_txt = cJSON_PrintUnformatted(spec);
    user = (char*)malloc(7000);
    model_out = (char*)malloc(16384);
    if (!spec_txt || !user || !model_out) goto done;
    {
        char sp[4200], ds[1500];
        XuClipUtf8(sp, sizeof(sp), spec_txt, 4000);
        XuClipUtf8(ds, sizeof(ds), desc ? desc : "", 1200);
        _snprintf(user, 7000, "结构化现场信息（JSON）：%s\n目击者口述补充：%s", sp, ds);
        user[6999] = 0;
    }
    model_out[0] = 0;
    rc = AiJsonSimpleRoleMax("extract", case_id, sys, user, 1400, model_out, 16384, lerr, (int)sizeof(lerr));
    if (rc && model_out[0]) {
        char* p = strchr(model_out, '{');
        char* e = p ? strrchr(p, '}') : NULL;
        if (p && e) {
            cJSON* j;
            *(e + 1) = 0;
            j = cJSON_Parse(p);
            if (j && cJSON_IsObject(j)) {
                cJSON* pr = cJSON_GetObjectItemCaseSensitive(j, "prompt");
                cJSON* sm = cJSON_GetObjectItemCaseSensitive(j, "summary");
                if (pr && cJSON_IsString(pr) && pr->valuestring && strlen(pr->valuestring) > 12) {
                    XuClipUtf8(out, (size_t)cap, pr->valuestring, 1400);
                    if (sm && cJSON_IsString(sm) && sm->valuestring) XuClipUtf8(summary, (size_t)scap, sm->valuestring, 180);
                    ok = 1;
                }
            }
            if (j) cJSON_Delete(j);
        }
    }
done:
    if (spec_txt) free(spec_txt);
    if (user) free(user);
    if (model_out) free(model_out);
    return ok;
}

/* ---------------------------------------------------------------- 图像生成 API 调用（支持参考图图生图） */
typedef struct {
    int ok, need_key, mode; /* mode: 1=图生图(带参考图) 2=文生图 */
    char* b64;
    char* url;
    char model[160];
    char backend[24];       /* ark / local-diffusion */
    char err[460];
    char note[260];
} PtGenRes;

static void pt_genres_init(PtGenRes* r) {
    memset(r, 0, sizeof(*r));
}
static void pt_genres_free(PtGenRes* r) {
    if (r->b64) { free(r->b64); r->b64 = NULL; }
    if (r->url) { free(r->url); r->url = NULL; }
}

/* 单次 API 调用：成功返回 1（out_b64 / out_url 至少一个为 malloc 字符串） */
static int pt_img_call(const char* base, const char* key, const char* model, const char* prompt, const char* size,
                       cJSON* images, char** out_b64, char** out_url, char* err, int ecap) {
    cJSON* body = NULL;
    char* body_txt = NULL;
    char* resp = NULL;
    char headers[760];
    char errbuf[260] = "";
    int ok = 0, st;
    *out_b64 = NULL;
    *out_url = NULL;
    if (err && ecap > 0) err[0] = 0;

    body = cJSON_CreateObject();
    if (!body) { if (err && ecap) XuCopy(err, (size_t)ecap, "内存不足"); return 0; }
    cJSON_AddStringToObject(body, "model", model);
    cJSON_AddStringToObject(body, "prompt", prompt);
    if (size && size[0]) cJSON_AddStringToObject(body, "size", size);
    cJSON_AddStringToObject(body, "response_format", "b64_json");
    cJSON_AddBoolToObject(body, "watermark", 0);
    if (images && cJSON_IsArray(images) && cJSON_GetArraySize(images) > 0) {
        if (cJSON_GetArraySize(images) == 1) {
            cJSON* one = cJSON_GetArrayItem(images, 0);
            if (one && cJSON_IsString(one) && one->valuestring) cJSON_AddStringToObject(body, "image", one->valuestring);
        } else {
            cJSON* arr = cJSON_CreateArray();
            cJSON* it = NULL;
            cJSON_ArrayForEach(it, images) {
                if (it && cJSON_IsString(it) && it->valuestring) cJSON_AddItemToArray(arr, cJSON_CreateString(it->valuestring));
            }
            cJSON_AddItemToObject(body, "image", arr);
        }
    }
    body_txt = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!body_txt) { if (err && ecap) XuCopy(err, (size_t)ecap, "内存不足"); return 0; }
    _snprintf(headers, sizeof(headers), "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n", key);
    headers[sizeof(headers) - 1] = 0;

    resp = (char*)malloc(PT_IMG_RESP_MAX);
    if (!resp) { free(body_txt); if (err && ecap) XuCopy(err, (size_t)ecap, "内存不足"); return 0; }
    resp[0] = 0;
    st = HttpJsonPost(base, headers, body_txt, resp, PT_IMG_RESP_MAX, errbuf, (int)sizeof(errbuf));
    free(body_txt);
    if (st > 0) {
        cJSON* rj = cJSON_Parse(resp);
        cJSON* data = rj ? cJSON_GetObjectItemCaseSensitive(rj, "data") : NULL;
        cJSON* first = (data && cJSON_IsArray(data)) ? cJSON_GetArrayItem(data, 0) : NULL;
        cJSON* b64 = first ? cJSON_GetObjectItemCaseSensitive(first, "b64_json") : NULL;
        cJSON* url = first ? cJSON_GetObjectItemCaseSensitive(first, "url") : NULL;
        if (b64 && cJSON_IsString(b64) && b64->valuestring && b64->valuestring[0]) {
            *out_b64 = _strdup(b64->valuestring);
            ok = (*out_b64 != NULL);
        } else if (url && cJSON_IsString(url) && url->valuestring && url->valuestring[0]) {
            *out_url = _strdup(url->valuestring);
            ok = (*out_url != NULL);
        } else {
            cJSON* er = rj ? cJSON_GetObjectItemCaseSensitive(rj, "error") : NULL;
            cJSON* em = er ? cJSON_GetObjectItemCaseSensitive(er, "message") : NULL;
            cJSON* ec = er ? cJSON_GetObjectItemCaseSensitive(er, "code") : NULL;
            char emsg[420];
            if (em && cJSON_IsString(em) && em->valuestring && em->valuestring[0]) {
                _snprintf(emsg, sizeof(emsg), "HTTP %d %s%s%s", st, (ec && cJSON_IsString(ec) && ec->valuestring) ? ec->valuestring : "", (ec && cJSON_IsString(ec) && ec->valuestring && ec->valuestring[0]) ? "：" : "", em->valuestring);
            } else {
                char snip[220];
                XuClipUtf8(snip, sizeof(snip), resp[0] ? resp : "响应缺少 b64_json/url", 200);
                _snprintf(emsg, sizeof(emsg), "HTTP %d：%s", st, snip);
            }
            emsg[sizeof(emsg) - 1] = 0;
            if (err && ecap > 0) XuCopy(err, (size_t)ecap, emsg);
            if (!ok && !*out_b64 && !*out_url) ok = 0;
        }
        if (!ok) { if (*out_b64) { free(*out_b64); *out_b64 = NULL; } if (*out_url) { free(*out_url); *out_url = NULL; } }
        if (rj) cJSON_Delete(rj);
    } else {
        char emsg[420];
        _snprintf(emsg, sizeof(emsg), "图像生成服务调用失败（%d）：%s", st, errbuf[0] ? errbuf : "网络/接口错误（请检查图像 API Base、Key 与模型名）");
        emsg[sizeof(emsg) - 1] = 0;
        if (err && ecap > 0) XuCopy(err, (size_t)ecap, emsg);
    }
    free(resp);
    return ok;
}

static int pt_err_looks_len(const char* e) {
    if (!e || !e[0]) return 0;
    if ((strstr(e, "prompt") || strstr(e, "提示词") || strstr(e, "文本") || strstr(e, "字符")) &&
        (strstr(e, "long") || strstr(e, "length") || strstr(e, "exceed") || strstr(e, "超过") || strstr(e, "过长") || strstr(e, "limit") || strstr(e, "length"))) return 1;
    return 0;
}

/* 统一图像生成：带参考图则图生图；失败时按提示词过长截短重试；带参考图失败且允许时回退纯文字提示词并标注 */
static int pt_gen_image(const char* prompt, const char* size, const char* model, const char* base, const char* key,
                        cJSON* images, int allow_text_fallback, PtGenRes* R) {
    int has_refs = images && cJSON_IsArray(images) && cJSON_GetArraySize(images) > 0;
    char err1[460] = "";
    char* b64 = NULL;
    char* url = NULL;
    int ok;
    pt_genres_init(R);
    XuCopy(R->backend, sizeof(R->backend), "ark");
    XuClipUtf8(R->model, sizeof(R->model), model ? model : "", 140);

    ok = pt_img_call(base, key, model, prompt, size, has_refs ? images : NULL, &b64, &url, err1, (int)sizeof(err1));
    if (!ok && pt_err_looks_len(err1)) {
        /* 提示词可能超出模型长度限制：截短到约 420 字节后重试一次 */
        char shortp[700];
        char err2[460] = "";
        XuClipUtf8(shortp, sizeof(shortp), prompt, 420);
        if (shortp[0]) {
            ok = pt_img_call(base, key, model, shortp, size, has_refs ? images : NULL, &b64, &url, err2, (int)sizeof(err2));
            if (!ok) XuCopy(err1, sizeof(err1), err2);
        }
    }
    if (ok) {
        R->ok = 1;
        R->mode = has_refs ? 1 : 2;
        R->b64 = b64;
        R->url = url;
        return 1;
    }
    if (has_refs && allow_text_fallback) {
        char err2[460] = "";
        char shortp[1600];
        char* b642 = NULL;
        char* url2 = NULL;
        XuClipUtf8(shortp, sizeof(shortp), prompt, 1100);
        if (pt_img_call(base, key, model, shortp, size, NULL, &b642, &url2, err2, (int)sizeof(err2))) {
            R->ok = 1;
            R->mode = 2;
            R->b64 = b642;
            R->url = url2;
            {
                char snip[140];
                XuClipUtf8(snip, sizeof(snip), err1[0] ? err1 : "参考图未被接受", 120);
                _snprintf(R->note, sizeof(R->note), "带参考图的图生图请求未成功（%s），已回退为纯文字提示词生成（text-to-image）", snip);
                R->note[sizeof(R->note) - 1] = 0;
            }
            return 1;
        }
        /* 两次都失败：把回退失败原因也拼接上 */
        {
            char both[460];
            _snprintf(both, sizeof(both), "图生图失败：%s；回退文生图也失败：%s", err1, err2[0] ? err2 : "未知错误");
            both[sizeof(both) - 1] = 0;
            XuCopy(R->err, sizeof(R->err), both);
        }
        return 0;
    }
    XuCopy(R->err, sizeof(R->err), err1[0] ? err1 : "图像生成失败（未返回 b64_json/url）");
    return 0;
}

/* 把参考图字符串规范为 data URL / URL */
static char* pt_img_ref_dup(const char* s) {
    const char* raw = s ? s : "";
    if (!raw[0]) return NULL;
    if (!strncmp(raw, "http://", 7) || !strncmp(raw, "https://", 8) || !strncmp(raw, "data:", 5)) return _strdup(raw);
    {
        const char* b64 = pt_strip_dataurl(raw);
        size_t l = strlen(b64) + 32;
        char* out = (char*)malloc(l);
        if (!out) return NULL;
        _snprintf(out, l, "data:image/png;base64,%s", b64);
        out[l - 1] = 0;
        return out;
    }
}

/* ---------------------------------------------------------------- 本地离线写实引擎（SD1.5 扩散模型，照片级） */
static void pt_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)(ms * 1000));
#endif
}

static void pt_exe_dir(char* out, int cap) {
    out[0] = 0;
#ifdef _WIN32
    {
        wchar_t w[MAX_PATH * 2];
        char u[MAX_PATH * 4];
        DWORD n = GetModuleFileNameW(NULL, w, MAX_PATH * 2);
        wchar_t* p;
        if (n == 0 || n >= MAX_PATH * 2) return;
        p = wcsrchr(w, L'\\');
        if (p) *p = 0;
        if (WideCharToMultiByte(CP_UTF8, 0, w, -1, u, (int)sizeof(u), NULL, NULL) <= 0) return;
        XuCopy(out, (size_t)cap, u);
    }
#endif
}

static int pt_file_exists(const char* p) {
#ifdef _WIN32
    wchar_t w[MAX_PATH * 2];
    DWORD a;
    if (!p || !p[0]) return 0;
    if (MultiByteToWideChar(CP_UTF8, 0, p, -1, w, MAX_PATH * 2) <= 0) return 0;
    a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
    (void)p;
    return 0;
#endif
}

/* 查找本地写实引擎的 Python 解释器与脚本路径（设置项优先，其次 exe 相邻目录约定） */
static int pt_local_find(char* py, int pycap, char* script, int scap) {
    char* v;
    char exe[600] = "", cand[1000];
    py[0] = 0; script[0] = 0;
    v = XuSettingGetDup("portrait_local_python", "");
    if (v && v[0] && pt_file_exists(v)) XuCopy(py, (size_t)pycap, v);
    if (v) free(v);
    v = XuSettingGetDup("portrait_local_script", "");
    if (v && v[0] && pt_file_exists(v)) XuCopy(script, (size_t)scap, v);
    if (v) free(v);
    pt_exe_dir(exe, (int)sizeof(exe));
    if (exe[0]) {
        if (!script[0]) {
            _snprintf(cand, sizeof(cand), "%s\\portrait_engine.py", exe); cand[sizeof(cand) - 1] = 0;
            if (pt_file_exists(cand)) XuCopy(script, (size_t)scap, cand);
        }
        if (!script[0]) {
            _snprintf(cand, sizeof(cand), "%s\\..\\c_app\\portrait_engine.py", exe); cand[sizeof(cand) - 1] = 0;
            if (pt_file_exists(cand)) XuCopy(script, (size_t)scap, cand);
        }
        if (!py[0]) {
            _snprintf(cand, sizeof(cand), "%s\\..\\recon_venv\\Scripts\\python.exe", exe); cand[sizeof(cand) - 1] = 0;
            if (pt_file_exists(cand)) XuCopy(py, (size_t)pycap, cand);
        }
        if (!py[0]) {
            _snprintf(cand, sizeof(cand), "%s\\portrait_engine\\python.exe", exe); cand[sizeof(cand) - 1] = 0;
            if (pt_file_exists(cand)) XuCopy(py, (size_t)pycap, cand);
        }
    }
    return (py[0] && script[0]) ? 1 : 0;
}

static int pt_local_health(const char* base) {
    char url[320], resp[512], errb[128] = "";
    _snprintf(url, sizeof(url), "%s/health", base ? base : "");
    url[sizeof(url) - 1] = 0;
    if (HttpJsonGet(url, "Accept: application/json\r\n", resp, (int)sizeof(resp), errb, (int)sizeof(errb)) <= 0) return 0;
    return (strstr(resp, "\"ok\"") && strstr(resp, "true")) ? 1 : 0;
}

static int pt_local_spawn(const char* py, const char* script, int port, char* err, int ecap) {
#if defined(_WIN32) && !defined(XIZHAO_OHOS)
    char cmd[1800];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    memset(&pi, 0, sizeof(pi));
    _snprintf(cmd, sizeof(cmd), "\"%s\" \"%s\" --port %d", py, script, port);
    cmd[sizeof(cmd) - 1] = 0;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        char emsg[220];
        _snprintf(emsg, sizeof(emsg), "无法启动本地写实引擎（CreateProcess 失败 %lu）", (unsigned long)GetLastError());
        emsg[sizeof(emsg) - 1] = 0;
        if (err && ecap > 0) XuCopy(err, (size_t)ecap, emsg);
        return 0;
    }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 1;
#else
    (void)py; (void)script; (void)port;
    if (err && ecap > 0) XuCopy(err, (size_t)ecap, "当前平台不支持自动启动本地写实引擎");
    return 0;
#endif
}

/* 本地写实引擎是否可用（脚本/解释器存在，或服务已在运行） */
static int pt_local_available(void) {
    char py[600], scr[600];
    char* base;
    int ok = 0;
    if (pt_local_find(py, (int)sizeof(py), scr, (int)sizeof(scr))) return 1;
    base = XuSettingGetDup("portrait_local_url", PT_LOCAL_URL_DEF);
    if (base && base[0]) ok = pt_local_health(base);
    if (base) free(base);
    return ok;
}

/* 本地扩散引擎（SD1.5）只懂英文提示词：用大模型把中文画像提示词编译为英文提示词与负向词 */
static int pt_en_from_llm(const char* zh_prompt, const char* hint, const char* case_id, char* out, int cap, char* neg, int ncap) {
    char sys[4096];
    char* user;
    char* model_out;
    char lerr[200] = "";
    int rc, ok = 0;
    if (!AiHasDeepSeek()) return 0;
    _snprintf(sys, sizeof(sys),
        "You are an expert prompt engineer for Stable Diffusion 1.5 (Realistic Vision) photorealistic image generation. "
        "Compile the given Chinese police-composite description into ONE compact English SD prompt for a RAW PHOTO realistic image. "
        "IMPORTANT for SD1.5: keep the prompt SHORT and concrete (<= 55 words); do NOT translate word-by-word; omit minor attributes that dilute focus. "
        "For a person portrait: ethnic East Asian Chinese, gender/age, face shape, hair, key features (glasses/beard/hat/mask), clothing colors, expression, 'front-facing head and shoulders portrait, plain neutral grey studio background, soft even lighting, natural skin texture, detailed face, 85mm lens, sharp focus, RAW photo, photorealistic'. "
        "For a vehicle: vehicle type/color, 3/4 front view, complete body, plain light grey studio background, photorealistic detailed photo. "
        "For a scene: start with location, time and weather. If there are 2 or more people, start with their total count and a grouping phrase like 'two men in front of a convenience store at night in light rain:' then describe each person in one short clause with position, action and clothing (e.g. 'one man in dark blue jacket and glasses stands on the left, holding a knife; another man in grey coat lies on the ground'; add vehicle like 'a white SUV parked on the right'); keep total prompt <= 60 words; make each subject visually distinct; avoid contradictory wording; never mention sketch, drawing or composite. "
        "Never request text, signs, watermark or border; do not invent facts. "
        "Output STRICT JSON only: {\"prompt\":\"...\",\"negative_prompt\":\"...\"}. Negative prompt: cartoon, illustration, painting, sketch, anime, 3d render, cgi, doll, plastic, deformed, disfigured, bad anatomy, extra fingers, text, watermark, border, frame, blurry, lowres, child. "
        "画面类型：%s。", hint ? hint : "person portrait");
    sys[sizeof(sys) - 1] = 0;
    user = (char*)malloc(6000);
    model_out = (char*)malloc(8192);
    if (!user || !model_out) { if (user) free(user); if (model_out) free(model_out); return 0; }
    {
        char zp[4200];
        XuClipUtf8(zp, sizeof(zp), zh_prompt ? zh_prompt : "", 3800);
        _snprintf(user, 6000, "中文画像资料（请编译为英文提示词）：\n%s", zp);
        user[5999] = 0;
    }
    model_out[0] = 0;
    rc = AiJsonSimpleRoleMax("extract", case_id, sys, user, 900, model_out, 8192, lerr, (int)sizeof(lerr));
    if (rc && model_out[0]) {
        char* p = strchr(model_out, '{');
        char* e = p ? strrchr(p, '}') : NULL;
        if (p && e) {
            cJSON* j;
            *(e + 1) = 0;
            j = cJSON_Parse(p);
            if (j && cJSON_IsObject(j)) {
                cJSON* pr = cJSON_GetObjectItemCaseSensitive(j, "prompt");
                cJSON* ng = cJSON_GetObjectItemCaseSensitive(j, "negative_prompt");
                if (pr && cJSON_IsString(pr) && pr->valuestring && strlen(pr->valuestring) > 12) {
                    XuClipUtf8(out, (size_t)cap, pr->valuestring, 1400);
                    if (neg && ncap > 0) {
                        if (ng && cJSON_IsString(ng) && ng->valuestring && ng->valuestring[0]) XuClipUtf8(neg, (size_t)ncap, ng->valuestring, 900);
                        else XuCopy(neg, (size_t)ncap, PT_NEG_DEFAULT);
                    }
                    ok = 1;
                }
            }
            if (j) cJSON_Delete(j);
        }
    }
    if (user) free(user);
    if (model_out) free(model_out);
    return ok;
}

static void pt_en_fallback(const char* ttype, char* out, int cap) {
    if (!strcmp(ttype, "vehicle")) XuCopy(out, (size_t)cap, "RAW photo, photorealistic, a vehicle photographed at 3/4 front angle, complete body, plain light gray studio background, soft studio lighting, detailed paint and reflections, 50mm lens, sharp focus, high detail");
    else if (!strcmp(ttype, "scene")) XuCopy(out, (size_t)cap, "cinematic RAW photo, photorealistic crime scene reconstruction, realistic environment and lighting, people and vehicles positioned naturally, detailed, natural depth of field, 35mm lens, high detail");
    else if (!strcmp(ttype, "evidence")) XuCopy(out, (size_t)cap, "RAW photo, photorealistic product photo of a single evidence object, centered, plain light gray studio background, soft lighting, detailed material texture, high detail");
    else XuCopy(out, (size_t)cap, "RAW photo, photorealistic portrait of a Chinese person, front-facing head and shoulders, plain light gray studio background, soft even lighting, natural skin texture, detailed face, natural expression, 85mm lens, sharp focus, high detail");
}

static void pt_make_en_prompt(const char* zh, const char* ttype_hint, const char* case_id, char* out, int cap, char* neg, int ncap) {
    char hint[80];
    out[0] = 0;
    if (neg && ncap > 0) neg[0] = 0;
    if (!strcmp(ttype_hint, "vehicle")) XuCopy(hint, sizeof(hint), "vehicle / car portrait");
    else if (!strcmp(ttype_hint, "evidence")) XuCopy(hint, sizeof(hint), "single evidence object product photo");
    else if (!strcmp(ttype_hint, "scene")) XuCopy(hint, sizeof(hint), "crime scene photo (environment first, then 2-3 subjects with left/center/right positions and actions)");
    else XuCopy(hint, sizeof(hint), "person portrait head and shoulders");
    if (!pt_en_from_llm(zh, hint, case_id, out, cap, neg, ncap)) {
        pt_en_fallback(ttype_hint, out, cap);
        if (neg && ncap > 0) XuCopy(neg, (size_t)ncap, PT_NEG_DEFAULT);
    }
    if (neg && ncap > 0 && !neg[0]) XuCopy(neg, (size_t)ncap, PT_NEG_DEFAULT);
    if (!out[0]) pt_en_fallback(ttype_hint, out, cap);
}

/* 调用本地写实引擎生成图像（必要时自动拉起引擎进程并等待就绪） */
static int pt_local_render(const char* en_prompt, const char* neg_prompt, const char* init_b64, double strength,
                           int width, int height, int hires, PtGenRes* R) {
    char* base = XuSettingGetDup("portrait_local_url", PT_LOCAL_URL_DEF);
    int alive = 0, tries, ok = 0;
    char* resp = NULL;
    char* body_txt = NULL;
    pt_genres_init(R);
    XuCopy(R->backend, sizeof(R->backend), "local-diffusion");
    R->mode = (init_b64 && init_b64[0]) ? 1 : 2;
    if (!base || !base[0]) { if (base) free(base); XuCopy(R->err, sizeof(R->err), "本地写实引擎地址未配置"); return 0; }
    alive = pt_local_health(base);
    if (!alive) {
        char py[600], script[600], serr[260] = "";
        int port = 8779;
        const char* colon = strrchr(base, ':');
        if (colon && colon[1]) { int pv = atoi(colon + 1); if (pv > 0 && pv < 65536) port = pv; }
        if (!pt_local_find(py, (int)sizeof(py), script, (int)sizeof(script))) {
            XuCopy(R->err, sizeof(R->err), "未找到本地写实引擎（portrait_engine.py / Python 环境），且未配置图像 API Key");
            free(base);
            return 0;
        }
        if (!pt_local_spawn(py, script, port, serr, (int)sizeof(serr))) {
            XuCopy(R->err, sizeof(R->err), serr[0] ? serr : "启动本地写实引擎失败");
            free(base);
            return 0;
        }
        for (tries = 0; tries < 40; tries++) {
            pt_sleep_ms(500);
            if (pt_local_health(base)) { alive = 1; break; }
        }
        if (!alive) {
            XuCopy(R->err, sizeof(R->err), "本地写实引擎启动超时（请检查 Python 环境 / 模型缓存 / 端口占用）");
            free(base);
            return 0;
        }
    }
    {
        cJSON* b = cJSON_CreateObject();
        cJSON_AddStringToObject(b, "prompt", en_prompt ? en_prompt : "");
        if (neg_prompt && neg_prompt[0]) cJSON_AddStringToObject(b, "negative_prompt", neg_prompt);
        if (width > 0) cJSON_AddNumberToObject(b, "width", width);
        if (height > 0) cJSON_AddNumberToObject(b, "height", height);
        cJSON_AddNumberToObject(b, "steps", 26);
        cJSON_AddNumberToObject(b, "guidance", 6.0);
        cJSON_AddBoolToObject(b, "hires", hires ? 1 : 0);
        if (init_b64 && init_b64[0]) {
            char* dataurl = pt_img_ref_dup(init_b64);
            if (dataurl) { cJSON_AddStringToObject(b, "init_image_b64", dataurl); free(dataurl); }
            cJSON_AddNumberToObject(b, "strength", strength > 0.05 ? strength : 0.62);
        }
        body_txt = cJSON_PrintUnformatted(b);
        cJSON_Delete(b);
    }
    if (!body_txt) { XuCopy(R->err, sizeof(R->err), "内存不足"); free(base); return 0; }
    resp = (char*)malloc(PT_IMG_RESP_MAX);
    if (resp) {
        char url2[340], rerr[200] = "";
        _snprintf(url2, sizeof(url2), "%s/render", base);
        url2[sizeof(url2) - 1] = 0;
        if (HttpJsonPost(url2, "Content-Type: application/json\r\nAccept: application/json\r\n", body_txt, resp, PT_IMG_RESP_MAX, rerr, (int)sizeof(rerr)) > 0) {
            cJSON* rj = cJSON_Parse(resp);
            if (rj && cJSON_IsObject(rj)) {
                int okj = XuJBool(rj, "ok", 0);
                const char* ib64 = XuJStr(rj, "image_b64");
                if (okj && ib64 && ib64[0]) {
                    const char* mm = XuJStr(rj, "model");
                    const char* md = XuJStr(rj, "mode");
                    R->ok = 1; ok = 1;
                    R->b64 = _strdup(ib64);
                    if (mm && mm[0]) XuClipUtf8(R->model, sizeof(R->model), mm, 100);
                    if (md && strstr(md, "image-to-image")) R->mode = 1;
                    if (!R->model[0]) XuCopy(R->model, sizeof(R->model), "local-sd15-realistic");
                } else {
                    const char* em = XuJStr(rj, "error");
                    char eb[420];
                    _snprintf(eb, sizeof(eb), "本地写实引擎返回错误：%s", (em && em[0]) ? em : "未知错误");
                    eb[sizeof(eb) - 1] = 0;
                    XuCopy(R->err, sizeof(R->err), eb);
                }
            } else {
                XuCopy(R->err, sizeof(R->err), "本地写实引擎响应不是合法 JSON");
            }
            if (rj) cJSON_Delete(rj);
        } else {
            char eb[420];
            _snprintf(eb, sizeof(eb), "本地写实引擎调用失败：%s", rerr[0] ? rerr : "网络错误");
            eb[sizeof(eb) - 1] = 0;
            XuCopy(R->err, sizeof(R->err), eb);
        }
        free(resp);
    } else {
        XuCopy(R->err, sizeof(R->err), "内存不足");
    }
    free(body_txt);
    free(base);
    return ok;
}

/* ---------------------------------------------------------------- AI：口述 → 结构化特征 */
static char* pt_ai_features(cJSON* root) {
    const char* text = XuJStr(root, "text");
    char ttype[24];
    char lerr[300] = "";
    char* model_out = NULL;
    cJSON* out = cJSON_CreateObject();
    char* sys = NULL;
    char* user = NULL;
    int rc, max_tokens = 1600;

    pt_norm_target(XuJStr(root, "target_type"), ttype, (int)sizeof(ttype));
    if (!text || !text[0]) { cJSON_Delete(out); return XuFail("缺少 text（目击者口述描述）"); }
    if (!AiHasDeepSeek()) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "error", "未配置 DeepSeek API Key：无法做口述特征解析（仍可手动拼图）");
        return XuPrint(out);
    }
    sys = (char*)malloc(8000);
    user = (char*)malloc(6400);
    model_out = (char*)malloc(40960);
    if (!sys || !user || !model_out) {
        if (sys) free(sys); if (user) free(user); if (model_out) free(model_out);
        cJSON_Delete(out); return XuFail("内存不足");
    }
    if (!strcmp(ttype, "suspect")) {
        _snprintf(sys, 8000,
            "你是刑侦模拟画像师。只根据目击者口述内容抽取结构化人像特征，不编造未提到的信息（未提到用空字符串或\"未知\"）；只输出严格 JSON，不要解释或 markdown。"
            "JSON 字段（全部为字符串，取值尽量用简短中文标准词）："
            "gender(男/女/不确定), age_range(如 10-20岁/20-30岁/30-40岁/40-50岁/50-60岁/60岁以上), face_shape(圆脸/方脸/长脸/瓜子脸/菱形脸/鹅蛋脸), skin_tone(白皙/偏白/正常/偏黑/黝黑), "
            "forehead(宽/窄/有皱纹/正常), hair_style(短发/长发/寸头/光头/卷发/马尾/丸子头/刘海/偏分/背头/平头/刺猬头/波波头/双马尾/脏辫/爆炸头/地中海/盘发), hair_color(黑色/棕色/黄色/白色/花白/红色/染发), "
            "hairline(高/低/正常/后移), eyebrows(浓眉/细眉/柳叶眉/剑眉/一字眉/八字眉/弯眉), eyes(大眼/小眼/双眼皮/单眼皮/三角眼/丹凤眼/下垂眼/上挑眼), eye_color(黑色/棕色/蓝色/灰色/其他), "
            "eyelids(双眼皮/单眼皮/内双), nose(高鼻梁/塌鼻梁/鹰钩鼻/宽鼻/蒜头鼻/朝天鼻/直鼻), mouth(薄唇/厚唇/宽嘴/小嘴/嘴角上扬/嘴角下垂/歪嘴), lips(薄/厚/正常/发绀), "
            "ears(招风耳/正常/耳廓小/耳垂大), teeth(整齐/不齐/缺牙/黄牙/戴牙套), beard(无/胡茬/络腮胡/山羊胡/八字胡/全须), mustache(无/短须/八字胡/一字胡), "
            "glasses(无/黑框眼镜/金属框眼镜/无框眼镜/墨镜/老花镜/护目镜), hat(无/鸭舌帽/棒球帽/毛线帽/渔夫帽/安全帽/礼帽/头巾/头盔), mask(无/口罩/医用口罩/面罩/围巾遮脸), "
            "build(瘦/中等/壮实/偏胖/健壮), height(如 165cm左右/170-175cm/高大/矮小), posture(体态/步态：如 走路跛/驼背/挺直/匆忙), "
            "clothing_top(上衣颜色款式，如 深蓝色夹克), clothing_outer(外套，如 黑色连帽外套), clothing_style(T恤/衬衫/POLO衫/卫衣/夹克/皮夹克/牛仔外套/西装外套/风衣/大衣/羽绒服/冲锋衣/运动服/背心/连衣裙/制服/工装/其他), clothing_pattern(纯色/条纹/格子/波点/印花/字母/迷彩/拼色/撞色/刺绣/破洞/做旧/其他), clothing_bottom(下装，如 蓝色牛仔裤/黑色运动裤), shoes(鞋，如 白色运动鞋), shoes_type(运动鞋/皮鞋/靴子/凉鞋/拖鞋/布鞋/高跟鞋/其他), "
            "bag(背包/手提物，如 黑色双肩包/白色塑料袋), bag_style(双肩包/单肩包/斜挎包/手提包/公文包/帆布包/塑料袋/纸袋/编织袋/拉杆箱/其他), accessories(手表/项链/戒指/手套/耳机/雨伞等), scar_mark(疤痕/痣/胎记/纹身等位置描述), "
            "expression(表情，如 凶狠/慌张/平静/阴沉), voice(口音/声音特征), other_notes(其他细节), summary(一句话画像要点摘要)。\n"
            "注意：仅输出 JSON 对象。");
    } else if (!strcmp(ttype, "vehicle")) {
        _snprintf(sys, 8000,
            "你是刑侦车辆/交通工具模拟画像师。只根据目击者口述抽取结构化车辆特征，不编造未提到的信息（未提到用空字符串或\"未知\"）；只输出严格 JSON，不要解释或 markdown。"
            "JSON 字段（全部为字符串，简短中文标准词）："
            "vehicle_type(轿车/SUV/MPV面包车/货车/客车/摩托车/电动自行车/自行车/三轮车/船/其他/不确定), color(主色：黑/白/银灰/灰/红/蓝/黄/绿/棕/橙/紫/其他), color2(副色/双拼，可空), "
            "pattern(涂装样式：纯色/双拼/条纹/迷彩/贴膜/警用涂装/其他，可空), body_style(两厢/三厢/高顶/厢式/平板/MPV/越野/敞篷/皮卡/厢货), "
            "windows(透明/深色/贴膜/部分遮挡/无窗), wheels(普通/大轮毂/破损/备胎/无牌), lights(普通/圆形大灯/方形大灯/贯穿尾灯/LED/破损/关闭), "
            "plate(车牌号码，看不清可写部分或\"看不清\"；不要臆造完整车牌), brand_mark(车标/品牌), text_mark(车身文字/广告/编号/贴纸), "
            "roof_sign(车顶标识：无/警灯/出租车顶灯/行李架/广告牌/大喇叭), cargo(载物：货物/箱体/梯子/油桶/篷布/家具等), damage(无/划痕/凹陷/破损/多处破损/泥渍), "
            "modification(改装：无/尾翼/行李架/警灯/喇叭/贴膜/改色/升高底盘等), direction(行驶方向/朝向：如 由东向西/向左侧/背向镜头), size(大小/车型级别：小型/中型/大型), "
            "occupants(车内人员：人数/司机特征等), other_notes(其他细节), summary(一句话画像要点摘要)。\n"
            "注意：仅输出 JSON 对象。");
    } else if (!strcmp(ttype, "scene")) {
        max_tokens = 2400;
        _snprintf(sys, 8000,
            "你是刑侦现场还原分析师。只根据群众/目击者对案发瞬间的口述，抽取结构化现场信息，不编造未提到的内容（未提到用空字符串或\"不明\"）；只输出严格 JSON，不要解释或 markdown。"
            "JSON 结构：{\"title\":\"还原标题(如 便利店门口抢劫瞬间)\",\"moment\":\"案发时刻/先后顺序描述\",\"time_of_day\":\"清晨/白天/正午/傍晚/夜晚/深夜/不明\","
            "\"weather\":\"晴/多云/阴/雨/雪/雾/大风/不明\",\"lighting\":\"自然光/路灯/室内灯光/霓虹灯/昏暗/强光/火光/不明\",\"ground\":\"柏油路/水泥地/地砖/木地板/泥土地/草地/地毯/台阶/不明\","
            "\"environment\":\"场景环境描述(地点/室内外/建筑/陈设/背景/气氛)\",\"atmosphere\":\"平静/紧张/混乱/昏暗/拥挤/空旷\","
            "\"entities\":[{\"role\":\"嫌疑人|被害人|目击者|路人|民警|其他\",\"kind\":\"suspect|vehicle|evidence\",\"name\":\"如 嫌疑人甲/白色SUV/黑色背包\","
            "\"position\":\"画面位置如 左侧前景/画面中央/右侧中景\",\"facing\":\"朝向如 面向右侧/背对镜头\",\"action\":\"动作如 持刀威胁/逃跑/倒地/站立张望/驾驶车辆\","
            "\"clothing\":\"衣着\",\"features\":{嫌疑人特征键：gender/age_range/face_shape/hair_style/hair_color/build/clothing_top/clothing_bottom/shoes/accessories/scar_mark/other_notes 等；"
            "车辆特征键：vehicle_type/color/color2/plate/brand_mark/text_mark/damage 等；物证特征键：category/color/material/size/features 等}}],"
            "\"other_notes\":\"其他细节\",\"summary\":\"一句话还原要点\"}。\n"
            "要求：人物、车辆、物证、环境逐一分条抽取；人物外观细节尽量写进 features；看不清的信息不要臆造；仅输出 JSON 对象。");
    } else {
        _snprintf(sys, 8000,
            "你是刑侦物证/物品模拟画像师。只根据目击者口述抽取结构化物体特征，不编造未提到的信息（未提到用空字符串或\"未知\"）；只输出严格 JSON，不要解释或 markdown。"
            "JSON 字段（全部为字符串，简短中文标准词）："
            "category(手机/双肩包/手提包/斜挎包/拉杆箱/行李箱/纸袋/塑料袋/刀具/箱子/鞋/手表/首饰/证件/笔记本电脑/平板/电子设备/钥匙/雨伞/口罩/手套/帽子/水杯/瓶子/工具/现金/其他), shape(圆形/方形/长条形/椭圆形/不规则), "
            "color(主色), color2(副色，可空), material(塑料/金属/皮革/帆布/玻璃/木质/纸质/织物/其他), size(尺寸描述如 20cm/手掌大/双肩包大小), "
            "brand(品牌/型号), text_mark(文字/编号/logo标识), damage(无/划痕/污渍/破损/缺失部件), features(明显特征：划痕/贴纸/挂件/破损/定制等), "
            "quantity(数量), stains(污渍/残留物/血迹等), other_notes(其他细节), summary(一句话画像要点摘要)。\n"
            "注意：仅输出 JSON 对象。");
    }
    sys[7999] = 0;
    _snprintf(user, 6400, "目击者口述原文（可能为语音转写，或有错别字）：\n%s", text);
    user[6399] = 0;

    model_out[0] = 0;
    rc = AiJsonSimpleRoleMax("extract", XuJStr(root, "case_id"), sys, user, max_tokens, model_out, 40960, lerr, (int)sizeof(lerr));
    if (!rc || !model_out[0]) {
        char emsg[380];
        _snprintf(emsg, sizeof(emsg), "大模型调用失败：%s", lerr[0] ? lerr : "未获得回复（网络或密钥问题）");
        emsg[sizeof(emsg) - 1] = 0;
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "error", emsg);
    } else {
        char* p = strchr(model_out, '{');
        char* e = NULL;
        cJSON* f = NULL;
        if (p) { e = strrchr(p, '}'); if (e) *(e + 1) = 0; }
        if (p) f = cJSON_Parse(p);
        if (!f || !cJSON_IsObject(f)) {
            if (f) cJSON_Delete(f);
            cJSON_AddBoolToObject(out, "ok", 0);
            cJSON_AddStringToObject(out, "error", "大模型回复不是合法 JSON 对象，请重试或手动拼图");
        } else {
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "target_type", ttype);
            cJSON_AddItemToObject(out, "features", f);
            cJSON_AddStringToObject(out, "note", !strcmp(ttype, "scene")
                ? "AI 从口述中抽取现场结构（环境 + 多实体，仅供参考），可逐项调整后再生成还原图"
                : "AI 从口述中抽取特征（仅供参考），可手动调整后保存");
        }
    }
    free(sys); free(user); free(model_out);
    return XuPrint(out);
}

/* ---------------------------------------------------------------- 取图像配置 / 编辑模型 */
static int pt_get_key(char* key, int kcap) {
    key[0] = 0;
    return AiGetSecret("portrait_img_key", key, kcap) && key[0] != 0;
}
/* 按 id 读取已保存画像的列（仅白名单列名，防注入）；返回 malloc 字符串或 NULL */
static char* pt_rec_field(const char* id, const char* col) {
    char sql[128];
    if (!id || !id[0] || !col) return NULL;
    if (strcmp(col, "png_b64") && strcmp(col, "features") && strcmp(col, "target_type") && strcmp(col, "name")) return NULL;
    pt_ensure_table();
    _snprintf(sql, sizeof(sql), "SELECT COALESCE(%s,'') FROM portrait_sketches WHERE id=? LIMIT 1", col);
    sql[sizeof(sql) - 1] = 0;
    return DbScalar(sql, (const char*[]){ id }, 1);
}
static char* pt_edit_model_dup(void) {
    char* em = XuSettingGetDup("portrait_img_edit_model", "");
    if (em && em[0]) return em;
    if (em) free(em);
    {
        char* mm = XuSettingGetDup("portrait_img_model", PT_IMG_MODEL_DEF);
        if (mm && (strstr(mm, "seedream-4") || strstr(mm, "seedream_4") || strstr(mm, "seededit") || strstr(mm, "-i2i") || strstr(mm, "Seedream-4"))) return mm;
        if (mm) free(mm);
    }
    return _strdup(PT_IMG_EDIT_MODEL_DEF);
}
static void pt_add_gen_result(cJSON* out, PtGenRes* R) {
    cJSON_AddBoolToObject(out, "ok", 1);
    if (R->b64) cJSON_AddStringToObject(out, "image_b64", R->b64);
    if (R->url) cJSON_AddStringToObject(out, "image_url", R->url);
    cJSON_AddStringToObject(out, "model", R->model);
    if (R->backend[0]) cJSON_AddStringToObject(out, "backend", R->backend);
    cJSON_AddBoolToObject(out, "ai_generated", 1);
    cJSON_AddStringToObject(out, "generation_mode", R->mode == 1 ? "image-to-image" : "text-to-image");
    if (R->note[0]) cJSON_AddStringToObject(out, "note", R->note);
    cJSON_AddStringToObject(out, "disclaimer", "AI 生成图像仅作办案辅助参考，不构成鉴定意见，须经办案人员核实；不得作为认定特定真实人物身份的依据");
}

/* ---------------------------------------------------------------- AI：写实模拟画像（单对象，文生图） */
static char* pt_ai_image(cJSON* root) {
    const char* ttype_in = XuJStr(root, "target_type");
    const char* name = XuJStr(root, "name");
    const char* desc = XuJStr(root, "description");
    const char* size_in = XuJStr(root, "size");
    cJSON* out = cJSON_CreateObject();
    char ttype[24], key[512] = "";
    char* model = NULL;
    char* base = NULL;
    char prompt[3000];
    cJSON* fobj = cJSON_GetObjectItemCaseSensitive(root, "features");
    cJSON* fdup = NULL;
    PtGenRes R;

    pt_norm_target(ttype_in, ttype, (int)sizeof(ttype));
    if (!strcmp(ttype, "scene")) {
        cJSON_Delete(out);
        return XuFail("现场还原请使用 /portrait/scene_recon（多人/多物/环境还原图）");
    }
    if (fobj && cJSON_IsObject(fobj)) fdup = fobj;
    else if (fobj && cJSON_IsString(fobj) && fobj->valuestring && fobj->valuestring[0]) {
        cJSON* p = cJSON_Parse(fobj->valuestring);
        if (p && cJSON_IsObject(p)) fdup = p; else if (p) cJSON_Delete(p);
    }
    prompt[0] = 0;
    pt_build_prompt(ttype, name, desc, fdup, prompt, (int)sizeof(prompt));
    if (fdup && fdup != fobj) cJSON_Delete(fdup);

    if (!pt_get_key(key, (int)sizeof(key))) {
        if (pt_local_available()) {
            char en[1700] = "", neg[1000] = "";
            pt_make_en_prompt(prompt, ttype, XuJStr(root, "case_id"), en, (int)sizeof(en), neg, (int)sizeof(neg));
            if (pt_local_render(en, neg, NULL, 0, 512, 512, 1, &R)) {
                pt_add_gen_result(out, &R);
                cJSON_AddStringToObject(out, "target_type", ttype);
                cJSON_AddStringToObject(out, "prompt", prompt);
                cJSON_AddStringToObject(out, "prompt_en", en);
                Audit("api", "PORTRAIT_AI_IMAGE", "portrait", ttype, "AI 写实模拟画像（本地扩散引擎，离线照片级）");
            } else {
                cJSON_AddBoolToObject(out, "ok", 0);
                cJSON_AddStringToObject(out, "error", R.err[0] ? R.err : "本地写实引擎生成失败");
                cJSON_AddStringToObject(out, "prompt", prompt);
                cJSON_AddStringToObject(out, "prompt_en", en);
            }
            pt_genres_free(&R);
            return XuPrint(out);
        }
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddBoolToObject(out, "need_key", 1);
        cJSON_AddStringToObject(out, "error", "未配置图像生成 API Key 且本地写实引擎不可用：请在画像室「AI 写实设置」填写（portrait_img_key，如火山方舟 Ark API Key），或在桌面端部署本地写实引擎（portrait_engine.py + Python 环境）后重试；本地拼图与提示词编译不受影响");
        cJSON_AddStringToObject(out, "prompt", prompt);
        return XuPrint(out);
    }
    model = XuSettingGetDup("portrait_img_model", PT_IMG_MODEL_DEF);
    base = XuSettingGetDup("portrait_img_base", PT_IMG_BASE_DEF);
    if (pt_gen_image(prompt, (size_in && size_in[0]) ? size_in : "1024x1024", model, base, key, NULL, 0, &R)) {
        pt_add_gen_result(out, &R);
        cJSON_AddStringToObject(out, "target_type", ttype);
        cJSON_AddStringToObject(out, "prompt", prompt);
        Audit("api", "PORTRAIT_AI_IMAGE", "portrait", ttype, "AI 写实模拟画像生成（文生图）");
    } else {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "error", R.err[0] ? R.err : "图像生成失败");
        cJSON_AddStringToObject(out, "prompt", prompt);
    }
    pt_genres_free(&R);
    free(model); free(base);
    return XuPrint(out);
}

/* ---------------------------------------------------------------- AI：拼图 → 写实精修（优先图生图） */
static char* pt_ai_refine(cJSON* root) {
    const char* rec_id = XuJStr(root, "id");
    const char* ttype_in = XuJStr(root, "target_type");
    const char* name = XuJStr(root, "name");
    const char* desc = XuJStr(root, "description");
    const char* size_in = XuJStr(root, "size");
    const char* png_raw = XuJStr(root, "png_b64");
    const char* png = pt_strip_dataurl(png_raw);
    cJSON* out = cJSON_CreateObject();
    char ttype[24], key[512] = "";
    char* model = NULL;
    char* base = NULL;
    char base_prompt[2600], prompt[3200];
    cJSON* fobj = cJSON_GetObjectItemCaseSensitive(root, "features");
    cJSON* fdup = NULL;
    cJSON* imgs = NULL;
    char* ref = NULL;
    char* rt = NULL;
    char* rn = NULL;
    char* rf = NULL;
    char* rp = NULL;
    char* rfn = NULL;
    PtGenRes R;

    /* 支持以已保存画像 id 作为来源（语义/编排调用时只需 id，无需回传图片与特征） */
    if (rec_id && rec_id[0]) {
        if (!ttype_in[0]) { rt = pt_rec_field(rec_id, "target_type"); if (rt && rt[0]) ttype_in = rt; }
        if (!name[0]) { rn = pt_rec_field(rec_id, "name"); if (rn && rn[0]) name = rn; }
        if (!(fobj && cJSON_IsObject(fobj))) {
            rf = pt_rec_field(rec_id, "features");
            if (rf && rf[0]) { fdup = cJSON_Parse(rf); if (fdup && !cJSON_IsObject(fdup)) { cJSON_Delete(fdup); fdup = NULL; } }
        }
        if ((!png || strlen(png) < 16)) {
            rp = pt_rec_field(rec_id, "png_b64");
            if (rp && rp[0]) { png = pt_strip_dataurl(rp); }
        }
    }
    pt_norm_target(ttype_in, ttype, (int)sizeof(ttype));
    if (!strcmp(ttype, "scene")) {
        if (rt) free(rt); if (rn) free(rn); if (rf) free(rf); if (rp) free(rp);
        if (fdup) cJSON_Delete(fdup);
        cJSON_Delete(out);
        return XuFail("现场还原请使用 /portrait/scene_recon（多人/多物/环境还原图）");
    }
    if (!png || strlen(png) < 16) {
        if (rt) free(rt); if (rn) free(rn); if (rf) free(rf); if (rp) free(rp);
        if (fdup) cJSON_Delete(fdup);
        cJSON_Delete(out);
        return XuFail("缺少 png_b64（或已保存拼图 id）：AI 精修需要先由本地分层拼图生成当前画像 PNG");
    }
    if (strlen(png) > PT_PNG_B64_MAX) {
        if (rt) free(rt); if (rn) free(rn); if (rf) free(rf); if (rp) free(rp);
        if (fdup) cJSON_Delete(fdup);
        cJSON_Delete(out);
        return XuFail("拼图画像过大（请缩小画布或降低分辨率后再精修）");
    }

    if (fobj && cJSON_IsObject(fobj)) fdup = fobj;
    else if (!fdup && fobj && cJSON_IsString(fobj) && fobj->valuestring && fobj->valuestring[0]) {
        cJSON* p = cJSON_Parse(fobj->valuestring);
        if (p && cJSON_IsObject(p)) fdup = p; else if (p) cJSON_Delete(p);
    }
    base_prompt[0] = 0;
    pt_build_prompt(ttype, name, desc, fdup, base_prompt, (int)sizeof(base_prompt));
    if (fdup && fdup != fobj) cJSON_Delete(fdup);
    (void)rfn;

    prompt[0] = 0;
    pt_app(&prompt[0], (int)sizeof(prompt), "在参考图（警方分层拼图合成画像）基础上进行照片级写实精修（photo-realistic refinement）：严格保持参考图的构图、朝向、脸型轮廓、发型、五官位置比例与关键特征、眼镜/胡须/帽子/口罩、衣着颜色款式（车辆/物品则为车型、车身或物品形状、颜色、标识、破损等）不变，将拼图精修为真实照片质感：真实皮肤纹理与毛孔细节、自然眼神光、细密发丝、布料纹理与衣褶、清晰自然的面部光影，85mm 人像摄影镜头，高清锐利，去除拼图描边与扁平色块。");
    pt_appf(prompt, (int)sizeof(prompt), "%s", base_prompt);
    pt_app(prompt, (int)sizeof(prompt), "人物不得像特定真实公众人物；不要添加参考图和描述中没有的文字、水印、边框。");

    cJSON_AddStringToObject(out, "prompt", prompt);
    if (!pt_get_key(key, (int)sizeof(key))) {
        if (pt_local_available()) {
            char en[1700] = "", neg[1000] = "";
            pt_make_en_prompt(prompt, ttype, XuJStr(root, "case_id"), en, (int)sizeof(en), neg, (int)sizeof(neg));
            if (pt_local_render(en, neg, NULL, 0, 512, 512, 1, &R)) {
                pt_add_gen_result(out, &R);
                cJSON_AddStringToObject(out, "target_type", ttype);
                cJSON_AddStringToObject(out, "refine_mode", R.mode == 1 ? "image-to-image" : "text-to-image");
                cJSON_AddStringToObject(out, "prompt_en", en);
                cJSON_AddStringToObject(out, "note", "本地离线写实引擎按拼图特征与描述生成照片级写实画像（配置 Ark Key 后可用拼图作为参考图做 Seedream 图生图精修）");
                Audit("api", "PORTRAIT_AI_REFINE", "portrait", ttype, "AI 精修（本地扩散引擎，离线照片级）");
            } else {
                cJSON_AddBoolToObject(out, "ok", 0);
                cJSON_AddStringToObject(out, "error", R.err[0] ? R.err : "本地写实引擎精修失败");
                cJSON_AddStringToObject(out, "prompt_en", en);
                if (R.note[0]) cJSON_AddStringToObject(out, "note", R.note);
            }
            pt_genres_free(&R);
            if (rt) free(rt); if (rn) free(rn); if (rf) free(rf); if (rp) free(rp);
            return XuPrint(out);
        }
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddBoolToObject(out, "need_key", 1);
        cJSON_AddStringToObject(out, "error", "未配置图像生成 API Key 且本地写实引擎不可用：请在画像室「AI 写实设置」填写（portrait_img_key，如火山方舟 Ark API Key），或部署本地写实引擎后重试；本地拼图与提示词编译不受影响");
        if (rt) free(rt); if (rn) free(rn); if (rf) free(rf); if (rp) free(rp);
        return XuPrint(out);
    }
    model = pt_edit_model_dup();
    base = XuSettingGetDup("portrait_img_base", PT_IMG_BASE_DEF);
    imgs = cJSON_CreateArray();
    ref = pt_img_ref_dup(png);
    if (imgs && ref) cJSON_AddItemToArray(imgs, cJSON_CreateString(ref));
    if (ref) free(ref);

    if (pt_gen_image(prompt, (size_in && size_in[0]) ? size_in : "1024x1024", model, base, key, imgs, 1, &R)) {
        pt_add_gen_result(out, &R);
        cJSON_AddStringToObject(out, "target_type", ttype);
        cJSON_AddStringToObject(out, "refine_mode", R.mode == 1 ? "image-to-image" : "text-to-image");
        Audit("api", "PORTRAIT_AI_REFINE", "portrait", ttype, R.mode == 1 ? "AI 精修（拼图图生图）" : "AI 精修（回退文生图）");
    } else {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "error", R.err[0] ? R.err : "AI 精修失败");
        if (R.note[0]) cJSON_AddStringToObject(out, "note", R.note);
    }
    pt_genres_free(&R);
    if (imgs) cJSON_Delete(imgs);
    free(model); free(base);
    if (rt) free(rt); if (rn) free(rn); if (rf) free(rf); if (rp) free(rp);
    return XuPrint(out);
}

/* ---------------------------------------------------------------- AI：多人/多物/环境现场瞬间还原图 */
static char* pt_scene_recon(cJSON* root) {
    const char* sid = XuJStr(root, "sketch_id");
    cJSON* work = NULL;
    cJSON* spec = NULL;
    const char* desc = XuJStr(root, "description");
    const char* size_in = XuJStr(root, "size");
    const char* title_in = XuJStr(root, "title");
    const char* case_in = XuJStr(root, "case_id");
    cJSON* out = cJSON_CreateObject();
    char title[180] = "";
    char prompt[3600] = "";
    char summary[260] = "";
    char key[512] = "";
    char* model = NULL;
    char* base = NULL;
    cJSON* imgs = NULL;
    cJSON* arr;
    int ent_n = 0, refs = 0, polish;
    PtGenRes R;

    if (!sid[0]) sid = XuJStr(root, "id");
    work = cJSON_Duplicate(root, 1);
    if (!work) work = cJSON_CreateObject();
    /* 支持已保存的现场拼图记录 id：自动补齐 png_b64 / features / title */
    if (sid && sid[0]) {
        if (!XuJStr(work, "png_b64")[0]) {
            char* sp = pt_rec_field(sid, "png_b64");
            if (sp && sp[0]) cJSON_AddStringToObject(work, "png_b64", sp);
            if (sp) free(sp);
        }
        if (!cJSON_GetObjectItemCaseSensitive(work, "features")) {
            char* sf = pt_rec_field(sid, "features");
            if (sf && sf[0]) {
                cJSON* fp = cJSON_Parse(sf);
                if (fp && cJSON_IsObject(fp)) cJSON_AddItemToObject(work, "features", fp);
                else if (fp) cJSON_Delete(fp);
            }
            if (sf) free(sf);
        }
        if (!XuJStr(work, "title")[0]) {
            char* sn = pt_rec_field(sid, "name");
            if (sn && sn[0]) cJSON_AddStringToObject(work, "title", sn);
            if (sn) free(sn);
        }
    }
    spec = pt_scene_spec(work);

    if (!title_in[0]) {
        cJSON* st = cJSON_GetObjectItemCaseSensitive(spec, "title");
        pt_json_text(st, title, (int)sizeof(title));
        if (!title[0]) {
            cJSON* sn = cJSON_GetObjectItemCaseSensitive(spec, "name");
            pt_json_text(sn, title, (int)sizeof(title));
        }
        if (!title[0]) {
            cJSON* sn2 = cJSON_GetObjectItemCaseSensitive(work, "name");
            pt_json_text(sn2, title, (int)sizeof(title));
        }
    } else XuClipUtf8(title, sizeof(title), title_in, 150);
    if (!title[0]) XuCopy(title, sizeof(title), "现场瞬间还原");

    arr = cJSON_GetObjectItemCaseSensitive(spec, "entities");
    if (arr && cJSON_IsArray(arr)) ent_n = cJSON_GetArraySize(arr);

    /* 整理参考图：拼图 PNG（如提供）+ 事后补拍照片（最多 4 张） */
    imgs = cJSON_CreateArray();
    {
        const char* png = pt_strip_dataurl(XuJStr(work, "png_b64"));
        if (png && strlen(png) >= 16 && strlen(png) <= PT_PNG_B64_MAX) {
            char* r = pt_img_ref_dup(png);
            if (r) { cJSON_AddItemToArray(imgs, cJSON_CreateString(r)); free(r); refs++; }
        }
    }
    {
        cJSON* photos = cJSON_GetObjectItemCaseSensitive(work, "photos");
        size_t total = 0;
        if (photos && cJSON_IsArray(photos)) {
            cJSON* it = NULL;
            int pn = 0;
            cJSON_ArrayForEach(it, photos) {
                char* r;
                size_t rl;
                if (pn >= 4) break;
                if (!it || !cJSON_IsString(it) || !it->valuestring || !it->valuestring[0]) continue;
                if (strlen(it->valuestring) > PT_REF_ONE_MAX) continue;
                total += strlen(it->valuestring);
                if (total > PT_REF_TOTAL_MAX) break;
                r = pt_img_ref_dup(it->valuestring);
                if (!r) continue;
                rl = strlen(r);
                if (rl > PT_REF_ONE_MAX) { free(r); continue; }
                /* 照片统一按 data URL 提交，未带前缀的按 png base64 处理 */
                cJSON_AddItemToArray(imgs, cJSON_CreateString(r));
                free(r);
                refs++; pn++;
            }
        }
    }

    /* 编译提示词：优先大模型润色（polish 默认开启），失败或关闭时用确定性编译 */
    polish = XuJBool(work, "polish", 1);
    if (!(polish && pt_scene_llm_prompt(spec, desc, case_in, prompt, (int)sizeof(prompt), summary, (int)sizeof(summary)))) {
        pt_build_scene_prompt(spec, title, desc, refs > 0, prompt, (int)sizeof(prompt));
        XuClipUtf8(summary, sizeof(summary), title, 200);
    }
    cJSON_AddStringToObject(out, "title", title);
    cJSON_AddStringToObject(out, "prompt", prompt);
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddNumberToObject(out, "entities_count", ent_n);
    cJSON_AddNumberToObject(out, "refs_count", refs);

    if (!pt_get_key(key, (int)sizeof(key))) {
        if (pt_local_available()) {
            char en[1700] = "", neg[1000] = "";
            const char* skb = pt_strip_dataurl(XuJStr(work, "png_b64"));
            pt_make_en_prompt(prompt, "scene", case_in, en, (int)sizeof(en), neg, (int)sizeof(neg));
            if (pt_local_render(en, neg, NULL, 0, 512, 512, 0, &R)) {
                pt_add_gen_result(out, &R);
                cJSON_AddStringToObject(out, "recon_mode", R.mode == 1 ? "image-to-image" : "text-to-image");
                cJSON_AddStringToObject(out, "prompt_en", en);
                cJSON_AddStringToObject(out, "note", refs > 1
                    ? "本地离线写实引擎（SD1.5）按现场环境与主要实体生成照片级还原图，复杂多人/照片参考图建议配置 Ark Key 用 Seedream 4.0"
                    : "本地离线写实引擎（SD1.5）按现场环境与主要实体生成照片级还原图；复杂多人/多车构图建议配置 Ark Key 用 Seedream 4.0");
                Audit("api", "PORTRAIT_SCENE_RECON", "portrait", "scene", "现场瞬间还原图（本地扩散引擎，离线照片级）");
            } else {
                cJSON_AddBoolToObject(out, "ok", 0);
                cJSON_AddStringToObject(out, "error", R.err[0] ? R.err : "本地写实引擎生成现场还原图失败");
                cJSON_AddStringToObject(out, "prompt_en", en);
                if (R.note[0]) cJSON_AddStringToObject(out, "note", R.note);
            }
            pt_genres_free(&R);
            cJSON_Delete(imgs);
            if (spec) cJSON_Delete(spec);
            cJSON_Delete(work);
            return XuPrint(out);
        }
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddBoolToObject(out, "need_key", 1);
        cJSON_AddStringToObject(out, "error", "未配置图像生成 API Key 且本地写实引擎不可用：请在画像室「AI 写实设置」填写（portrait_img_key，如火山方舟 Ark API Key）或在桌面端部署本地写实引擎后重试；上方已生成完整提示词，可手动用于图像工具");
        cJSON_Delete(imgs);
        if (spec) cJSON_Delete(spec);
        cJSON_Delete(work);
        return XuPrint(out);
    }

    model = pt_edit_model_dup();
    base = XuSettingGetDup("portrait_img_base", PT_IMG_BASE_DEF);
    if (pt_gen_image(prompt, (size_in && size_in[0]) ? size_in : "1280x720", model, base, key, imgs, 1, &R)) {
        pt_add_gen_result(out, &R);
        cJSON_AddStringToObject(out, "recon_mode", R.mode == 1 ? "image-to-image" : "text-to-image");
        Audit("api", "PORTRAIT_SCENE_RECON", "portrait", "scene", R.mode == 1 ? "现场瞬间还原图（参考拼图/照片图生图）" : "现场瞬间还原图（文生图）");
    } else {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "error", R.err[0] ? R.err : "现场还原图生成失败");
        if (R.note[0]) cJSON_AddStringToObject(out, "note", R.note);
    }
    pt_genres_free(&R);
    free(model); free(base);
    cJSON_Delete(imgs);
    if (spec) cJSON_Delete(spec);
    cJSON_Delete(work);
    return XuPrint(out);
}

/* ---------------------------------------------------------------- 配置（图像生成 Key/模型/Base/编辑模型） */
static char* pt_config(cJSON* root) {
    const char* key = XuJStr(root, "key");
    const char* model = XuJStr(root, "model");
    const char* base = XuJStr(root, "base");
    const char* emodel = XuJStr(root, "edit_model");
    const char* lurl = XuJStr(root, "local_url");
    cJSON* out = cJSON_CreateObject();
    char cur[512] = "";
    char* m;
    char* b;
    char* em;
    if ((key && key[0]) || (model && model[0]) || (base && base[0]) || (emodel && emodel[0]) || (lurl && lurl[0])) {
        if (key && key[0]) { if (!AiSetSetting("portrait_img_key", key)) { cJSON_Delete(out); return XuFail("密钥保存失败"); } }
        if (model && model[0]) AiSetSetting("portrait_img_model", model);
        if (base && base[0]) AiSetSetting("portrait_img_base", base);
        if (emodel && emodel[0]) AiSetSetting("portrait_img_edit_model", emodel);
        if (lurl && lurl[0]) AiSetSetting("portrait_local_url", lurl);
        Audit("api", "PORTRAIT_CONFIG", "setting", "portrait_img", "AI 写实/精修画像配置更新（不记录密钥明文）");
    }
    m = XuSettingGetDup("portrait_img_model", PT_IMG_MODEL_DEF);
    b = XuSettingGetDup("portrait_img_base", PT_IMG_BASE_DEF);
    em = pt_edit_model_dup();
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddBoolToObject(out, "has_key", AiGetSecret("portrait_img_key", cur, (int)sizeof(cur)) && cur[0] != 0);
    cJSON_AddStringToObject(out, "model", m ? m : "");
    cJSON_AddStringToObject(out, "base", b ? b : "");
    cJSON_AddStringToObject(out, "edit_model", em ? em : "");
    cJSON_AddStringToObject(out, "default_edit_model", PT_IMG_EDIT_MODEL_DEF);
    {
        char py[600], script[600];
        char* lu = XuSettingGetDup("portrait_local_url", PT_LOCAL_URL_DEF);
        cJSON_AddBoolToObject(out, "local_engine", pt_local_available() ? 1 : 0);
        cJSON_AddStringToObject(out, "local_url", lu ? lu : PT_LOCAL_URL_DEF);
        (void)py; (void)script;
        if (lu) free(lu);
    }
    if (m) free(m);
    if (b) free(b);
    if (em) free(em);
    return XuPrint(out);
}

/* ---------------------------------------------------------------- 入口分发 */
char* XzPortraitAction(const char* action, const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    char* out = NULL;
    if (err && err_cap > 0) err[0] = 0;
    if (req_json && req_json[0]) {
        root = cJSON_Parse(req_json);
        if (root && !cJSON_IsObject(root)) { cJSON_Delete(root); root = NULL; }
    }
    if (!root) root = cJSON_CreateObject();
    if (!action || !action[0]) action = "list";
    if (!strcmp(action, "save")) out = pt_save(root);
    else if (!strcmp(action, "list")) out = pt_list(root);
    else if (!strcmp(action, "get")) out = pt_get(root);
    else if (!strcmp(action, "delete")) out = pt_delete(root);
    else if (!strcmp(action, "ai_features")) out = pt_ai_features(root);
    else if (!strcmp(action, "ai_image")) out = pt_ai_image(root);
    else if (!strcmp(action, "ai_refine")) out = pt_ai_refine(root);
    else if (!strcmp(action, "scene_recon")) out = pt_scene_recon(root);
    else if (!strcmp(action, "config")) out = pt_config(root);
    else out = NULL;
    cJSON_Delete(root);
    if (!out) {
        if (err && err_cap > 0) XuCopy(err, (size_t)err_cap, "未知的画像操作（支持 save/list/get/delete/ai_features/ai_image/ai_refine/scene_recon/config）");
        return NULL;
    }
    return out;
}
