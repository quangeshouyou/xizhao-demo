# -*- coding: utf-8 -*-
"""兼容层第三批：时间/文件/管道等补齐。"""
import os
D = os.path.dirname(os.path.abspath(__file__))

C_CODE = r'''

/* ================= 第二批补齐的 Win32 API ================= */
#include <sys/ioctl.h>
#include <sys/statvfs.h>
#include <utime.h>

int64_t _strtoi64(const char* s, char** end, int base) { return (int64_t)strtoll(s, end, base); }
uint64_t _strtoui64(const char* s, char** end, int base) { return (uint64_t)strtoull(s, end, base); }
int _fseeki64(FILE* f, long long off, int whence) { return fseeko(f, (off_t)off, whence); }
long long _ftelli64(FILE* f) { return (long long)ftello(f); }

DWORD GetEnvironmentVariableA(const char* name, char* buf, DWORD size) {
    const char* v = name ? getenv(name) : NULL;
    if (!v) return 0;
    if (!buf || size == 0) return (DWORD)strlen(v);
    snprintf(buf, size, "%s", v);
    return (DWORD)strlen(v);
}

DWORD GetFileAttributesA(const char* path) {
    if (!path) return INVALID_FILE_ATTRIBUTES;
    struct stat st;
    if (stat(path, &st) != 0) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES; }
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}

DWORD GetModuleFileNameA(HMODULE mod, char* buf, DWORD size) {
    (void)mod;
    if (!buf || size == 0) return 0;
    snprintf(buf, size, "%s", g_base_dir);
    return (DWORD)strlen(buf);
}

DWORD GetCurrentDirectoryW(DWORD n, LPWSTR buf) {
    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) cwd[0] = 0;
    DWORD need = (DWORD)MultiByteToWideChar(CP_UTF8, 0, cwd, -1, NULL, 0);
    if (!buf || n < need) return need;
    MultiByteToWideChar(CP_UTF8, 0, cwd, -1, buf, (int)n);
    return (DWORD)wcslen(buf);
}

DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }

BOOL GetDiskFreeSpaceExW(LPCWSTR path, ULARGE_INTEGER* freeAvail, ULARGE_INTEGER* total, ULARGE_INTEGER* totalFree) {
    char* u = x_path_u8(path);
    if (!u) return FALSE;
    struct statvfs sv;
    int rc = statvfs(u, &sv);
    free(u);
    if (rc != 0) return FALSE;
    unsigned long long fr = (unsigned long long)sv.f_bavail * sv.f_frsize;
    unsigned long long tf = (unsigned long long)sv.f_blocks * sv.f_frsize;
    if (freeAvail) freeAvail->QuadPart = fr;
    if (total) total->QuadPart = tf;
    if (totalFree) totalFree->QuadPart = tf;
    return TRUE;
}

DWORD SearchPathW(LPCWSTR mod, LPCWSTR file, LPCWSTR ext, DWORD outLen, LPWSTR outBuf, LPWSTR* filePart) {
    (void)mod; (void)filePart;
    if (!file || !outBuf || outLen == 0) return 0;
    char fn[512] = {0};
    WideCharToMultiByte(CP_UTF8, 0, file, -1, fn, sizeof(fn), NULL, NULL);
    char ex[128] = {0};
    if (ext) WideCharToMultiByte(CP_UTF8, 0, ext, -1, ex, sizeof(ex), NULL, NULL);
    const char* dirs[3];
    static char pathEnv[2048];
    const char* pe = getenv("PATH");
    int nd = 0;
    dirs[nd++] = g_base_dir;
    if (pe) { strncpy(pathEnv, pe, sizeof(pathEnv) - 1); pathEnv[sizeof(pathEnv) - 1] = 0; dirs[nd++] = pathEnv; }
    char foundU[1200] = {0};
    for (int i = 0; i < nd && !foundU[0]; i++) {
        char cand[1300];
        snprintf(cand, sizeof(cand), "%s/%s%s", dirs[i], fn, ex[0] ? ex : "");
        struct stat st;
        if (stat(cand, &st) == 0) {
            strncpy(foundU, cand, sizeof(foundU) - 1);
            break;
        }
    }
    if (!foundU[0]) { SetLastError(ERROR_FILE_NOT_FOUND); return 0; }
    DWORD need = (DWORD)MultiByteToWideChar(CP_UTF8, 0, foundU, -1, NULL, 0);
    if (need > outLen) return need;
    MultiByteToWideChar(CP_UTF8, 0, foundU, -1, outBuf, (int)outLen);
    return (DWORD)wcslen(outBuf);
}

DWORD GetTempFileNameW(LPCWSTR path, LPCWSTR prefix, UINT unique, LPWSTR outBuf) {
    char p[1024] = {0}, pre[64];
    strcpy(pre, "tmp");
    if (path) WideCharToMultiByte(CP_UTF8, 0, path, -1, p, sizeof(p), NULL, NULL);
    if (prefix) WideCharToMultiByte(CP_UTF8, 0, prefix, -1, pre, sizeof(pre), NULL, NULL);
    char full[1300];
    snprintf(full, sizeof(full), "%s/%s%04u.tmp", p[0] ? p : g_base_dir, pre, (unsigned)(unique & 0xFFFF));
    FILE* f = fopen(full, "wb");
    if (f) fclose(f);
    MultiByteToWideChar(CP_UTF8, 0, full, -1, outBuf, 1024);
    return unique;
}

BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, LARGE_INTEGER* newPos, DWORD method) {
    XFile* f = (XFile*)h;
    if (!f || f->kind != 2) return FALSE;
    int whence = method == FILE_BEGIN ? SEEK_SET : (method == FILE_CURRENT ? SEEK_CUR : SEEK_END);
    off_t np = lseek(f->fd, (off_t)dist.QuadPart, whence);
    if (np == (off_t)-1) return FALSE;
    if (newPos) newPos->QuadPart = (long long)np;
    return TRUE;
}

static void x_ft_to_filetime(long long sec, long long nsec, FILETIME* ft) {
    unsigned long long t = (unsigned long long)(sec + 11644473600LL) * 10000000ULL + (unsigned long long)(nsec / 100);
    ft->dwLowDateTime = (DWORD)(t & 0xFFFFFFFFULL);
    ft->dwHighDateTime = (DWORD)(t >> 32);
}
static long long x_ft_to_sec(const FILETIME* ft) {
    unsigned long long t = ((unsigned long long)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
    return (long long)(t / 10000000ULL) - 11644473600LL;
}

BOOL GetFileTime(HANDLE h, FILETIME* c, FILETIME* a, FILETIME* w) {
    XFile* f = (XFile*)h;
    if (!f || f->kind != 2) return FALSE;
    struct stat st;
    if (fstat(f->fd, &st) != 0) return FALSE;
    if (c) x_ft_to_filetime(st.st_ctime, 0, c);
    if (a) x_ft_to_filetime(st.st_atime, 0, a);
    if (w) x_ft_to_filetime(st.st_mtime, 0, w);
    return TRUE;
}

BOOL SetFileTime(HANDLE h, const FILETIME* c, const FILETIME* a, const FILETIME* w) {
    (void)c; (void)a;
    XFile* f = (XFile*)h;
    if (!f || f->kind != 2 || !w) return FALSE;
    struct utimbuf ut;
    ut.actime = (time_t)x_ft_to_sec(w);
    ut.modtime = ut.actime;
    return futime(f->fd, &ut) == 0 ? TRUE : FALSE;
}

void GetSystemTime(SYSTEMTIME* st) {
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    st->wYear = (WORD)(tmv.tm_year + 1900); st->wMonth = (WORD)(tmv.tm_mon + 1);
    st->wDayOfWeek = (WORD)tmv.tm_wday; st->wDay = (WORD)tmv.tm_mday;
    st->wHour = (WORD)tmv.tm_hour; st->wMinute = (WORD)tmv.tm_min;
    st->wSecond = (WORD)tmv.tm_sec; st->wMilliseconds = 0;
}

void GetLocalTime(SYSTEMTIME* st) { GetLocalTime_(st); }

BOOL SystemTimeToFileTime(const SYSTEMTIME* st, FILETIME* ft) {
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = st->wYear - 1900; tmv.tm_mon = st->wMonth - 1; tmv.tm_mday = st->wDay;
    tmv.tm_hour = st->wHour; tmv.tm_min = st->wMinute; tmv.tm_sec = st->wSecond;
    time_t t = timegm(&tmv);
    x_ft_to_filetime((long long)t, (long long)st->wMilliseconds * 1000000LL, ft);
    return TRUE;
}

BOOL FileTimeToSystemTime(const FILETIME* ft, SYSTEMTIME* st) {
    time_t t = (time_t)x_ft_to_sec(ft);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    st->wYear = (WORD)(tmv.tm_year + 1900); st->wMonth = (WORD)(tmv.tm_mon + 1);
    st->wDayOfWeek = (WORD)tmv.tm_wday; st->wDay = (WORD)tmv.tm_mday;
    st->wHour = (WORD)tmv.tm_hour; st->wMinute = (WORD)tmv.tm_min;
    st->wSecond = (WORD)tmv.tm_sec; st->wMilliseconds = 0;
    return TRUE;
}

BOOL FileTimeToLocalFileTime(const FILETIME* in, FILETIME* out) {
    *out = *in;
    return TRUE;
}

void GetSystemTimeAsFileTime(FILETIME* ft) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    x_ft_to_filetime((long long)ts.tv_sec, ts.tv_nsec, ft);
}

BOOL CreatePipe(HANDLE* rd, HANDLE* wr, LPVOID sa, DWORD size) {
    (void)sa; (void)size;
    int fds[2];
    if (pipe(fds) != 0) return FALSE;
    XFile* fr = (XFile*)calloc(1, sizeof(XFile)); fr->kind = 2; fr->fd = fds[0];
    XFile* fw = (XFile*)calloc(1, sizeof(XFile)); fw->kind = 2; fw->fd = fds[1];
    if (rd) *rd = (HANDLE)fr;
    if (wr) *wr = (HANDLE)fw;
    return TRUE;
}

BOOL SetHandleInformation(HANDLE h, DWORD mask, DWORD flags) { (void)h; (void)mask; (void)flags; return TRUE; }

BOOL PeekNamedPipe(HANDLE h, LPVOID buf, DWORD bufsz, DWORD* bytesRead, DWORD* totalAvail, DWORD* bytesLeft) {
    (void)buf; (void)bufsz; (void)bytesRead; (void)bytesLeft;
    XFile* f = (XFile*)h;
    if (!f || f->kind != 2) return FALSE;
    int avail = 0;
#ifdef FIONREAD
    if (ioctl(f->fd, FIONREAD, &avail) != 0) avail = 0;
#endif
    if (totalAvail) *totalAvail = (DWORD)avail;
    return TRUE;
}

UINT WinExec(const char* cmd, UINT show) {
    (void)cmd; (void)show;
    SetLastError(ERROR_FILE_NOT_FOUND);
    return 2;
}
'''

H_ADD = r'''
BOOL GetDiskFreeSpaceExW(LPCWSTR path, ULARGE_INTEGER* freeAvail, ULARGE_INTEGER* total, ULARGE_INTEGER* totalFree);
DWORD GetCurrentDirectoryW(DWORD n, LPWSTR buf);
DWORD GetCurrentProcessId(void);
DWORD SearchPathW(LPCWSTR mod, LPCWSTR file, LPCWSTR ext, DWORD outLen, LPWSTR outBuf, LPWSTR* filePart);
DWORD GetTempFileNameW(LPCWSTR path, LPCWSTR prefix, UINT unique, LPWSTR outBuf);
BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, LARGE_INTEGER* newPos, DWORD method);
BOOL GetFileTime(HANDLE h, FILETIME* c, FILETIME* a, FILETIME* w);
BOOL SetFileTime(HANDLE h, const FILETIME* c, const FILETIME* a, const FILETIME* w);
void GetSystemTime(SYSTEMTIME* st);
void GetLocalTime(SYSTEMTIME* st);
BOOL SystemTimeToFileTime(const SYSTEMTIME* st, FILETIME* ft);
BOOL FileTimeToSystemTime(const FILETIME* ft, SYSTEMTIME* st);
BOOL FileTimeToLocalFileTime(const FILETIME* in, FILETIME* out);
void GetSystemTimeAsFileTime(FILETIME* ft);
BOOL CreatePipe(HANDLE* rd, HANDLE* wr, LPVOID sa, DWORD size);
BOOL SetHandleInformation(HANDLE h, DWORD mask, DWORD flags);
BOOL PeekNamedPipe(HANDLE h, LPVOID buf, DWORD bufsz, DWORD* bytesRead, DWORD* totalAvail, DWORD* bytesLeft);
UINT WinExec(const char* cmd, UINT show);
DWORD GetEnvironmentVariableA(const char* name, char* buf, DWORD size);
DWORD GetFileAttributesA(const char* path);
DWORD GetModuleFileNameA(HMODULE mod, char* buf, DWORD size);
int64_t _strtoi64(const char* s, char** end, int base);
uint64_t _strtoui64(const char* s, char** end, int base);
int _fseeki64(FILE* f, long long off, int whence);
long long _ftelli64(FILE* f);
'''

p = os.path.join(D, 'ohos_compat.c')
s = open(p, encoding='utf-8').read()
if '_strtoi64' not in s:
    s += C_CODE
    open(p, 'w', encoding='utf-8').write(s)

p = os.path.join(D, 'ohos_compat.h')
h = open(p, encoding='utf-8').read()
if 'GetDiskFreeSpaceExW' not in h:
    h = h.replace('void* LocalFree(void* p);', 'void* LocalFree(void* p);' + H_ADD)
    open(p, 'w', encoding='utf-8').write(h)
print('patch4 ok')
