/* 犀照·鸿蒙取证插件原生实现：Windows EVTX 解析（文件头/Chunk/记录头 + UTF-16LE 字符串启发式） */
#include "xz_fx_common.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define EVTX_HEADER_SIZE 4096
#define EVTX_CHUNK_SIZE 65536
#define EVTX_CHUNK_HDR_RECS 512

static uint16_t e_le16(const unsigned char* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t e_le32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t e_le64(const unsigned char* p) {
    return (uint64_t)e_le32(p) | ((uint64_t)e_le32(p + 4) << 32);
}

typedef struct {
    char** items;
    int n, cap;
} EStrList;

static void esl_free(EStrList* l) {
    for (int i = 0; i < l->n; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->n = l->cap = 0;
}

static void esl_add(EStrList* l, char* s) {
    if (!s) return;
    if (l->n >= l->cap) {
        int ncap = l->cap ? l->cap * 2 : 16;
        char** ni = (char**)realloc(l->items, (size_t)ncap * sizeof(char*));
        if (!ni) { free(s); return; }
        l->items = ni;
        l->cap = ncap;
    }
    l->items[l->n++] = s;
}

/* 从二进制块收集可读 UTF-16LE 字符串（>=2 字符），并 strip */
static void evtx_utf16_strings(const unsigned char* blob, size_t n, EStrList* out) {
    XzFxBuf cur;
    XzFxBufInit(&cur);
    int cplen = 0;
    size_t i = 0;
    #define FLUSH_CUR() do { \
        if (cplen >= 2) { \
            char* raw = XzFxBufTake(&cur); \
            if (raw) { \
                char* st = XzFxStripDup(raw); \
                free(raw); \
                if (st && st[0]) esl_add(out, st); else free(st); \
            } \
        } else { \
            XzFxBufFree(&cur); \
        } \
        XzFxBufInit(&cur); \
        cplen = 0; \
    } while (0)
    while (i + 1 < n) {
        uint32_t code = (uint32_t)blob[i] | ((uint32_t)blob[i + 1] << 8);
        i += 2;
        int good = (code >= 0x20 && code < 0xD800) || (code >= 0xE000 && code < 0xFFFE) ||
                   code == 9 || code == 10 || code == 13;
        if (good) {
            XzFxBufAppendCp(&cur, code);
            cplen++;
        } else {
            FLUSH_CUR();
        }
    }
    FLUSH_CUR();
    #undef FLUSH_CUR
}

static int esl_is(const char* s, const char* a, const char* b) {
    if (a && strcmp(s, a) == 0) return 1;
    if (b && strcmp(s, b) == 0) return 1;
    return 0;
}

static int esl_blocked(const char* s) {
    static const char* blocked[] = {
        "eventid", "timecreated", "channel", "computer", "provider", "level",
        "eventdata", "data", "event", "eventrecordid", "keywords", NULL
    };
    for (int i = 0; blocked[i]; i++)
        if (strcmp(s, blocked[i]) == 0) return 1;
    return 0;
}

/* 返回新分配字符串或 NULL */
static char* evtx_after(const EStrList* l, const char** lows, const char* ka, const char* kb) {
    for (int k = 0; k < l->n; k++) {
        if (!esl_is(lows[k], ka, kb)) continue;
        int upto = k + 4 < l->n ? k + 4 : l->n;
        for (int t = k + 1; t < upto; t++) {
            char* ts = XzFxStripDup(l->items[t]);
            if (!ts) continue;
            if (ts[0]) {
                char* tl = XzFxAsciiLowerDup(ts, strlen(ts));
                int blk = tl ? esl_blocked(tl) : 0;
                free(tl);
                if (!blk) return ts;
            }
            free(ts);
        }
    }
    return NULL;
}

static int evtx_known_channel(const char* s) {
    static const char* chans[] = { "Security", "System", "Application", "Setup", "Forwarded Events", NULL };
    for (int i = 0; chans[i]; i++)
        if (strcmp(s, chans[i]) == 0) return 1;
    return 0;
}

static void evtx_extract_fields(const EStrList* strs, char** event_id, char** channel,
                                char** computer, char** provider, char** level) {
    *event_id = *channel = *computer = *provider = *level = NULL;
    char** lows = (char**)calloc((size_t)(strs->n ? strs->n : 1), sizeof(char*));
    if (!lows) return;
    for (int i = 0; i < strs->n; i++) {
        char* st = XzFxStripDup(strs->items[i]);
        if (!st) st = XzFxStrDup("");
        lows[i] = st;
        XzFxAsciiLowerInplace(lows[i]);
    }
    char* eid = evtx_after(strs, (const char**)lows, "eventid", "event_id");
    if (eid && XzFxIsAllDigitsAscii(eid)) *event_id = eid; else free(eid);
    char* ch = evtx_after(strs, (const char**)lows, "channel", NULL);
    if (!ch) {
        for (int i = 0; i < strs->n; i++) {
            char* st = XzFxStripDup(strs->items[i]);
            if (st && evtx_known_channel(st)) { ch = st; break; }
            free(st);
        }
    }
    if (ch) *channel = ch;
    *computer = evtx_after(strs, (const char**)lows, "computer", "computername");
    char* prov = evtx_after(strs, (const char**)lows, "provider", "providername");
    if (!prov) {
        for (int i = 0; i < strs->n; i++) {
            char* st = XzFxStripDup(strs->items[i]);
            if (st && strncmp(st, "Microsoft-Windows-", 18) == 0) { prov = st; break; }
            free(st);
        }
    }
    if (prov) *provider = prov;
    char* lv = evtx_after(strs, (const char**)lows, "level", NULL);
    if (lv && XzFxIsAllDigitsAscii(lv)) *level = lv; else free(lv);
    for (int i = 0; i < strs->n; i++) free(lows[i]);
    free(lows);
}

static int evtx_find_sig(const unsigned char* chunk, size_t from, size_t len) {
    static const unsigned char pat[4] = { 0x2A, 0x2A, 0x00, 0x00 };
    if (from + 4 > len) return -1;
    for (size_t i = from; i + 4 <= len; i++) {
        if (chunk[i] == pat[0] && chunk[i+1] == pat[1] && chunk[i+2] == pat[2] && chunk[i+3] == pat[3])
            return (int)i;
    }
    return -1;
}

int XzFxRunEvtx(XzFxCtx* c, const char* input_path) {
    size_t n = 0;
    int too_large = 0;
    unsigned char* data = XzFxReadFileAll(input_path, &n, 512ULL * 1024 * 1024, &too_large);
    if (!data) {
        if (too_large) XzFxFail(c, "E_BAD_INPUT", "输入文件超过 512MB 解析上限");
        else XzFxFail(c, "E_BAD_INPUT", "无法读取输入文件");
        return 2;
    }
    if (n < EVTX_HEADER_SIZE || memcmp(data, "ElfFile\0", 8) != 0) {
        XzFxFail(c, "E_BAD_INPUT", "不是有效的 EVTX 文件（缺少 ElfFile 文件头）");
        free(data);
        return 2;
    }
    uint64_t first_chunk = e_le64(data + 8);
    uint64_t last_chunk = e_le64(data + 16);
    uint64_t next_rec = e_le64(data + 24);
    uint16_t minor = e_le16(data + 36);
    uint16_t major = e_le16(data + 38);
    uint16_t chunk_count = e_le16(data + 42);
    (void)chunk_count;
    char version[64];
    snprintf(version, sizeof(version), "%d.%d", (int)major, (int)minor);
    cJSON* extra = cJSON_CreateObject();
    cJSON_AddNumberToObject(extra, "first_chunk", (double)first_chunk);
    cJSON_AddNumberToObject(extra, "last_chunk", (double)last_chunk);
    cJSON_AddNumberToObject(extra, "next_record_id", (double)next_rec);
    cJSON_AddStringToObject(extra, "version", version);
    XzFxMeta(c, "evtx", extra);

    const unsigned char* region = data + EVTX_HEADER_SIZE;
    size_t region_len = n - EVTX_HEADER_SIZE;
    int total_chunks = (int)(region_len / EVTX_CHUNK_SIZE);
    int valid_chunks = 0, bad_chunks = 0, bad_records = 0, record_count = 0;
    int max_records = c->max_entities;

    for (int ci = 0; ci < total_chunks; ci++) {
        if (XzFxCheckDeadline(c)) break;
        if (record_count >= max_records) {
            c->partial = 1;
            c->truncated = 1;
            XzFxNote(c, "事件记录超过实体上限 %d 已截断", max_records);
            break;
        }
        const unsigned char* chunk = region + (size_t)ci * EVTX_CHUNK_SIZE;
        if (memcmp(chunk, "ElfChnk\0", 8) != 0) {
            bad_chunks++;
            continue;
        }
        valid_chunks++;
        int p = EVTX_CHUNK_HDR_RECS;
        while (p + 24 <= EVTX_CHUNK_SIZE) {
            uint32_t sig = e_le32(chunk + p);
            if (sig == 0) break;
            if (sig != 0x00002A2Au) {
                int nxt = evtx_find_sig(chunk, (size_t)p + 4, EVTX_CHUNK_SIZE);
                if (nxt < 0 || nxt < p) { bad_records++; break; }
                p = nxt;
                continue;
            }
            uint32_t rsize = e_le32(chunk + p + 4);
            if (rsize < 24 || (uint64_t)p + rsize > EVTX_CHUNK_SIZE) {
                bad_records++;
                int nxt = evtx_find_sig(chunk, (size_t)p + 4, EVTX_CHUNK_SIZE);
                if (nxt < 0) break;
                p = nxt;
                continue;
            }
            uint64_t rec_id = e_le64(chunk + p + 8);
            uint64_t written = e_le64(chunk + p + 16);
            const unsigned char* binxml = chunk + p + 24;
            size_t binlen = (size_t)rsize - 24;
            char observed[40] = { 0 };
            XzFxFiletimeToIso(written, observed, sizeof(observed));
            EStrList strings;
            memset(&strings, 0, sizeof(strings));
            evtx_utf16_strings(binxml, binlen, &strings);
            char* f_event_id = NULL, *f_channel = NULL, *f_computer = NULL, *f_provider = NULL, *f_level = NULL;
            evtx_extract_fields(&strings, &f_event_id, &f_channel, &f_computer, &f_provider, &f_level);
            int found = (f_event_id && f_event_id[0]) + (f_channel && f_channel[0]) +
                        (f_computer && f_computer[0]) + (f_provider && f_provider[0]);
            double conf = found >= 2 ? 0.65 : (found == 1 ? 0.55 : 0.4);
            if (record_count >= max_records) {
                c->partial = 1;
                c->truncated = 1;
                free(f_event_id); free(f_channel); free(f_computer); free(f_provider); free(f_level);
                esl_free(&strings);
                break;
            }
            cJSON* attrs = cJSON_CreateObject();
            char buf[64];
            snprintf(buf, sizeof(buf), "%llu", (unsigned long long)rec_id);
            cJSON_AddStringToObject(attrs, "record_id", buf);
            cJSON_AddStringToObject(attrs, "event_id", f_event_id ? f_event_id : "");
            cJSON_AddStringToObject(attrs, "channel", f_channel ? f_channel : "");
            cJSON_AddStringToObject(attrs, "computer", f_computer ? f_computer : "");
            cJSON_AddStringToObject(attrs, "provider", f_provider ? f_provider : "");
            cJSON_AddStringToObject(attrs, "level", f_level ? f_level : "");
            snprintf(buf, sizeof(buf), "%llu", (unsigned long long)written);
            cJSON_AddStringToObject(attrs, "written_filetime", buf);
            cJSON_AddNumberToObject(attrs, "record_size", (double)rsize);
            cJSON_AddNumberToObject(attrs, "string_count", (double)strings.n);
            cJSON* sample = cJSON_CreateArray();
            for (int si = 0; si < strings.n && si < 24; si++)
                cJSON_AddItemToArray(sample, cJSON_CreateString(strings.items[si]));
            cJSON_AddItemToObject(attrs, "strings_sample", sample);
            char eidbuf[64];
            snprintf(eidbuf, sizeof(eidbuf), "evtx-evt-%d", record_count + 1);
            char loc[64];
            snprintf(loc, sizeof(loc), "chunk:%d+off:%d", ci, p);
            snprintf(buf, sizeof(buf), "%llu", (unsigned long long)written);
            XzFxEntity(c, "event", eidbuf, attrs, loc, "evtx-record-header+utf16le-heuristic",
                       conf, "heuristic", observed, buf, NULL, 0);
            record_count++;
            p += (int)rsize;
            free(f_event_id); free(f_channel); free(f_computer); free(f_provider); free(f_level);
            esl_free(&strings);
        }
    }
    if (bad_chunks) {
        c->partial = 1;
        XzFxNote(c, "跳过 %d 个无效 chunk", bad_chunks);
    }
    if (bad_records) {
        c->partial = 1;
        XzFxNote(c, "跳过 %d 个损坏记录", bad_records);
    }
    if (total_chunks == 0) {
        c->partial = 1;
        XzFxNote(c, "文件头之后没有完整 chunk 数据");
    }
    cJSON* lim = cJSON_CreateArray();
    cJSON_AddItemToArray(lim, cJSON_CreateString("EventID/Channel/Computer/Provider 为 UTF-16LE 字符串启发式提取，未实现完整 BinXML 模板解块"));
    cJSON_AddItemToArray(lim, cJSON_CreateString("坏 chunk/坏记录被跳过"));
    cJSON* extra2 = cJSON_CreateObject();
    cJSON_AddNumberToObject(extra2, "chunks_total", total_chunks);
    cJSON_AddNumberToObject(extra2, "chunks_valid", valid_chunks);
    cJSON_AddNumberToObject(extra2, "chunks_bad", bad_chunks);
    cJSON_AddNumberToObject(extra2, "records", record_count);
    cJSON_AddNumberToObject(extra2, "bad_records", bad_records);
    XzFxSummary(c, lim, extra2);
    free(data);
    return 0;
}
