/* xz_ingest.c - ingest_parse.py 的纯 C 原生实现（office/pdf/文本/图片/音视频/模型/归档） */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "xz_ingest.h"
#include "xz_util.h"
#include "xz_zip.h"
#include "xz_xml.h"
#include "xz_pdf.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/stat.h>

#define ING_MAX_TEXT (200u * 1024u)
#define ING_MAX_ARCHIVE_LIST 200
#define ING_MAX_ZIP_MEMBER (64u * 1024u * 1024u)

/* ---------------- 文本清理与截断 ---------------- */
static char* ing_clean_text(const char* s) {
    if (!s) return xz_strdup("");
    return xz_clean_text(s, strlen(s), 0);
}

static char* truncate_utf8(const char* s, size_t limit) {
    if (!s) return xz_strdup("");
    size_t len = strlen(s);
    if (len <= limit) return xz_strdup(s);
    size_t cut = limit;
    /* 退回到合法的 UTF-8 字符边界 */
    while (cut > 0 && (((unsigned char)s[cut] & 0xC0) == 0x80)) cut--;
    char* out = (char*)malloc(cut + 1);
    if (!out) return xz_strdup("");
    memcpy(out, s, cut);
    out[cut] = 0;
    /* 若截断点处所在码点的前导字节被包含但后续不完整，上面的回退已避免 */
    return out;
}

/* ---------------- 结果 JSON ---------------- */
static char* make_result_json(int ok, const char* kind, const char* mime, const char* text,
                              cJSON* meta_take, const char* error) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", ok ? 1 : 0);
    cJSON_AddStringToObject(root, "kind", (kind && kind[0]) ? kind : "other");
    cJSON_AddStringToObject(root, "mime", (mime && mime[0]) ? mime : "application/octet-stream");
    char* cleaned = ing_clean_text(text ? text : "");
    char* trunc = truncate_utf8(cleaned ? cleaned : "", ING_MAX_TEXT);
    free(cleaned);
    cJSON_AddStringToObject(root, "text", trunc ? trunc : "");
    free(trunc);
    cJSON* meta = meta_take;
    if (!meta) {
        meta = cJSON_CreateObject();
        cJSON_AddNullToObject(meta, "size_bytes");
    } else if (!cJSON_GetObjectItemCaseSensitive(meta, "size_bytes")) {
        cJSON_AddNullToObject(meta, "size_bytes");
    }
    cJSON_AddItemToObject(root, "meta", meta);
    cJSON_AddStringToObject(root, "error", error ? error : "");
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

/* ---------------- 文本编码读取 ---------------- */
static char* read_text_file(const char* path, char* enc_out, size_t enc_cap) {
    size_t rawlen = 0;
    int trunc = 0;
    unsigned char* raw = xz_read_file(path, 0, &rawlen, &trunc);
    (void)trunc;
    if (!raw) return NULL;
    char* s = xz_decode_text_bytes(raw, rawlen, enc_out, enc_cap);
    free(raw);
    return s;
}

/* ---------------- ZIP 辅助 ---------------- */
/* 读取整个文件并打开 ZIP。返回 0 成功；-1 无法读取/非 ZIP；-2 内存不足 */
static int zip_load(const char* path, XzZip* z, uint8_t** fbuf, size_t* flen) {
    *fbuf = NULL;
    *flen = 0;
    int trunc = 0;
    uint8_t* data = xz_read_file(path, 512u * 1024u * 1024u, flen, &trunc);
    (void)trunc;
    if (!data) return -1;
    if (xz_zip_open(z, data, *flen) != 0) {
        free(data);
        return -1;
    }
    *fbuf = data;
    return 0;
}

static void zip_unload(XzZip* z, uint8_t* fbuf) {
    xz_zip_close(z);
    free(fbuf);
}

/* 从 ZIP 读取成员，将错误映射为 ingest 语义的错误字符串。成功返回 1。 */
static int zip_get_member(XzZip* z, int idx, uint8_t** out, size_t* outlen, char* err, size_t ecap) {
    char zerr[512] = { 0 };
    int rc = xz_zip_read(z, idx, ING_MAX_ZIP_MEMBER, out, outlen, zerr, sizeof(zerr));
    if (rc == 0) return 1;
    if (rc == -1) snprintf(err, ecap, "ZIP 安全校验失败：%s", zerr);
    else if (rc == -3) snprintf(err, ecap, "解析异常：内存不足");
    else snprintf(err, ecap, "文件不是有效的 Office/ZIP 包");
    return 0;
}

/* ---------------- XML 文本收集 ---------------- */
static void xml_collect_texts_rec(XzXmlNode* node, const char* tag, char*** arr, int* n, int* cap) {
    if (!node || node->is_text) return;
    if (node->name && strcmp(node->name, tag) == 0) {
        const char* t = xz_xml_text(node);
        if (t && t[0]) {
            if (*n >= *cap) {
                int nc = *cap ? *cap * 2 : 16;
                char** na = (char**)realloc(*arr, (size_t)nc * sizeof(char*));
                if (na) { *arr = na; *cap = nc; }
            }
            if (*n < *cap) (*arr)[(*n)++] = xz_strdup(t);
        }
    }
    for (int i = 0; i < node->nkids; i++) {
        if (node->kids[i] && !node->kids[i]->is_text) xml_collect_texts_rec(node->kids[i], tag, arr, n, cap);
    }
}

static void free_str_array(char** arr, int n) {
    if (!arr) return;
    for (int i = 0; i < n; i++) free(arr[i]);
    free(arr);
}

static char* join_strings(char** arr, int n, const char* sep) {
    XzBuf b;
    xz_buf_init(&b);
    for (int i = 0; i < n; i++) {
        if (i > 0) xz_buf_puts(&b, sep);
        xz_buf_puts(&b, arr[i] ? arr[i] : "");
    }
    return xz_buf_take(&b);
}

/* 收集 <p> 段落：返回 malloc 段落文本 */
static void xml_collect_para_text(XzXmlNode* node, XzBuf* out) {
    if (!node || node->is_text) return;
    const char* lt = node->name ? node->name : "";
    if (strcmp(lt, "t") == 0) {
        const char* t = xz_xml_text(node);
        if (t && t[0]) xz_buf_puts(out, t);
    } else if (strcmp(lt, "tab") == 0) {
        xz_buf_putc(out, '\t');
    } else if (strcmp(lt, "br") == 0 || strcmp(lt, "cr") == 0) {
        xz_buf_putc(out, '\n');
    }
    for (int i = 0; i < node->nkids; i++) {
        if (node->kids[i] && !node->kids[i]->is_text) xml_collect_para_text(node->kids[i], out);
    }
}

static void xml_collect_paragraphs_rec(XzXmlNode* node, XzBuf* joined, int* first) {
    if (!node || node->is_text) return;
    if (node->name && strcmp(node->name, "p") == 0) {
        XzBuf buf;
        xz_buf_init(&buf);
        xml_collect_para_text(node, &buf);
        if (buf.len > 0) {
            if (!*first) xz_buf_putc(joined, '\n');
            xz_buf_append(joined, buf.p, buf.len);
            *first = 0;
        }
        xz_buf_free(&buf);
    }
    for (int i = 0; i < node->nkids; i++) {
        if (node->kids[i] && !node->kids[i]->is_text) xml_collect_paragraphs_rec(node->kids[i], joined, first);
    }
}

/* ---------------- Office 解析 ---------------- */
static int parse_docx(const char* path, char** text_out, int* paragraphs_out, int* entries_out,
                      char* err, size_t ecap) {
    *text_out = NULL;
    *paragraphs_out = 0;
    if (entries_out) *entries_out = -1;
    XzZip z;
    uint8_t* fbuf = NULL;
    size_t flen = 0;
    if (zip_load(path, &z, &fbuf, &flen) != 0) {
        snprintf(err, ecap, "文件不是有效的 Office/ZIP 包");
        return 0;
    }
    char zerr[512] = { 0 };
    if (xz_zip_check_safety(&z, zerr, sizeof(zerr)) != 0) {
        snprintf(err, ecap, "ZIP 安全校验失败：%s", zerr);
        zip_unload(&z, fbuf);
        return 0;
    }
    int idx = xz_zip_find(&z, "word/document.xml");
    if (idx < 0) {
        if (entries_out) *entries_out = z.n;
        snprintf(err, ecap, "DOCX 缺少 word/document.xml");
        zip_unload(&z, fbuf);
        return 0;
    }
    uint8_t* data = NULL;
    size_t dlen = 0;
    if (!zip_get_member(&z, idx, &data, &dlen, err, ecap)) {
        zip_unload(&z, fbuf);
        return 0;
    }
    zip_unload(&z, fbuf);
    char xerr[256] = { 0 };
    XzXmlNode* root = xz_xml_parse(data, dlen, xerr, sizeof(xerr));
    free(data);
    if (!root) {
        snprintf(err, ecap, "XML 解析失败：%s", xerr[0] ? xerr : "XML 解析失败");
        return 0;
    }
    XzBuf joined;
    xz_buf_init(&joined);
    int first = 1;
    xml_collect_paragraphs_rec(root, &joined, &first);
    xz_xml_free(root);
    char* text = xz_buf_take(&joined);
    int paragraphs = text && text[0] ? 1 : 0;
    if (text) {
        for (const char* p = text; *p; p++) if (*p == '\n') paragraphs++;
    }
    *text_out = text;
    *paragraphs_out = paragraphs;
    return 1;
}

static int slide_num_cmp(const void* a, const void* b) {
    const int* x = (const int*)a;
    const int* y = (const int*)b;
    return (*x < *y) ? -1 : (*x > *y ? 1 : 0);
}

static int parse_pptx(const char* path, char** text_out, int* slides_out, char* err, size_t ecap) {
    *text_out = NULL;
    *slides_out = 0;
    XzZip z;
    uint8_t* fbuf = NULL;
    size_t flen = 0;
    if (zip_load(path, &z, &fbuf, &flen) != 0) {
        snprintf(err, ecap, "文件不是有效的 Office/ZIP 包");
        return 0;
    }
    char zerr[512] = { 0 };
    if (xz_zip_check_safety(&z, zerr, sizeof(zerr)) != 0) {
        snprintf(err, ecap, "ZIP 安全校验失败：%s", zerr);
        zip_unload(&z, fbuf);
        return 0;
    }
    /* 收集 ppt/slides/slide(\d+).xml，按 (number, name) 排序 */
    int n = 0, cap = 0;
    int* idxs = NULL;
    size_t* nums = NULL;
    for (int i = 0; i < z.n; i++) {
        const char* name = z.ents[i].name;
        if (!name) continue;
        const char* prefix = "ppt/slides/slide";
        size_t pl = strlen(prefix);
        if (strncmp(name, prefix, pl) != 0) continue;
        const char* p = name + pl;
        if (!(*p >= '0' && *p <= '9')) continue;
        size_t num = 0;
        while (*p >= '0' && *p <= '9') { num = num * 10 + (size_t)(*p - '0'); p++; }
        if (strcmp(p, ".xml") != 0) continue;
        if (n >= cap) {
            int nc = cap ? cap * 2 : 16;
            int* ni = (int*)realloc(idxs, (size_t)nc * sizeof(int));
            size_t* nn = (size_t*)realloc(nums, (size_t)nc * sizeof(size_t));
            if (!ni || !nn) { free(ni); free(nn); zip_unload(&z, fbuf); snprintf(err, ecap, "解析异常：内存不足"); return 0; }
            idxs = ni; nums = nn; cap = nc;
        }
        idxs[n] = i;
        nums[n] = num;
        n++;
    }
    /* 简单插入排序（按 slide 编号，编号相同保持原顺序） */
    for (int i = 1; i < n; i++) {
        int ti = idxs[i];
        size_t tn = nums[i];
        int j = i - 1;
        while (j >= 0 && nums[j] > tn) {
            idxs[j + 1] = idxs[j];
            nums[j + 1] = nums[j];
            j--;
        }
        idxs[j + 1] = ti;
        nums[j + 1] = tn;
    }
    (void)slide_num_cmp;
    XzBuf joined;
    xz_buf_init(&joined);
    int first_slide = 1;
    for (int s = 0; s < n; s++) {
        uint8_t* data = NULL;
        size_t dlen = 0;
        if (!zip_get_member(&z, idxs[s], &data, &dlen, err, ecap)) {
            free(idxs); free(nums); xz_buf_free(&joined); zip_unload(&z, fbuf);
            return 0;
        }
        char xerr[256] = { 0 };
        XzXmlNode* root = xz_xml_parse(data, dlen, xerr, sizeof(xerr));
        free(data);
        if (!root) {
            snprintf(err, ecap, "XML 解析失败：%s", xerr[0] ? xerr : "XML 解析失败");
            free(idxs); free(nums); xz_buf_free(&joined); zip_unload(&z, fbuf);
            return 0;
        }
        char** parts = NULL;
        int np = 0, capp = 0;
        xml_collect_texts_rec(root, "t", &parts, &np, &capp);
        xz_xml_free(root);
        if (np > 0) {
            if (!first_slide) xz_buf_puts(&joined, "\n\n");
            char* jt = join_strings(parts, np, "\n");
            xz_buf_puts(&joined, jt ? jt : "");
            free(jt);
            first_slide = 0;
        }
        free_str_array(parts, np);
    }
    int slides = n;
    free(idxs);
    free(nums);
    zip_unload(&z, fbuf);
    *text_out = xz_buf_take(&joined);
    *slides_out = slides;
    return 1;
}

static int parse_xlsx(const char* path, char** text_out, int* sheets_out, int* shared_out,
                      char* err, size_t ecap) {
    *text_out = NULL;
    *sheets_out = 0;
    *shared_out = 0;
    XzZip z;
    uint8_t* fbuf = NULL;
    size_t flen = 0;
    if (zip_load(path, &z, &fbuf, &flen) != 0) {
        snprintf(err, ecap, "文件不是有效的 Office/ZIP 包");
        return 0;
    }
    char zerr[512] = { 0 };
    if (xz_zip_check_safety(&z, zerr, sizeof(zerr)) != 0) {
        snprintf(err, ecap, "ZIP 安全校验失败：%s", zerr);
        zip_unload(&z, fbuf);
        return 0;
    }
    char** shared = NULL;
    int nshared = 0, capshared = 0;
    int si = xz_zip_find(&z, "xl/sharedStrings.xml");
    if (si >= 0) {
        uint8_t* data = NULL;
        size_t dlen = 0;
        if (!zip_get_member(&z, si, &data, &dlen, err, ecap)) {
            free_str_array(shared, nshared);
            zip_unload(&z, fbuf);
            return 0;
        }
        char xerr[256] = { 0 };
        XzXmlNode* root = xz_xml_parse(data, dlen, xerr, sizeof(xerr));
        free(data);
        if (!root) {
            snprintf(err, ecap, "XML 解析失败：%s", xerr[0] ? xerr : "XML 解析失败");
            free_str_array(shared, nshared);
            zip_unload(&z, fbuf);
            return 0;
        }
        xml_collect_texts_rec(root, "t", &shared, &nshared, &capshared);
        xz_xml_free(root);
    }
    int sheets = 0;
    int wi = xz_zip_find(&z, "xl/workbook.xml");
    if (wi >= 0) {
        uint8_t* data = NULL;
        size_t dlen = 0;
        if (zip_get_member(&z, wi, &data, &dlen, err, ecap)) {
            char xerr[256] = { 0 };
            XzXmlNode* root = xz_xml_parse(data, dlen, xerr, sizeof(xerr));
            free(data);
            if (root) {
                /* 统计 local_tag == "sheet" 的元素数量 */
                XzXmlNode** stack = (XzXmlNode**)malloc(sizeof(XzXmlNode*) * 256);
                if (stack) {
                    int sp = 0, scap = 256;
                    stack[sp++] = root;
                    while (sp > 0) {
                        XzXmlNode* nd = stack[--sp];
                        if (!nd || nd->is_text) continue;
                        if (nd->name && strcmp(nd->name, "sheet") == 0) sheets++;
                        for (int k = nd->nkids - 1; k >= 0; k--) {
                            if (nd->kids[k] && !nd->kids[k]->is_text) {
                                if (sp >= scap) {
                                    scap *= 2;
                                    XzXmlNode** ns = (XzXmlNode**)realloc(stack, sizeof(XzXmlNode*) * (size_t)scap);
                                    if (!ns) break;
                                    stack = ns;
                                }
                                stack[sp++] = nd->kids[k];
                            }
                        }
                    }
                    free(stack);
                }
                xz_xml_free(root);
            } else {
                sheets = 0;
            }
        } else {
            /* 与脚本一致：workbook 读取失败按异常传播（但脚本仅捕获 XML 解析异常为 0） */
            err[0] = 0;
            sheets = 0;
        }
    }
    zip_unload(&z, fbuf);
    char* text = join_strings(shared, nshared, "\n");
    free_str_array(shared, nshared);
    *text_out = text;
    *sheets_out = sheets;
    *shared_out = nshared;
    return 1;
}

/* ---------------- 极简 HTML 解析 ---------------- */
typedef struct {
    XzBuf parts;
    XzBuf title;
    int skip;
    int in_title;
} HtmlState;

static void html_append_entities(XzBuf* out, const char* s, size_t len) {
    size_t i = 0;
    while (i < len) {
        if (s[i] != '&') { xz_buf_putc(out, s[i]); i++; continue; }
        size_t semi = i + 1;
        size_t maxs = i + 16 < len ? i + 16 : len;
        while (semi < maxs && s[semi] != ';' && s[semi] != '&' && s[semi] != ' ' && s[semi] != '<') semi++;
        if (semi >= len || s[semi] != ';') { xz_buf_putc(out, s[i]); i++; continue; }
        size_t elen = semi - (i + 1);
        const char* ent = s + i + 1;
        if (elen == 3 && memcmp(ent, "amp", 3) == 0) xz_buf_putc(out, '&');
        else if (elen == 2 && memcmp(ent, "lt", 2) == 0) xz_buf_putc(out, '<');
        else if (elen == 2 && memcmp(ent, "gt", 2) == 0) xz_buf_putc(out, '>');
        else if (elen == 4 && memcmp(ent, "quot", 4) == 0) xz_buf_putc(out, '"');
        else if (elen == 4 && memcmp(ent, "apos", 4) == 0) xz_buf_putc(out, '\'');
        else if (elen == 4 && memcmp(ent, "nbsp", 4) == 0) xz_utf8_append_cp(out, 0x00A0);
        else if (elen == 4 && memcmp(ent, "copy", 4) == 0) xz_utf8_append_cp(out, 0x00A9);
        else if (elen == 3 && memcmp(ent, "reg", 3) == 0) xz_utf8_append_cp(out, 0x00AE);
        else if (elen == 5 && memcmp(ent, "trade", 5) == 0) xz_utf8_append_cp(out, 0x2122);
        else if (elen == 6 && memcmp(ent, "hellip", 6) == 0) xz_utf8_append_cp(out, 0x2026);
        else if (elen == 5 && memcmp(ent, "mdash", 5) == 0) xz_utf8_append_cp(out, 0x2014);
        else if (elen == 5 && memcmp(ent, "ndash", 5) == 0) xz_utf8_append_cp(out, 0x2013);
        else if (elen == 6 && memcmp(ent, "ldquo", 6) == 0) xz_utf8_append_cp(out, 0x201C);
        else if (elen == 6 && memcmp(ent, "rdquo", 6) == 0) xz_utf8_append_cp(out, 0x201D);
        else if (elen == 6 && memcmp(ent, "lsquo", 6) == 0) xz_utf8_append_cp(out, 0x2018);
        else if (elen == 6 && memcmp(ent, "rsquo", 6) == 0) xz_utf8_append_cp(out, 0x2019);
        else if (elen == 6 && memcmp(ent, "middot", 6) == 0) xz_utf8_append_cp(out, 0x00B7);
        else if (elen == 5 && memcmp(ent, "times", 5) == 0) xz_utf8_append_cp(out, 0x00D7);
        else if (elen == 4 && memcmp(ent, "deg", 4) == 0) xz_utf8_append_cp(out, 0x00B0);
        else if (elen == 1 && ent[0] == '#') {
            /* &#; 不合法，原样输出 */
            xz_buf_append(out, s + i, semi + 1 - i);
        } else if (elen >= 2 && ent[0] == '#') {
            uint32_t cp = 0;
            int ok = 0;
            if (ent[1] == 'x' || ent[1] == 'X') {
                for (size_t k = 2; k < elen; k++) {
                    char c = ent[k];
                    int v;
                    if (c >= '0' && c <= '9') v = c - '0';
                    else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
                    else { ok = 0; break; }
                    cp = cp * 16 + (uint32_t)v;
                    ok = 1;
                }
            } else {
                for (size_t k = 1; k < elen; k++) {
                    char c = ent[k];
                    if (c < '0' || c > '9') { ok = 0; break; }
                    cp = cp * 10 + (uint32_t)(c - '0');
                    ok = 1;
                }
            }
            if (ok && cp > 0) xz_utf8_append_cp(out, cp);
            else xz_buf_append(out, s + i, semi + 1 - i);
        } else {
            xz_buf_append(out, s + i, semi + 1 - i);
        }
        i = semi + 1;
    }
}

static int ci_starts_with(const char* s, size_t len, const char* tok) {
    size_t tl = strlen(tok);
    if (len < tl) return 0;
    for (size_t i = 0; i < tl; i++) {
        char a = s[i], b = tok[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static void html_start_tag(HtmlState* st, const char* tag) {
    if (strcmp(tag, "script") == 0 || strcmp(tag, "style") == 0 || strcmp(tag, "noscript") == 0) {
        st->skip++;
    } else if (strcmp(tag, "title") == 0) {
        st->in_title = 1;
    } else if (strcmp(tag, "p") == 0 || strcmp(tag, "div") == 0 || strcmp(tag, "br") == 0 ||
               strcmp(tag, "li") == 0 || strcmp(tag, "tr") == 0 ||
               strcmp(tag, "h1") == 0 || strcmp(tag, "h2") == 0 || strcmp(tag, "h3") == 0 ||
               strcmp(tag, "h4") == 0 || strcmp(tag, "h5") == 0 || strcmp(tag, "h6") == 0) {
        xz_buf_putc(&st->parts, '\n');
    }
}

static void html_end_tag(HtmlState* st, const char* tag) {
    if ((strcmp(tag, "script") == 0 || strcmp(tag, "style") == 0 || strcmp(tag, "noscript") == 0) && st->skip > 0) {
        st->skip--;
    } else if (strcmp(tag, "title") == 0) {
        st->in_title = 0;
    } else if (strcmp(tag, "p") == 0 || strcmp(tag, "div") == 0 || strcmp(tag, "li") == 0 || strcmp(tag, "tr") == 0) {
        xz_buf_putc(&st->parts, '\n');
    }
}

static char* html_cleanup(const char* s) {
    /* 规则 1: [ \t]+\n -> \n；规则 2: \n{3,} -> \n\n；规则 3: strip 首尾空白 */
    XzBuf a, b;
    xz_buf_init(&a);
    xz_buf_init(&b);
    size_t len = strlen(s);
    size_t i = 0;
    while (i < len) {
        if (s[i] == ' ' || s[i] == '\t') {
            size_t j = i;
            while (j < len && (s[j] == ' ' || s[j] == '\t')) j++;
            if (j < len && s[j] == '\n') { i = j; continue; }
            xz_buf_append(&a, s + i, j - i);
            i = j;
        } else {
            xz_buf_putc(&a, s[i]);
            i++;
        }
    }
    const char* t = a.p ? a.p : "";
    size_t tl = a.len;
    i = 0;
    while (i < tl) {
        if (t[i] == '\n') {
            size_t j = i;
            while (j < tl && t[j] == '\n') j++;
            size_t cnt = j - i;
            if (cnt >= 3) { xz_buf_puts(&b, "\n\n"); }
            else if (cnt == 2) xz_buf_puts(&b, "\n\n");
            else xz_buf_putc(&b, '\n');
            i = j;
        } else {
            xz_buf_putc(&b, t[i]);
            i++;
        }
    }
    xz_buf_free(&a);
    char* res = xz_trim_ws(xz_buf_cstr(&b));
    xz_buf_free(&b);
    return res ? res : xz_strdup("");
}

static int parse_html(const char* path, char** text_out, char* enc_out, size_t enc_cap,
                      char** title_out, char* err, size_t ecap) {
    (void)err; (void)ecap;
    *text_out = NULL;
    *title_out = NULL;
    char* raw = read_text_file(path, enc_out, enc_cap);
    if (!raw) { snprintf(err, ecap, "解析异常：读取文件失败"); return 0; }
    HtmlState st;
    memset(&st, 0, sizeof(st));
    xz_buf_init(&st.parts);
    xz_buf_init(&st.title);
    const char* s = raw;
    size_t n = strlen(raw);
    size_t i = 0;
    while (i < n) {
        if (s[i] != '<') {
            size_t j = i;
            while (j < n && s[j] != '<') j++;
            if (!st.skip) {
                XzBuf seg;
                xz_buf_init(&seg);
                html_append_entities(&seg, s + i, j - i);
                if (seg.len) {
                    xz_buf_append(&st.parts, seg.p, seg.len);
                    if (st.in_title) xz_buf_append(&st.title, seg.p, seg.len);
                }
                xz_buf_free(&seg);
            }
            i = j;
            continue;
        }
        /* 处理标签 */
        if (i + 3 < n && s[i + 1] == '!' && s[i + 2] == '-' && s[i + 3] == '-') {
            size_t j = i + 4;
            while (j + 2 < n && !(s[j] == '-' && s[j + 1] == '-' && s[j + 2] == '>')) j++;
            i = (j + 2 < n) ? j + 3 : n;
            continue;
        }
        if (i + 1 < n && (s[i + 1] == '!' || s[i + 1] == '?')) {
            size_t j = i + 2;
            while (j < n && s[j] != '>') j++;
            i = j < n ? j + 1 : n;
            continue;
        }
        if (i + 1 < n && s[i + 1] == '/') {
            size_t j = i + 2;
            char tag[64];
            size_t tl = 0;
            while (j < n && s[j] != '>' && s[j] != ' ' && s[j] != '\t' && s[j] != '\n' && s[j] != '\r' && s[j] != '/') {
                if (tl + 1 < sizeof(tag)) {
                    char c = s[j];
                    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                    tag[tl++] = c;
                }
                j++;
            }
            tag[tl] = 0;
            while (j < n && s[j] != '>') j++;
            i = j < n ? j + 1 : n;
            html_end_tag(&st, tag);
            continue;
        }
        if (i + 1 < n && ((s[i + 1] >= 'a' && s[i + 1] <= 'z') || (s[i + 1] >= 'A' && s[i + 1] <= 'Z'))) {
            size_t j = i + 1;
            char tag[64];
            size_t tl = 0;
            while (j < n && s[j] != '>' && s[j] != ' ' && s[j] != '\t' && s[j] != '\n' && s[j] != '\r' && s[j] != '/') {
                if (tl + 1 < sizeof(tag)) {
                    char c = s[j];
                    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                    tag[tl++] = c;
                }
                j++;
            }
            tag[tl] = 0;
            int self_close = 0;
            int in_q = 0;
            char qchar = 0;
            while (j < n) {
                char c = s[j];
                if (in_q) {
                    if (c == qchar) in_q = 0;
                } else if (c == '"' || c == '\'') {
                    in_q = 1; qchar = c;
                } else if (c == '>') {
                    if (j > i + 1 && s[j - 1] == '/') self_close = 1;
                    break;
                }
                j++;
            }
            i = j < n ? j + 1 : n;
            html_start_tag(&st, tag);
            if (self_close) html_end_tag(&st, tag);
            /* 原始文本标签（script/style/noscript）：跳过内容到对应结束标签 */
            if (!self_close && (strcmp(tag, "script") == 0 || strcmp(tag, "style") == 0 || strcmp(tag, "noscript") == 0)) {
                char close_tok[80];
                snprintf(close_tok, sizeof(close_tok), "</%s", tag);
                while (i < n) {
                    if (s[i] == '<' && ci_starts_with(s + i, n - i, close_tok)) break;
                    i++;
                }
            }
            continue;
        }
        /* 孤立 '<' 按文本处理 */
        if (!st.skip) xz_buf_putc(&st.parts, '<');
        i++;
    }
    free(raw);
    char* text = html_cleanup(st.parts.p ? st.parts.p : "");
    char* title = xz_trim_ws(st.title.p ? st.title.p : "");
    xz_buf_free(&st.parts);
    xz_buf_free(&st.title);
    if (title && title[0]) {
        /* 截断到 200 个字符 */
        size_t cps = 0, k = 0;
        size_t tlen = strlen(title);
        while (k < tlen && cps < 200) {
            uint32_t cp;
            int step = xz_utf8_decode(title + k, title + tlen, &cp);
            if (step <= 0) break;
            k += (size_t)step;
            cps++;
        }
        title[k] = 0;
        *title_out = title;
    } else {
        free(title);
    }
    *text_out = text;
    return 1;
}

/* ---------------- CSV / JSON ---------------- */
static int parse_csv_stats(const char* text, size_t len, int* rows_out, int* cols_out) {
    size_t i = 0;
    int rows = 0, cols = 0;
    while (i < len && rows < 200000) {
        int fields = 0;
        for (;;) {
            fields++;
            if (i < len && text[i] == '"') {
                i++;
                while (i < len) {
                    if (text[i] == '"') {
                        if (i + 1 < len && text[i + 1] == '"') { i += 2; continue; }
                        i++;
                        break;
                    }
                    i++;
                }
                while (i < len && text[i] != ',' && text[i] != '\n' && text[i] != '\r') i++;
            } else {
                while (i < len && text[i] != ',' && text[i] != '\n' && text[i] != '\r') i++;
            }
            if (i >= len) break;
            if (text[i] == ',') { i++; continue; }
            if (text[i] == '\r') { i++; if (i < len && text[i] == '\n') i++; }
            else i++;
            break;
        }
        if (rows == 0) cols = fields;
        rows++;
    }
    *rows_out = rows;
    *cols_out = cols;
    return 1;
}

static char* json_top_type(const char* trimmed) {
    if (!trimmed || !trimmed[0]) return NULL;
    char c = trimmed[0];
    if (c == '{') return xz_strdup("dict");
    if (c == '[') return xz_strdup("list");
    if (c == '"') return xz_strdup("str");
    if (strncmp(trimmed, "true", 4) == 0 || strncmp(trimmed, "false", 5) == 0) return xz_strdup("bool");
    if (strncmp(trimmed, "null", 4) == 0) return xz_strdup("NoneType");
    if (c == '-' || (c >= '0' && c <= '9')) {
        const char* p = trimmed;
        int is_float = 0;
        while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            if (*p == '.' || *p == 'e' || *p == 'E') is_float = 1;
            p++;
        }
        return xz_strdup(is_float ? "float" : "int");
    }
    return xz_strdup("unknown");
}

/* ---------------- WAV 元数据 ---------------- */
static void parse_wav_meta(const char* path, cJSON* meta) {
    size_t len = 0;
    int trunc = 0;
    unsigned char* d = xz_read_file(path, 256u * 1024u * 1024u, &len, &trunc);
    (void)trunc;
    if (!d) return;
    if (len < 12 || memcmp(d, "RIFF", 4) != 0 || memcmp(d + 8, "WAVE", 4) != 0) { free(d); return; }
    int channels = 0, bits = 0, fmt = 0;
    uint32_t rate = 0;
    uint64_t data_size = 0;
    int have_fmt = 0, have_data = 0;
    size_t pos = 12;
    while (pos + 8 <= len) {
        const unsigned char* cid = d + pos;
        uint32_t csize = (uint32_t)d[pos + 4] | ((uint32_t)d[pos + 5] << 8) | ((uint32_t)d[pos + 6] << 16) | ((uint32_t)d[pos + 7] << 24);
        size_t body = pos + 8;
        if (memcmp(cid, "fmt ", 4) == 0 && csize >= 16 && body + 16 <= len) {
            fmt = d[body] | (d[body + 1] << 8);
            channels = d[body + 2] | (d[body + 3] << 8);
            rate = (uint32_t)d[body + 4] | ((uint32_t)d[body + 5] << 8) | ((uint32_t)d[body + 6] << 16) | ((uint32_t)d[body + 7] << 24);
            bits = d[body + 14] | (d[body + 15] << 8);
            have_fmt = 1;
        } else if (memcmp(cid, "data", 4) == 0) {
            data_size = csize;
            have_data = 1;
        }
        if (have_fmt && have_data) break;
        size_t adv = (size_t)csize + (csize & 1);
        if (body > len || adv > len - body) break;
        pos = body + adv; /* adv==0 时 pos 仍严格增大（body = pos+8） */
    }
    free(d);
    if (!have_fmt || !have_data) return;
    if (!(fmt == 1 || fmt == 0xFFFE)) return;
    int sampwidth = (bits + 7) / 8;
    if (channels <= 0 || rate == 0 || sampwidth <= 0) return;
    double frames = (double)data_size / ((double)channels * (double)sampwidth);
    double duration = frames / (double)rate;
    /* Python round(duration, 2) */
    double rounded = (double)((long long)(duration * 100.0 + (duration >= 0 ? 0.5 : -0.5))) / 100.0;
    cJSON_AddNumberToObject(meta, "duration", rounded);
    cJSON_AddNumberToObject(meta, "channels", channels);
    cJSON_AddNumberToObject(meta, "sample_rate", (double)rate);
}

/* ---------------- sniff / 扩展名表 ---------------- */
typedef struct { const char* ext; const char* mime; } ExtMime;
static const ExtMime g_mime_by_ext[] = {
    { "pdf", "application/pdf" },
    { "docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document" },
    { "pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation" },
    { "xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet" },
    { "txt", "text/plain" }, { "log", "text/plain" },
    { "md", "text/markdown" }, { "markdown", "text/markdown" },
    { "html", "text/html" }, { "htm", "text/html" },
    { "csv", "text/csv" }, { "json", "application/json" },
    { "mp3", "audio/mpeg" }, { "wav", "audio/wav" }, { "m4a", "audio/mp4" },
    { "aac", "audio/aac" }, { "flac", "audio/flac" }, { "ogg", "audio/ogg" },
    { "mp4", "video/mp4" }, { "mov", "video/quicktime" }, { "avi", "video/x-msvideo" },
    { "mkv", "video/x-matroska" }, { "webm", "video/webm" },
    { "zip", "application/zip" }, { "rar", "application/vnd.rar" },
    { "7z", "application/x-7z-compressed" }, { "gz", "application/gzip" },
    { "tar", "application/x-tar" },
    { NULL, NULL }
};
static const char* mime_by_ext(const char* ext) {
    for (int i = 0; g_mime_by_ext[i].ext; i++) {
        if (strcmp(ext, g_mime_by_ext[i].ext) == 0) return g_mime_by_ext[i].mime;
    }
    return NULL;
}

static const char* kind_for_ext(const char* ext) {
    if (strcmp(ext, "txt") == 0 || strcmp(ext, "log") == 0) return "text";
    if (strcmp(ext, "md") == 0 || strcmp(ext, "markdown") == 0) return "markdown";
    if (strcmp(ext, "html") == 0 || strcmp(ext, "htm") == 0) return "html";
    if (strcmp(ext, "csv") == 0) return "csv";
    if (strcmp(ext, "json") == 0) return "json";
    if (strcmp(ext, "pdf") == 0) return "pdf";
    if (strcmp(ext, "docx") == 0) return "docx";
    if (strcmp(ext, "pptx") == 0) return "pptx";
    if (strcmp(ext, "xlsx") == 0) return "xlsx";
    if (strcmp(ext, "png") == 0 || strcmp(ext, "jpg") == 0 || strcmp(ext, "jpeg") == 0 ||
        strcmp(ext, "gif") == 0 || strcmp(ext, "bmp") == 0 || strcmp(ext, "webp") == 0 ||
        strcmp(ext, "tif") == 0 || strcmp(ext, "tiff") == 0) return "image";
    if (strcmp(ext, "mp3") == 0 || strcmp(ext, "wav") == 0 || strcmp(ext, "m4a") == 0 ||
        strcmp(ext, "aac") == 0 || strcmp(ext, "flac") == 0 || strcmp(ext, "ogg") == 0) return "audio";
    if (strcmp(ext, "mp4") == 0 || strcmp(ext, "mov") == 0 || strcmp(ext, "avi") == 0 ||
        strcmp(ext, "mkv") == 0 || strcmp(ext, "webm") == 0) return "video";
    if (strcmp(ext, "zip") == 0 || strcmp(ext, "rar") == 0 || strcmp(ext, "7z") == 0 ||
        strcmp(ext, "gz") == 0 || strcmp(ext, "tar") == 0 || strcmp(ext, "bz2") == 0 ||
        strcmp(ext, "xz") == 0) return "archive";
    if (strcmp(ext, "ply") == 0 || strcmp(ext, "glb") == 0 || strcmp(ext, "gltf") == 0 ||
        strcmp(ext, "obj") == 0 || strcmp(ext, "fbx") == 0 || strcmp(ext, "stl") == 0) return "model";
    return NULL;
}

static void sniff_kind_mime(const unsigned char* h, size_t hn, const char** kind, const char** mime) {
    *kind = NULL;
    *mime = "";
    if (hn >= 4 && memcmp(h, "%PDF", 4) == 0) { *kind = "pdf"; *mime = "application/pdf"; return; }
    if (hn >= 4 && memcmp(h, "PK\x03\x04", 4) == 0) { *kind = "archive"; *mime = "application/zip"; return; }
    if (hn >= 8 && memcmp(h, "\x89PNG\r\n\x1a\n", 8) == 0) { *kind = "image"; *mime = "image/png"; return; }
    if (hn >= 3 && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF) { *kind = "image"; *mime = "image/jpeg"; return; }
    if (hn >= 4 && memcmp(h, "GIF8", 4) == 0) { *kind = "image"; *mime = "image/gif"; return; }
    if (hn >= 2 && h[0] == 'B' && h[1] == 'M') { *kind = "image"; *mime = "image/bmp"; return; }
    if (hn >= 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WAVE", 4) == 0) { *kind = "audio"; *mime = "audio/wav"; return; }
    if (hn >= 4 && ((h[0] == 'I' && h[1] == 'I' && h[2] == 0x2A && h[3] == 0) ||
                    (h[0] == 'M' && h[1] == 'M' && h[2] == 0 && h[3] == 0x2A))) { *kind = "image"; *mime = "image/tiff"; return; }
    if ((hn >= 3 && memcmp(h, "ID3", 3) == 0) ||
        (hn >= 2 && ((h[0] == 0xFF && h[1] == 0xFB) || (h[0] == 0xFF && h[1] == 0xF3)))) { *kind = "audio"; *mime = "audio/mpeg"; return; }
    if (hn >= 4 && memcmp(h, "OggS", 4) == 0) { *kind = "audio"; *mime = "audio/ogg"; return; }
    if (hn >= 4 && memcmp(h, "fLaC", 4) == 0) { *kind = "audio"; *mime = "audio/flac"; return; }
    if (hn >= 12 && memcmp(h + 4, "ftyp", 4) == 0) { *kind = "video"; *mime = "video/mp4"; return; }
    if (hn >= 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "AVI ", 4) == 0) { *kind = "video"; *mime = "video/x-msvideo"; return; }
}

static const char* detect_zip_office(const char* path) {
    XzZip z;
    uint8_t* fbuf = NULL;
    size_t flen = 0;
    if (zip_load(path, &z, &fbuf, &flen) != 0) return NULL;
    char zerr[256];
    if (xz_zip_check_safety(&z, zerr, sizeof(zerr)) != 0) {
        zip_unload(&z, fbuf);
        return NULL;
    }
    const char* res = NULL;
    if (xz_zip_has_prefix(&z, "word/")) res = "docx";
    else if (xz_zip_has_prefix(&z, "ppt/")) res = "pptx";
    else if (xz_zip_has_prefix(&z, "xl/")) res = "xlsx";
    zip_unload(&z, fbuf);
    return res;
}

/* ---------------- 模型 / 归档 ---------------- */
static void parse_model_meta(const char* path, const char* ext, cJSON* meta) {
    cJSON_AddStringToObject(meta, "model_format", ext);
    if (strcmp(ext, "ply") == 0) {
        size_t n = 0;
        int trunc = 0;
        unsigned char* head = xz_read_file(path, 2048, &n, &trunc);
        (void)trunc;
        if (head) {
            char* h = xz_latin1_to_utf8(head, n);
            free(head);
            if (h) {
                char* endh = strstr(h, "end_header");
                if (endh) *endh = 0;
                /* 截断到 1200 个字符 */
                size_t cps = 0, k = 0, hl = strlen(h);
                while (k < hl && cps < 1200) {
                    uint32_t cp;
                    int step = xz_utf8_decode(h + k, h + hl, &cp);
                    if (step <= 0) break;
                    k += (size_t)step;
                    cps++;
                }
                h[k] = 0;
                cJSON_AddStringToObject(meta, "ply_header", h);
                /* 查找 element vertex <digits> */
                const char* p = h;
                while ((p = strstr(p, "element vertex")) != NULL) {
                    const char* q = p + 14;
                    if (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') {
                        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
                        if (*q >= '0' && *q <= '9') {
                            long long v = 0;
                            while (*q >= '0' && *q <= '9') { v = v * 10 + (*q - '0'); q++; }
                            cJSON_AddNumberToObject(meta, "vertices", (double)v);
                            break;
                        }
                    }
                    p++;
                }
                free(h);
            }
        }
    }
}

/* ---------------- 主解析 ---------------- */
char* XzIngestParseJson(const char* path) {
    if (!path || !path[0]) {
        return make_result_json(0, "other", "application/octet-stream", "",
                                NULL, "缺少文件路径参数");
    }
    struct stat stbuf;
    if (stat(path, &stbuf) != 0 ||
#ifdef _MSC_VER
        (stbuf.st_mode & _S_IFDIR) != 0
#else
        S_ISDIR(stbuf.st_mode)
#endif
    ) {
        char* e = NULL;
        {
            XzBuf b;
            xz_buf_init(&b);
            xz_buf_printf(&b, "文件不存在：%s", path);
            e = xz_buf_take(&b);
        }
        char* js = make_result_json(0, "other", "application/octet-stream", "", NULL, e);
        free(e);
        return js;
    }
    long long size = (long long)stbuf.st_size;
    char ext[32];
    xz_get_ext_lower(path, ext, sizeof(ext));
    if (strcmp(ext, "doc") == 0 || strcmp(ext, "xls") == 0 || strcmp(ext, "ppt") == 0) {
        cJSON* meta = cJSON_CreateObject();
        cJSON_AddNumberToObject(meta, "size_bytes", (double)size);
        cJSON_AddStringToObject(meta, "legacy_office", ext);
        char* e = NULL;
        {
            XzBuf b;
            xz_buf_init(&b);
            xz_buf_printf(&b, "不支持旧版 Office（%s），请另存为 docx/pptx/xlsx", ext);
            e = xz_buf_take(&b);
        }
        char* js = make_result_json(0, "other", "application/octet-stream", "", meta, e);
        free(e);
        return js;
    }
    const char* kind = kind_for_ext(ext);
    const char* mime = mime_by_ext(ext);
    if (!mime) mime = "";
    unsigned char head[64];
    size_t hn = 0;
    {
        FILE* f = fopen(path, "rb");
        if (f) { hn = fread(head, 1, sizeof(head), f); fclose(f); }
    }
    const char* skind = NULL;
    const char* smime = "";
    sniff_kind_mime(head, hn, &skind, &smime);
    if (skind && (kind == NULL || (strcmp(skind, kind) != 0 &&
                   (strcmp(skind, "pdf") == 0 || strcmp(skind, "image") == 0 ||
                    strcmp(skind, "audio") == 0 || strcmp(skind, "video") == 0)))) {
        kind = skind;
        mime = (smime && smime[0]) ? smime : mime;
    }
    if (!kind) {
        if (skind) {
            kind = skind;
            mime = smime;
        } else {
            unsigned char sample[4096];
            size_t sn = 0;
            FILE* f = fopen(path, "rb");
            if (f) { sn = fread(sample, 1, sizeof(sample), f); fclose(f); }
            int has_nul = 0;
            for (size_t i = 0; i < sn; i++) if (sample[i] == 0) { has_nul = 1; break; }
            if (sn > 0 && !has_nul) { kind = "text"; mime = "text/plain"; }
            else kind = "other";
        }
        if (strcmp(kind, "archive") == 0) {
            const char* office = detect_zip_office(path);
            if (office) {
                kind = office;
                const char* om = mime_by_ext(office);
                mime = om ? om : "application/zip";
            }
        }
    }
    if (!mime || !mime[0]) {
        const char* km = mime_by_ext(kind);
        mime = km ? km : "application/octet-stream";
    }

    cJSON* meta = cJSON_CreateObject();
    cJSON_AddNumberToObject(meta, "size_bytes", (double)size);
    char extmime[64] = { 0 };
    char* text = xz_strdup("");
    char err[1024] = { 0 };
    int ok = 1;

    if (strcmp(kind, "docx") == 0) {
        char* t = NULL;
        int paragraphs = 0;
        int entries = -1;
        if (parse_docx(path, &t, &paragraphs, &entries, err, sizeof(err))) {
            free(text); text = t ? t : xz_strdup("");
            cJSON_AddNumberToObject(meta, "paragraphs", paragraphs);
        } else {
            ok = 0;
            if (entries >= 0) cJSON_AddNumberToObject(meta, "entries", entries);
        }
    } else if (strcmp(kind, "pptx") == 0) {
        char* t = NULL;
        int slides = 0;
        if (parse_pptx(path, &t, &slides, err, sizeof(err))) {
            free(text); text = t ? t : xz_strdup("");
            cJSON_AddNumberToObject(meta, "slides", slides);
        } else ok = 0;
    } else if (strcmp(kind, "xlsx") == 0) {
        char* t = NULL;
        int sheets = 0, shared = 0;
        if (parse_xlsx(path, &t, &sheets, &shared, err, sizeof(err))) {
            free(text); text = t ? t : xz_strdup("");
            cJSON_AddNumberToObject(meta, "sheets", sheets);
            cJSON_AddNumberToObject(meta, "shared_strings", shared);
        } else ok = 0;
    } else if (strcmp(kind, "pdf") == 0) {
        size_t flen = 0;
        int trunc = 0;
        unsigned char* data = xz_read_file(path, 512u * 1024u * 1024u, &flen, &trunc);
        (void)trunc;
        if (!data) {
            ok = 0;
            snprintf(err, sizeof(err), "pdftotext 调用失败：无法读取文件");
        } else {
            char** pages = NULL;
            int np = 0;
            char perr[256] = { 0 };
            if (xz_pdf_extract_text(data, flen, &pages, &np, perr, sizeof(perr)) != 0) {
                ok = 0;
                snprintf(err, sizeof(err), "pdftotext 解析失败：%s", perr[0] ? perr : "无法解析 PDF");
            } else {
                XzBuf b;
                xz_buf_init(&b);
                for (int i = 0; i < np; i++) {
                    xz_buf_puts(&b, pages[i] ? pages[i] : "");
                    xz_buf_putc(&b, '\f');
                }
                free(text);
                text = xz_buf_take(&b);
                int pcnt = 0;
                for (const char* p = text; *p; p++) if (*p == '\f') pcnt++;
                if (pcnt == 0) {
                    char* tw = xz_trim_ws(text);
                    if (tw && tw[0]) pcnt = 1;
                    free(tw);
                }
                cJSON_AddNumberToObject(meta, "pages", pcnt);
                xz_pdf_free_pages(pages, np);
            }
            free(data);
        }
    } else if (strcmp(kind, "html") == 0) {
        char enc[32] = { 0 };
        char* t = NULL;
        char* title = NULL;
        if (parse_html(path, &t, enc, sizeof(enc), &title, err, sizeof(err))) {
            free(text); text = t ? t : xz_strdup("");
            cJSON_AddStringToObject(meta, "encoding", enc);
            if (title && title[0]) cJSON_AddStringToObject(meta, "title", title);
        } else ok = 0;
        free(title);
    } else if (strcmp(kind, "markdown") == 0 || strcmp(kind, "text") == 0) {
        char enc[32] = { 0 };
        char* t = read_text_file(path, enc, sizeof(enc));
        if (t) {
            free(text); text = t;
            cJSON_AddStringToObject(meta, "encoding", enc);
        } else {
            ok = 0;
            snprintf(err, sizeof(err), "解析异常：读取文件失败");
        }
    } else if (strcmp(kind, "csv") == 0) {
        char enc[32] = { 0 };
        char* t = read_text_file(path, enc, sizeof(enc));
        if (t) {
            int rows = 0, cols = 0;
            parse_csv_stats(t, strlen(t), &rows, &cols);
            free(text); text = t;
            cJSON_AddNumberToObject(meta, "rows", rows);
            cJSON_AddNumberToObject(meta, "cols", cols);
            cJSON_AddStringToObject(meta, "encoding", enc);
        } else {
            ok = 0;
            snprintf(err, sizeof(err), "解析异常：读取文件失败");
        }
    } else if (strcmp(kind, "json") == 0) {
        char enc[32] = { 0 };
        char* t = read_text_file(path, enc, sizeof(enc));
        if (t) {
            free(text); text = t;
            cJSON_AddStringToObject(meta, "encoding", enc);
            char* trimmed = xz_trim_ws(t);
            const char* parse_end = NULL;
            cJSON* jv = cJSON_ParseWithOpts(t, &parse_end, 0);
            int valid = 0;
            if (jv) {
                /* 检查剩余仅空白 */
                const char* rest = parse_end ? parse_end : t + strlen(t);
                char* rw = xz_trim_ws(rest);
                if (!rw || !rw[0]) valid = 1;
                free(rw);
            }
            if (valid) {
                char* tt = json_top_type(trimmed ? trimmed : "");
                if (tt) cJSON_AddStringToObject(meta, "top_type", tt);
                free(tt);
                if (jv && (cJSON_IsObject(jv) || cJSON_IsArray(jv))) {
                    cJSON_AddNumberToObject(meta, "items", cJSON_GetArraySize(jv));
                }
            } else {
                size_t off = 0;
                if (parse_end && parse_end >= t && parse_end <= t + strlen(t)) off = (size_t)(parse_end - t);
                else if (jv) off = strlen(t);
                if (jv) {
                    /* 跳过 extra data 前的空白，定位到第一个多余字符（与 Python 报错列一致） */
                    while (t[off] == ' ' || t[off] == '\t' || t[off] == '\n' || t[off] == '\r') off++;
                }
                int line = 1, col = 1;
                for (size_t i = 0; i < off && t[i]; i++) {
                    if (t[i] == '\n') { line++; col = 1; }
                    else col++;
                }
                char msg[160];
                if (jv) {
                    snprintf(msg, sizeof(msg), "Extra data: line %d column %d (char %zu)", line, col, off);
                } else {
                    snprintf(msg, sizeof(msg), "Expecting value: line %d column %d (char %zu)", line, col, off);
                }
                cJSON_AddStringToObject(meta, "invalid", msg);
            }
            if (jv) cJSON_Delete(jv);
            free(trimmed);
        } else {
            ok = 0;
            snprintf(err, sizeof(err), "解析异常：读取文件失败");
        }
    } else if (strcmp(kind, "image") == 0) {
        static const ExtMime img_mimes[] = {
            { "png", "image/png" }, { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" },
            { "gif", "image/gif" }, { "bmp", "image/bmp" },
            { "webp", "image/webp" }, { "tif", "image/tiff" }, { "tiff", "image/tiff" },
            { NULL, NULL }
        };
        const char* im = NULL;
        for (int i = 0; img_mimes[i].ext; i++) {
            if (strcmp(ext, img_mimes[i].ext) == 0) { im = img_mimes[i].mime; break; }
        }
        if (!im) {
            if (smime && smime[0]) im = smime;
            else {
                snprintf(extmime, sizeof(extmime), "image/%s", ext[0] ? ext : "octet-stream");
                im = extmime;
            }
        }
        mime = im;
        cJSON_AddBoolToObject(meta, "ocr", 0);
        /* 鸿蒙端无 tesseract，图片 OCR 由入库链路的视觉分析完成；此处保持 ocr=false */
    } else if (strcmp(kind, "audio") == 0) {
        parse_wav_meta(path, meta);
    } else if (strcmp(kind, "video") == 0) {
        /* 仅元数据 */
    } else if (strcmp(kind, "model") == 0) {
        mime = "application/octet-stream";
        parse_model_meta(path, ext, meta);
        free(text);
        text = xz_strdup("三维模型/3DGS 点云文件（本地扫描资产）");
    } else if (strcmp(kind, "archive") == 0) {
        cJSON_AddStringToObject(meta, "format", ext[0] ? ext : "unknown");
        XzZip z;
        uint8_t* fbuf = NULL;
        size_t flen = 0;
        if (zip_load(path, &z, &fbuf, &flen) != 0) {
            if (hn >= 4 && memcmp(head, "PK\x03\x04", 4) == 0) {
                mime = "application/zip";
                ok = 0;
                snprintf(err, sizeof(err), "ZIP 读取失败：文件不是有效的 ZIP 包");
            } else {
                mime = "application/octet-stream";
                ok = 0;
                snprintf(err, sizeof(err), "仅支持 zip 结构内容解析");
            }
        } else {
            char zerr[512] = { 0 };
            if (xz_zip_check_safety(&z, zerr, sizeof(zerr)) != 0) {
                zip_unload(&z, fbuf);
                mime = "application/zip";
                ok = 0;
                snprintf(err, sizeof(err), "ZIP 读取失败：%s", zerr);
            } else {
                cJSON_AddNumberToObject(meta, "entries", z.n);
                cJSON* files = cJSON_CreateArray();
                for (int i = 0; i < z.n && i < ING_MAX_ARCHIVE_LIST; i++) {
                    const char* nm = z.ents[i].name ? z.ents[i].name : "";
                    size_t cps = 0, k = 0, nl = strlen(nm);
                    while (k < nl && cps < 300) {
                        uint32_t cp;
                        int step = xz_utf8_decode(nm + k, nm + nl, &cp);
                        if (step <= 0) break;
                        k += (size_t)step;
                        cps++;
                    }
                    char* cut = xz_strndup(nm, k);
                    cJSON_AddItemToArray(files, cJSON_CreateString(cut ? cut : ""));
                    free(cut);
                }
                cJSON_AddItemToObject(meta, "files", files);
                XzBuf nb;
                xz_buf_init(&nb);
                for (int i = 0; i < z.n; i++) {
                    if (i > 0) xz_buf_putc(&nb, '\n');
                    xz_buf_puts(&nb, z.ents[i].name ? z.ents[i].name : "");
                }
                free(text);
                text = xz_buf_take(&nb);
                mime = "application/zip";
                zip_unload(&z, fbuf);
            }
        }
    } else {
        ok = 0;
        snprintf(err, sizeof(err), "不支持的文件类型");
    }

    char* js = make_result_json(ok, kind, mime, text, meta, ok ? "" : err);
    free(text);
    return js;
}
