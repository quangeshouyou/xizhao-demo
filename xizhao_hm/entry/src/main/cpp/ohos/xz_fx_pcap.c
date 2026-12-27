/* 犀照·鸿蒙取证插件原生实现：PCAP/PCAPNG 解析（flow 统计/DNS/明文 HTTP） */
#include "xz_fx_common.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

static uint16_t p_le16(const unsigned char* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t p_le32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t p_be16(const unsigned char* p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t p_be32(const unsigned char* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint16_t p_u16(const unsigned char* p, int be) { return be ? p_be16(p) : p_le16(p); }
static uint32_t p_u32(const unsigned char* p, int be) { return be ? p_be32(p) : p_le32(p); }

static void pcap_fmt_ipv4(const unsigned char* p, char* out, int cap) {
    snprintf(out, (size_t)cap, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
}

static void pcap_fmt_ipv6(const unsigned char* p, char* out, int cap) {
    /* IPv4-mapped ::ffff:a.b.c.d 与 Python socket.inet_ntop 一致 */
    int mapped = 1;
    for (int i = 0; i < 10; i++) if (p[i] != 0) { mapped = 0; break; }
    if (mapped && p[10] == 0xFF && p[11] == 0xFF) {
        snprintf(out, (size_t)cap, "::ffff:%u.%u.%u.%u", p[12], p[13], p[14], p[15]);
        return;
    }
    uint16_t g[8];
    for (int i = 0; i < 8; i++) g[i] = (uint16_t)(((uint16_t)p[i*2] << 8) | p[i*2+1]);
    int best_start = -1, best_len = 0;
    for (int i = 0; i < 8; ) {
        if (g[i] == 0) {
            int j = i;
            while (j < 8 && g[j] == 0) j++;
            if (j - i > best_len) { best_start = i; best_len = j - i; }
            i = j;
        } else i++;
    }
    if (best_len < 2) best_start = -1;
    char buf[64];
    size_t used = 0;
    int first_tok = 1, after_comp = 0;
    for (int i = 0; i < 8; ) {
        if (i == best_start) {
            if (used + 2 < sizeof(buf)) { buf[used++] = ':'; buf[used++] = ':'; }
            i += best_len;
            first_tok = 0;
            after_comp = 1;
            continue;
        }
        if (!first_tok && !after_comp) {
            if (used + 1 < sizeof(buf)) buf[used++] = ':';
        }
        size_t w = (size_t)snprintf(buf + used, sizeof(buf) - used, "%x", g[i]);
        used += w;
        first_tok = 0;
        after_comp = 0;
        i++;
    }
    buf[used] = 0;
    snprintf(out, (size_t)cap, "%s", buf);
}

/* ---------------- 数据包记录 ---------------- */
typedef struct {
    double ts;
    uint64_t size;
    const unsigned char* frame;
    size_t len;
    int linktype;
} PRec;

/* ---------------- 流表 ---------------- */
typedef struct {
    char proto[8];
    char sip[64];
    int sport;
    char dip[64];
    int dport;
    long long packets;
    long long bytes;
    double start_ts, end_ts;
} PFlow;

typedef struct {
    PFlow* flows;
    int n, cap;
    int* slots;       /* 哈希槽：flow index + 1 */
    int slot_cap;
} FlowTab;

static uint64_t pfnv(const char* s) {
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

static int ep_cmp(const char* ip1, int p1, const char* ip2, int p2) {
    int c = strcmp(ip1, ip2);
    if (c != 0) return c;
    if (p1 < p2) return -1;
    if (p1 > p2) return 1;
    return 0;
}

static void flow_make_key(const char* proto, const char* sip, int sport,
                          const char* dip, int dport, char* out, int cap) {
    const char *aip = sip, *bip = dip;
    int ap = sport, bp = dport;
    if (ep_cmp(sip, sport, dip, dport) > 0) {
        aip = dip; bip = sip; ap = dport; bp = sport;
    }
    snprintf(out, (size_t)cap, "%s|%s|%d|%s|%d", proto, aip, ap, bip, bp);
}

static void flow_rehash(FlowTab* t, int ncap) {
    int* ns = (int*)calloc((size_t)ncap, sizeof(int));
    if (!ns) return;
    int mask = ncap - 1;
    for (int i = 0; i < t->n; i++) {
        PFlow* f = &t->flows[i];
        char key[256];
        flow_make_key(f->proto, f->sip, f->sport, f->dip, f->dport, key, sizeof(key));
        int pos = (int)(pfnv(key) & (uint64_t)mask);
        while (ns[pos]) pos = (pos + 1) & mask;
        ns[pos] = i + 1;
    }
    free(t->slots);
    t->slots = ns;
    t->slot_cap = ncap;
}

/* ---------------- HTTP 待配对请求 ---------------- */
typedef struct {
    int alive;
    int key;          /* flow 索引 */
    char* method;
    char* uri;
    char* host;
    char* ua;
    char sip[64];
    int sport;
    char dip[64];
    int dport;
    double ts;
    size_t bytes;
} HPend;

typedef struct {
    XzFxCtx* ctx;
    FlowTab ft;
    int dns_count;
    int http_count;
    HPend* pends;
    int npend, pend_cap;
    long long packet_count;
    long long total_bytes;
    int has_first, has_last;
    double first_ts, last_ts;
    int skipped_non_ip;
} PAz;

static int az_record_flow(PAz* a, const char* proto, const char* sip, int sport,
                          const char* dip, int dport, uint64_t size, double ts) {
    if (a->ft.slot_cap == 0) flow_rehash(&a->ft, 8192);
    if (a->ft.slot_cap <= 0 || !a->ft.slots) return -1;
    char key[256];
    flow_make_key(proto, sip, sport, dip, dport, key, sizeof(key));
    int mask = a->ft.slot_cap - 1;
    int pos = (int)(pfnv(key) & (uint64_t)mask);
    int found = -1;
    while (a->ft.slots && a->ft.slots[pos]) {
        int idx = a->ft.slots[pos] - 1;
        PFlow* f = &a->ft.flows[idx];
        char fk[256];
        flow_make_key(f->proto, f->sip, f->sport, f->dip, f->dport, fk, sizeof(fk));
        if (strcmp(fk, key) == 0) { found = idx; break; }
        pos = (pos + 1) & mask;
    }
    if (found < 0) {
        if (a->ft.n >= 3000) {
            a->ctx->partial = 1;
            a->ctx->truncated = 1;
            return -1;
        }
        if (a->ft.n >= a->ft.cap) {
            int ncap = a->ft.cap ? a->ft.cap * 2 : 64;
            PFlow* nf = (PFlow*)realloc(a->ft.flows, (size_t)ncap * sizeof(PFlow));
            if (!nf) return -1;
            a->ft.flows = nf;
            a->ft.cap = ncap;
        }
        PFlow* f = &a->ft.flows[a->ft.n];
        memset(f, 0, sizeof(*f));
        snprintf(f->proto, sizeof(f->proto), "%s", proto);
        snprintf(f->sip, sizeof(f->sip), "%s", sip);
        f->sport = sport;
        snprintf(f->dip, sizeof(f->dip), "%s", dip);
        f->dport = dport;
        f->packets = 0;
        f->bytes = 0;
        f->start_ts = ts;
        f->end_ts = ts;
        found = a->ft.n;
        a->ft.n++;
        /* 哈希表容量检查 */
        if ((a->ft.n + 1) * 10 > a->ft.slot_cap * 7) {
            flow_rehash(&a->ft, a->ft.slot_cap * 2);
        } else {
            int m2 = a->ft.slot_cap - 1;
            int p2 = (int)(pfnv(key) & (uint64_t)m2);
            while (a->ft.slots[p2]) p2 = (p2 + 1) & m2;
            a->ft.slots[p2] = found + 1;
        }
    }
    PFlow* f = &a->ft.flows[found];
    f->packets++;
    f->bytes += (long long)size;
    if (ts < f->start_ts) f->start_ts = ts;
    if (ts > f->end_ts) f->end_ts = ts;
    return found;
}

static char* pcap_trunc_cp(const char* s, size_t n, size_t max_cp) {
    size_t take = n;
    if (take && XzFxUtf8Count(s) > max_cp) {
        /* 仅在必要时计算前缀 */
        size_t pb = XzFxUtf8PrefixBytes(s, max_cp);
        take = pb;
    }
    char* r = (char*)malloc(take + 1);
    if (!r) return XzFxStrDup("");
    if (take) memcpy(r, s, take);
    r[take] = 0;
    return r;
}

static const char* qtype_name(uint16_t t, char* buf, int cap) {
    switch (t) {
        case 1: return "A";
        case 2: return "NS";
        case 5: return "CNAME";
        case 6: return "SOA";
        case 12: return "PTR";
        case 15: return "MX";
        case 16: return "TXT";
        case 28: return "AAAA";
        case 33: return "SRV";
        default:
            snprintf(buf, (size_t)cap, "%u", (unsigned)t);
            return buf;
    }
}

/* 将 ASCII 字节按 errors=replace 解码并 lower */
static char* pcap_ascii_replace_lower(const unsigned char* p, size_t n) {
    XzFxBuf b;
    XzFxBufInit(&b);
    for (size_t i = 0; i < n; i++) {
        if (p[i] < 0x80) XzFxBufAppendc(&b, (char)p[i]);
        else XzFxBufAppendCp(&b, 0xFFFD);
    }
    char* s = XzFxBufTake(&b);
    if (!s) s = XzFxStrDup("");
    XzFxAsciiLowerInplace(s);
    return s;
}

static void az_parse_dns(PAz* a, const unsigned char* payload, size_t len,
                         double ts, const char* sip, int sport, const char* dip, int dport) {
    if (len < 12) return;
    if (a->dns_count >= 3000) {
        a->ctx->partial = 1;
        a->ctx->truncated = 1;
        return;
    }
    uint16_t txid = p_be16(payload);
    uint16_t flags = p_be16(payload + 2);
    uint16_t qd = p_be16(payload + 4);
    int qr = (flags >> 15) & 1;
    if (qd < 1) return;
    size_t p = 12;
    XzFxBuf qn;
    XzFxBufInit(&qn);
    int nlabels = 0;
    while (p < len) {
        unsigned ln = payload[p];
        p++;
        if (ln == 0) break;
        if (ln & 0xC0) break;
        if (p + ln > len) { /* Python 切片不报错但后续 qtype 可能不足；保持循环后判断 */ }
        size_t use = (p + ln <= len) ? ln : (len - p);
        if (nlabels) XzFxBufAppendc(&qn, '.');
        for (size_t i = 0; i < use; i++) {
            unsigned c = payload[p + i];
            if (c < 0x80) {
                char lc = (char)((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
                XzFxBufAppendc(&qn, lc);
            } else {
                XzFxBufAppendCp(&qn, 0xFFFD);
            }
        }
        nlabels++;
        p += ln;
        if (p > len) p = len;
    }
    if (p + 4 > len) { XzFxBufFree(&qn); return; }
    uint16_t qtype = p_be16(payload + p);
    uint16_t qclass = p_be16(payload + p + 2);
    if (nlabels == 0) { XzFxBufFree(&qn); return; }
    if (qr == 0) {
        a->dns_count++;
        char* qname = XzFxBufTake(&qn);
        if (!qname) qname = XzFxStrDup("");
        char iso[40] = { 0 };
        XzFxPcapIsoTs(ts, 0.0, iso, sizeof(iso));
        char loc[80];
        snprintf(loc, sizeof(loc), "frame@%s", iso);
        char tbuf[64], tw[64];
        snprintf(tbuf, sizeof(tbuf), "pcap-dns-%d", a->dns_count);
        snprintf(tw, sizeof(tw), "%.6f", ts);
        char qtbuf[32];
        const char* qtn = qtype_name(qtype, qtbuf, sizeof(qtbuf));
        cJSON* attrs = cJSON_CreateObject();
        cJSON_AddStringToObject(attrs, "direction", "query");
        cJSON_AddStringToObject(attrs, "qname", qname);
        cJSON_AddStringToObject(attrs, "qtype", qtn);
        cJSON_AddNumberToObject(attrs, "qtype_code", qtype);
        cJSON_AddNumberToObject(attrs, "qclass", qclass);
        cJSON_AddStringToObject(attrs, "src_ip", sip);
        cJSON_AddNumberToObject(attrs, "src_port", sport);
        cJSON_AddStringToObject(attrs, "dst_ip", dip);
        cJSON_AddNumberToObject(attrs, "dst_port", dport);
        cJSON_AddNumberToObject(attrs, "txid", txid);
        XzFxEntity(a->ctx, "dns_event", tbuf, attrs, loc, "udp-dns-query",
                   0.95, "parsed", iso, tw, NULL, 0);
        free(qname);
    } else {
        XzFxBufFree(&qn);
    }
}

/* 弹出指定 key 的 pending 请求（保持其余顺序） */
static int az_pend_find(PAz* a, int key) {
    for (int i = 0; i < a->npend; i++)
        if (a->pends[i].key == key) return i;
    return -1;
}

static void az_pend_remove(PAz* a, int idx, HPend* out) {
    *out = a->pends[idx];
    for (int i = idx; i + 1 < a->npend; i++) a->pends[i] = a->pends[i + 1];
    a->npend--;
}

static void az_parse_http(PAz* a, const unsigned char* payload, size_t len,
                          double ts, const char* sip, int sport, const char* dip, int dport, int key) {
    if (len == 0) return;
    if (a->http_count >= 2000) {
        a->ctx->partial = 1;
        a->ctx->truncated = 1;
        return;
    }
    if (len >= 5 && memcmp(payload, "HTTP/", 5) == 0) {
        /* 响应 */
        size_t line_end = len;
        for (size_t i = 0; i + 1 < len; i++) {
            if (payload[i] == '\r' && payload[i + 1] == '\n') { line_end = i; break; }
        }
        char* line = XzFxLatin1Decode(payload, line_end);
        if (!line) line = XzFxStrDup("");
        /* split(" ") */
        int status = 0;
        char* sp = strchr(line, ' ');
        if (sp) {
            char* second = sp + 1;
            char* sp2 = strchr(second, ' ');
            size_t sl = sp2 ? (size_t)(sp2 - second) : strlen(second);
            if (sl > 0) {
                int alld = 1;
                for (size_t i = 0; i < sl; i++) if (second[i] < '0' || second[i] > '9') { alld = 0; break; }
                if (alld) status = atoi(second);
            }
        }
        free(line);
        int pi = az_pend_find(a, key);
        if (pi >= 0) {
            HPend pend;
            az_pend_remove(a, pi, &pend);
            a->http_count++;
            char idbuf[64], loc[256], iso[40] = { 0 }, tw[64];
            snprintf(idbuf, sizeof(idbuf), "pcap-http-%d", a->http_count);
            snprintf(loc, sizeof(loc), "tcp:%s:%d->%s:%d", pend.sip, pend.sport, pend.dip, pend.dport);
            XzFxPcapIsoTs(pend.ts, 0.0, iso, sizeof(iso));
            snprintf(tw, sizeof(tw), "%.6f", pend.ts);
            cJSON* attrs = cJSON_CreateObject();
            cJSON_AddStringToObject(attrs, "method", pend.method ? pend.method : "");
            cJSON_AddStringToObject(attrs, "host", pend.host ? pend.host : "");
            cJSON_AddStringToObject(attrs, "uri", pend.uri ? pend.uri : "");
            cJSON_AddNumberToObject(attrs, "status", status);
            cJSON_AddStringToObject(attrs, "client_ip", pend.sip);
            cJSON_AddNumberToObject(attrs, "client_port", pend.sport);
            cJSON_AddStringToObject(attrs, "server_ip", pend.dip);
            cJSON_AddNumberToObject(attrs, "server_port", pend.dport);
            cJSON_AddStringToObject(attrs, "user_agent", pend.ua ? pend.ua : "");
            cJSON_AddNumberToObject(attrs, "request_bytes", (double)pend.bytes);
            cJSON_AddNumberToObject(attrs, "response_bytes", (double)len);
            XzFxEntity(a->ctx, "http_event", idbuf, attrs, loc, "tcp-payload-http",
                       0.9, "parsed", iso, tw, NULL, 0);
            free(pend.method); free(pend.uri); free(pend.host); free(pend.ua);
        } else {
            a->http_count++;
            char idbuf[64], loc[256], iso[40] = { 0 }, tw[64];
            snprintf(idbuf, sizeof(idbuf), "pcap-http-%d", a->http_count);
            snprintf(loc, sizeof(loc), "tcp:%s:%d->%s:%d", sip, sport, dip, dport);
            XzFxPcapIsoTs(ts, 0.0, iso, sizeof(iso));
            snprintf(tw, sizeof(tw), "%.6f", ts);
            cJSON* attrs = cJSON_CreateObject();
            cJSON_AddStringToObject(attrs, "method", "");
            cJSON_AddStringToObject(attrs, "host", "");
            cJSON_AddStringToObject(attrs, "uri", "");
            cJSON_AddNumberToObject(attrs, "status", status);
            cJSON_AddStringToObject(attrs, "client_ip", dip);
            cJSON_AddNumberToObject(attrs, "client_port", dport);
            cJSON_AddStringToObject(attrs, "server_ip", sip);
            cJSON_AddNumberToObject(attrs, "server_port", sport);
            cJSON_AddStringToObject(attrs, "user_agent", "");
            cJSON_AddNumberToObject(attrs, "request_bytes", 0);
            cJSON_AddNumberToObject(attrs, "response_bytes", (double)len);
            XzFxEntity(a->ctx, "http_event", idbuf, attrs, loc, "tcp-payload-http",
                       0.75, "parsed", iso, tw, NULL, 0);
        }
        return;
    }
    /* 请求 */
    static const char* methods[] = {
        "GET ", "POST ", "HEAD ", "PUT ", "DELETE ", "OPTIONS ", "PATCH ", NULL
    };
    int is_req = 0;
    for (int i = 0; methods[i]; i++) {
        size_t ml = strlen(methods[i]);
        if (len >= ml && memcmp(payload, methods[i], ml) == 0) { is_req = 1; break; }
    }
    if (!is_req) return;
    size_t head_len = len;
    for (size_t i = 0; i + 3 < len; i++) {
        if (payload[i] == '\r' && payload[i + 1] == '\n' &&
            payload[i + 2] == '\r' && payload[i + 3] == '\n') {
            head_len = i;
            break;
        }
    }
    /* 按 \r\n 分行 */
    char* method = NULL;
    char* uri = NULL;
    char* host = NULL;
    char* ua = NULL;
    size_t line_start = 0;
    int first_line = 1;
    while (line_start <= head_len) {
        size_t line_end = line_start;
        while (line_end + 1 < head_len) {
            if (payload[line_end] == '\r' && payload[line_end + 1] == '\n') break;
            line_end++;
        }
        size_t llen, next_pos;
        if (line_end + 1 < head_len && payload[line_end] == '\r' && payload[line_end + 1] == '\n') {
            llen = line_end - line_start;
            next_pos = line_end + 2;
        } else {
            llen = head_len - line_start;
            next_pos = head_len + 1;
        }
        if (first_line) {
            char* fl = XzFxLatin1Decode(payload + line_start, llen);
            if (!fl) fl = XzFxStrDup("");
            char* sp = strchr(fl, ' ');
            if (sp) {
                *sp = 0;
                method = XzFxStrDup(fl);
                char* rest = sp + 1;
                char* sp2 = strchr(rest, ' ');
                if (sp2) *sp2 = 0;
                uri = XzFxStrDup(rest);
            } else {
                method = XzFxStrDup(fl);
                uri = XzFxStrDup("");
            }
            free(fl);
            first_line = 0;
        } else {
            const unsigned char* lp = payload + line_start;
            if (llen >= 5) {
                char low5[6];
                for (int k = 0; k < 5; k++) {
                    unsigned char c = lp[k];
                    low5[k] = (char)((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
                }
                low5[5] = 0;
                if (strncmp(low5, "host:", 5) == 0) {
                    size_t s = 5;
                    while (s < llen && (lp[s] == ' ' || lp[s] == '\t' || lp[s] == '\r' || lp[s] == '\n' || lp[s] == '\v' || lp[s] == '\f')) s++;
                    size_t e = llen;
                    while (e > s && (lp[e-1] == ' ' || lp[e-1] == '\t' || lp[e-1] == '\r' || lp[e-1] == '\n' || lp[e-1] == '\v' || lp[e-1] == '\f')) e--;
                    free(host);
                    host = XzFxLatin1Decode(lp + s, e - s);
                }
            }
            if (llen >= 11) {
                char low11[12];
                for (int k = 0; k < 11; k++) {
                    unsigned char c = lp[k];
                    low11[k] = (char)((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
                }
                low11[11] = 0;
                if (strcmp(low11, "user-agent:") == 0) {
                    size_t s = 11;
                    while (s < llen && (lp[s] == ' ' || lp[s] == '\t' || lp[s] == '\r' || lp[s] == '\n' || lp[s] == '\v' || lp[s] == '\f')) s++;
                    size_t e = llen;
                    while (e > s && (lp[e-1] == ' ' || lp[e-1] == '\t' || lp[e-1] == '\r' || lp[e-1] == '\n' || lp[e-1] == '\v' || lp[e-1] == '\f')) e--;
                    free(ua);
                    ua = XzFxLatin1Decode(lp + s, e - s);
                }
            }
        }
        if (next_pos > head_len) break;
        line_start = next_pos;
    }
    if (!method) { method = XzFxStrDup(""); }
    if (!uri) uri = XzFxStrDup("");
    if (!host) host = XzFxStrDup("");
    if (!ua) ua = XzFxStrDup("");
    char* uri_t = pcap_trunc_cp(uri, strlen(uri), 2000);
    char* host_t = pcap_trunc_cp(host, strlen(host), 500);
    char* ua_t = pcap_trunc_cp(ua, strlen(ua), 300);
    free(uri); free(host); free(ua);
    int pi = az_pend_find(a, key);
    if (pi < 0) {
        if (a->npend >= a->pend_cap) {
            int ncap = a->pend_cap ? a->pend_cap * 2 : 16;
            HPend* np = (HPend*)realloc(a->pends, (size_t)ncap * sizeof(HPend));
            if (!np) { free(method); free(host_t); free(uri_t); free(ua_t); return; }
            a->pends = np;
            a->pend_cap = ncap;
        }
        pi = a->npend++;
        memset(&a->pends[pi], 0, sizeof(HPend));
        a->pends[pi].alive = 1;
        a->pends[pi].key = key;
    } else {
        free(a->pends[pi].method);
        free(a->pends[pi].uri);
        free(a->pends[pi].host);
        free(a->pends[pi].ua);
    }
    HPend* hp = &a->pends[pi];
    hp->method = method;
    hp->uri = uri_t;
    hp->host = host_t;
    hp->ua = ua_t;
    snprintf(hp->sip, sizeof(hp->sip), "%s", sip);
    hp->sport = sport;
    snprintf(hp->dip, sizeof(hp->dip), "%s", dip);
    hp->dport = dport;
    hp->ts = ts;
    hp->bytes = len;
}

static void az_flush_http(PAz* a) {
    while (a->npend > 0) {
        HPend pend;
        az_pend_remove(a, 0, &pend);
        if (a->http_count >= 2000) {
            free(pend.method); free(pend.uri); free(pend.host); free(pend.ua);
            break;
        }
        a->http_count++;
        char idbuf[64], loc[256], iso[40] = { 0 }, tw[64];
        snprintf(idbuf, sizeof(idbuf), "pcap-http-%d", a->http_count);
        snprintf(loc, sizeof(loc), "tcp:%s:%d->%s:%d", pend.sip, pend.sport, pend.dip, pend.dport);
        XzFxPcapIsoTs(pend.ts, 0.0, iso, sizeof(iso));
        snprintf(tw, sizeof(tw), "%.6f", pend.ts);
        cJSON* attrs = cJSON_CreateObject();
        cJSON_AddStringToObject(attrs, "method", pend.method ? pend.method : "");
        cJSON_AddStringToObject(attrs, "host", pend.host ? pend.host : "");
        cJSON_AddStringToObject(attrs, "uri", pend.uri ? pend.uri : "");
        cJSON_AddNumberToObject(attrs, "status", 0);
        cJSON_AddStringToObject(attrs, "client_ip", pend.sip);
        cJSON_AddNumberToObject(attrs, "client_port", pend.sport);
        cJSON_AddStringToObject(attrs, "server_ip", pend.dip);
        cJSON_AddNumberToObject(attrs, "server_port", pend.dport);
        cJSON_AddStringToObject(attrs, "user_agent", pend.ua ? pend.ua : "");
        cJSON_AddNumberToObject(attrs, "request_bytes", (double)pend.bytes);
        cJSON_AddNumberToObject(attrs, "response_bytes", 0);
        XzFxEntity(a->ctx, "http_event", idbuf, attrs, loc, "tcp-payload-http",
                   0.8, "parsed", iso, tw, NULL, 0);
        free(pend.method); free(pend.uri); free(pend.host); free(pend.ua);
    }
}

/* ---------------- 传输层/网络层 ---------------- */
static void az_handle_transport(PAz* a, int proto, const unsigned char* payload, size_t len,
                                double ts, uint64_t size, const char* sip, const char* dip) {
    if (proto == 6) {
        if (len < 20) return;
        int sport = p_be16(payload);
        int dport = p_be16(payload + 2);
        int doff = ((payload[12] >> 4) & 0x0F) * 4;
        if (doff < 20 || (size_t)doff > len) doff = 20;
        int fidx = az_record_flow(a, "TCP", sip, sport, dip, dport, size, ts);
        if (fidx < 0) return;
        const unsigned char* tpay = payload + doff;
        size_t tlen = len - (size_t)doff;
        if ((dport == 80 || dport == 8080 || sport == 80 || sport == 8080) && tlen > 0)
            az_parse_http(a, tpay, tlen, ts, sip, sport, dip, dport, fidx);
    } else if (proto == 17) {
        if (len < 8) return;
        int sport = p_be16(payload);
        int dport = p_be16(payload + 2);
        uint16_t ulen = p_be16(payload + 4);
        az_record_flow(a, "UDP", sip, sport, dip, dport, size, ts);
        size_t end = len;
        if (ulen >= 8 && ulen < end) end = ulen;
        const unsigned char* upay = payload + 8;
        size_t ulen_actual = end > 8 ? end - 8 : 0;
        if ((sport == 53 || dport == 53) && ulen_actual > 0)
            az_parse_dns(a, upay, ulen_actual, ts, sip, sport, dip, dport);
    } else if (proto == 1 || proto == 58) {
        az_record_flow(a, proto == 1 ? "ICMP" : "ICMPv6", sip, 0, dip, 0, size, ts);
    }
}

static void az_handle_ipv4(PAz* a, const unsigned char* data, size_t len, double ts, uint64_t size) {
    if (len < 20) return;
    unsigned ver = data[0] >> 4;
    if (ver != 4) return;
    size_t ihl = (size_t)(data[0] & 0x0F) * 4;
    if (ihl < 20 || len < ihl) return;
    uint16_t total_len = p_be16(data + 2);
    int proto = data[9];
    char sip[64], dip[64];
    pcap_fmt_ipv4(data + 12, sip, sizeof(sip));
    pcap_fmt_ipv4(data + 16, dip, sizeof(dip));
    size_t end = len;
    if (total_len >= ihl && total_len < len) end = total_len;
    az_handle_transport(a, proto, data + ihl, end - ihl, ts, size, sip, dip);
}

static void az_handle_ipv6(PAz* a, const unsigned char* data, size_t len, double ts, uint64_t size) {
    if (len < 40) return;
    if ((data[0] >> 4) != 6) return;
    uint16_t plen = p_be16(data + 4);
    int nxt = data[6];
    char sip[128], dip[128];
    pcap_fmt_ipv6(data + 8, sip, sizeof(sip));
    pcap_fmt_ipv6(data + 24, dip, sizeof(dip));
    size_t end = len;
    if (plen) {
        size_t want = 40 + (size_t)plen;
        if (want < end) end = want;
    }
    const unsigned char* payload = data + 40;
    size_t paylen = end > 40 ? end - 40 : 0;
    int hops = 0;
    while ((nxt == 0 || nxt == 43 || nxt == 60) && hops < 4) {
        hops++;
        if (paylen < 8) return;
        nxt = payload[0];
        size_t hlen = ((size_t)payload[1] + 1) * 8;
        if (hlen > paylen) { payload += paylen; paylen = 0; }
        else { payload += hlen; paylen -= hlen; }
    }
    az_handle_transport(a, nxt, payload, paylen, ts, size, sip, dip);
}

static void az_handle_frame(PAz* a, int linktype, const unsigned char* frame, size_t len,
                            double ts, uint64_t size) {
    a->packet_count++;
    a->total_bytes += (long long)size;
    if (!a->has_first || ts < a->first_ts) { a->first_ts = ts; a->has_first = 1; }
    if (!a->has_last || ts > a->last_ts) { a->last_ts = ts; a->has_last = 1; }
    if (linktype == 1) {
        if (len < 14) return;
        uint16_t etype = p_be16(frame + 12);
        size_t off = 14;
        while ((etype == 0x8100 || etype == 0x88A8) && len >= off + 4) {
            etype = p_be16(frame + off + 2);
            off += 4;
        }
        if (etype == 0x0800) az_handle_ipv4(a, frame + off, len - off, ts, size);
        else if (etype == 0x86DD) az_handle_ipv6(a, frame + off, len - off, ts, size);
        else a->skipped_non_ip++;
    } else if (linktype == 101) {
        if (len > 0) {
            unsigned v = frame[0] >> 4;
            if (v == 4) az_handle_ipv4(a, frame, len, ts, size);
            else if (v == 6) az_handle_ipv6(a, frame, len, ts, size);
        }
    } else if (linktype == 0) {
        if (len >= 4) {
            uint32_t fam = p_le32(frame);
            if (fam == 2) az_handle_ipv4(a, frame + 4, len - 4, ts, size);
            else if (fam == 10 || fam == 24 || fam == 28 || fam == 30)
                az_handle_ipv6(a, frame + 4, len - 4, ts, size);
        }
    } else if (linktype == 113) {
        if (len >= 16) {
            uint16_t proto = p_be16(frame + 14);
            if (proto == 0x0800) az_handle_ipv4(a, frame + 16, len - 16, ts, size);
            else if (proto == 0x86DD) az_handle_ipv6(a, frame + 16, len - 16, ts, size);
        }
    } else {
        a->skipped_non_ip++;
    }
}

static void az_emit_flows(PAz* a) {
    for (int i = 0; i < a->ft.n; i++) {
        PFlow* f = &a->ft.flows[i];
        double dur = f->end_ts - f->start_ts;
        if (dur < 0.0) dur = 0.0;
        char idbuf[64], loc[256];
        char st[40] = { 0 }, et[40] = { 0 }, tw[64];
        snprintf(idbuf, sizeof(idbuf), "pcap-flow-%d", i + 1);
        snprintf(loc, sizeof(loc), "5tuple:%s:%d-%s:%d", f->sip, f->sport, f->dip, f->dport);
        XzFxPcapIsoTs(f->start_ts, 0.0, st, sizeof(st));
        XzFxPcapIsoTs(f->end_ts, 0.0, et, sizeof(et));
        snprintf(tw, sizeof(tw), "%.6f", f->start_ts);
        cJSON* attrs = cJSON_CreateObject();
        cJSON_AddStringToObject(attrs, "proto", f->proto);
        cJSON_AddStringToObject(attrs, "src_ip", f->sip);
        cJSON_AddNumberToObject(attrs, "src_port", f->sport);
        cJSON_AddStringToObject(attrs, "dst_ip", f->dip);
        cJSON_AddNumberToObject(attrs, "dst_port", f->dport);
        cJSON_AddNumberToObject(attrs, "packets", (double)f->packets);
        cJSON_AddNumberToObject(attrs, "bytes", (double)f->bytes);
        cJSON_AddStringToObject(attrs, "start_time", st);
        cJSON_AddStringToObject(attrs, "end_time", et);
        char* drep = XzFxPyFloatRepr(XzFxRound3(dur * 1000.0));
        cJSON_AddItemToObject(attrs, "duration_ms", cJSON_CreateRaw(drep ? drep : "0.0"));
        free(drep);
        XzFxEntity(a->ctx, "flow_event", idbuf, attrs, loc, "packet-header-aggregate",
                   0.95, "parsed", st, tw, NULL, 0);
    }
}

/* ---------------- PCAP / PCAPNG 记录抽取 ---------------- */
static void pcap_free_recs(PRec* recs) { free(recs); }

static int parse_pcap_classic(const unsigned char* data, size_t n, int* linktype,
                              PRec** out_recs, int* out_n, cJSON** out_meta,
                              char* err, int ecap) {
    if (n < 4) { snprintf(err, (size_t)ecap, "file too small"); return 0; }
    int be = 0, nano = 0;
    if (data[0] == 0xD4 && data[1] == 0xC3 && data[2] == 0xB2 && data[3] == 0xA1) { be = 0; nano = 0; }
    else if (data[0] == 0xA1 && data[1] == 0xB2 && data[2] == 0xC3 && data[3] == 0xD4) { be = 1; nano = 0; }
    else if (data[0] == 0x4D && data[1] == 0x3C && data[2] == 0xB2 && data[3] == 0xA1) { be = 0; nano = 1; }
    else if (data[0] == 0xA1 && data[1] == 0xB2 && data[2] == 0x3C && data[3] == 0x4D) { be = 1; nano = 1; }
    else { snprintf(err, (size_t)ecap, "unknown pcap magic"); return 0; }
    if (n < 24) { snprintf(err, (size_t)ecap, "pcap global header truncated"); return 0; }
    uint16_t vmaj = p_u16(data + 4, be);
    uint16_t vmin = p_u16(data + 6, be);
    int32_t snap = (int32_t)p_u32(data + 16, be);
    int32_t net = (int32_t)p_u32(data + 20, be);
    *linktype = (int)net;
    PRec* recs = NULL;
    int nrec = 0, cap = 0;
    size_t p = 24;
    while (p + 16 <= n) {
        uint32_t ts_sec = p_u32(data + p, be);
        uint32_t ts_frac = p_u32(data + p + 4, be);
        uint32_t incl_len = p_u32(data + p + 8, be);
        uint32_t orig_len = p_u32(data + p + 12, be);
        p += 16;
        if (incl_len > 16u * 1024u * 1024u || p + incl_len > n) break;
        if (nrec >= cap) {
            int ncap = cap ? cap * 2 : 64;
            PRec* nr = (PRec*)realloc(recs, (size_t)ncap * sizeof(PRec));
            if (!nr) { free(recs); snprintf(err, (size_t)ecap, "out of memory"); return 0; }
            recs = nr;
            cap = ncap;
        }
        PRec* r = &recs[nrec++];
        r->ts = (double)ts_sec + (nano ? (double)ts_frac / 1e9 : (double)ts_frac / 1e6);
        r->size = orig_len ? orig_len : incl_len;
        r->frame = data + p;
        r->len = incl_len;
        r->linktype = (int)net;
        p += incl_len;
    }
    cJSON* meta = cJSON_CreateObject();
    char vb[32];
    snprintf(vb, sizeof(vb), "%d.%d", (int)vmaj, (int)vmin);
    cJSON_AddStringToObject(meta, "version", vb);
    cJSON_AddNumberToObject(meta, "snaplen", (double)snap);
    cJSON_AddBoolToObject(meta, "nanosecond", nano ? 1 : 0);
    *out_recs = recs;
    *out_n = nrec;
    *out_meta = meta;
    return 1;
}

typedef struct { int linktype; uint32_t snaplen; int tsresol; } PIfc;

static int parse_pcapng(const unsigned char* data, size_t n,
                        PRec** out_recs, int* out_n, cJSON** out_meta,
                        char* err, int ecap) {
    if (n < 12) { snprintf(err, (size_t)ecap, "pcapng too small"); return 0; }
    if (!(data[0] == 0x0a && data[1] == 0x0d && data[2] == 0x0d && data[3] == 0x0a)) {
        snprintf(err, (size_t)ecap, "not pcapng");
        return 0;
    }
    int be = 0;
    if (data[8] == 0x4d && data[9] == 0x3c && data[10] == 0x2b && data[11] == 0x1a) be = 0;
    else if (data[8] == 0x1a && data[9] == 0x2b && data[10] == 0x3c && data[11] == 0x4d) be = 1;
    else { snprintf(err, (size_t)ecap, "bad pcapng byte-order magic"); return 0; }
    PIfc* ifaces = NULL;
    int nif = 0, ifcap = 0;
    PRec* recs = NULL;
    int nrec = 0, cap = 0;
    size_t p = 0;
    while (p + 12 <= n) {
        uint32_t btype = p_u32(data + p, be);
        uint32_t blen = p_u32(data + p + 4, be);
        if (blen < 12 || (blen % 4) != 0 || p + blen > n) break;
        if (btype == 0x0A0D0D0A) {
            const unsigned char* bm = data + p + 8;
            if (bm[0] == 0x4d && bm[1] == 0x3c && bm[2] == 0x2b && bm[3] == 0x1a) be = 0;
            else if (bm[0] == 0x1a && bm[1] == 0x2b && bm[2] == 0x3c && bm[3] == 0x4d) be = 1;
            else break;
        } else if (btype == 1) {
            if (blen >= 20) {
                PIfc ifc;
                ifc.linktype = p_u16(data + p + 8, be);
                ifc.snaplen = p_u32(data + p + 12, be);
                ifc.tsresol = 6;
                size_t q = p + 16;
                size_t endq = p + blen - 4;
                while (q + 4 <= endq) {
                    uint16_t ocode = p_u16(data + q, be);
                    uint16_t olen = p_u16(data + q + 2, be);
                    q += 4;
                    if (ocode == 0) break;
                    if (ocode == 9 && olen >= 1 && q < endq)
                        ifc.tsresol = data[q]; /* 保留最高位（128 表示 2 的幂分辨率） */
                    q += ((size_t)olen + 3) & ~(size_t)3;
                }
                if (nif >= ifcap) {
                    int ncap = ifcap ? ifcap * 2 : 4;
                    PIfc* ni = (PIfc*)realloc(ifaces, (size_t)ncap * sizeof(PIfc));
                    if (!ni) break;
                    ifaces = ni;
                    ifcap = ncap;
                }
                ifaces[nif++] = ifc;
            }
        } else if (btype == 6) {
            if (blen >= 32 && nif > 0) {
                uint32_t iface_id = p_u32(data + p + 8, be);
                uint32_t ts_hi = p_u32(data + p + 12, be);
                uint32_t ts_lo = p_u32(data + p + 16, be);
                uint32_t cap_len = p_u32(data + p + 20, be);
                uint32_t orig_len = p_u32(data + p + 24, be);
                if ((int)iface_id < nif) {
                    PIfc* ifc = &ifaces[iface_id];
                    uint64_t raw_ts = ((uint64_t)ts_hi << 32) | ts_lo;
                    int tsres = ifc->tsresol;
                    double div;
                    if (tsres >= 128) div = pow(2.0, (double)(tsres & 0x7F)); /* 原 1ULL<<127 为移位 UB */
                    else div = pow(10.0, (double)tsres);
                    double ts = div != 0.0 ? (double)raw_ts / div : 0.0;
                    size_t start = p + 28;
                    if (start > n) start = n;
                    size_t flen = cap_len;
                    if (start + flen > n) flen = n - start;
                    if (nrec >= cap) {
                        int ncap = cap ? cap * 2 : 64;
                        PRec* nr = (PRec*)realloc(recs, (size_t)ncap * sizeof(PRec));
                        if (!nr) break;
                        recs = nr;
                        cap = ncap;
                    }
                    PRec* r = &recs[nrec++];
                    r->ts = ts;
                    r->size = orig_len;
                    r->frame = data + start;
                    r->len = flen;
                    r->linktype = ifc->linktype;
                }
            }
        }
        p += blen;
    }
    cJSON* meta = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    for (int i = 0; i < nif; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "linktype", ifaces[i].linktype);
        cJSON_AddNumberToObject(o, "snaplen", (double)ifaces[i].snaplen);
        cJSON_AddNumberToObject(o, "tsresol", ifaces[i].tsresol);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(meta, "interfaces", arr);
    cJSON_AddBoolToObject(meta, "block_count_present", 1);
    free(ifaces);
    *out_recs = recs;
    *out_n = nrec;
    *out_meta = meta;
    return 1;
}

int XzFxRunPcap(XzFxCtx* c, const char* input_path) {
    size_t n = 0;
    int too_large = 0;
    unsigned char* data = XzFxReadFileAll(input_path, &n, 512ULL * 1024 * 1024, &too_large);
    if (!data) {
        if (too_large) XzFxFail(c, "E_BAD_INPUT", "输入文件超过 512MB 解析上限");
        else XzFxFail(c, "E_BAD_INPUT", "无法读取输入文件");
        return 2;
    }
    const char* fmt = NULL;
    int linktype = 1;
    PRec* recs = NULL;
    int nrec = 0;
    cJSON* fmeta = NULL;
    char err[256] = { 0 };
    if (n >= 4 && data[0] == 0x0a && data[1] == 0x0d && data[2] == 0x0d && data[3] == 0x0a) {
        fmt = "pcapng";
        if (!parse_pcapng(data, n, &recs, &nrec, &fmeta, err, sizeof(err))) {
            char msg[400];
            snprintf(msg, sizeof(msg), "不是有效的 pcap/pcapng 文件: %s", err);
            XzFxFail(c, "E_BAD_INPUT", msg);
            free(data);
            return 2;
        }
    } else {
        fmt = "pcap";
        if (!parse_pcap_classic(data, n, &linktype, &recs, &nrec, &fmeta, err, sizeof(err))) {
            char msg[400];
            snprintf(msg, sizeof(msg), "不是有效的 pcap/pcapng 文件: %s", err);
            XzFxFail(c, "E_BAD_INPUT", msg);
            free(data);
            return 2;
        }
    }
    int has_iface = 1;
    if (fmt && strcmp(fmt, "pcapng") == 0) {
        cJSON* ia = cJSON_GetObjectItemCaseSensitive(fmeta, "interfaces");
        if (ia && cJSON_IsArray(ia) && cJSON_GetArraySize(ia) == 0) has_iface = 0;
    }
    if (!has_iface) {
        c->partial = 1;
        XzFxNote(c, "pcapng 未发现 IDB 接口块");
    }
    cJSON* extra = cJSON_CreateObject();
    cJSON_AddNumberToObject(extra, "link_type", linktype);
    cJSON_AddItemToObject(extra, "file_meta", fmeta ? fmeta : cJSON_CreateObject());
    XzFxMeta(c, fmt, extra);

    PAz az;
    memset(&az, 0, sizeof(az));
    az.ctx = c;
    for (int i = 0; i < nrec; i++) {
        if (XzFxCheckDeadline(c)) break;
        az_handle_frame(&az, recs[i].linktype, recs[i].frame, recs[i].len, recs[i].ts, recs[i].size);
    }
    az_flush_http(&az);
    az_emit_flows(&az);
    if (az.skipped_non_ip) XzFxNote(c, "跳过 %d 个非 IP 帧", az.skipped_non_ip);

    cJSON* lim = cJSON_CreateArray();
    cJSON_AddItemToArray(lim, cJSON_CreateString("未解密 TLS/HTTPS（仅统计 flow）"));
    cJSON_AddItemToArray(lim, cJSON_CreateString("未做完整 TCP 流重组（HTTP 按单包载荷摘要）"));
    cJSON_AddItemToArray(lim, cJSON_CreateString("仅识别 80/8080 明文 HTTP"));
    cJSON_AddItemToArray(lim, cJSON_CreateString("pcapng 仅支持最小 SHB/IDB/EPB 块"));
    cJSON* ex2 = cJSON_CreateObject();
    cJSON_AddStringToObject(ex2, "format", fmt ? fmt : "");
    cJSON_AddNumberToObject(ex2, "packets", (double)az.packet_count);
    cJSON_AddNumberToObject(ex2, "bytes", (double)az.total_bytes);
    cJSON_AddNumberToObject(ex2, "flows", az.ft.n);
    cJSON_AddNumberToObject(ex2, "dns_events", az.dns_count);
    cJSON_AddNumberToObject(ex2, "http_events", az.http_count);
    char ft[40] = { 0 }, lt[40] = { 0 };
    if (az.has_first && az.first_ts != 0.0) XzFxPcapIsoTs(az.first_ts, 0.0, ft, sizeof(ft));
    if (az.has_last && az.last_ts != 0.0) XzFxPcapIsoTs(az.last_ts, 0.0, lt, sizeof(lt));
    cJSON_AddStringToObject(ex2, "first_time", ft);
    cJSON_AddStringToObject(ex2, "last_time", lt);
    XzFxSummary(c, lim, ex2);

    for (int i = 0; i < az.npend; i++) {
        free(az.pends[i].method); free(az.pends[i].uri); free(az.pends[i].host); free(az.pends[i].ua);
    }
    free(az.pends);
    free(az.ft.flows);
    free(az.ft.slots);
    free(recs);
    free(data);
    return 0;
}
