/* xz_scene.c - auto_scene.py 的纯 C + SQLite 实现 */
#include "xz_scene.h"
#include "xz_util.h"
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* scene_kind_of(const char* text) {
    const char* t = text ? text : "";
    if (strstr(t, "监控") || strstr(t, "摄像")) return "camera";
    if (strstr(t, "视频")) return "video";
    if (strstr(t, "音频") || strstr(t, "录音")) return "audio";
    if (strstr(t, "照片") || strstr(t, "图像")) return "photo";
    if (strstr(t, "足迹") || strstr(t, "脚印")) return "footprint";
    if (strstr(t, "尸体") || strstr(t, "遗体")) return "body";
    if (strstr(t, "刀具") || strstr(t, "凶器") || strstr(t, "工具")) return "tool";
    if (strstr(t, "车辆") || strstr(t, "汽车")) return "vehicle";
    if (strstr(t, "手机")) return "phone";
    if (strstr(t, "电脑")) return "computer";
    if (strstr(t, "指纹")) return "fingerprint";
    if (strstr(t, "血迹")) return "blood";
    return "evidence";
}

/* Python json.dumps(ensure_ascii=False) 风格的字符串转义（双引号包裹） */
static void json_quote_py(XzBuf* b, const char* s) {
    xz_buf_putc(b, '"');
    if (s) {
        for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
            unsigned char c = *p;
            switch (c) {
            case '"': xz_buf_puts(b, "\\\""); break;
            case '\\': xz_buf_puts(b, "\\\\"); break;
            case '\n': xz_buf_puts(b, "\\n"); break;
            case '\r': xz_buf_puts(b, "\\r"); break;
            case '\t': xz_buf_puts(b, "\\t"); break;
            case '\b': xz_buf_puts(b, "\\b"); break;
            case '\f': xz_buf_puts(b, "\\f"); break;
            default:
                if (c < 0x20) xz_buf_printf(b, "\\u%04x", (unsigned)c);
                else xz_buf_putc(b, (char)c);
                break;
            }
        }
    }
    xz_buf_putc(b, '"');
}

static void scene_new_id(char* out, size_t cap) {
    char rnd[32];
    xz_random_hex(6, rnd, sizeof(rnd));
    snprintf(out, cap, "ann_%llx%s", (unsigned long long)xz_now_ms_wall(), rnd);
}

/* 插入一条未定位标注；若同 case_id+label 已存在则跳过。返回 1 表示新建。 */
static int scene_add(sqlite3* db, const char* case_id, const char* evid, const char* kind,
                     const char* label, const char* note, const char* meta_json, const char* media_url) {
    sqlite3_stmt* st = NULL; 
    if (S.prepare_v2(db, "SELECT COUNT(*) FROM scene_annotations WHERE case_id=? AND label=?",
                     -1, &st, NULL) != SQLITE_OK) return 0;
    S.bind_text(st, 1, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, label ? label : "", -1, SQLITE_TRANSIENT);
    int exists = 0;
    if (S.step(st) == SQLITE_ROW) exists = S.column_int(st, 0);
    S.finalize(st);
    
    if (exists) return 0;
    char at[32];
    xz_now_str(at);
    char id[80];
    scene_new_id(id, sizeof(id));
    if (S.prepare_v2(db,
        "INSERT INTO scene_annotations(id,case_id,evidence_id,kind,label,x,y,z,note,created_at,"
        "media_url,media_type,thumbnail_url,observed_at,source,status,metadata) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &st, NULL) != SQLITE_OK) return 0;
    S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 3, evid ? evid : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 4, kind ? kind : "evidence", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 5, label ? label : "", -1, SQLITE_TRANSIENT);
    S.bind_int64(st, 6, -1);
    S.bind_int64(st, 7, -1);
    S.bind_int64(st, 8, -1);
    S.bind_text(st, 9, note ? note : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 10, at, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 11, media_url ? media_url : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 12, "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 13, "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 14, at, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 15, "auto_scene", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 16, "unplaced", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 17, meta_json ? meta_json : "{}", -1, SQLITE_TRANSIENT);
    int rc = S.step(st);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) 
    S.finalize(st);
    return (rc == SQLITE_DONE || rc == SQLITE_ROW) ? 1 : 0;
}

static const char* col_txt(sqlite3_stmt* st, int idx, const char* def) {
    const unsigned char* t = S.column_text(st, idx);
    return t ? (const char*)t : def;
}

/* 先读取全部行再释放语句，避免同一连接上“读游标未关闭时写同库”造成锁冲突 */
#define SCENE_MAX_COLS 8
typedef struct {
    char* v[SCENE_MAX_COLS];
} SceneRow;

typedef struct {
    SceneRow* rows;
    int n, cap, ncols;
} RowSet;

static void rs_free(RowSet* rs) {
    for (int i = 0; i < rs->n; i++) {
        for (int c = 0; c < SCENE_MAX_COLS; c++) free(rs->rows[i].v[c]);
    }
    free(rs->rows);
    memset(rs, 0, sizeof(*rs));
}

static int rs_load(sqlite3* db, const char* sql, const char* case_id, RowSet* rs) {
    memset(rs, 0, sizeof(*rs));
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    S.bind_text(st, 1, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
    while (S.step(st) == SQLITE_ROW) {
        int nc = S.column_count ? S.column_count(st) : 0;
        if (nc > SCENE_MAX_COLS) nc = SCENE_MAX_COLS;
        if (rs->n >= rs->cap) {
            int ncap = rs->cap ? rs->cap * 2 : 16;
            SceneRow* nr = (SceneRow*)calloc((size_t)ncap, sizeof(SceneRow));
            if (!nr) break;
            if (rs->rows) {
                memcpy(nr, rs->rows, (size_t)rs->n * sizeof(SceneRow));
                free(rs->rows);
            }
            rs->rows = nr;
            rs->cap = ncap;
        }
        rs->ncols = nc;
        for (int c = 0; c < nc; c++) rs->rows[rs->n].v[c] = xz_strdup(col_txt(st, c, ""));
        rs->n++;
    }
    S.finalize(st);
    return 1;
}

static int ends_with_ci(const char* s, const char* suffix) {
    if (!s || !suffix) return 0;
    size_t sl = strlen(s), fl = strlen(suffix);
    if (sl < fl) return 0;
    for (size_t i = 0; i < fl; i++) {
        char a = s[sl - fl + i], b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static int starts_with(const char* s, const char* prefix) {
    return s && prefix && strncmp(s, prefix, strlen(prefix)) == 0;
}

static const char* rowof(const SceneRow* r, int i) {
    return r->v[i] ? r->v[i] : "";
}

static int scene_run_conn(sqlite3* db, const char* case_id, int* created_out) {
    *created_out = 0;
    if (S.exec(db,
        "CREATE TABLE IF NOT EXISTS scene_annotations(id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT,"
        " kind TEXT, label TEXT, x REAL, y REAL, z REAL, note TEXT, created_at TEXT, media_url TEXT,"
        " media_type TEXT, thumbnail_url TEXT, observed_at TEXT, source TEXT, status TEXT, metadata TEXT)",
        NULL, NULL, NULL) != SQLITE_OK) return -1;
    if (S.exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return -1;
    int made = 0;
    int failed = 0;
    RowSet rs;
    memset(&rs, 0, sizeof(rs));
    XzBuf meta, lb, tmp;
    xz_buf_init(&meta);
    xz_buf_init(&lb);
    xz_buf_init(&tmp);

    /* 1) 证据对象 */
    if (!failed && rs_load(db,
        "SELECT id,code,COALESCE(type,''),COALESCE(description,''),COALESCE(source,'') "
        "FROM evidence WHERE case_id=? ORDER BY collected_at LIMIT 60", case_id, &rs)) {
        
        for (int i = 0; i < rs.n; i++) {
            const SceneRow* r = &rs.rows[i];
            const char* eid = rowof(r, 0);
            const char* code = rowof(r, 1);
            const char* etype = rowof(r, 2);
            const char* desc = rowof(r, 3);
            const char* src = rowof(r, 4);
            tmp.len = 0; if (tmp.p) tmp.p[0] = 0;
            xz_buf_printf(&tmp, "%s %s", etype, code);
            const char* kind = scene_kind_of(tmp.p ? tmp.p : "");
            lb.len = 0; if (lb.p) lb.p[0] = 0;
            xz_buf_printf(&lb, "%s %s", code, etype);
            const char* media = (starts_with(src, "http://") || starts_with(src, "https://")) ? src : "";
            meta.len = 0; if (meta.p) meta.p[0] = 0;
            xz_buf_puts(&meta, "{\"auto\": true, \"object\": \"evidence\", \"evidence_id\": ");
            json_quote_py(&meta, eid);
            xz_buf_puts(&meta, ", \"description\": ");
            json_quote_py(&meta, desc);
            xz_buf_putc(&meta, '}');
            if (scene_add(db, case_id, eid, kind, lb.p ? lb.p : "", desc, meta.p ? meta.p : "{}", media)) made++;
        }
        rs_free(&rs);
    } else if (!failed) failed = 1;

    /* 2) 人员 */
    if (!failed && rs_load(db,
        "SELECT p.name,COALESCE(cp.role,''),COALESCE(p.tags,'') FROM case_persons cp "
        "LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT 40", case_id, &rs)) {
        for (int i = 0; i < rs.n; i++) {
            const SceneRow* r = &rs.rows[i];
            const char* name = rowof(r, 0);
            const char* role = rowof(r, 1);
            const char* tags = rowof(r, 2);
            const char* kind = (strstr(role, "尸") || strstr(role, "被害")) ? "body" : "witness";
            lb.len = 0; if (lb.p) lb.p[0] = 0;
            xz_buf_printf(&lb, "%s %s", name, role);
            meta.len = 0; if (meta.p) meta.p[0] = 0;
            xz_buf_puts(&meta, "{\"auto\": true, \"object\": \"person\", \"role\": ");
            json_quote_py(&meta, role);
            xz_buf_puts(&meta, ", \"tags\": ");
            json_quote_py(&meta, tags);
            xz_buf_putc(&meta, '}');
            if (scene_add(db, case_id, "", kind, lb.p ? lb.p : "", role, meta.p ? meta.p : "{}", "")) made++;
        }
        rs_free(&rs);
    } else if (!failed) failed = 1;

    /* 3) 文书 */
    if (!failed && rs_load(db,
        "SELECT title,COALESCE(type,'') FROM documents WHERE case_id=? LIMIT 30", case_id, &rs)) {
        for (int i = 0; i < rs.n; i++) {
            const SceneRow* r = &rs.rows[i];
            const char* title = rowof(r, 0);
            const char* dtype = rowof(r, 1);
            lb.len = 0; if (lb.p) lb.p[0] = 0;
            xz_buf_printf(&lb, "文书 %s", title);
            meta.len = 0; if (meta.p) meta.p[0] = 0;
            xz_buf_puts(&meta, "{\"auto\": true, \"object\": \"document\", \"type\": ");
            json_quote_py(&meta, dtype);
            xz_buf_putc(&meta, '}');
            if (scene_add(db, case_id, "", "document", lb.p ? lb.p : "", dtype, meta.p ? meta.p : "{}", "")) made++;
        }
        rs_free(&rs);
    } else if (!failed) failed = 1;

    /* 4) 媒体文件 */
    if (!failed && rs_load(db,
        "SELECT id,COALESCE(name,''),COALESCE(mime,''),COALESCE(kind,''),COALESCE(summary,''),"
        "COALESCE(linked_module,''),COALESCE(linked_id,''),COALESCE(sha256,'') "
        "FROM ingested_files WHERE case_id=? AND COALESCE(status,'')!='error' "
        "ORDER BY created_at DESC LIMIT 60", case_id, &rs)) {
        for (int i = 0; i < rs.n; i++) {
            const SceneRow* r = &rs.rows[i];
            const char* fid = rowof(r, 0);
            const char* name = rowof(r, 1);
            const char* mime = rowof(r, 2);
            const char* kind = rowof(r, 3);
            const char* summary = rowof(r, 4);
            const char* lmod = rowof(r, 5);
            const char* lid = rowof(r, 6);
            const char* sha = rowof(r, 7);
            if (ends_with_ci(name, ".ply") || ends_with_ci(name, ".glb") || ends_with_ci(name, ".gltf") ||
                ends_with_ci(name, ".obj") || ends_with_ci(name, ".fbx") || ends_with_ci(name, ".stl")) continue;
            tmp.len = 0; if (tmp.p) tmp.p[0] = 0;
            xz_buf_printf(&tmp, "%s %s", name, summary);
            const char* text = tmp.p ? tmp.p : "";
            const char* skind = NULL;
            if (strcmp(kind, "photo") == 0 || starts_with(mime, "image/")) {
                skind = (strstr(text, "监控") || strstr(text, "摄像")) ? "camera" : "photo";
            } else if (strcmp(kind, "video") == 0 || starts_with(mime, "video/")) {
                skind = (strstr(text, "监控") || strstr(text, "摄像")) ? "camera" : "video";
            } else if (strcmp(kind, "audio") == 0 || starts_with(mime, "audio/")) {
                skind = "audio";
            } else {
                continue;
            }
            lb.len = 0; if (lb.p) lb.p[0] = 0;
            xz_buf_printf(&lb, "媒体 %s", name[0] ? name : fid);
            const char* note = summary[0] ? summary : (name[0] ? name : "");
            const char* evid = (strcmp(lmod, "evidence") == 0) ? lid : "";
            meta.len = 0; if (meta.p) meta.p[0] = 0;
            xz_buf_puts(&meta, "{\"auto\": true, \"object\": \"media\", \"file_id\": ");
            json_quote_py(&meta, fid);
            xz_buf_puts(&meta, ", \"mime\": ");
            json_quote_py(&meta, mime);
            xz_buf_puts(&meta, ", \"sha256\": ");
            json_quote_py(&meta, sha);
            xz_buf_puts(&meta, ", \"original_kind\": ");
            json_quote_py(&meta, kind);
            xz_buf_putc(&meta, '}');
            XzBuf mu;
            xz_buf_init(&mu);
            xz_buf_printf(&mu, "/media?id=%s", fid);
            if (scene_add(db, case_id, evid, skind, lb.p ? lb.p : "", note, meta.p ? meta.p : "{}", mu.p ? mu.p : "")) made++;
            xz_buf_free(&mu);
        }
        rs_free(&rs);
    } else if (!failed) failed = 1;

    /* 5) 财物 */
    if (!failed && rs_load(db,
        "SELECT code,COALESCE(name,''),COALESCE(category,'') FROM properties WHERE case_id=? LIMIT 30", case_id, &rs)) {
        for (int i = 0; i < rs.n; i++) {
            const SceneRow* r = &rs.rows[i];
            const char* code = rowof(r, 0);
            const char* name = rowof(r, 1);
            const char* cat = rowof(r, 2);
            lb.len = 0; if (lb.p) lb.p[0] = 0;
            xz_buf_printf(&lb, "财物 %s %s", code, name);
            meta.len = 0; if (meta.p) meta.p[0] = 0;
            xz_buf_puts(&meta, "{\"auto\": true, \"object\": \"property\", \"category\": ");
            json_quote_py(&meta, cat);
            xz_buf_putc(&meta, '}');
            if (scene_add(db, case_id, "", "money", lb.p ? lb.p : "", cat, meta.p ? meta.p : "{}", "")) made++;
        }
        rs_free(&rs);
    } else if (!failed) failed = 1;

    xz_buf_free(&meta);
    xz_buf_free(&lb);
    xz_buf_free(&tmp);
    if (failed) {
        S.exec(db, "ROLLBACK", NULL, NULL, NULL);
        *created_out = 0;
        return -1;
    }
    if (S.exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        S.exec(db, "ROLLBACK", NULL, NULL, NULL);
        *created_out = 0;
        return -1;
    }
    *created_out = made;
    return 0;
}

static char* scene_error_json(const char* msg) {
    XzBuf b;
    xz_buf_init(&b);
    xz_buf_puts(&b, "{\"ok\": false, \"error\": ");
    json_quote_py(&b, msg ? msg : "unknown");
    xz_buf_putc(&b, '}');
    return xz_buf_take(&b);
}

char* XzAutoSceneRunJson(const char* case_id, const char* db_path) {
    if (!case_id || !case_id[0]) return scene_error_json("missing case_id");
    int use_global = (!db_path || !db_path[0]);
    if (!use_global && !xz_file_exists(db_path)) {
        XzBuf b;
        xz_buf_init(&b);
        xz_buf_printf(&b, "db not found: %s", db_path);
        char* js = scene_error_json(b.p ? b.p : "");
        xz_buf_free(&b);
        return js;
    }
    if (use_global && !g_db) {
        const char* base = XizhaoGetBaseDir();
        XzBuf b;
        xz_buf_init(&b);
        xz_buf_printf(&b, "db not found: %s/data/xizhao.db", base ? base : "");
        char* js = scene_error_json(b.p ? b.p : "");
        xz_buf_free(&b);
        return js;
    }
    if (S.open_v2 == NULL) SqlInit();
    int created = 0;
    int rc = -1;
    if (use_global) {
        DbLock();
        rc = scene_run_conn(g_db, case_id, &created);
        DbUnlock();
    } else {
        sqlite3* db = NULL;
        if (S.open_v2 && S.open_v2(db_path, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK) {
            S.exec(db, "PRAGMA busy_timeout=20000", NULL, NULL, NULL);
            rc = scene_run_conn(db, case_id, &created);
            S.close(db);
        }
    }
    if (rc != 0) return scene_error_json("scene_annotations 写入失败");
    XzBuf b;
    xz_buf_init(&b);
    xz_buf_printf(&b, "{\"ok\": true, \"created\": %d, \"case_id\": ", created);
    json_quote_py(&b, case_id);
    xz_buf_putc(&b, '}');
    return xz_buf_take(&b);
}
