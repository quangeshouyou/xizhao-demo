/* path_guard.h - 路径边界/重解析点（符号链接、junction）防护公共内联助手
 *
 * 使用方式：在已包含 windows.h 的 C 源文件或 data_cmds.inc 中包含本头文件。
 * 所有函数均为 static，不引入新的编译/链接依赖。
 */
#ifndef XIZHAO_PATH_GUARD_H
#define XIZHAO_PATH_GUARD_H

#include <windows.h>
#include <wchar.h>
#include <string.h>

/* 将 / 统一为 \（就地修改） */
static void PgSlashToBack(wchar_t* s) {
    if (!s) return;
    for (; *s; s++) if (*s == L'/') *s = L'\\';
}

/* 去掉尾部反斜杠（保留盘符根 "C:\" 的语义：全部去掉对比较无碍） */
static void PgStripTrailW(wchar_t* s) {
    size_t n = s ? wcslen(s) : 0;
    while (n > 0 && (s[n - 1] == L'\\' || s[n - 1] == L'/')) s[--n] = 0;
}

/* 词法包含判断：full 是否等于 base 或位于 base 之下（大小写不敏感） */
static int PgWithinLexW(const wchar_t* base, const wchar_t* full) {
    size_t bl;
    if (!base || !full) return 0;
    bl = wcslen(base);
    while (bl > 0 && (base[bl - 1] == L'\\' || base[bl - 1] == L'/')) bl--;
    if (bl == 0) return 0;
    if (_wcsnicmp(full, base, bl) != 0) return 0;
    return full[bl] == L'\\' || full[bl] == L'/' || full[bl] == 0;
}

/* 逐级检查已存在路径组件是否为重解析点（symlink/junction/mount point 等）。
 * 任何组件不存在时停止（后续组件也不存在）；存在重解析点返回 1。 */
static int PgPathHasReparseW(const wchar_t* fullW) {
    wchar_t buf[4096];
    size_t len, i, start = 0;
    if (!fullW || !fullW[0]) return 1;
    len = wcslen(fullW);
    if (len >= sizeof(buf) / sizeof(buf[0])) return 1;
    wcscpy(buf, fullW);
    PgSlashToBack(buf);
    if (len >= 2 && buf[1] == L':') start = 2;
    else if (len >= 4 && buf[0] == L'\\' && buf[1] == L'\\' && buf[2] == L'?' && buf[3] == L'\\') start = 4;
    for (i = start; i <= len; i++) {
        if (i == len || buf[i] == L'\\') {
            wchar_t saved;
            DWORD a;
            if (i < len && i <= start) continue;
            if (i == start) continue;
            saved = buf[i];
            buf[i] = 0;
            if (buf[0] && !(wcslen(buf) == 2 && buf[1] == L':')) {
                a = GetFileAttributesW(buf);
                if (a == INVALID_FILE_ATTRIBUTES) { buf[i] = saved; return 0; }
                if (a & FILE_ATTRIBUTE_REPARSE_POINT) { buf[i] = saved; return 1; }
            }
            buf[i] = saved;
        }
    }
    return 0;
}

/* 通过句柄解析最终真实路径（去除 \\?\ 前缀）。成功返回 1。 */
static int PgFinalPathW(const wchar_t* pathW, wchar_t* out, int cap) {
    HANDLE h;
    DWORD n;
    if (!pathW || !out || cap <= 0) return 0;
    h = CreateFileW(pathW, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    n = GetFinalPathNameByHandleW(h, out, (DWORD)cap, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (n == 0 || n >= (DWORD)cap) return 0;
    if (wcsncmp(out, L"\\\\?\\", 4) == 0) memmove(out, out + 4, (wcslen(out + 4) + 1) * sizeof(wchar_t));
    PgSlashToBack(out);
    PgStripTrailW(out);
    return 1;
}

/* 核心校验：candW 必须位于 baseW 之内（规范化后词法包含），
 * base 与候选路径经过的所有已存在组件均不得是重解析点，
 * 最近已存在祖先（mustExist 时即候选本身）经句柄解析后的真实路径仍位于 base 真实路径之内。
 * 成功返回 1，并可将规范化后的候选路径写入 out。 */
static int PgSafeWithinW(const wchar_t* baseW, const wchar_t* candW, int mustExist,
                         wchar_t* out, int cap) {
    wchar_t baseFull[4096], candFull[4096], baseFinal[4096], ancFinal[4096], anc[4096];
    DWORD n;
    DWORD attr;
    if (!baseW || !candW || !candW[0]) return 0;
    n = GetFullPathNameW(baseW, (DWORD)(sizeof(baseFull) / sizeof(baseFull[0])), baseFull, NULL);
    if (n == 0 || n >= sizeof(baseFull) / sizeof(baseFull[0])) return 0;
    PgSlashToBack(baseFull);
    PgStripTrailW(baseFull);
    n = GetFullPathNameW(candW, (DWORD)(sizeof(candFull) / sizeof(candFull[0])), candFull, NULL);
    if (n == 0 || n >= sizeof(candFull) / sizeof(candFull[0])) return 0;
    PgSlashToBack(candFull);
    PgStripTrailW(candFull);
    if (!baseFull[0] || !PgWithinLexW(baseFull, candFull)) return 0;
    if (PgPathHasReparseW(baseFull)) return 0;
    wcscpy(baseFinal, baseFull);
    if (GetFileAttributesW(baseFull) != INVALID_FILE_ATTRIBUTES) {
        if (!PgFinalPathW(baseFull, baseFinal, (int)(sizeof(baseFinal) / sizeof(baseFinal[0])))) return 0;
    }
    wcscpy(anc, candFull);
    attr = GetFileAttributesW(anc);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        if (mustExist) return 0;
        for (;;) {
            wchar_t* sl = wcsrchr(anc, L'\\');
            if (!sl || sl == anc) return 0;
            if (sl == anc + 2 && anc[1] == L':') return 0;
            *sl = 0;
            attr = GetFileAttributesW(anc);
            if (attr != INVALID_FILE_ATTRIBUTES) break;
        }
    }
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) return 0;
    if (PgPathHasReparseW(anc)) return 0;
    if (!PgFinalPathW(anc, ancFinal, (int)(sizeof(ancFinal) / sizeof(ancFinal[0])))) return 0;
    if (!PgWithinLexW(baseFinal, ancFinal)) return 0;
    if (out && cap > 0) {
        wcsncpy(out, candFull, (size_t)cap - 1);
        out[cap - 1] = 0;
    }
    return 1;
}

#endif /* XIZHAO_PATH_GUARD_H */
