#define _CRT_SECURE_NO_WARNINGS
#include "kg.h"
#include "db.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>

/* ===================== 通用小工具 ===================== */
static const char* KTxt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static void KClip(const char* src, char* dst, int cap) {
    int n;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = 0; return; }
    n = (int)strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}

static void KNow(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_s(&tmv, &t);
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &tmv);
}

static void KAddDays(int days, char* out, int cap) {
    time_t t = time(NULL) + (time_t)days * 86400;
    struct tm tmv;
    localtime_s(&tmv, &t);
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &tmv);
}

static int KDefaultTtlDays(void) {
    const char* e = getenv("KG_FACT_TTL_DAYS");
    int d = e ? atoi(e) : 0;
    if (d > 0) return d;
    return 90;
}

static void KNodeId(const char* cid, const char* type, const char* ref, char* out, int cap) {
    char canon[1500];
    char h[65];
    _snprintf(canon, sizeof(canon), "n|%s|%s|%s", cid ? cid : "", type ? type : "", ref ? ref : "");
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    _snprintf(out, cap, "kn_%.32s", h);
}

static void KEdgeId(const char* cid, const char* type, const char* src, const char* dst, const char* extra, char* out, int cap) {
    char canon[2200];
    char h[65];
    _snprintf(canon, sizeof(canon), "e|%s|%s|%s|%s|%s", cid ? cid : "", type ? type : "",
              src ? src : "", dst ? dst : "", extra ? extra : "");
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    _snprintf(out, cap, "ke_%.32s", h);
}

/* 将 JSON 字符串列写入输出对象：可解析则作为对象，否则作为字符串 */
static void KAddJsonField(cJSON* o, const char* key, const char* raw) {
    cJSON* p = NULL;
    if (raw && raw[0]) p = cJSON_Parse(raw);
    if (p) cJSON_AddItemToObject(o, key, p);
    else cJSON_AddStringToObject(o, key, raw ? raw : "");
}

/* ===================== 建表 ===================== */

void KgEnsureTables(void) {
    if (!g_db) return;
    DbLock();
    DbRun("CREATE TABLE IF NOT EXISTS kg_nodes("
          "id TEXT PRIMARY KEY, case_id TEXT, type TEXT, label TEXT, subtitle TEXT, "
          "ref_id TEXT, metadata TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_nodes_case ON kg_nodes(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_nodes_type ON kg_nodes(type)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_nodes_ref ON kg_nodes(ref_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS kg_edges("
          "id TEXT PRIMARY KEY, case_id TEXT, src TEXT, dst TEXT, type TEXT, label TEXT, "
          "confidence REAL, source TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_edges_case ON kg_edges(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_edges_src ON kg_edges(src)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_edges_dst ON kg_edges(dst)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_edges_type ON kg_edges(type)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS kg_facts("
          "id TEXT PRIMARY KEY, case_id TEXT, subject TEXT, predicate TEXT, object TEXT, "
          "confidence REAL, source TEXT, valid_from TEXT, valid_until TEXT, verified_at TEXT, "
          "status TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_facts_case ON kg_facts(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_facts_sp ON kg_facts(case_id,subject,predicate)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_facts_status ON kg_facts(status)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS kg_conflicts("
          "id TEXT PRIMARY KEY, case_id TEXT, subject TEXT, predicate TEXT, old_object TEXT, "
          "new_object TEXT, old_fact_id TEXT, new_fact_id TEXT, status TEXT, created_at TEXT, resolved_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_conflicts_case ON kg_conflicts(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_kg_conflicts_status ON kg_conflicts(status)", NULL, 0);
    DbUnlock();
}

/* ===================== 图谱抽取与重建 ===================== */

typedef struct {
    int n;
    char id[96];
    char code[200];
    char node[96];
    char extra[400]; /* person: name / evidence: description */
} KgRef;

static void KInsNode(sqlite3_stmt* st, const char* cid, const char* now,
                     const char* type, const char* label, const char* subtitle,
                     const char* ref, const char* meta, const char* created, const char* updated,
                     char* out_id, int out_cap, int* cnt) {
    char id[96];
    char nowbuf[32];
    if (!now || !now[0]) { KNow(nowbuf, sizeof(nowbuf)); now = nowbuf; }
    KNodeId(cid, type, ref ? ref : "", id, sizeof(id));
    if (out_id && out_cap > 0) _snprintf(out_id, out_cap, "%s", id);
    S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, cid ? cid : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 3, type ? type : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 4, (label && label[0]) ? label : (type ? type : ""), -1, SQLITE_TRANSIENT);
    S.bind_text(st, 5, subtitle ? subtitle : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 6, ref ? ref : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 7, (meta && meta[0]) ? meta : "{}", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 8, (created && created[0]) ? created : now, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 9, (updated && updated[0]) ? updated : now, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_DONE && cnt) (*cnt)++;
    sqlite3_reset(st);
}

static void KInsEdge(sqlite3_stmt* st, const char* cid, const char* now,
                     const char* src, const char* dst, const char* type, const char* label,
                     double conf, const char* source, const char* created, int* cnt) {
    char id[96];
    char nowbuf[32];
    if (!src || !src[0] || !dst || !dst[0]) return;
    if (!now || !now[0]) { KNow(nowbuf, sizeof(nowbuf)); now = nowbuf; }
    KEdgeId(cid, type, src, dst, source, id, sizeof(id));
    S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, cid ? cid : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 3, src, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 4, dst, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 5, type ? type : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 6, label ? label : "", -1, SQLITE_TRANSIENT);
    {
        /* SqlApi 无 bind_double：以文本绑定到 REAL 列，SQLite 按列亲和性转为数值 */
        char cf[32];
        _snprintf(cf, sizeof(cf), "%.3f", conf);
        S.bind_text(st, 7, cf, -1, SQLITE_TRANSIENT);
    }
    S.bind_text(st, 8, source ? source : "derived", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 9, (created && created[0]) ? created : now, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_DONE && cnt) (*cnt)++;
    sqlite3_reset(st);
}

static char* KMeta(const char* k1, const char* v1, const char* k2, const char* v2,
                   const char* k3, const char* v3, const char* k4, const char* v4,
                   const char* k5, const char* v5) {
    cJSON* o = cJSON_CreateObject();
    char* js;
    if (!o) return NULL;
    if (k1 && v1) cJSON_AddStringToObject(o, k1, v1);
    if (k2 && v2) cJSON_AddStringToObject(o, k2, v2);
    if (k3 && v3) cJSON_AddStringToObject(o, k3, v3);
    if (k4 && v4) cJSON_AddStringToObject(o, k4, v4);
    if (k5 && v5) cJSON_AddStringToObject(o, k5, v5);
    js = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return js;
}

static void KAddNodeMeta(sqlite3_stmt* st, const char* cid, const char* now,
                         const char* type, const char* label, const char* subtitle,
                         const char* ref, char* meta_owned,
                         const char* created, const char* updated,
                         char* out_id, int out_cap, int* cnt) {
    KInsNode(st, cid, now, type, label, subtitle, ref, meta_owned ? meta_owned : "{}", created, updated, out_id, out_cap, cnt);
    if (meta_owned) free(meta_owned);
}

/* 在文本中查找人员姓名（用于待办责任人匹配）；返回人员索引，无匹配返回 -1 */
static int KFindPersonByName(KgRef* persons, int np, const char* text) {
    int best = -1;
    size_t bestLen = 0;
    if (!text || !text[0]) return -1;
    for (int i = 0; i < np; i++) {
        const char* nm = persons[i].extra;
        size_t l;
        if (!nm || !nm[0]) continue;
        l = strlen(nm);
        if (l < 2) continue;
        if (strstr(text, nm) && l > bestLen) { best = i; bestLen = l; }
    }
    return best;
}

static int KFindPersonById(KgRef* persons, int np, const char* id) {
    if (!id || !id[0]) return -1;
    for (int i = 0; i < np; i++)
        if (strcmp(persons[i].id, id) == 0) return i;
    return -1;
}

static void KExtractLocked(const char* cid, const char* now, int* out_nodes, int* out_edges) {
    sqlite3_stmt* stn = NULL;
    sqlite3_stmt* ste = NULL;
    sqlite3_stmt* st = NULL;
    int cntN = 0, cntE = 0;
    char case_node[96] = "";
    KgRef* persons = NULL;
    KgRef* evs = NULL;
    int np = 0, ne = 0;

    if (S.prepare_v2(g_db,
            "INSERT OR REPLACE INTO kg_nodes(id,case_id,type,label,subtitle,ref_id,metadata,created_at,updated_at) "
            "VALUES(?,?,?,?,?,?,?,?,?)", -1, &stn, NULL) != SQLITE_OK) return;
    if (S.prepare_v2(g_db,
            "INSERT OR REPLACE INTO kg_edges(id,case_id,src,dst,type,label,confidence,source,created_at) "
            "VALUES(?,?,?,?,?,?,?,?,?)", -1, &ste, NULL) != SQLITE_OK) { S.finalize(stn); return; }

    persons = (KgRef*)calloc(200, sizeof(KgRef));
    evs = (KgRef*)calloc(500, sizeof(KgRef));
    if (!persons) persons = NULL;
    if (!evs) evs = NULL;

    /* ---- 1. 案件节点 ---- */
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(case_no,''),COALESCE(title,''),COALESCE(type,''),COALESCE(status,''),"
            "COALESCE(severity,''),COALESCE(owner,''),COALESCE(summary,''),COALESCE(created_at,'') FROM cases WHERE id=? LIMIT 1",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const char* case_no = KTxt(st, 0);
            const char* title = KTxt(st, 1);
            const char* ctype = KTxt(st, 2);
            const char* status = KTxt(st, 3);
            const char* sev = KTxt(st, 4);
            const char* owner = KTxt(st, 5);
            const char* sum = KTxt(st, 6);
            const char* cat = KTxt(st, 7);
            char sub[300], m[2048] = "";
            char* mj = KMeta("case_no", case_no, "type", ctype, "status", status, "severity", sev, "owner", owner);
            if (mj) {
                /* 附加摘要进 metadata */
                cJSON* mo = cJSON_Parse(mj);
                if (mo) {
                    cJSON_AddStringToObject(mo, "summary", sum);
                    free(mj);
                    mj = cJSON_PrintUnformatted(mo);
                    cJSON_Delete(mo);
                }
            }
            if (mj) { _snprintf(m, sizeof(m), "%s", mj); free(mj); }
            _snprintf(sub, sizeof(sub), "%s · %s · %s", case_no[0] ? case_no : "无案号", status, ctype);
            KInsNode(stn, cid, now, "case", title[0] ? title : case_no, sub, cid, m, cat, now, case_node, sizeof(case_node), &cntN);
        }
        S.finalize(st);
    }
    if (!case_node[0]) KNodeId(cid, "case", cid, case_node, sizeof(case_node));

    /* ---- 2. 人员 ---- */
    if (persons && S.prepare_v2(g_db,
            "SELECT COALESCE(cp.person_id,''),COALESCE(p.name,''),COALESCE(cp.role,''),COALESCE(p.tags,'') "
            "FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT 200",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && np < 200) {
            const char* pid = KTxt(st, 0);
            const char* name = KTxt(st, 1);
            const char* role = KTxt(st, 2);
            const char* tags = KTxt(st, 3);
            char sub[300];
            char* mj;
            if (!pid[0]) continue;
            _snprintf(persons[np].id, sizeof(persons[np].id), "%s", pid);
            KClip(name, persons[np].extra, (int)sizeof(persons[np].extra));
            _snprintf(sub, sizeof(sub), "%s%s%s", role[0] ? role : "涉案人员", tags[0] ? " · " : "", tags);
            mj = KMeta("role", role, "tags", tags, NULL, NULL, NULL, NULL, NULL, NULL);
            KInsNode(stn, cid, now, "person", name[0] ? name : pid, sub, pid, mj ? mj : "{}", now, now, persons[np].node, sizeof(persons[np].node), &cntN);
            if (mj) free(mj);
            if (case_node[0]) {
                char eid[96];
                KEdgeId(cid, "contains", case_node, persons[np].node, "case_persons", eid, sizeof(eid));
                KInsEdge(ste, cid, now, case_node, persons[np].node, "contains", "包含人员", 1.0, "case_persons", now, &cntE);
                KEdgeId(cid, "involves", persons[np].node, case_node, "case_persons", eid, sizeof(eid));
                KInsEdge(ste, cid, now, persons[np].node, case_node, "involves", "涉案", 0.95, "case_persons", now, &cntE);
            }
            np++;
        }
        S.finalize(st);
    }

    /* ---- 3. 证据 + 保管链 ---- */
    if (evs && S.prepare_v2(g_db,
            "SELECT id,COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),COALESCE(source,''),"
            "COALESCE(hash,''),COALESCE(description,''),COALESCE(collected_at,'') FROM evidence WHERE case_id=? LIMIT 500",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && ne < 500) {
            const char* id = KTxt(st, 0);
            const char* code = KTxt(st, 1);
            const char* etype = KTxt(st, 2);
            const char* status = KTxt(st, 3);
            const char* source = KTxt(st, 4);
            const char* hash = KTxt(st, 5);
            const char* desc = KTxt(st, 6);
            const char* collected = KTxt(st, 7);
            char sub[400];
            char* mj;
            if (!id[0]) continue;
            _snprintf(evs[ne].id, sizeof(evs[ne].id), "%s", id);
            _snprintf(evs[ne].code, sizeof(evs[ne].code), "%s", code);
            KClip(desc, evs[ne].extra, (int)sizeof(evs[ne].extra));
            _snprintf(sub, sizeof(sub), "%s · %s%s%s", etype, status, source[0] ? " · 来源:" : "", source);
            mj = KMeta("code", code, "type", etype, "status", status, "hash", hash, "collected_at", collected);
            if (mj) {
                cJSON* mo = cJSON_Parse(mj);
                if (mo) {
                    cJSON_AddStringToObject(mo, "description", desc);
                    free(mj);
                    mj = cJSON_PrintUnformatted(mo);
                    cJSON_Delete(mo);
                }
            }
            KInsNode(stn, cid, now, "evidence", code[0] ? code : (desc[0] ? desc : id), sub, id,
                     mj ? mj : "{}", collected, now, evs[ne].node, sizeof(evs[ne].node), &cntN);
            if (mj) free(mj);
            if (case_node[0]) {
                KInsEdge(ste, cid, now, case_node, evs[ne].node, "contains", "包含证据", 1.0, "evidence", now, &cntE);
            }
            /* 保管链流转节点与边 */
            {
                sqlite3_stmt* sc = NULL;
                if (S.prepare_v2(g_db,
                        "SELECT id,COALESCE(action,''),COALESCE(from_party,''),COALESCE(to_party,''),"
                        "COALESCE(at,''),COALESCE(hash,'') FROM evidence_custody WHERE evidence_id=? ORDER BY rowid LIMIT 200",
                        -1, &sc, NULL) == SQLITE_OK) {
                    S.bind_text(sc, 1, id, -1, SQLITE_TRANSIENT);
                    while (S.step(sc) == SQLITE_ROW) {
                        const char* cidc = KTxt(sc, 0);
                        const char* act = KTxt(sc, 1);
                        const char* fromp = KTxt(sc, 2);
                        const char* top = KTxt(sc, 3);
                        const char* at = KTxt(sc, 4);
                        const char* chash = KTxt(sc, 5);
                        char cnode[96], sub[400], refbuf[200];
                        char* cmj;
                        if (!cidc[0]) continue;
                        _snprintf(refbuf, sizeof(refbuf), "custody:%s", cidc);
                        _snprintf(sub, sizeof(sub), "%s → %s · %s", fromp[0] ? fromp : "无", top[0] ? top : "无", at);
                        cmj = KMeta("action", act, "from", fromp, "to", top, "at", at, "hash", chash);
                        KInsNode(stn, cid, now, "custody", act[0] ? act : "流转", sub, refbuf,
                                 cmj ? cmj : "{}", at, now, cnode, sizeof(cnode), &cntN);
                        if (cmj) free(cmj);
                        KInsEdge(ste, cid, now, evs[ne].node, cnode, "custody", "保管链流转", 1.0, "evidence_custody", at, &cntE);
                    }
                    S.finalize(sc);
                }
            }
            ne++;
        }
        S.finalize(st);
    }

    /* ---- 4. 文书 ---- */
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(title,''),COALESCE(type,''),COALESCE(status,''),COALESCE(created_at,'') "
            "FROM documents WHERE case_id=? ORDER BY created_at LIMIT 300", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = KTxt(st, 0);
            const char* title = KTxt(st, 1);
            const char* dtype = KTxt(st, 2);
            const char* status = KTxt(st, 3);
            const char* cat = KTxt(st, 4);
            char sub[300], nid[96];
            char* mj;
            if (!id[0]) continue;
            _snprintf(sub, sizeof(sub), "%s · %s", dtype, status);
            mj = KMeta("type", dtype, "status", status, NULL, NULL, NULL, NULL, NULL, NULL);
            KInsNode(stn, cid, now, "document", title[0] ? title : dtype, sub, id, mj ? mj : "{}", cat, now, nid, sizeof(nid), &cntN);
            if (mj) free(mj);
            KInsEdge(ste, cid, now, case_node, nid, "contains", "包含文书", 1.0, "documents", cat, &cntE);
        }
        S.finalize(st);
    }

    /* ---- 5. 期限 + 措施 ---- */
    {
        /* 先建立措施节点，记录 measure_id -> node 供期限连接 */
        int nm = 0;
        char m_ids[200][96];
        char m_nodes[200][96];
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(type,''),COALESCE(status,''),COALESCE(start_at,''),COALESCE(person_id,''),COALESCE(legal_basis,'') "
                "FROM measures WHERE case_id=? LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nm < 200) {
                const char* id = KTxt(st, 0);
                const char* mtype = KTxt(st, 1);
                const char* status = KTxt(st, 2);
                const char* start = KTxt(st, 3);
                const char* pid = KTxt(st, 4);
                const char* basis = KTxt(st, 5);
                char sub[400], nid[96];
                char* mj;
                if (!id[0]) continue;
                _snprintf(sub, sizeof(sub), "%s · %s · 起:%s", status, basis, start);
                mj = KMeta("type", mtype, "status", status, "start_at", start, "legal_basis", basis, "person_id", pid);
                KInsNode(stn, cid, now, "measure", mtype[0] ? mtype : "强制措施", sub, id, mj ? mj : "{}", start, now, nid, sizeof(nid), &cntN);
                if (mj) free(mj);
                if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含措施", 1.0, "measures", start, &cntE);
                {
                    int pi = KFindPersonById(persons, np, pid);
                    if (pi >= 0) KInsEdge(ste, cid, now, persons[pi].node, nid, "subject_to", "适用措施", 0.9, "measures.person_id", start, &cntE);
                }
                _snprintf(m_ids[nm], sizeof(m_ids[nm]), "%s", id);
                _snprintf(m_nodes[nm], sizeof(m_nodes[nm]), "%s", nid);
                nm++;
            }
            S.finalize(st);
        }
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(node_type,''),COALESCE(due_at,''),COALESCE(status,''),COALESCE(measure_id,''),COALESCE(legal_basis,'') "
                "FROM deadlines WHERE case_id=? ORDER BY due_at LIMIT 300", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* id = KTxt(st, 0);
                const char* ntype = KTxt(st, 1);
                const char* due = KTxt(st, 2);
                const char* status = KTxt(st, 3);
                const char* mid = KTxt(st, 4);
                const char* basis = KTxt(st, 5);
                char sub[400], nid[96];
                char* mj;
                if (!id[0]) continue;
                _snprintf(sub, sizeof(sub), "到期:%s · %s%s%s", due, status, basis[0] ? " · " : "", basis);
                mj = KMeta("node_type", ntype, "due_at", due, "status", status, "measure_id", mid, "legal_basis", basis);
                KInsNode(stn, cid, now, "deadline", ntype[0] ? ntype : "期限节点", sub, id, mj ? mj : "{}", now, now, nid, sizeof(nid), &cntN);
                if (mj) free(mj);
                if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含期限", 1.0, "deadlines", due, &cntE);
                for (int k = 0; k < nm; k++) {
                    if (strcmp(m_ids[k], mid) == 0) {
                        KInsEdge(ste, cid, now, m_nodes[k], nid, "generates", "产生期限", 0.95, "deadlines.measure_id", due, &cntE);
                        break;
                    }
                }
            }
            S.finalize(st);
        }
    }

    /* ---- 6. 涉案财物 ---- */
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(code,''),COALESCE(name,''),COALESCE(category,''),COALESCE(status,''),"
            "COALESCE(CAST(value AS TEXT),''),COALESCE(created_at,'') FROM properties WHERE case_id=? LIMIT 300",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = KTxt(st, 0);
            const char* code = KTxt(st, 1);
            const char* name = KTxt(st, 2);
            const char* cate = KTxt(st, 3);
            const char* status = KTxt(st, 4);
            const char* val = KTxt(st, 5);
            const char* cat = KTxt(st, 6);
            char sub[400], nid[96];
            char* mj;
            if (!id[0]) continue;
            _snprintf(sub, sizeof(sub), "%s · %s · 价值:%s", code, status, val);
            mj = KMeta("code", code, "category", cate, "status", status, "value", val, "name", name);
            KInsNode(stn, cid, now, "property", name[0] ? name : code, sub, id, mj ? mj : "{}", cat, now, nid, sizeof(nid), &cntN);
            if (mj) free(mj);
            KInsEdge(ste, cid, now, case_node, nid, "contains", "包含财物", 1.0, "properties", cat, &cntE);
        }
        S.finalize(st);
    }

    /* ---- 7. 会议 + 纪要/待办 + 转写段 ---- */
    {
        int nmt = 0;
        char mt_ids[200][96];
        char mt_nodes[200][96];
        char mt_titles[200][200];
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(title,''),COALESCE(kind,''),COALESCE(status,''),COALESCE(created_at,'') "
                "FROM meetings WHERE case_id=? ORDER BY created_at LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nmt < 200) {
                const char* mid = KTxt(st, 0);
                const char* title = KTxt(st, 1);
                const char* kind = KTxt(st, 2);
                const char* status = KTxt(st, 3);
                const char* cat = KTxt(st, 4);
                char sub[300], nid[96];
                char* mj;
                if (!mid[0]) continue;
                _snprintf(sub, sizeof(sub), "%s · %s · %s", kind, status, cat);
                mj = KMeta("kind", kind, "status", status, "created_at", cat, NULL, NULL, NULL, NULL);
                KInsNode(stn, cid, now, "meeting", title[0] ? title : mid, sub, mid, mj ? mj : "{}", cat, now, nid, sizeof(nid), &cntN);
                if (mj) free(mj);
                if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含会议", 1.0, "meetings", cat, &cntE);
                _snprintf(mt_ids[nmt], sizeof(mt_ids[nmt]), "%s", mid);
                _snprintf(mt_nodes[nmt], sizeof(mt_nodes[nmt]), "%s", nid);
                KClip(title, mt_titles[nmt], (int)sizeof(mt_titles[nmt]));

                /* 该会议的纪要与待办 */
                {
                    sqlite3_stmt* sm = NULL;
                    if (S.prepare_v2(g_db,
                            "SELECT id,COALESCE(overview,''),COALESCE(topics,''),COALESCE(decisions,''),"
                            "COALESCE(actions,''),COALESCE(created_at,'') FROM minutes WHERE meeting_id=? ORDER BY created_at DESC LIMIT 5",
                            -1, &sm, NULL) == SQLITE_OK) {
                        S.bind_text(sm, 1, mid, -1, SQLITE_TRANSIENT);
                        while (S.step(sm) == SQLITE_ROW) {
                            const char* moid = KTxt(sm, 0);
                            const char* ov = KTxt(sm, 1);
                            const char* topics = KTxt(sm, 2);
                            const char* dec = KTxt(sm, 3);
                            const char* acts = KTxt(sm, 4);
                            const char* mcat = KTxt(sm, 5);
                            char msub[400], mnid[96], mref[300];
                            char* mmj;
                            if (!moid[0]) continue;
                            _snprintf(mref, sizeof(mref), "minutes:%s", moid);
                            KClip(ov, msub, (int)sizeof(msub));
                            mmj = KMeta("meeting_id", mid, "overview", msub[0] ? msub : "", "topics", topics, "decisions", dec, "created_at", mcat);
                            KInsNode(stn, cid, now, "minutes", "会议纪要", msub[0] ? msub : (title[0] ? title : moid), mref,
                                     mmj ? mmj : "{}", mcat, now, mnid, sizeof(mnid), &cntN);
                            if (mmj) free(mmj);
                            KInsEdge(ste, cid, now, nid, mnid, "generates", "生成纪要", 1.0, "minutes", mcat, &cntE);

                            /* 解析待办 actions：JSON 数组 或 文本行 */
                            {
                                int todo_idx = 0;
                                cJSON* aj = (acts[0] == '[' || acts[0] == '{') ? cJSON_Parse(acts) : NULL;
                                if (aj && cJSON_IsArray(aj)) {
                                    cJSON* it = NULL;
                                    cJSON_ArrayForEach(it, aj) {
                                        char text[400] = "", owner[200] = "", due[80] = "";
                                        if (cJSON_IsString(it)) {
                                            KClip(it->valuestring ? it->valuestring : "", text, (int)sizeof(text));
                                        } else if (cJSON_IsObject(it)) {
                                            cJSON* v;
                                            v = cJSON_GetObjectItemCaseSensitive(it, "text");
                                            if (!v) v = cJSON_GetObjectItemCaseSensitive(it, "content");
                                            if (!v) v = cJSON_GetObjectItemCaseSensitive(it, "title");
                                            if (!v) v = cJSON_GetObjectItemCaseSensitive(it, "task");
                                            if (v && cJSON_IsString(v) && v->valuestring) KClip(v->valuestring, text, (int)sizeof(text));
                                            v = cJSON_GetObjectItemCaseSensitive(it, "owner");
                                            if (!v) v = cJSON_GetObjectItemCaseSensitive(it, "assignee");
                                            if (!v) v = cJSON_GetObjectItemCaseSensitive(it, "person");
                                            if (!v) v = cJSON_GetObjectItemCaseSensitive(it, "who");
                                            if (v && cJSON_IsString(v) && v->valuestring) KClip(v->valuestring, owner, (int)sizeof(owner));
                                            v = cJSON_GetObjectItemCaseSensitive(it, "due");
                                            if (!v) v = cJSON_GetObjectItemCaseSensitive(it, "deadline");
                                            if (v && cJSON_IsString(v) && v->valuestring) KClip(v->valuestring, due, (int)sizeof(due));
                                        }
                                        if (!text[0]) continue;
                                        {
                                            char tref[320], tsub[300], tnid[96];
                                            char* tmj;
                                            int pi = -1;
                                            _snprintf(tref, sizeof(tref), "todo:%s:%d", moid, todo_idx);
                                            _snprintf(tsub, sizeof(tsub), "责任人:%s%s%s · 来源:%s", owner[0] ? owner : "待定", due[0] ? " · 期限:" : "", due, mt_titles[nmt]);
                                            tmj = KMeta("meeting_id", mid, "minutes_id", moid, "owner", owner, "due", due, "text", text);
                                            KInsNode(stn, cid, now, "todo", text, tsub, tref, tmj ? tmj : "{}", mcat, now, tnid, sizeof(tnid), &cntN);
                                            if (tmj) free(tmj);
                                            KInsEdge(ste, cid, now, tnid, nid, "from_meeting", "来源会议", 0.95, "minutes.actions", mcat, &cntE);
                                            if (owner[0]) pi = KFindPersonByName(persons, np, owner);
                                            if (pi < 0) pi = KFindPersonByName(persons, np, text);
                                            if (pi >= 0) KInsEdge(ste, cid, now, tnid, persons[pi].node, "assigned_to", "责任人", 0.85, "minutes.actions.owner", mcat, &cntE);
                                            todo_idx++;
                                        }
                                    }
                                } else if (acts[0] && !aj) {
                                    /* 纯文本：按换行/分号切分 */
                                    char buf[2048];
                                    char* save = NULL;
                                    char* tok;
                                    KClip(acts, buf, (int)sizeof(buf));
                                    tok = strtok_s(buf, "\r\n;；", &save);
                                    while (tok && todo_idx < 50) {
                                        while (*tok == ' ' || *tok == '\t' || *tok == '-') tok++;
                                        if (*tok) {
                                            char tref[320], tnid[96];
                                            char* tmj;
                                            int pi = KFindPersonByName(persons, np, tok);
                                            _snprintf(tref, sizeof(tref), "todo:%s:%d", moid, todo_idx);
                                            tmj = KMeta("meeting_id", mid, "minutes_id", moid, "text", tok, "owner", pi >= 0 ? persons[pi].extra : "", NULL, NULL);
                                            KInsNode(stn, cid, now, "todo", tok, "来源会议纪要文本", tref, tmj ? tmj : "{}", mcat, now, tnid, sizeof(tnid), &cntN);
                                            if (tmj) free(tmj);
                                            KInsEdge(ste, cid, now, tnid, nid, "from_meeting", "来源会议", 0.9, "minutes.actions", mcat, &cntE);
                                            if (pi >= 0) KInsEdge(ste, cid, now, tnid, persons[pi].node, "assigned_to", "责任人", 0.8, "minutes.actions.owner", mcat, &cntE);
                                            todo_idx++;
                                        }
                                        tok = strtok_s(NULL, "\r\n;；", &save);
                                    }
                                }
                                if (aj) cJSON_Delete(aj);
                            }
                        }
                        S.finalize(sm);
                    }
                }
                nmt++;
            }
            S.finalize(st);
        }
        /* 转写段：会议 -含- 转写段（上限 300，避免图过大） */
        if (nmt > 0 && S.prepare_v2(g_db,
                "SELECT u.id,u.meeting_id,COALESCE(u.speaker,0),COALESCE(u.text,''),COALESCE(u.ms,0) "
                "FROM utterances u JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? ORDER BY u.meeting_id,u.rowid LIMIT 300",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* uid = KTxt(st, 0);
                const char* mid = KTxt(st, 1);
                int speaker = S.column_int(st, 2);
                const char* text = KTxt(st, 3);
                const char* ms = KTxt(st, 4);
                char sub[200], nid[96], nref[300];
                char* mj;
                const char* mnode = NULL;
                if (!uid[0]) continue;
                for (int k = 0; k < nmt; k++) {
                    if (strcmp(mt_ids[k], mid) == 0) { mnode = mt_nodes[k]; break; }
                }
                if (!mnode) continue;
                _snprintf(nref, sizeof(nref), "utt:%s", uid);
                _snprintf(sub, sizeof(sub), "说话人%d · %s ms", speaker, ms);
                mj = KMeta("meeting_id", mid, "speaker", sub, "ms", ms, "text", text, NULL, NULL);
                /* speaker 字段用数值更合适，但纯文本元数据足够前端展示 */
                KInsNode(stn, cid, now, "utterance", text[0] ? text : uid, sub, nref, mj ? mj : "{}", now, now, nid, sizeof(nid), &cntN);
                if (mj) free(mj);
                KInsEdge(ste, cid, now, mnode, nid, "contains_utterance", "含转写段", 1.0, "utterances", now, &cntE);
            }
            S.finalize(st);
        }
    }

    /* ---- 8. 现场标注 ---- */
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(kind,''),COALESCE(label,''),COALESCE(evidence_id,''),COALESCE(source,''),"
            "COALESCE(status,''),COALESCE(note,''),COALESCE(observed_at,''),COALESCE(created_at,'') "
            "FROM scene_annotations WHERE case_id=? ORDER BY created_at LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = KTxt(st, 0);
            const char* kind = KTxt(st, 1);
            const char* label = KTxt(st, 2);
            const char* evid = KTxt(st, 3);
            const char* source = KTxt(st, 4);
            const char* status = KTxt(st, 5);
            const char* note = KTxt(st, 6);
            const char* obs = KTxt(st, 7);
            const char* cat = KTxt(st, 8);
            char sub[400], nid[96];
            char* mj;
            if (!id[0]) continue;
            _snprintf(sub, sizeof(sub), "%s · %s%s%s%s%s", kind, status, source[0] ? " · " : "", source,
                      note[0] ? " · " : "", note);
            mj = KMeta("kind", kind, "evidence_id", evid, "source", source, "status", status, "note", note);
            KInsNode(stn, cid, now, "annotation", label[0] ? label : kind, sub, id, mj ? mj : "{}", obs[0] ? obs : cat, now, nid, sizeof(nid), &cntN);
            if (mj) free(mj);
            if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含标注", 1.0, "scene_annotations", cat, &cntE);
            if (evid[0]) {
                for (int k = 0; k < ne; k++) {
                    if (strcmp(evs[k].id, evid) == 0) {
                        KInsEdge(ste, cid, now, nid, evs[k].node, "annotates", "标注证据", 0.9, "scene_annotations.evidence_id", cat, &cntE);
                        break;
                    }
                }
            }
        }
        S.finalize(st);
    }

    /* ---- 9. 现场模型 ---- */
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(name,''),COALESCE(environment,''),COALESCE(weather,''),COALESCE(source,''),"
            "COALESCE(created_at,''),COALESCE(updated_at,'') FROM scene_models WHERE case_id=? ORDER BY created_at LIMIT 200",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = KTxt(st, 0);
            const char* name = KTxt(st, 1);
            const char* env = KTxt(st, 2);
            const char* weather = KTxt(st, 3);
            const char* source = KTxt(st, 4);
            const char* cat = KTxt(st, 5);
            const char* uat = KTxt(st, 6);
            char sub[400], nid[96];
            char* mj;
            if (!id[0]) continue;
            _snprintf(sub, sizeof(sub), "%s · %s · %s", env, weather, source);
            mj = KMeta("environment", env, "weather", weather, "source", source, NULL, NULL, NULL, NULL);
            KInsNode(stn, cid, now, "model", name[0] ? name : "现场模型", sub, id, mj ? mj : "{}", cat, uat, nid, sizeof(nid), &cntN);
            if (mj) free(mj);
            if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含现场模型", 1.0, "scene_models", cat, &cntE);
        }
        S.finalize(st);
    }

    /* ---- 10. 入库文件 ---- */
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(name,''),COALESCE(kind,''),COALESCE(title,''),COALESCE(summary,''),"
            "COALESCE(sha256,''),COALESCE(linked_module,''),COALESCE(linked_id,''),COALESCE(status,''),COALESCE(created_at,'') "
            "FROM ingested_files WHERE case_id=? ORDER BY created_at LIMIT 300", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = KTxt(st, 0);
            const char* name = KTxt(st, 1);
            const char* kind = KTxt(st, 2);
            const char* title = KTxt(st, 3);
            const char* sum = KTxt(st, 4);
            const char* sha = KTxt(st, 5);
            const char* lm = KTxt(st, 6);
            const char* lid = KTxt(st, 7);
            const char* status = KTxt(st, 8);
            const char* cat = KTxt(st, 9);
            char sub[500], nid[96];
            char* mj;
            if (!id[0]) continue;
            _snprintf(sub, sizeof(sub), "%s · %s · %.200s", kind, status, sum);
            mj = KMeta("name", name, "kind", kind, "status", status, "sha256", sha, "linked", lm);
            if (mj) {
                cJSON* mo = cJSON_Parse(mj);
                if (mo) {
                    cJSON_AddStringToObject(mo, "linked_id", lid);
                    cJSON_AddStringToObject(mo, "title", title);
                    free(mj);
                    mj = cJSON_PrintUnformatted(mo);
                    cJSON_Delete(mo);
                }
            }
            KInsNode(stn, cid, now, "file", title[0] ? title : (name[0] ? name : id), sub, id, mj ? mj : "{}", cat, now, nid, sizeof(nid), &cntN);
            if (mj) free(mj);
            if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含入库文件", 1.0, "ingested_files", cat, &cntE);
        }
        S.finalize(st);
    }

    /* ---- 10.5 证物条目（evidence_items，/evidence/item 写入） ---- */
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),COALESCE(created_at,'') "
            "FROM evidence_items WHERE case_id=? ORDER BY created_at LIMIT 300", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = KTxt(st, 0);
            const char* eikind = KTxt(st, 1);
            const char* eilabel = KTxt(st, 2);
            const char* einote = KTxt(st, 3);
            const char* eicat = KTxt(st, 4);
            char sub[400], nid[96];
            char* mj;
            if (!id[0]) continue;
            _snprintf(sub, sizeof(sub), "%s · %.200s", eikind, einote);
            mj = KMeta("kind", eikind, "note", einote, NULL, NULL, NULL, NULL, NULL, NULL);
            KInsNode(stn, cid, now, "evidence_item", eilabel[0] ? eilabel : eikind, sub, id,
                     mj ? mj : "{}", eicat, now, nid, sizeof(nid), &cntN);
            if (mj) free(mj);
            if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含证物条目", 1.0, "evidence_items", eicat, &cntE);
        }
        S.finalize(st);
    }

    /* ---- 11. 资金流水 ---- */
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(account_from,''),COALESCE(account_to,''),COALESCE(CAST(amount AS TEXT),''),"
            "COALESCE(at,''),COALESCE(source,'') FROM finance_transactions WHERE case_id=? LIMIT 300", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = KTxt(st, 0);
            const char* froma = KTxt(st, 1);
            const char* toa = KTxt(st, 2);
            const char* amt = KTxt(st, 3);
            const char* at = KTxt(st, 4);
            const char* source = KTxt(st, 5);
            char label[300], sub[400], nid[96];
            char* mj;
            if (!id[0]) continue;
            _snprintf(label, sizeof(label), "%s → %s ¥%s", froma, toa, amt);
            _snprintf(sub, sizeof(sub), "%s · %s", at, source);
            mj = KMeta("account_from", froma, "account_to", toa, "amount", amt, "at", at, "source", source);
            KInsNode(stn, cid, now, "finance", label, sub, id, mj ? mj : "{}", at, now, nid, sizeof(nid), &cntN);
            if (mj) free(mj);
            if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含资金流水", 1.0, "finance_transactions", at, &cntE);
        }
        S.finalize(st);
    }

    /* ---- 12. 案件事件 + 事件关联证据 ---- */
    if (S.prepare_v2(g_db,
            "SELECT seq,COALESCE(actor,''),COALESCE(kind,''),COALESCE(detail,''),COALESCE(at,''),COALESCE(hash,'') "
            "FROM case_events WHERE case_id=? ORDER BY seq LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* seq = KTxt(st, 0);
            const char* actor = KTxt(st, 1);
            const char* kind = KTxt(st, 2);
            const char* detail = KTxt(st, 3);
            const char* at = KTxt(st, 4);
            const char* hash = KTxt(st, 5);
            char ref[64], sub[400], nid[96];
            char* mj;
            int matched = 0;
            if (!seq[0]) continue;
            _snprintf(ref, sizeof(ref), "event:%s", seq);
            KClip(detail, sub, (int)sizeof(sub));
            mj = KMeta("seq", seq, "actor", actor, "kind", kind, "detail", sub, "hash", hash);
            KInsNode(stn, cid, now, "event", kind[0] ? kind : "案件事件", sub, ref, mj ? mj : "{}", at, now, nid, sizeof(nid), &cntN);
            if (mj) free(mj);
            if (case_node[0]) KInsEdge(ste, cid, now, case_node, nid, "contains", "包含案件事件", 1.0, "case_events", at, &cntE);
            /* 事件-关联-证据：detail 含证据编号/ID，或 kind 涉及证据 */
            for (int k = 0; k < ne; k++) {
                int hit = 0;
                if (evs[k].code[0] && strstr(detail, evs[k].code)) hit = 1;
                if (!hit && evs[k].id[0] && strstr(detail, evs[k].id)) hit = 1;
                if (!hit && evs[k].extra[0] && strlen(evs[k].extra) >= 4 && strstr(detail, evs[k].extra)) hit = 1;
                if (hit) {
                    KInsEdge(ste, cid, now, nid, evs[k].node, "relates_to", "关联证据", 0.9, "case_events.detail", at, &cntE);
                    matched = 1;
                }
            }
            if (!matched && (strstr(kind, "证据") || strstr(kind, "物证") || strstr(kind, "扣押"))) {
                int lim = ne < 30 ? ne : 30;
                for (int k = 0; k < lim; k++)
                    KInsEdge(ste, cid, now, nid, evs[k].node, "relates_to", "关联证据", 0.6, "case_events.kind", at, &cntE);
            }
        }
        S.finalize(st);
    }

    S.finalize(ste);
    S.finalize(stn);
    if (persons) free(persons);
    if (evs) free(evs);
    if (out_nodes) *out_nodes = cntN;
    if (out_edges) *out_edges = cntE;
}

/* 重建后从真实业务表派生治理事实（状态类），通过 KgFactUpsert 触发冲突/续期逻辑。
 * 先在锁内把候选事实读入堆数组，释放锁后再逐条 upsert，避免同连接读写语句交叉。 */
typedef struct {
    char* subject;
    char* object;
    char* source;
} KgDeriveRow;

static void DeriveAdd(KgDeriveRow* rows, int* n, int cap, const char* subj, const char* obj, const char* src) {
    if (*n >= cap || !subj || !subj[0] || !obj || !obj[0]) return;
    rows[*n].subject = _strdup(subj);
    rows[*n].object = _strdup(obj);
    rows[*n].source = _strdup(src);
    (*n)++;
}

static void KgDeriveFacts(const char* cid) {
    sqlite3_stmt* st = NULL;
    KgDeriveRow* rows = (KgDeriveRow*)calloc(1100, sizeof(KgDeriveRow));
    int nr = 0;
    if (!rows) return;

    DbLock();
    if (g_db) {
        if (S.prepare_v2(g_db, "SELECT COALESCE(status,''),COALESCE(type,'') FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) DeriveAdd(rows, &nr, 1100, cid, KTxt(st, 0), "kg.rebuild:cases");
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(code,''),COALESCE(status,'') FROM evidence WHERE case_id=? LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nr < 1100) {
                char subj[300];
                const char* id = KTxt(st, 0);
                const char* code = KTxt(st, 1);
                const char* status = KTxt(st, 2);
                if (!status[0]) continue;
                _snprintf(subj, sizeof(subj), "evidence:%s", code[0] ? code : id);
                DeriveAdd(rows, &nr, 1100, subj, status, "kg.rebuild:evidence");
            }
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(status,'') FROM documents WHERE case_id=? LIMIT 300", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nr < 1100) {
                char subj[300];
                const char* id = KTxt(st, 0);
                const char* title = KTxt(st, 1);
                const char* status = KTxt(st, 2);
                if (!status[0]) continue;
                _snprintf(subj, sizeof(subj), "document:%s", title[0] ? title : id);
                DeriveAdd(rows, &nr, 1100, subj, status, "kg.rebuild:documents");
            }
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(node_type,''),COALESCE(status,'') FROM deadlines WHERE case_id=? LIMIT 300", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nr < 1100) {
                char subj[300];
                const char* id = KTxt(st, 0);
                const char* nt = KTxt(st, 1);
                const char* status = KTxt(st, 2);
                if (!status[0]) continue;
                _snprintf(subj, sizeof(subj), "deadline:%s:%s", nt[0] ? nt : "节点", id);
                DeriveAdd(rows, &nr, 1100, subj, status, "kg.rebuild:deadlines");
            }
            S.finalize(st);
        }
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(p.name,''),COALESCE(cp.role,'') FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id "
                "WHERE cp.case_id=? LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nr < 1100) {
                char subj[300];
                const char* name = KTxt(st, 0);
                const char* role = KTxt(st, 1);
                if (!name[0] || !role[0]) continue;
                _snprintf(subj, sizeof(subj), "person:%s", name);
                DeriveAdd(rows, &nr, 1100, subj, role, "kg.rebuild:case_persons");
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    for (int i = 0; i < nr; i++) {
        const char* pred = "status";
        double conf = 0.9;
        char* js = NULL;
        if (strncmp(rows[i].subject, "person:", 7) == 0) { pred = "role"; conf = 0.85; }
        else if (strcmp(rows[i].subject, cid) == 0) { pred = "case.status"; conf = 0.95; }
        else if (strncmp(rows[i].subject, "deadline:", 9) == 0) conf = 0.88;
        KgFactUpsert(cid, rows[i].subject, pred, rows[i].object, conf, rows[i].source, 0, &js);
        if (js) free(js);
        free(rows[i].subject); free(rows[i].object); free(rows[i].source);
    }
    free(rows);
    }

/* 输出图谱 JSON（需已存在 case；内部自行加锁） */
static char* KgGraphJsonInternal(const char* cid, int rebuilt) {
    cJSON* root = cJSON_CreateObject();
    cJSON* nodes = cJSON_CreateArray();
    cJSON* edges = cJSON_CreateArray();
    cJSON* stats = cJSON_CreateObject();
    cJSON* ntypes = cJSON_CreateObject();
    cJSON* etypes = cJSON_CreateObject();
    int ncount = 0, ecount = 0;
    sqlite3_stmt* st = NULL;
    char* out = NULL;

    if (!root || !nodes || !edges || !stats || !ntypes || !etypes) {
        if (root) cJSON_Delete(root);
        if (nodes) cJSON_Delete(nodes);
        if (edges) cJSON_Delete(edges);
        if (stats) cJSON_Delete(stats);
        if (ntypes) cJSON_Delete(ntypes);
        if (etypes) cJSON_Delete(etypes);
        return _strdup("{\"ok\":0,\"message\":\"内存不足\"}");
    }

    DbLock();
    KgEnsureTables();
    if (g_db && S.prepare_v2(g_db,
            "SELECT id,type,COALESCE(label,''),COALESCE(subtitle,''),COALESCE(ref_id,''),COALESCE(metadata,'{}'),"
            "COALESCE(created_at,''),COALESCE(updated_at,'') FROM kg_nodes WHERE case_id=? ORDER BY type,label LIMIT 5000",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* type = KTxt(st, 1);
            cJSON* tv;
            cJSON_AddStringToObject(o, "id", KTxt(st, 0));
            cJSON_AddStringToObject(o, "type", type);
            cJSON_AddStringToObject(o, "label", KTxt(st, 2));
            cJSON_AddStringToObject(o, "subtitle", KTxt(st, 3));
            cJSON_AddStringToObject(o, "ref_id", KTxt(st, 4));
            KAddJsonField(o, "metadata", KTxt(st, 5));
            cJSON_AddStringToObject(o, "created_at", KTxt(st, 6));
            cJSON_AddStringToObject(o, "updated_at", KTxt(st, 7));
            cJSON_AddItemToArray(nodes, o);
            tv = cJSON_GetObjectItemCaseSensitive(ntypes, type);
            if (tv && cJSON_IsNumber(tv)) tv->valuedouble += 1;
            else cJSON_AddNumberToObject(ntypes, type, 1);
            ncount++;
        }
        S.finalize(st);
    }
    if (g_db && S.prepare_v2(g_db,
            "SELECT id,src,dst,type,COALESCE(label,''),COALESCE(confidence,0),COALESCE(source,''),COALESCE(created_at,'') "
            "FROM kg_edges WHERE case_id=? ORDER BY type,src LIMIT 20000", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* type = KTxt(st, 3);
            const char* cf = KTxt(st, 5);
            cJSON* tv;
            cJSON_AddStringToObject(o, "id", KTxt(st, 0));
            cJSON_AddStringToObject(o, "src", KTxt(st, 1));
            cJSON_AddStringToObject(o, "dst", KTxt(st, 2));
            cJSON_AddStringToObject(o, "type", type);
            cJSON_AddStringToObject(o, "label", KTxt(st, 4));
            cJSON_AddNumberToObject(o, "confidence", atof(cf));
            cJSON_AddStringToObject(o, "source", KTxt(st, 6));
            cJSON_AddStringToObject(o, "created_at", KTxt(st, 7));
            cJSON_AddItemToArray(edges, o);
            tv = cJSON_GetObjectItemCaseSensitive(etypes, type);
            if (tv && cJSON_IsNumber(tv)) tv->valuedouble += 1;
            else cJSON_AddNumberToObject(etypes, type, 1);
            ecount++;
        }
        S.finalize(st);
    }
    {
        int conflicts_total = 0, conflicts_pending = 0, active_facts = 0, conflict_facts = 0, expired_facts = 0;
        const char* ps[1] = { cid };
        conflicts_total = DbInt("SELECT COUNT(*) FROM kg_conflicts WHERE case_id=?", ps, 1);
        conflicts_pending = DbInt("SELECT COUNT(*) FROM kg_conflicts WHERE case_id=? AND status='pending'", ps, 1);
        active_facts = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='active'", ps, 1);
        conflict_facts = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='conflict'", ps, 1);
        expired_facts = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='expired'", ps, 1);
        cJSON_AddNumberToObject(stats, "nodes", ncount);
        cJSON_AddNumberToObject(stats, "edges", ecount);
        cJSON_AddItemToObject(stats, "node_types", ntypes);
        cJSON_AddItemToObject(stats, "edge_types", etypes);
        cJSON_AddNumberToObject(stats, "conflicts", conflicts_total);
        cJSON_AddNumberToObject(stats, "pending_conflicts", conflicts_pending);
        cJSON_AddNumberToObject(stats, "active_facts", active_facts);
        cJSON_AddNumberToObject(stats, "conflict_facts", conflict_facts);
        cJSON_AddNumberToObject(stats, "expired_facts", expired_facts);
        cJSON_AddBoolToObject(root, "ok", 1);
        cJSON_AddStringToObject(root, "case_id", cid);
        cJSON_AddBoolToObject(root, "rebuilt", rebuilt ? 1 : 0);
        cJSON_AddNumberToObject(root, "conflicts_count", conflicts_pending);
        cJSON_AddNumberToObject(root, "conflicts_total", conflicts_total);
        cJSON_AddItemToObject(root, "stats", stats);
        cJSON_AddItemToObject(root, "nodes", nodes);
        cJSON_AddItemToObject(root, "edges", edges);
    }
    DbUnlock();
    out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
}

int KgRebuildCase(const char* case_id, char** json_out) {
    char* cid = NULL;
    char now[32];
    int trans = 0;
    int ok = 0;
    if (json_out) *json_out = NULL;
    if (!case_id || !case_id[0]) {
        if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"缺少 case_id\"}");
        return 0;
    }
    KNow(now, sizeof(now));
    DbLock();
    if (!g_db) {
        DbUnlock();
        if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"数据库未就绪\"}");
        return 0;
    }
    KgEnsureTables();
    {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_id }, 1);
        if (r && r[0]) cid = _strdup(r);
        free(r);
        if (!cid) {
            r = DbScalar("SELECT id FROM cases WHERE case_no=? LIMIT 1", (const char*[]){ case_id }, 1);
            if (r && r[0]) cid = _strdup(r);
            free(r);
        }
    }
    if (!cid || !cid[0]) {
        DbUnlock();
        free(cid);
        if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"案件不存在\"}");
        return 0;
    }
    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        free(cid);
        if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"数据库忙，请稍后重试\"}");
        return 0;
    }
    trans = 1;
    {
        int n0 = DbInt("SELECT COUNT(*) FROM kg_nodes WHERE case_id=?", (const char*[]){ cid }, 1);
        int e0 = DbInt("SELECT COUNT(*) FROM kg_edges WHERE case_id=?", (const char*[]){ cid }, 1);
        if (DbRun("DELETE FROM kg_nodes WHERE case_id=?", (const char*[]){ cid }, 1) &&
            DbRun("DELETE FROM kg_edges WHERE case_id=?", (const char*[]){ cid }, 1)) {
            int n1 = 0, e1 = 0;
            KExtractLocked(cid, now, &n1, &e1);
            ok = 1; /* 空案件/无抽取项也视为重建成功（n1==0 可提交） */
        }
        (void)n0; (void)e0;
    }
    if (trans) {
        if (ok) { if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) ok = 0; }
        if (!ok) S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
    }
    DbUnlock();
    if (ok) KgDeriveFacts(cid);
    if (json_out) *json_out = KgGraphJsonInternal(cid, 1);
    free(cid);
    return ok;
}

/* ===================== 查询接口 ===================== */

static char* KCaseExists(const char* cid_in, char** out_id) {
    /* 返回错误 JSON 或 NULL 表示成功（out_id 为真实案件 id） */
    char* r;
    if (!cid_in || !cid_in[0]) return _strdup("{\"ok\":0,\"message\":\"缺少 case_id\"}");
    DbLock();
    KgEnsureTables();
    r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ cid_in }, 1);
    if (!r || !r[0]) {
        free(r);
        r = DbScalar("SELECT id FROM cases WHERE case_no=? LIMIT 1", (const char*[]){ cid_in }, 1);
    }
    DbUnlock();
    if (!r || !r[0]) { free(r); return _strdup("{\"ok\":0,\"message\":\"案件不存在\"}"); }
    *out_id = r;
    return NULL;
}

char* KgGraphJson(const char* case_id) {
    char* cid = NULL;
    char* err = KCaseExists(case_id, &cid);
    int n;
    if (err) return err;
    DbLock();
    n = DbInt("SELECT COUNT(*) FROM kg_nodes WHERE case_id=?", (const char*[]){ cid }, 1);
    DbUnlock();
    if (n == 0) {
        char* js = NULL;
        if (KgRebuildCase(cid, &js) && js) { free(cid); return js; }
        if (js) free(js);
    }
    {
        char* out = KgGraphJsonInternal(cid, 0);
        free(cid);
        return out;
    }
}

static void KEscapeLike(const char* q, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    for (int i = 0; q && q[i] && j < cap - 3; i++) {
        char c = q[i];
        if (c == '%' || c == '_' || c == '\\') out[j++] = '\\';
        out[j++] = c;
    }
    out[j] = 0;
}

char* KgSearchJson(const char* case_id, const char* q) {
    char* cid = NULL;
    char* err;
    char escaped[400], pattern[420];
    cJSON* root;
    cJSON* nodes;
    cJSON* edges;
    cJSON* adjacent;
    char matched[120][96];
    int nm = 0;
    int ncount;
    sqlite3_stmt* st = NULL;

    if (!q || !q[0]) return _strdup("{\"ok\":0,\"message\":\"缺少搜索关键词 q\"}");
    err = KCaseExists(case_id, &cid);
    if (err) return err;

    DbLock();
    ncount = DbInt("SELECT COUNT(*) FROM kg_nodes WHERE case_id=?", (const char*[]){ cid }, 1);
    DbUnlock();
    if (ncount == 0) {
        char* js = NULL;
        KgRebuildCase(cid, &js);
        if (js) free(js);
    }

    root = cJSON_CreateObject();
    nodes = cJSON_CreateArray();
    edges = cJSON_CreateArray();
    adjacent = cJSON_CreateArray();
    KEscapeLike(q, escaped, (int)sizeof(escaped));
    _snprintf(pattern, sizeof(pattern), "%%%s%%", escaped);

    DbLock();
    KgEnsureTables();
    if (g_db && S.prepare_v2(g_db,
            "SELECT id,type,COALESCE(label,''),COALESCE(subtitle,''),COALESCE(ref_id,''),COALESCE(metadata,'{}'),"
            "COALESCE(created_at,''),COALESCE(updated_at,'') FROM kg_nodes "
            "WHERE case_id=? AND (label LIKE ? ESCAPE '\\' OR type LIKE ? ESCAPE '\\') ORDER BY type,label LIMIT 120",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, pattern, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, pattern, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && nm < 120) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", KTxt(st, 0));
            cJSON_AddStringToObject(o, "type", KTxt(st, 1));
            cJSON_AddStringToObject(o, "label", KTxt(st, 2));
            cJSON_AddStringToObject(o, "subtitle", KTxt(st, 3));
            cJSON_AddStringToObject(o, "ref_id", KTxt(st, 4));
            KAddJsonField(o, "metadata", KTxt(st, 5));
            cJSON_AddStringToObject(o, "created_at", KTxt(st, 6));
            cJSON_AddStringToObject(o, "updated_at", KTxt(st, 7));
            cJSON_AddItemToArray(nodes, o);
            _snprintf(matched[nm], sizeof(matched[nm]), "%s", KTxt(st, 0));
            nm++;
        }
        S.finalize(st);
    }
    /* 收集相邻边与相邻节点 */
    if (nm > 0 && g_db && S.prepare_v2(g_db,
            "SELECT id,src,dst,type,COALESCE(label,''),COALESCE(confidence,0),COALESCE(source,''),COALESCE(created_at,'') "
            "FROM kg_edges WHERE case_id=? ORDER BY type LIMIT 20000", -1, &st, NULL) == SQLITE_OK) {
        char neighbor_ids[240][96];
        int nn = 0;
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* src = KTxt(st, 1);
            const char* dst = KTxt(st, 2);
            int hit = 0;
            for (int i = 0; i < nm; i++) {
                if (strcmp(matched[i], src) == 0 || strcmp(matched[i], dst) == 0) { hit = 1; break; }
            }
            if (!hit) continue;
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", KTxt(st, 0));
                cJSON_AddStringToObject(o, "src", src);
                cJSON_AddStringToObject(o, "dst", dst);
                cJSON_AddStringToObject(o, "type", KTxt(st, 3));
                cJSON_AddStringToObject(o, "label", KTxt(st, 4));
                cJSON_AddNumberToObject(o, "confidence", atof(KTxt(st, 5)));
                cJSON_AddStringToObject(o, "source", KTxt(st, 6));
                cJSON_AddStringToObject(o, "created_at", KTxt(st, 7));
                cJSON_AddItemToArray(edges, o);
            }
            for (int side = 0; side < 2; side++) {
                const char* other = side == 0 ? dst : src;
                int is_matched = 0, seen = 0;
                for (int i = 0; i < nm; i++) if (strcmp(matched[i], other) == 0) { is_matched = 1; break; }
                if (is_matched) continue;
                for (int i = 0; i < nn; i++) if (strcmp(neighbor_ids[i], other) == 0) { seen = 1; break; }
                if (!seen && nn < 240) _snprintf(neighbor_ids[nn++], sizeof(neighbor_ids[nn]), "%s", other);
            }
        }
        S.finalize(st);
        /* 相邻节点详情 */
        for (int i = 0; i < nn; i++) {
            sqlite3_stmt* sn = NULL;
            if (S.prepare_v2(g_db,
                    "SELECT id,type,COALESCE(label,''),COALESCE(subtitle,''),COALESCE(ref_id,''),COALESCE(metadata,'{}'),"
                    "COALESCE(created_at,''),COALESCE(updated_at,'') FROM kg_nodes WHERE id=? LIMIT 1", -1, &sn, NULL) == SQLITE_OK) {
                S.bind_text(sn, 1, neighbor_ids[i], -1, SQLITE_TRANSIENT);
                if (S.step(sn) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", KTxt(sn, 0));
                    cJSON_AddStringToObject(o, "type", KTxt(sn, 1));
                    cJSON_AddStringToObject(o, "label", KTxt(sn, 2));
                    cJSON_AddStringToObject(o, "subtitle", KTxt(sn, 3));
                    cJSON_AddStringToObject(o, "ref_id", KTxt(sn, 4));
                    KAddJsonField(o, "metadata", KTxt(sn, 5));
                    cJSON_AddStringToObject(o, "created_at", KTxt(sn, 6));
                    cJSON_AddStringToObject(o, "updated_at", KTxt(sn, 7));
                    cJSON_AddItemToArray(adjacent, o);
                }
                S.finalize(sn);
            }
        }
    }
    DbUnlock();

    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid);
    cJSON_AddStringToObject(root, "q", q);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(nodes));
    cJSON_AddItemToObject(root, "nodes", nodes);
    cJSON_AddItemToObject(root, "edges", edges);
    cJSON_AddItemToObject(root, "adjacent_nodes", adjacent);
    free(cid);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
    }
}

char* KgConflictsJson(const char* case_id) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    int pending = 0, resolved = 0;
    char* cid = NULL;
    DbLock();
    KgEnsureTables();
    if (case_id && case_id[0]) {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ case_id, case_id }, 2);
        if (r && r[0]) cid = _strdup(r);
        free(r);
    }
    if (g_db) {
        const char* sql = (cid && cid[0])
            ? "SELECT id,case_id,subject,predicate,COALESCE(old_object,''),COALESCE(new_object,''),COALESCE(old_fact_id,''),"
              "COALESCE(new_fact_id,''),COALESCE(status,''),COALESCE(created_at,''),COALESCE(resolved_at,'') "
              "FROM kg_conflicts WHERE case_id=? ORDER BY CASE status WHEN 'pending' THEN 0 ELSE 1 END, created_at DESC LIMIT 300"
            : "SELECT id,case_id,subject,predicate,COALESCE(old_object,''),COALESCE(new_object,''),COALESCE(old_fact_id,''),"
              "COALESCE(new_fact_id,''),COALESCE(status,''),COALESCE(created_at,''),COALESCE(resolved_at,'') "
              "FROM kg_conflicts ORDER BY CASE status WHEN 'pending' THEN 0 ELSE 1 END, created_at DESC LIMIT 300";
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            if (cid && cid[0]) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* status = KTxt(st, 8);
                cJSON_AddStringToObject(o, "id", KTxt(st, 0));
                cJSON_AddStringToObject(o, "case_id", KTxt(st, 1));
                cJSON_AddStringToObject(o, "subject", KTxt(st, 2));
                cJSON_AddStringToObject(o, "predicate", KTxt(st, 3));
                cJSON_AddStringToObject(o, "old_object", KTxt(st, 4));
                cJSON_AddStringToObject(o, "new_object", KTxt(st, 5));
                cJSON_AddStringToObject(o, "old_fact_id", KTxt(st, 6));
                cJSON_AddStringToObject(o, "new_fact_id", KTxt(st, 7));
                cJSON_AddStringToObject(o, "status", status);
                cJSON_AddStringToObject(o, "created_at", KTxt(st, 9));
                cJSON_AddStringToObject(o, "resolved_at", KTxt(st, 10));
                cJSON_AddItemToArray(arr, o);
                if (strcmp(status, "pending") == 0) pending++; else resolved++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    if (cid) cJSON_AddStringToObject(root, "case_id", cid);
    else cJSON_AddStringToObject(root, "case_id", case_id ? case_id : "");
    cJSON_AddNumberToObject(root, "pending", pending);
    cJSON_AddNumberToObject(root, "resolved", resolved);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "conflicts", arr);
    free(cid);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
    }
}

char* KgFactsJson(const char* case_id, const char* status) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    char* cid = NULL;
    DbLock();
    KgEnsureTables();
    int case_unknown = 0;
    if (case_id && case_id[0]) {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ case_id, case_id }, 2);
        if (r && r[0]) cid = _strdup(r);
        else case_unknown = 1;
        free(r);
    }
    /* 传入不存在的 case_id 时不得退化为“无过滤”返回全部案件事实 */
    if (!case_unknown && g_db && S.prepare_v2(g_db,
            "SELECT id,case_id,subject,predicate,object,COALESCE(confidence,0),COALESCE(source,''),COALESCE(valid_from,''),"
            "COALESCE(valid_until,''),COALESCE(verified_at,''),COALESCE(status,''),COALESCE(created_at,''),COALESCE(updated_at,'') "
            "FROM kg_facts WHERE (?='' OR case_id=?) AND (?='' OR status=?) ORDER BY CASE status WHEN 'conflict' THEN 0 WHEN 'active' THEN 1 ELSE 2 END, updated_at DESC LIMIT 500",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid ? cid : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, cid ? cid : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, status ? status : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 4, status ? status : "", -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", KTxt(st, 0));
            cJSON_AddStringToObject(o, "case_id", KTxt(st, 1));
            cJSON_AddStringToObject(o, "subject", KTxt(st, 2));
            cJSON_AddStringToObject(o, "predicate", KTxt(st, 3));
            cJSON_AddStringToObject(o, "object", KTxt(st, 4));
            cJSON_AddNumberToObject(o, "confidence", atof(KTxt(st, 5)));
            cJSON_AddStringToObject(o, "source", KTxt(st, 6));
            cJSON_AddStringToObject(o, "valid_from", KTxt(st, 7));
            cJSON_AddStringToObject(o, "valid_until", KTxt(st, 8));
            cJSON_AddStringToObject(o, "verified_at", KTxt(st, 9));
            cJSON_AddStringToObject(o, "status", KTxt(st, 10));
            cJSON_AddStringToObject(o, "created_at", KTxt(st, 11));
            cJSON_AddStringToObject(o, "updated_at", KTxt(st, 12));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", case_unknown ? 0 : 1);
    if (case_unknown) cJSON_AddStringToObject(root, "message", "案件不存在");
    cJSON_AddStringToObject(root, "case_id", cid ? cid : (case_id ? case_id : ""));
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "facts", arr);
    free(cid);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
    }
}

/* ===================== 治理记忆：事实与冲突 ===================== */

int KgFactUpsert(const char* case_id, const char* subject, const char* predicate,
                 const char* object, double confidence, const char* source,
                 int ttl_days, char** json_out) {
    char* cid = NULL;
    char now[32], until[32];
    int ttl;
    cJSON* res = NULL;
    sqlite3_stmt* st = NULL;
    char same_id[96] = "", same_status[32] = "";
    double same_conf = 0;
    char old_id[96] = "", old_obj[600] = "", old_status[32] = "";
    char* out = NULL;

    if (json_out) *json_out = NULL;
    if (!subject || !subject[0] || !predicate || !predicate[0] || !object || !object[0]) {
        if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"subject/predicate/object 不能为空\"}");
        return 0;
    }
    ttl = ttl_days > 0 ? ttl_days : KDefaultTtlDays();
    KNow(now, sizeof(now));
    KAddDays(ttl, until, sizeof(until));

    DbLock();
    if (!g_db) { DbUnlock(); if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"数据库未就绪\"}"); return 0; }
    KgEnsureTables();
    {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_id ? case_id : "" }, 1);
        if (r && r[0]) cid = _strdup(r);
        free(r);
        if (!cid && case_id && case_id[0]) {
            r = DbScalar("SELECT id FROM cases WHERE case_no=? LIMIT 1", (const char*[]){ case_id }, 1);
            if (r && r[0]) cid = _strdup(r);
            free(r);
        }
    }
    if (!cid || !cid[0]) {
        DbUnlock();
        free(cid);
        if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"案件不存在\"}");
        return 0;
    }
    if (S.prepare_v2(g_db,
            "SELECT id,object,status,COALESCE(confidence,0) FROM kg_facts WHERE case_id=? AND subject=? AND predicate=? "
            "AND status IN ('active','conflict') ORDER BY CASE status WHEN 'active' THEN 0 ELSE 1 END, updated_at DESC, rowid DESC LIMIT 20",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, subject, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, predicate, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = KTxt(st, 0);
            const char* obj = KTxt(st, 1);
            const char* status = KTxt(st, 2);
            double cf = atof(KTxt(st, 3));
            if (!old_id[0]) {
                _snprintf(old_id, sizeof(old_id), "%s", id);
                KClip(obj, old_obj, (int)sizeof(old_obj));
                _snprintf(old_status, sizeof(old_status), "%s", status);
            }
            if (!same_id[0] && strcmp(obj, object) == 0) {
                _snprintf(same_id, sizeof(same_id), "%s", id);
                _snprintf(same_status, sizeof(same_status), "%s", status);
                same_conf = cf;
                break;
            }
        }
        S.finalize(st);
    }

    /* 多步写操作统一事务保护 */
    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        free(cid);
        if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"数据库忙，请稍后重试\"}");
        return 0;
    }
    int wok = 1;
    res = cJSON_CreateObject();
    if (same_id[0]) {
        /* 相同 object：刷新 verified_at / confidence，并续期 valid_until */
        double ncf = confidence > same_conf ? confidence : same_conf;
        if (ncf <= 0) ncf = same_conf;
        {
            char cf[32];
            _snprintf(cf, sizeof(cf), "%.3f", ncf);
            wok = DbRun("UPDATE kg_facts SET verified_at=?, valid_until=?, updated_at=?, confidence=? WHERE id=?",
                  (const char*[]){ now, until, now, cf, same_id }, 5);
        }
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddStringToObject(res, "status", same_status[0] ? same_status : "active");
        cJSON_AddStringToObject(res, "result", "refreshed");
        cJSON_AddStringToObject(res, "fact_id", same_id);
        cJSON_AddStringToObject(res, "valid_until", until);
        cJSON_AddNumberToObject(res, "confidence", ncf);
        cJSON_AddBoolToObject(res, "refreshed", 1);
        cJSON_AddStringToObject(res, "case_id", cid);
    } else if (old_id[0]) {
        /* 已存在不同 object：查重挂起冲突 */
        char dup_cid[96] = "", dup_fid[96] = "";
        sqlite3_stmt* sd = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(new_fact_id,'') FROM kg_conflicts WHERE case_id=? AND subject=? AND predicate=? "
                "AND old_object=? AND new_object=? AND status='pending' ORDER BY created_at DESC, rowid DESC LIMIT 1",
                -1, &sd, NULL) == SQLITE_OK) {
            S.bind_text(sd, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(sd, 2, subject, -1, SQLITE_TRANSIENT);
            S.bind_text(sd, 3, predicate, -1, SQLITE_TRANSIENT);
            S.bind_text(sd, 4, old_obj, -1, SQLITE_TRANSIENT);
            S.bind_text(sd, 5, object, -1, SQLITE_TRANSIENT);
            if (S.step(sd) == SQLITE_ROW) {
                _snprintf(dup_cid, sizeof(dup_cid), "%s", KTxt(sd, 0));
                _snprintf(dup_fid, sizeof(dup_fid), "%s", KTxt(sd, 1));
            }
            S.finalize(sd);
        }
        if (dup_cid[0]) {
            char cf[32];
            _snprintf(cf, sizeof(cf), "%.3f", confidence > 0 ? confidence : 0.7);
            if (dup_fid[0]) {
                wok = DbRun("UPDATE kg_facts SET verified_at=?, valid_until=?, updated_at=?, confidence=? WHERE id=?",
                      (const char*[]){ now, until, now, cf, dup_fid }, 5);
            }
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "status", "conflict");
            cJSON_AddStringToObject(res, "result", "conflict_exists");
            cJSON_AddStringToObject(res, "fact_id", dup_fid);
            cJSON_AddStringToObject(res, "conflict_id", dup_cid);
            cJSON_AddStringToObject(res, "old_fact_id", old_id);
            cJSON_AddStringToObject(res, "old_object", old_obj);
            cJSON_AddBoolToObject(res, "duplicate", 1);
            cJSON_AddStringToObject(res, "case_id", cid);
        } else {
            char new_fid[64], conf_id[64], cf[32];
            NewId("fact", new_fid, sizeof(new_fid));
            NewId("conf", conf_id, sizeof(conf_id));
            _snprintf(cf, sizeof(cf), "%.3f", confidence > 0 ? confidence : 0.7);
            wok = DbRun("INSERT INTO kg_facts(id,case_id,subject,predicate,object,confidence,source,valid_from,valid_until,verified_at,status,created_at,updated_at) "
                  "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                  (const char*[]){ new_fid, cid, subject, predicate, object, cf, source ? source : "kg.fact",
                                   now, until, now, "conflict", now, now }, 13);
            if (wok) wok = DbRun("INSERT INTO kg_conflicts(id,case_id,subject,predicate,old_object,new_object,old_fact_id,new_fact_id,status,created_at,resolved_at) "
                  "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                  (const char*[]){ conf_id, cid, subject, predicate, old_obj, object, old_id, new_fid, "pending", now, "" }, 11);
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "status", "conflict");
            cJSON_AddStringToObject(res, "result", "conflict_created");
            cJSON_AddStringToObject(res, "fact_id", new_fid);
            cJSON_AddStringToObject(res, "conflict_id", conf_id);
            cJSON_AddStringToObject(res, "old_fact_id", old_id);
            cJSON_AddStringToObject(res, "old_object", old_obj);
            cJSON_AddStringToObject(res, "new_object", object);
            cJSON_AddStringToObject(res, "case_id", cid);
        }
    } else {
        char fid[64], cf[32];
        NewId("fact", fid, sizeof(fid));
        _snprintf(cf, sizeof(cf), "%.3f", confidence > 0 ? confidence : 0.8);
        wok = DbRun("INSERT INTO kg_facts(id,case_id,subject,predicate,object,confidence,source,valid_from,valid_until,verified_at,status,created_at,updated_at) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
              (const char*[]){ fid, cid, subject, predicate, object, cf, source ? source : "kg.fact",
                               now, until, now, "active", now, now }, 13);
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddStringToObject(res, "status", "active");
        cJSON_AddStringToObject(res, "result", "created");
        cJSON_AddStringToObject(res, "fact_id", fid);
        cJSON_AddStringToObject(res, "valid_until", until);
        cJSON_AddStringToObject(res, "case_id", cid);
    }
    if (!wok || S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        if (res) { cJSON_Delete(res); res = NULL; }
        DbUnlock();
        free(cid);
        if (json_out) *json_out = _strdup("{\"ok\":0,\"message\":\"事实写入失败\"}");
        return 0;
    }
    DbUnlock();
    out = res ? cJSON_PrintUnformatted(res) : NULL;
    if (res) cJSON_Delete(res);
    free(cid);
    if (json_out) *json_out = out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
    return 1;
}

char* KgRevalidateCase(const char* case_id) {
    cJSON* root = cJSON_CreateObject();
    cJSON* expired_list = cJSON_CreateArray();
    char now[32];
    int ttl = KDefaultTtlDays();
    char* cid = NULL;
    int checked = 0, expired_new = 0, active = 0, expired_total = 0, conflict_facts = 0, pending_conflicts = 0;
    sqlite3_stmt* st = NULL;
    char exp_ids[500][96];
    int ne = 0;

    KNow(now, sizeof(now));

    DbLock();
    if (!g_db) { DbUnlock(); cJSON_Delete(expired_list); cJSON_Delete(root); return _strdup("{\"ok\":0,\"message\":\"数据库未就绪\"}"); }
    KgEnsureTables();
    if (case_id && case_id[0]) {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ case_id, case_id }, 2);
        if (r && r[0]) cid = _strdup(r);
        free(r);
        if (!cid) {
            DbUnlock();
            cJSON_Delete(expired_list); cJSON_Delete(root);
            return _strdup("{\"ok\":0,\"message\":\"案件不存在\"}");
        }
    }
    {
        const char* sql_count = cid
            ? "SELECT COUNT(*) FROM kg_facts WHERE case_id=?"
            : "SELECT COUNT(*) FROM kg_facts";
        checked = cid ? DbInt(sql_count, (const char*[]){ cid }, 1) : DbInt(sql_count, NULL, 0);
    }
    {
        /* 过期判定仅依据 fact 自身的 valid_until（不再用默认 90 天覆盖长 TTL） */
        const char* sql =
            "SELECT id,subject,predicate,object,COALESCE(valid_until,''),COALESCE(verified_at,'') FROM kg_facts "
            "WHERE (?='' OR case_id=?) AND status='active' AND ("
            " COALESCE(valid_until,'')='' OR valid_until<?) "
            "ORDER BY updated_at LIMIT 500";
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid ? cid : "", -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, cid ? cid : "", -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, now, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && ne < 500) {
                const char* fid = KTxt(st, 0);
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", fid);
                cJSON_AddStringToObject(o, "subject", KTxt(st, 1));
                cJSON_AddStringToObject(o, "predicate", KTxt(st, 2));
                cJSON_AddStringToObject(o, "object", KTxt(st, 3));
                cJSON_AddStringToObject(o, "valid_until", KTxt(st, 4));
                cJSON_AddStringToObject(o, "verified_at", KTxt(st, 5));
                cJSON_AddItemToArray(expired_list, o);
                _snprintf(exp_ids[ne], sizeof(exp_ids[ne]), "%s", fid);
                ne++;
            }
            S.finalize(st);
        }
    }
    for (int i = 0; i < ne; i++) {
        if (DbRun("UPDATE kg_facts SET status='expired', updated_at=? WHERE id=?", (const char*[]){ now, exp_ids[i] }, 2))
            expired_new++;
    }
    {
        const char* ps[2] = { cid ? cid : "", cid ? cid : "" };
        if (cid) {
            active = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='active'", ps, 1);
            expired_total = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='expired'", ps, 1);
            conflict_facts = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='conflict'", ps, 1);
            pending_conflicts = DbInt("SELECT COUNT(*) FROM kg_conflicts WHERE case_id=? AND status='pending'", ps, 1);
        } else {
            active = DbInt("SELECT COUNT(*) FROM kg_facts WHERE status='active'", NULL, 0);
            expired_total = DbInt("SELECT COUNT(*) FROM kg_facts WHERE status='expired'", NULL, 0);
            conflict_facts = DbInt("SELECT COUNT(*) FROM kg_facts WHERE status='conflict'", NULL, 0);
            pending_conflicts = DbInt("SELECT COUNT(*) FROM kg_conflicts WHERE status='pending'", NULL, 0);
        }
    }
    DbUnlock();

    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid ? cid : "");
    cJSON_AddStringToObject(root, "now", now);
    cJSON_AddNumberToObject(root, "ttl_days", ttl);
    cJSON_AddNumberToObject(root, "checked", checked);
    cJSON_AddNumberToObject(root, "expired_new", expired_new);
    cJSON_AddNumberToObject(root, "expired", expired_new);
    cJSON_AddNumberToObject(root, "active", active);
    cJSON_AddNumberToObject(root, "expired_total", expired_total);
    cJSON_AddNumberToObject(root, "conflict_facts", conflict_facts);
    cJSON_AddNumberToObject(root, "pending_conflicts", pending_conflicts);
    cJSON_AddItemToObject(root, "expired_facts", expired_list);
    free(cid);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
    }
}

char* KgConflictResolveJson(const char* conflict_id, const char* choose) {
    cJSON* root = cJSON_CreateObject();
    char status[32] = "", subject[300] = "", predicate[120] = "", old_obj[600] = "", new_obj[600] = "";
    char case_id[160] = "", old_fid[96] = "", new_fid[96] = "";
    char now[32], until[32];
    int ttl = KDefaultTtlDays();
    int use_new = 0;
    char* out = NULL;

    if (!conflict_id || !conflict_id[0]) return _strdup("{\"ok\":0,\"message\":\"缺少 id\"}");
    if (!choose || !choose[0]) return _strdup("{\"ok\":0,\"message\":\"缺少 choose（old 或 new）\"}");
    if (_stricmp(choose, "new") == 0 || !strcmp(choose, "新") || strcmp(choose, "1") == 0) use_new = 1;
    else if (_stricmp(choose, "old") == 0 || !strcmp(choose, "旧") || strcmp(choose, "0") == 0) use_new = 0;
    else return _strdup("{\"ok\":0,\"message\":\"choose 必须为 old 或 new\"}");

    KNow(now, sizeof(now));
    KAddDays(ttl, until, sizeof(until));

    DbLock();
    if (!g_db) { DbUnlock(); cJSON_Delete(root); return _strdup("{\"ok\":0,\"message\":\"数据库未就绪\"}"); }
    KgEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(status,''),COALESCE(case_id,''),COALESCE(subject,''),COALESCE(predicate,''),"
                "COALESCE(old_object,''),COALESCE(new_object,''),COALESCE(old_fact_id,''),COALESCE(new_fact_id,'') "
                "FROM kg_conflicts WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, conflict_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                _snprintf(status, sizeof(status), "%s", KTxt(st, 0));
                _snprintf(case_id, sizeof(case_id), "%s", KTxt(st, 1));
                _snprintf(subject, sizeof(subject), "%s", KTxt(st, 2));
                _snprintf(predicate, sizeof(predicate), "%s", KTxt(st, 3));
                KClip(KTxt(st, 4), old_obj, (int)sizeof(old_obj));
                KClip(KTxt(st, 5), new_obj, (int)sizeof(new_obj));
                _snprintf(old_fid, sizeof(old_fid), "%s", KTxt(st, 6));
                _snprintf(new_fid, sizeof(new_fid), "%s", KTxt(st, 7));
            }
            S.finalize(st);
        }
    }
    if (!status[0]) {
        DbUnlock(); cJSON_Delete(root);
        return _strdup("{\"ok\":0,\"message\":\"冲突不存在\"}");
    }
    if (strcmp(status, "pending") != 0) {
        DbUnlock(); cJSON_Delete(root);
        {
            char msg[256];
            _snprintf(msg, sizeof(msg), "{\"ok\":0,\"message\":\"冲突已处理\",\"status\":\"%s\"}", status);
            return _strdup(msg);
        }
    }
    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock(); cJSON_Delete(root);
        return _strdup("{\"ok\":0,\"message\":\"数据库忙，请稍后重试\"}");
    }
    int wok = 1;
    if (use_new) {
        if (new_fid[0]) wok = wok && DbRun("UPDATE kg_facts SET status='active', verified_at=?, valid_until=?, updated_at=? WHERE id=?",
                              (const char*[]){ now, until, now, new_fid }, 4);
        if (wok && old_fid[0]) wok = wok && DbRun("UPDATE kg_facts SET status='superseded', updated_at=? WHERE id=?",
                              (const char*[]){ now, old_fid }, 2);
    } else {
        if (old_fid[0]) wok = wok && DbRun("UPDATE kg_facts SET status='active', verified_at=?, valid_until=?, updated_at=? WHERE id=?",
                              (const char*[]){ now, until, now, old_fid }, 4);
        if (wok && new_fid[0]) wok = wok && DbRun("UPDATE kg_facts SET status='superseded', updated_at=? WHERE id=?",
                              (const char*[]){ now, new_fid }, 2);
    }
    if (wok) wok = wok && DbRun("UPDATE kg_conflicts SET status='resolved', resolved_at=? WHERE id=?",
          (const char*[]){ now, conflict_id }, 2);
    if (!wok || S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock(); cJSON_Delete(root);
        return _strdup("{\"ok\":0,\"message\":\"冲突处理写入失败\"}");
    }
    DbUnlock();

    /* 审计记录（在锁外调用，内部自管事务） */
    Audit("kg", "KG_CONFLICT_RESOLVED", "kg_conflict", conflict_id, use_new ? "choose=new" : "choose=old");

    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "id", conflict_id);
    cJSON_AddStringToObject(root, "case_id", case_id);
    cJSON_AddStringToObject(root, "status", "resolved");
    cJSON_AddStringToObject(root, "chosen", use_new ? "new" : "old");
    cJSON_AddStringToObject(root, "subject", subject);
    cJSON_AddStringToObject(root, "predicate", predicate);
    cJSON_AddStringToObject(root, "old_object", old_obj);
    cJSON_AddStringToObject(root, "new_object", new_obj);
    cJSON_AddStringToObject(root, "active_fact_id", use_new ? new_fid : old_fid);
    cJSON_AddStringToObject(root, "superseded_fact_id", use_new ? old_fid : new_fid);
    cJSON_AddStringToObject(root, "resolved_at", now);
    out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
}

/* ===================== 案件上下文治理摘要 ===================== */

char* KgSummaryForContext(const char* case_id, int max_chars) {
    char* buf;
    size_t cap;
    int ncount = 0;
    char* cid = NULL;
    if (max_chars <= 0) max_chars = 1200;
    cap = (size_t)max_chars + 64;
    buf = (char*)malloc(cap);
    if (!buf) return _strdup("");
    buf[0] = 0;
    if (!case_id || !case_id[0] || !g_db) return buf;

    DbLock();
    KgEnsureTables();
    {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_id }, 1);
        if (r && r[0]) cid = _strdup(r);
        free(r);
        /* 与其它 KG 查询一致：也支持传案号 */
        if (!cid) {
            r = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", (const char*[]){ case_id }, 1);
            if (r && r[0]) cid = _strdup(r);
            free(r);
        }
    }
    if (cid) ncount = DbInt("SELECT COUNT(*) FROM kg_nodes WHERE case_id=?", (const char*[]){ cid }, 1);
    DbUnlock();
    if (!cid) return buf;
    if (ncount == 0) {
        char* js = NULL;
        KgRebuildCase(cid, &js);
        if (js) free(js);
    }

    DbLock();
    KgEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        int ecount = 0, active = 0, conflict_facts = 0, expired = 0, pending = 0;
        const char* ps[1] = { cid };
        ncount = DbInt("SELECT COUNT(*) FROM kg_nodes WHERE case_id=?", ps, 1);
        ecount = DbInt("SELECT COUNT(*) FROM kg_edges WHERE case_id=?", ps, 1);
        active = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='active'", ps, 1);
        conflict_facts = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='conflict'", ps, 1);
        expired = DbInt("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND status='expired'", ps, 1);
        pending = DbInt("SELECT COUNT(*) FROM kg_conflicts WHERE case_id=? AND status='pending'", ps, 1);

        if (strlen(buf) + 64 < cap)
            _snprintf(buf + strlen(buf), cap - strlen(buf),
                      "【案件知识图谱与治理记忆】\n- 图谱：节点 %d 个，关联边 %d 条\n", ncount, ecount);

        /* 节点类型分布 */
        if (strlen(buf) + 64 < cap &&
            S.prepare_v2(g_db, "SELECT type,COUNT(*) FROM kg_nodes WHERE case_id=? GROUP BY type ORDER BY CASE type WHEN 'case' THEN 0 ELSE 1 END, COUNT(*) DESC LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
            int first = 1;
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            strncat(buf, "- 节点类型：", cap - strlen(buf) - 1);
            while (S.step(st) == SQLITE_ROW) {
                char part[128];
                _snprintf(part, sizeof(part), "%s%s=%s", first ? "" : "、", KTxt(st, 0), KTxt(st, 1));
                strncat(buf, part, cap - strlen(buf) - 1);
                first = 0;
            }
            strncat(buf, "\n", cap - strlen(buf) - 1);
            S.finalize(st);
        }
        /* 关键关联（边标签计数） */
        if (strlen(buf) + 64 < cap &&
            S.prepare_v2(g_db, "SELECT COALESCE(NULLIF(label,''),type),COUNT(*) FROM kg_edges WHERE case_id=? GROUP BY 1 ORDER BY 2 DESC LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
            int first = 1;
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            strncat(buf, "- 关键关联：", cap - strlen(buf) - 1);
            while (S.step(st) == SQLITE_ROW) {
                char part[128];
                _snprintf(part, sizeof(part), "%s%s×%s", first ? "" : "、", KTxt(st, 0), KTxt(st, 1));
                strncat(buf, part, cap - strlen(buf) - 1);
                first = 0;
            }
            strncat(buf, "\n", cap - strlen(buf) - 1);
            S.finalize(st);
        }
        if (strlen(buf) + 96 < cap)
            _snprintf(buf + strlen(buf), cap - strlen(buf),
                      "- 治理事实：生效 %d 条，冲突事实 %d 条，过期 %d 条；未解决冲突 %d 条%s\n",
                      active, conflict_facts, expired, pending,
                      pending > 0 ? "（需先处理冲突再采信冲突事实）" : "");
        /* 未解决冲突明细 */
        if (pending > 0 && strlen(buf) + 64 < cap &&
            S.prepare_v2(g_db, "SELECT subject,predicate,COALESCE(old_object,''),COALESCE(new_object,'') FROM kg_conflicts "
                              "WHERE case_id=? AND status='pending' ORDER BY created_at DESC LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            strncat(buf, "- 未解决冲突：\n", cap - strlen(buf) - 1);
            while (S.step(st) == SQLITE_ROW) {
                char line[600];
                _snprintf(line, sizeof(line), "  · %s.%s：旧「%.150s」 vs 新「%.150s」\n",
                          KTxt(st, 0), KTxt(st, 1), KTxt(st, 2), KTxt(st, 3));
                strncat(buf, line, cap - strlen(buf) - 1);
            }
            S.finalize(st);
        }
        /* 过期事实提示 */
        if (expired > 0 && strlen(buf) + 64 < cap &&
            S.prepare_v2(g_db, "SELECT subject,predicate,object,COALESCE(valid_until,'') FROM kg_facts "
                              "WHERE case_id=? AND status='expired' ORDER BY updated_at DESC LIMIT 4", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            strncat(buf, "- 过期事实（需重新核验）：\n", cap - strlen(buf) - 1);
            while (S.step(st) == SQLITE_ROW) {
                char line[400];
                _snprintf(line, sizeof(line), "  · %s.%s=%s（有效期至 %s）\n", KTxt(st, 0), KTxt(st, 1), KTxt(st, 2), KTxt(st, 3));
                strncat(buf, line, cap - strlen(buf) - 1);
            }
            S.finalize(st);
        }
        /* 生效事实样例 */
        if (active > 0 && strlen(buf) + 64 < cap &&
            S.prepare_v2(g_db, "SELECT subject,predicate,object FROM kg_facts WHERE case_id=? AND status='active' ORDER BY updated_at DESC LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            strncat(buf, "- 已生效事实：", cap - strlen(buf) - 1);
            {
                int first = 1;
                while (S.step(st) == SQLITE_ROW) {
                    char line[300];
                    _snprintf(line, sizeof(line), "%s%s.%s=%s", first ? "" : "；", KTxt(st, 0), KTxt(st, 1), KTxt(st, 2));
                    strncat(buf, line, cap - strlen(buf) - 1);
                    first = 0;
                }
            }
            strncat(buf, "\n", cap - strlen(buf) - 1);
            S.finalize(st);
        }
        if (strlen(buf) > 0 && strlen(buf) > (size_t)max_chars) {
            size_t cut = (size_t)max_chars;
            while (cut > 0 && ((unsigned char)buf[cut] & 0xC0) == 0x80) cut--;
            buf[cut] = 0;
        }
    }
    DbUnlock();
    free(cid);
    return buf;
}
