/* 鸿蒙 Win32 兼容层实现（POSIX / musl） */
#include "ohos_compat.h"
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <dirent.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdarg.h>
#include <errno.h>

static char* x_path_u8(LPCWSTR path);
/* Windows 的 select 忽略第一个参数 nfds；POSIX(Linux/musl) 的 select 必须传最大 fd+1，
 * 传 0 时内核不监听任何 fd、永远超时返回 0，导致 accept/HTTP 读取全卡死。这里按 fd_set 实际位图补算 nfds。 */
#include <sys/select.h>
int X_select_win(int nfds, fd_set* rfds, fd_set* wfds, fd_set* efds, struct timeval* tv) {
    if (nfds <= 0) {
        int maxfd = -1;
        for (int fd = 0; fd < FD_SETSIZE; fd++) {
            if ((rfds && FD_ISSET(fd, rfds)) || (wfds && FD_ISSET(fd, wfds)) || (efds && FD_ISSET(fd, efds))) maxfd = fd;
        }
        nfds = maxfd + 1;
    }
    return select(nfds, rfds, wfds, efds, tv);
}

static __thread DWORD g_last_err = 0;

DWORD GetLastError(void) { return g_last_err; }
void SetLastError(DWORD e) { g_last_err = e; }

/* ---------------- 时间 ---------------- */
DWORD GetTickCount(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (DWORD)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}
ULONGLONG GetTickCount64(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (ULONGLONG)ts.tv_sec * 1000ULL + (ULONGLONG)ts.tv_nsec / 1000000ULL;
}
void Sleep(DWORD ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}
BOOL QueryPerformanceCounter(LARGE_INTEGER* li) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    li->QuadPart = (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    return TRUE;
}
BOOL QueryPerformanceFrequency(LARGE_INTEGER* li) {
    li->QuadPart = 1000000000LL;
    return TRUE;
}

/* ---------------- 临界区 ---------------- */
/* Windows 的 CRITICAL_SECTION 可被同一线程重入（如 DbMigrate 持 DbLock 时再调
 * DbBackupTo 又取 DbLock），因此用 recursive 互斥量，避免同线程自锁死锁。 */
void InitializeCriticalSection(CRITICAL_SECTION* cs) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&cs->m, &attr);
    pthread_mutexattr_destroy(&attr);
}
void DeleteCriticalSection(CRITICAL_SECTION* cs) { pthread_mutex_destroy(&cs->m); }
void EnterCriticalSection(CRITICAL_SECTION* cs) { pthread_mutex_lock(&cs->m); }
void LeaveCriticalSection(CRITICAL_SECTION* cs) { pthread_mutex_unlock(&cs->m); }
BOOL TryEnterCriticalSection(CRITICAL_SECTION* cs) { return pthread_mutex_trylock(&cs->m) == 0 ? TRUE : FALSE; }

BOOL InitOnceExecuteOnce(INIT_ONCE* once, BOOL (*cb)(void*, void*, void**), void* param, void** ctx) {
    pthread_mutex_lock(&once->m);
    BOOL r = TRUE;
    if (!once->done) {
        r = cb(param, NULL, ctx);
        if (r) once->done = 1;
    }
    pthread_mutex_unlock(&once->m);
    return r;
}

/* ---------------- 文件句柄结构（CloseHandle 与文件接口共用） ---------------- */
typedef struct {
    int kind; /* 2 = file */
    int fd;
    DIR* dir;
} XFile;

/* ---------------- 线程 ---------------- */
/* OHOS musl 的 pthread_t 在 join 后立即失效，再次 pthread_join 会解引用已释放的线程描述符
 * 触发 SIGSEGV（此前 WaitForSingleObject 已 join、CloseHandle 又 join 一次，导致编排 DAG
 * 运行时原生闪退）。这里统一使用 detached 线程 + 完成标志轮询，不再调用 pthread_join；
 * CloseHandle 只释放句柄内存；线程内自关闭（如连接工作线程）延迟到线程函数返回后由线程释放。 */
typedef struct {
    int kind;            /* 1 = thread */
    pthread_t th;
    volatile int finished;
    DWORD exit_code;
    pthread_mutex_t mu;
    int close_pending;
} XThread;

typedef struct {
    LPTHREAD_START_ROUTINE fn;
    LPVOID param;
    XThread* handle;
} XThreadStart;

static void* x_thread_entry(void* arg) {
    XThreadStart* ts = (XThreadStart*)arg;
    XThread* th = ts->handle;
    DWORD rc = ts->fn(ts->param);
    free(ts);
    pthread_mutex_lock(&th->mu);
    th->exit_code = rc;
    __atomic_store_n(&th->finished, 1, __ATOMIC_SEQ_CST);
    int do_free = th->close_pending;
    pthread_mutex_unlock(&th->mu);
    if (do_free) {
        pthread_mutex_destroy(&th->mu);
        free(th);
    }
    return (void*)(uintptr_t)rc;
}

HANDLE CreateThread(LPVOID sa, size_t stack, LPTHREAD_START_ROUTINE fn, LPVOID param, DWORD flags, DWORD* tid) {
    (void)sa; (void)flags;
    XThread* th = (XThread*)calloc(1, sizeof(XThread));
    if (!th) return NULL;
    th->kind = 1;
    pthread_mutex_init(&th->mu, NULL);
    XThreadStart* ts = (XThreadStart*)calloc(1, sizeof(XThreadStart));
    if (!ts) { pthread_mutex_destroy(&th->mu); free(th); return NULL; }
    ts->fn = fn; ts->param = param; ts->handle = th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* 与 Windows 线程栈容量对齐（Windows CreateThread 默认 1MB，部分逻辑如 ForensicsParse
     * 使用数百 KB 栈对象）；鸿蒙 pthread 默认栈较小，统一提高到 4MB 防止栈溢出崩溃。 */
    {
        size_t ss = (stack >= 512 * 1024) ? stack : (size_t)4 * 1024 * 1024;
        pthread_attr_setstacksize(&attr, ss);
    }
    int rc = pthread_create(&th->th, &attr, x_thread_entry, ts);
    pthread_attr_destroy(&attr);
    if (rc != 0) { free(ts); pthread_mutex_destroy(&th->mu); free(th); return NULL; }
    if (tid) *tid = (DWORD)(uintptr_t)th->th;
    return (HANDLE)th;
}

BOOL CloseHandle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return TRUE;
    int kind = *(int*)h;
    if (kind == 1) {
        XThread* th = (XThread*)h;
        int do_free = 0;
        pthread_mutex_lock(&th->mu);
        if (__atomic_load_n(&th->finished, __ATOMIC_SEQ_CST)) do_free = 1;
        else th->close_pending = 1; /* 仍在运行：由线程入口在返回前释放 */
        pthread_mutex_unlock(&th->mu);
        if (do_free) {
            pthread_mutex_destroy(&th->mu);
            free(th);
        }
        return TRUE;
    }
    if (kind == 2) { /* 文件句柄：关闭 fd 并释放，避免反复读写文件泄漏 fd/内存 */
        XFile* f = (XFile*)h;
        if (f->fd >= 0) close(f->fd);
        if (f->dir) closedir(f->dir);
        free(f);
        return TRUE;
    }
    if (kind == 3) { free(h); return TRUE; }
    return TRUE;
}

DWORD WaitForSingleObject(HANDLE h, DWORD ms) {
    if (!h) return WAIT_FAILED;
    int kind = *(int*)h;
    if (kind == 1) {
        XThread* th = (XThread*)h;
        ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
        for (;;) {
            if (__atomic_load_n(&th->finished, __ATOMIC_SEQ_CST)) return WAIT_OBJECT_0;
            if (ms != INFINITE && GetTickCount64() >= end) return WAIT_TIMEOUT;
            Sleep(3);
        }
    }
    return WAIT_OBJECT_0;
}

BOOL GetExitCodeThread(HANDLE h, DWORD* code) {
    if (!h || !code) return FALSE;
    XThread* th = (XThread*)h;
    *code = __atomic_load_n(&th->finished, __ATOMIC_SEQ_CST) ? th->exit_code : STILL_ACTIVE;
    return TRUE;
}

BOOL TerminateThread(HANDLE h, DWORD code) {
    (void)h; (void)code;
    return FALSE; /* POSIX 线程不可安全强杀 */
}

DWORD GetCurrentThreadId(void) { return (DWORD)(uintptr_t)pthread_self(); }
void ExitThread(DWORD code) { pthread_exit((void*)(uintptr_t)code); }

LONG InterlockedIncrement(LONG* p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
LONG InterlockedDecrement(LONG* p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
LONG InterlockedExchange(LONG* p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
LONG InterlockedCompareExchange(LONG* p, LONG exch, LONG comp) {
    __atomic_compare_exchange_n(p, &comp, exch, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return comp;
}

/* ---------------- 编码转换（UTF-8 <-> UTF-32） ---------------- */
static int utf8_to_cp(const unsigned char* s, int len, int* consumed) {
    unsigned char c = s[0];
    if (c < 0x80) { *consumed = 1; return c; }
    if ((c & 0xE0) == 0xC0 && len >= 2) {
        *consumed = 2;
        return ((c & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && len >= 3) {
        *consumed = 3;
        return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && len >= 4) {
        *consumed = 4;
        return ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *consumed = 1;
    return 0xFFFD;
}

int MultiByteToWideChar(UINT cp, DWORD flags, const char* src, int srclen, wchar_t* dst, int dstcap) {
    (void)cp; (void)flags;
    if (!src) return 0;
    int n = srclen < 0 ? (int)strlen(src) + 1 : srclen;
    const unsigned char* p = (const unsigned char*)src;
    int i = 0, out = 0;
    while (i < n) {
        int used = 0;
        int c = utf8_to_cp(p + i, n - i, &used);
        i += used;
        if (dst && out < dstcap) dst[out] = (wchar_t)c;
        out++;
    }
    return out;
}

static int cp_to_utf8(unsigned int c, char* out) {
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

int WideCharToMultiByte(UINT cp, DWORD flags, const wchar_t* src, int srclen, char* dst, int dstcap,
                        const char* def, BOOL* used) {
    (void)cp; (void)flags; (void)def; (void)used;
    if (!src) return 0;
    int n = srclen < 0 ? (int)wcslen(src) + 1 : srclen;
    int out = 0;
    char tmp[4];
    for (int i = 0; i < n; i++) {
        int k = cp_to_utf8((unsigned int)src[i], tmp);
        if (dst && out + k <= dstcap) {
            memcpy(dst + out, tmp, k);
        }
        out += k;
    }
    return out;
}

char* X_U82W_Alloc(const char* s) {
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t) + 2);
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return (char*)w;
}

char* X_W2U8_Alloc(const wchar_t* s) {
    if (!s) return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
    char* u = (char*)malloc((size_t)n + 1);
    if (!u) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, s, -1, u, n, NULL, NULL);
    return u;
}

/* ---------------- 宽字符格式化（把 Windows 的 %s/%c 语义转换为 POSIX 的 %ls/%lc） ---------------- */
static void x_fix_wide_fmt(const wchar_t* fmt, wchar_t* out, size_t cap) {
    size_t o = 0;
    for (const wchar_t* p = fmt; *p && o + 10 < cap; ++p) {
        if (*p != L'%') { out[o++] = *p; continue; }
        out[o++] = *p;
        const wchar_t* q = p + 1;
        if (*q == L'%') { out[o++] = *q; p = q; continue; }
        while (*q && (wcschr(L"-+ #0", *q) || iswdigit((wint_t)*q) || *q == L'.' || *q == L'*')) {
            out[o++] = *q; q++;
        }
        int is_long = 0, is_short = 0;
        while (*q == L'l' || *q == L'h' || *q == L'I' || *q == L'j' || *q == L'z' || *q == L't') {
            if (*q == L'l') is_long = 1;
            if (*q == L'h') is_short = 1; /* %hs/%hc：MSVC 表示窄字符，输出 %s/%c 交给 musl 宽 printf（窄串），不保留 h */
            if (*q != L'h') out[o++] = *q;
            q++;
        }
        if (*q == L's') {
            if (!is_long && !is_short) out[o++] = L'l';
            out[o++] = L's';
            q++;
        } else if (*q == L'c') {
            if (!is_long && !is_short) out[o++] = L'l';
            out[o++] = L'c';
            q++;
        } else if (*q == L'S') {
            out[o++] = L's';
            q++;
        } else if (*q) {
            out[o++] = *q;
            q++;
        }
        p = q - 1;
    }
    out[o] = 0;
}

int X_Vsnwprintf(wchar_t* buf, size_t count, const wchar_t* fmt, va_list ap) {
    wchar_t f2[1024];
    x_fix_wide_fmt(fmt, f2, 1024);
    if (!buf || count == 0) return -1;
    int r = vswprintf(buf, count, f2, ap);
    if (r < 0) { buf[0] = 0; buf[count - 1] = 0; }
    return r;
}

int X_Snwprintf(wchar_t* buf, size_t count, const wchar_t* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = X_Vsnwprintf(buf, count, fmt, ap);
    va_end(ap);
    return r;
}

int X_swprintf(wchar_t* buf, size_t count, const wchar_t* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = X_Vsnwprintf(buf, count, fmt, ap);
    va_end(ap);
    return r;
}

/* ---------------- 文件/字符串安全函数 ---------------- */
FILE* X_wfopen(const wchar_t* path, const wchar_t* mode) {
    char* p = x_path_u8(path);
    char* m = X_W2U8_Alloc(mode);
    FILE* f = (p && m) ? fopen(p, m) : NULL;
    free(p); free(m);
    return f;
}

errno_t X_wfopen_s(FILE** f, const wchar_t* path, const wchar_t* mode) {
    if (!f) return EINVAL;
    *f = X_wfopen(path, mode);
    if (!*f) { SetLastError((DWORD)errno); return errno ? errno : ENOENT; }
    return 0;
}

errno_t X_fopen_s(FILE** f, const char* path, const char* mode) {
    if (!f) return EINVAL;
    *f = fopen(path, mode);
    return *f ? 0 : (errno ? errno : ENOENT);
}

int X_wcsicmp(const wchar_t* a, const wchar_t* b) {
    while (*a && *b) {
        int ca = towlower((wint_t)*a), cb = towlower((wint_t)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return (int)towlower((wint_t)*a) - (int)towlower((wint_t)*b);
}

int X_wcsnicmp(const wchar_t* a, const wchar_t* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int ca = towlower((wint_t)a[i]), cb = towlower((wint_t)b[i]);
        if (ca != cb) return ca - cb;
        if (!a[i]) return 0;
    }
    return 0;
}

errno_t X_wcscpy_s(wchar_t* dst, size_t dstsz, const wchar_t* src) {
    if (!dst || dstsz == 0) return EINVAL;
    if (!src) { dst[0] = 0; return 0; }
    size_t i = 0;
    for (; i + 1 < dstsz && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}

errno_t X_wcsncpy_s(wchar_t* dst, size_t dstsz, const wchar_t* src, size_t count) {
    if (!dst || dstsz == 0) return EINVAL;
    if (!src) { dst[0] = 0; return 0; }
    size_t i = 0;
    for (; i + 1 < dstsz && i < count && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}

errno_t X_wcscat_s(wchar_t* dst, size_t dstsz, const wchar_t* src) {
    if (!dst || !src || dstsz == 0) return EINVAL;
    size_t n = wcslen(dst);
    size_t i = 0;
    for (; n + i + 1 < dstsz && src[i]; i++) dst[n + i] = src[i];
    dst[n + i] = 0;
    return 0;
}

errno_t X_strcpy_s(char* dst, size_t dstsz, const char* src) {
    if (!dst || dstsz == 0) return EINVAL;
    if (!src) { dst[0] = 0; return 0; }
    size_t i = 0;
    for (; i + 1 < dstsz && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}

errno_t X_strncpy_s(char* dst, size_t dstsz, const char* src, size_t count) {
    if (!dst || dstsz == 0) return EINVAL;
    if (!src) { dst[0] = 0; return 0; }
    size_t i = 0;
    for (; i + 1 < dstsz && i < count && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}

errno_t X_strcat_s(char* dst, size_t dstsz, const char* src) {
    if (!dst || !src || dstsz == 0) return EINVAL;
    size_t n = strlen(dst);
    size_t i = 0;
    for (; n + i + 1 < dstsz && src[i]; i++) dst[n + i] = src[i];
    dst[n + i] = 0;
    return 0;
}

errno_t X_localtime_s(struct tm* tm, const time_t* t) {
    return localtime_r(t, tm) ? 0 : 1;
}
errno_t X_gmtime_s(struct tm* tm, const time_t* t) {
    return gmtime_r(t, tm) ? 0 : 1;
}

wchar_t* X_itow(int v, wchar_t* buf, int radix) {
    wchar_t tmp[40];
    int i = 0, neg = 0;
    unsigned int x;
    if (radix < 2 || radix > 36) { buf[0] = 0; return buf; }
    if (v < 0 && radix == 10) { neg = 1; x = (unsigned int)(-(long long)v); } else { x = (unsigned int)v; }
    if (x == 0) tmp[i++] = L'0';
    while (x) {
        int d = (int)(x % (unsigned)radix);
        tmp[i++] = (wchar_t)(d < 10 ? L'0' + d : L'a' + d - 10);
        x /= (unsigned)radix;
    }
    int o = 0;
    if (neg) buf[o++] = L'-';
    while (i > 0) buf[o++] = tmp[--i];
    buf[o] = 0;
    return buf;
}

int X_wtoi(const wchar_t* s) {
    while (*s == L' ' || *s == L'\t') s++;
    int sign = 1;
    if (*s == L'-') { sign = -1; s++; }
    else if (*s == L'+') s++;
    long long v = 0;
    while (*s >= L'0' && *s <= L'9') { v = v * 10 + (*s - L'0'); s++; }
    return (int)(sign * v);
}

size_t X_wcslen(const wchar_t* s) { return wcslen(s); }

static char* x_path_u8(LPCWSTR path) {
    char* u = X_W2U8_Alloc(path);
    if (u) { for (char* q = u; *q; ++q) if (*q == '\\') *q = '/'; }
    return u;
}

/* ---------------- 基础目录 ---------------- */
static char g_base_dir[1024] = "/data/local/tmp/xizhao_data";

void XizhaoSetBaseDir(const char* utf8dir) {
    if (!utf8dir || !*utf8dir) return;
    strncpy(g_base_dir, utf8dir, sizeof(g_base_dir) - 1);
    g_base_dir[sizeof(g_base_dir) - 1] = 0;
    mkdir(g_base_dir, 0777);
    chdir(g_base_dir);
}
const char* XizhaoGetBaseDir(void) { return g_base_dir; }

/* ---------------- 文件句柄 ---------------- */
HANDLE CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPVOID sa, DWORD disp, DWORD flags, HANDLE templ) {
    (void)share; (void)sa; (void)flags; (void)templ;
    char* u = x_path_u8(path);
    if (!u) { SetLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
    int ofl = 0;
    if ((access & GENERIC_READ) && (access & GENERIC_WRITE)) ofl = O_RDWR;
    else if (access & GENERIC_READ) ofl = O_RDONLY;
    else if (access & GENERIC_WRITE) ofl = O_WRONLY;
    if (ofl == 0) ofl = O_RDONLY;
    if (disp == CREATE_ALWAYS) ofl |= O_CREAT | O_TRUNC;
    else if (disp == CREATE_NEW) ofl |= O_CREAT | O_EXCL;      /* 已存在必须失败，与 Windows 一致 */
    else if (disp == TRUNCATE_EXISTING) ofl |= O_TRUNC;        /* 不创建新文件 */
    else if (disp == OPEN_ALWAYS) ofl |= O_CREAT;
    if (access & FILE_APPEND_DATA) ofl |= O_APPEND;
    int fd = open(u, ofl, 0666);
    if (fd < 0) {
        SetLastError((DWORD)errno == ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED);
        free(u);
        return INVALID_HANDLE_VALUE;
    }
    free(u);
    XFile* f = (XFile*)calloc(1, sizeof(XFile));
    f->kind = 2;
    f->fd = fd;
    return (HANDLE)f;
}

BOOL ReadFile(HANDLE h, LPVOID buf, DWORD n, DWORD* rd, LPVOID ov) {
    (void)ov;
    XFile* f = (XFile*)h;
    if (!f || f->kind != 2) return FALSE;
    /* 循环读取直到读满/EOF：POSIX read 可能短读，Windows ReadFile 对磁盘文件会尽量读满 */
    size_t total = 0;
    while (total < n) {
        ssize_t r = read(f->fd, (char*)buf + total, n - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (total == 0) { SetLastError((DWORD)errno); return FALSE; }
            break;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    if (rd) *rd = (DWORD)total;
    return TRUE;
}

BOOL WriteFile(HANDLE h, LPCVOID buf, DWORD n, DWORD* wr, LPVOID ov) {
    (void)ov;
    XFile* f = (XFile*)h;
    if (!f || f->kind != 2) return FALSE;
    size_t total = 0;
    while (total < n) {
        ssize_t r = write(f->fd, (const char*)buf + total, n - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (total == 0) { SetLastError((DWORD)errno); return FALSE; }
            break;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    if (wr) *wr = (DWORD)total;
    return TRUE;
}

BOOL GetFileSizeEx(HANDLE h, LARGE_INTEGER* out) {
    XFile* f = (XFile*)h;
    if (!f || f->kind != 2 || !out) return FALSE;
    struct stat st;
    if (fstat(f->fd, &st) != 0) return FALSE;
    out->QuadPart = (long long)st.st_size;
    return TRUE;
}

BOOL DeleteFileW(LPCWSTR path) {
    char* u = x_path_u8(path);
    if (!u) return FALSE;
    int rc = unlink(u);
    if (rc != 0 && errno == ENOENT) { SetLastError(ERROR_FILE_NOT_FOUND); free(u); return FALSE; }
    free(u);
    return rc == 0 ? TRUE : FALSE;
}

BOOL MoveFileExW(LPCWSTR src, LPCWSTR dst, DWORD flags) {
    char* s = x_path_u8(src);
    char* d = x_path_u8(dst);
    if (!s || !d) { free(s); free(d); return FALSE; }
    int rc = rename(s, d);
    if (rc != 0 && (flags & MOVEFILE_COPY_ALLOWED)) {
        /* 跨目录复制 + 删除 */
        FILE* fi = fopen(s, "rb");
        FILE* fo = fi ? fopen(d, "wb") : NULL;
        if (fi && fo) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), fi)) > 0) fwrite(buf, 1, n, fo);
            fclose(fo);
            fclose(fi);
            unlink(s);
            rc = 0;
        } else {
            if (fi) fclose(fi);
            if (fo) fclose(fo);
        }
    }
    free(s); free(d);
    return rc == 0 ? TRUE : FALSE;
}

BOOL CopyFileW(LPCWSTR src, LPCWSTR dst, BOOL fail_if_exists) {
    char* s = x_path_u8(src);
    char* d = x_path_u8(dst);
    if (!s || !d) { free(s); free(d); return FALSE; }
    if (fail_if_exists) {
        struct stat st;
        if (stat(d, &st) == 0) { free(s); free(d); SetLastError(ERROR_ALREADY_EXISTS); return FALSE; }
    }
    FILE* fi = fopen(s, "rb");
    FILE* fo = fi ? fopen(d, "wb") : NULL;
    int ok = 0;
    if (fi && fo) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fi)) > 0) fwrite(buf, 1, n, fo);
        ok = 1;
    }
    if (fi) fclose(fi);
    if (fo) fclose(fo);
    free(s); free(d);
    return ok ? TRUE : FALSE;
}

BOOL CreateDirectoryW(LPCWSTR path, LPVOID sa) {
    (void)sa;
    char* u = x_path_u8(path);
    if (!u) return FALSE;
    int rc = mkdir(u, 0777);
    int e = errno;
    free(u);
    if (rc == 0 || e == EEXIST) return TRUE;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

BOOL RemoveDirectoryW(LPCWSTR path) {
    char* u = x_path_u8(path);
    if (!u) return FALSE;
    int rc = rmdir(u);
    free(u);
    return rc == 0 ? TRUE : FALSE;
}

DWORD GetFileAttributesW(LPCWSTR path) {
    char* u = x_path_u8(path);
    if (!u) return INVALID_FILE_ATTRIBUTES;
    struct stat st;
    DWORD r = INVALID_FILE_ATTRIBUTES;
    if (stat(u, &st) == 0) {
        r = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    }
    free(u);
    if (r == INVALID_FILE_ATTRIBUTES) SetLastError(ERROR_FILE_NOT_FOUND);
    return r;
}

BOOL SetFileAttributesW(LPCWSTR path, DWORD attrs) {
    (void)attrs;
    char* u = x_path_u8(path);
    if (!u) return FALSE;
    struct stat st;
    BOOL ok = (stat(u, &st) == 0) ? TRUE : FALSE;
    free(u);
    if (!ok) SetLastError(ERROR_FILE_NOT_FOUND);
    return ok;
}

typedef struct {
    DIR* dir;
    char dirpart[1024];
    char pat[256];
    int first;
} XFind;

static BOOL x_fill_find(XFind* f, WIN32_FIND_DATAW* d, const char* name, int is_dir) {
    if (!d) return TRUE;
    memset(d, 0, sizeof(*d));
    memset(d->cFileName, 0, sizeof(d->cFileName));
    MultiByteToWideChar(CP_UTF8, 0, name, -1, d->cFileName, MAX_PATH);
    d->dwFileAttributes = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    /* 填充文件大小与修改时间（备份列表/合规哈希清单依赖这些字段） */
    if (f && f->dirpart[0]) {
        char full[1400];
        snprintf(full, sizeof(full), "%s/%s", f->dirpart, name);
        struct stat st;
        if (stat(full, &st) == 0) {
            unsigned long long sz = (unsigned long long)st.st_size;
            d->nFileSizeHigh = (DWORD)(sz >> 32);
            d->nFileSizeLow = (DWORD)(sz & 0xFFFFFFFFu);
            long long sec = (long long)st.st_mtime + 11644473600LL;
            unsigned long long ft = (unsigned long long)sec * 10000000ULL;
            d->ftLastWriteTime.dwLowDateTime = (DWORD)(ft & 0xFFFFFFFFu);
            d->ftLastWriteTime.dwHighDateTime = (DWORD)(ft >> 32);
            d->ftCreationTime = d->ftLastWriteTime;
            d->ftLastAccessTime = d->ftLastWriteTime;
            if (S_ISDIR(st.st_mode)) d->dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
        }
    }
    return TRUE;
}

HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW* data) {
    char* u = x_path_u8(pattern);
    if (!u) return INVALID_HANDLE_VALUE;
    char* slash = strrchr(u, '/');
    char* bslash = strrchr(u, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    char dirp[1024], pat[256];
    if (slash) {
        size_t dl = (size_t)(slash - u);
        if (dl >= sizeof(dirp)) dl = sizeof(dirp) - 1;
        memcpy(dirp, u, dl);
        dirp[dl] = 0;
        strncpy(pat, slash + 1, sizeof(pat) - 1);
        pat[sizeof(pat) - 1] = 0;
        if (dl == 0) strcpy(dirp, "/");
    } else {
        strcpy(dirp, ".");
        strncpy(pat, u, sizeof(pat) - 1);
        pat[sizeof(pat) - 1] = 0;
    }
    free(u);
    DIR* dd = opendir(dirp);
    if (!dd) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    XFind* f = (XFind*)calloc(1, sizeof(XFind));
    f->dir = dd;
    strncpy(f->dirpart, dirp, sizeof(f->dirpart) - 1);
    strncpy(f->pat, pat, sizeof(f->pat) - 1);
    f->first = 1;
    /* 读第一项（跳过 . / ..，与 Windows FindFirstFile 语义一致；fnmatch("*") 会匹配点目录） */
    struct dirent* ent;
    while ((ent = readdir(dd)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (fnmatch(f->pat, ent->d_name, 0) == 0) {
            x_fill_find(f, data, ent->d_name, ent->d_type == DT_DIR);
            f->first = 0;
            return (HANDLE)f;
        }
    }
    closedir(dd);
    free(f);
    SetLastError(ERROR_FILE_NOT_FOUND);
    return INVALID_HANDLE_VALUE;
}

BOOL FindNextFileW(HANDLE h, WIN32_FIND_DATAW* data) {
    XFind* f = (XFind*)h;
    if (!f || !f->dir) return FALSE;
    struct dirent* ent;
    while ((ent = readdir(f->dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (fnmatch(f->pat, ent->d_name, 0) == 0) {
            x_fill_find(f, data, ent->d_name, ent->d_type == DT_DIR);
            return TRUE;
        }
    }
    SetLastError(ERROR_NO_MORE_FILES);
    return FALSE;
}

BOOL FindClose(HANDLE h) {
    XFind* f = (XFind*)h;
    if (!f) return FALSE;
    if (f->dir) closedir(f->dir);
    free(f);
    return TRUE;
}

/* Windows 下 GetModuleFileName 返回可执行文件完整路径（调用方用 strrchr('\\') 去掉文件名得到程序目录）。
 * 鸿蒙端没有同名 exe 文件，返回 "<基础目录>\\xizhao_pc.exe" 保持同样的“路径+文件名”语义，
 * 使 db/compliance/eval/ocr 等按 Windows 规则截目录的代码在鸿蒙上得到正确目录。 */
DWORD GetModuleFileNameW(HMODULE mod, LPWSTR buf, DWORD size) {
    (void)mod;
    char full[1100];
    if (!buf || size == 0) return 0;
    snprintf(full, sizeof(full), "%s\\xizhao_pc.exe", g_base_dir);
    MultiByteToWideChar(CP_UTF8, 0, full, -1, buf, (int)size);
    buf[size - 1] = 0; /* 截断时 MultiByteToWideChar 不写结束符，补 NUL 防止 wcslen 越界 */
    return (DWORD)wcslen(buf);
}

DWORD GetTempPathW(DWORD size, LPWSTR buf) {
    if (!buf || size == 0) return 0;
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s/tmp", g_base_dir);
    mkdir(tmp, 0777);
    MultiByteToWideChar(CP_UTF8, 0, tmp, -1, buf, (int)size);
    buf[size - 1] = 0;
    return (DWORD)wcslen(buf);
}

DWORD GetEnvironmentVariableW(LPCWSTR name, LPWSTR buf, DWORD size) {
    char* n = X_W2U8_Alloc(name);
    if (!n) return 0;
    const char* v = getenv(n);
    free(n);
    if (!v) return 0;
    if (!buf || size == 0) return (DWORD)strlen(v);
    MultiByteToWideChar(CP_UTF8, 0, v, -1, buf, (int)size);
    return (DWORD)strlen(v);
}

BOOL CreateProcessW(LPCWSTR app, LPWSTR cmdline, LPVOID pa, LPVOID ta, BOOL inherit, DWORD flags,
                    LPVOID env, LPCWSTR cwd, LPVOID si, LPVOID pi) {
    (void)app; (void)cmdline; (void)pa; (void)ta; (void)inherit; (void)flags; (void)env;
    (void)cwd; (void)si; (void)pi;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

BOOL GetLocalTime_(SYSTEMTIME* st) {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    st->wYear = (WORD)(tmv.tm_year + 1900);
    st->wMonth = (WORD)(tmv.tm_mon + 1);
    st->wDayOfWeek = (WORD)tmv.tm_wday;
    st->wDay = (WORD)tmv.tm_mday;
    st->wHour = (WORD)tmv.tm_hour;
    st->wMinute = (WORD)tmv.tm_min;
    st->wSecond = (WORD)tmv.tm_sec;
    st->wMilliseconds = 0;
    return TRUE;
}
void GetSystemTimeAsFileTime_(FILETIME* ft) {
    if (ft) { ft->dwLowDateTime = 0; ft->dwHighDateTime = 0; }
}


DWORD GetFullPathNameW(LPCWSTR path, DWORD nBufferLength, LPWSTR buffer, LPWSTR* filePart) {
    if (!path) return 0;
    char* u = x_path_u8(path);
    if (!u) return 0;
    char full[2048];
    if (u[0] == '/') {
        strncpy(full, u, sizeof(full) - 1);
        full[sizeof(full) - 1] = 0;
    } else {
        snprintf(full, sizeof(full), "%s/%s", g_base_dir, u);
    }
    free(u);
    /* 词法规范化化简：处理 .. / . */
    {
        char norm[2048];
        char* parts[128];
        int np = 0;
        char tmp[2048];
        strncpy(tmp, full, sizeof(tmp) - 1); tmp[sizeof(tmp) - 1] = 0;
        char* p = tmp;
        while (*p) {
            while (*p == '/') p++;
            if (!*p) break;
            char* st = p;
            while (*p && *p != '/') p++;
            if (*p) *p++ = 0;
            if (strcmp(st, ".") == 0) continue;
            if (strcmp(st, "..") == 0) { if (np > 0) np--; continue; }
            if (np < 128) parts[np++] = st;
        }
        size_t o = 0;
        norm[o++] = '/';
        for (int i = 0; i < np; i++) {
            size_t l = strlen(parts[i]);
            if (o + l + 2 >= sizeof(norm)) break;
            memcpy(norm + o, parts[i], l); o += l;
            if (i + 1 < np) norm[o++] = '/';
        }
        norm[o] = 0;
        strncpy(full, norm, sizeof(full) - 1); full[sizeof(full) - 1] = 0;
    }
    DWORD n = (DWORD)strlen(full);
    if (!buffer || nBufferLength == 0) return n + 1;
    if (n + 1 > nBufferLength) return n + 1;
    MultiByteToWideChar(CP_UTF8, 0, full, -1, buffer, (int)nBufferLength);
    if (filePart) *filePart = NULL;
    return n;
}

DWORD GetFinalPathNameByHandleW(HANDLE h, LPWSTR out, DWORD cap, DWORD flags) {
    (void)flags;
    XFile* f = (XFile*)h;
    if (!f || f->kind != 2 || !out || cap == 0) return 0;
    char linkp[64], target[2048];
    snprintf(linkp, sizeof(linkp), "/proc/self/fd/%d", f->fd);
    ssize_t n = readlink(linkp, target, sizeof(target) - 1);
    if (n <= 0) return 0;
    target[n] = 0;
    DWORD need = (DWORD)MultiByteToWideChar(CP_UTF8, 0, target, -1, NULL, 0);
    if (need > cap) return need;
    MultiByteToWideChar(CP_UTF8, 0, target, -1, out, (int)cap);
    return (DWORD)wcslen(out);
}

BOOL GetFileAttributesExW(LPCWSTR path, int infoLevel, LPVOID data) {
    (void)infoLevel;
    if (!path || !data) return FALSE;
    char* u = x_path_u8(path);
    if (!u) return FALSE;
    struct stat st;
    int rc = stat(u, &st);
    free(u);
    if (rc != 0) { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
    WIN32_FILE_ATTRIBUTE_DATA* d = (WIN32_FILE_ATTRIBUTE_DATA*)data;
    memset(d, 0, sizeof(*d));
    d->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    d->nFileSizeHigh = (DWORD)(((unsigned long long)st.st_size) >> 32);
    d->nFileSizeLow = (DWORD)((unsigned long long)st.st_size & 0xFFFFFFFFu);
    return TRUE;
}


#include <ifaddrs.h>
#include <net/if.h>

int InetPtonA(int family, const char* src, void* dst) {
    return inet_pton(family, src, dst) == 1 ? 1 : 0;
}

ULONG GetAdaptersAddresses(ULONG family, ULONG flags, PVOID reserved, PIP_ADAPTER_ADDRESSES addrs, PULONG size) {
    (void)flags; (void)reserved;
    if (!addrs || !size) return ERROR_INVALID_PARAMETER;
    struct ifaddrs* ifa0 = NULL;
    if (getifaddrs(&ifa0) != 0) return ERROR_NO_MORE_FILES;
    int n = 0;
    for (struct ifaddrs* it = ifa0; it; it = it->ifa_next) {
        if (!it->ifa_addr) continue;
        int fam = it->ifa_addr->sa_family;
        if (fam == AF_INET || fam == AF_INET6) n++;
    }
    size_t need = sizeof(IP_ADAPTER_ADDRESSES);
    size_t per = sizeof(IP_ADAPTER_UNICAST_ADDRESS) + sizeof(struct sockaddr_storage);
    need += (size_t)n * per;
    if (*size < need) { *size = (ULONG)need; freeifaddrs(ifa0); return ERROR_BUFFER_OVERFLOW; }
    memset(addrs, 0, need);
    IP_ADAPTER_ADDRESSES* ad = addrs;
    unsigned char* cursor = (unsigned char*)addrs + sizeof(IP_ADAPTER_ADDRESSES);
    IP_ADAPTER_UNICAST_ADDRESS* un = NULL;
    for (struct ifaddrs* it = ifa0; it; it = it->ifa_next) {
        if (!it->ifa_addr) continue;
        int fam = it->ifa_addr->sa_family;
        if (fam != AF_INET && fam != AF_INET6) continue;
        if (fam == AF_INET && family == AF_INET6) continue;
        if (fam == AF_INET6 && family == AF_INET) continue;
        IP_ADAPTER_UNICAST_ADDRESS* node = (IP_ADAPTER_UNICAST_ADDRESS*)cursor;
        cursor += sizeof(IP_ADAPTER_UNICAST_ADDRESS);
        struct sockaddr_storage* ss = (struct sockaddr_storage*)cursor;
        cursor += sizeof(struct sockaddr_storage);
        memset(node, 0, sizeof(*node));
        memset(ss, 0, sizeof(*ss));
        if (fam == AF_INET) memcpy(ss, it->ifa_addr, sizeof(struct sockaddr_in));
        else memcpy(ss, it->ifa_addr, sizeof(struct sockaddr_in6));
        node->Address.lpSockaddr = (struct sockaddr*)ss;
        node->Address.iSockaddrLength = fam == AF_INET ? (int)sizeof(struct sockaddr_in) : (int)sizeof(struct sockaddr_in6);
        if (!un) ad->FirstUnicastAddress = node;
        else un->Next = node;
        un = node;
    }
    freeifaddrs(ifa0);
    *size = (ULONG)need;
    return 0;
}

HMODULE LoadLibraryW(LPCWSTR name) {
    if (!name) return NULL;
    char* u = X_W2U8_Alloc(name);
    if (!u) return NULL;
    int ok = (strstr(u, "iphlpapi") != NULL);
    free(u);
    return ok ? (HMODULE)(uintptr_t)0x1001 : NULL;
}
BOOL FreeLibrary(HMODULE h) { (void)h; return TRUE; }
void* GetProcAddress(HMODULE h, const char* name) {
    (void)h;
    if (name && strcmp(name, "GetAdaptersAddresses") == 0) return (void*)GetAdaptersAddresses;
    return NULL;
}

typedef struct { int kind; } XJob;
HANDLE CreateJobObjectW(LPVOID sa, LPCWSTR name) { (void)sa; (void)name; XJob* j = (XJob*)calloc(1, sizeof(XJob)); if (j) j->kind = 3; return (HANDLE)j; }
BOOL SetInformationJobObject(HANDLE job, int infoClass, LPVOID info, DWORD len) { (void)job; (void)infoClass; (void)info; (void)len; return TRUE; }
BOOL AssignProcessToJobObject(HANDLE job, HANDLE proc) { (void)job; (void)proc; return TRUE; }
BOOL TerminateJobObject(HANDLE job, UINT code) { (void)job; (void)code; return TRUE; }
BOOL TerminateProcess(HANDLE h, UINT code) { (void)h; (void)code; return FALSE; }
DWORD ResumeThread(HANDLE h) { (void)h; return 0; }
BOOL GetExitCodeProcess(HANDLE h, DWORD* code) { (void)h; if (code) *code = 0; return TRUE; }
time_t X_mkgmtime(struct tm* tm) { return timegm(tm); }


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
    snprintf(buf, size, "%s\\xizhao_pc.exe", g_base_dir);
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
    outBuf[outLen - 1] = 0;
    return (DWORD)wcslen(outBuf);
}

DWORD GetTempFileNameW(LPCWSTR path, LPCWSTR prefix, UINT unique, LPWSTR outBuf) {
    char p[1024] = {0}, pre[64];
    static volatile unsigned s_seq = 0;
    strcpy(pre, "tmp");
    if (path) WideCharToMultiByte(CP_UTF8, 0, path, -1, p, sizeof(p), NULL, NULL);
    if (prefix) WideCharToMultiByte(CP_UTF8, 0, prefix, -1, pre, sizeof(pre), NULL, NULL);
    for (char* q = p; *q; ++q) if (*q == '\\') *q = '/';
    for (int ch = 0; ch < (int)sizeof(pre) - 1; ch++) {
        if (pre[ch] == '/' || pre[ch] == '\\' || pre[ch] == ':' || pre[ch] == '*' ||
            pre[ch] == '?' || pre[ch] == '"' || pre[ch] == '<' || pre[ch] == '>' || pre[ch] == '|') pre[ch] = '_';
        if (!pre[ch]) break;
    }
    if (!outBuf) return 0;
    /* 与 Windows 语义一致：unique=0 时自动选一个尚未占用的编号并创建空文件，成功返回非 0 编号 */
    unsigned base = unique ? (unique & 0xFFFFu) : (unsigned)(__atomic_add_fetch(&s_seq, 1, __ATOMIC_SEQ_CST) & 0xFFFFu);
    for (unsigned t = 0; t < 0xFFFFu; t++) {
        unsigned num = (base + t) & 0xFFFFu;
        char full[1300];
        snprintf(full, sizeof(full), "%s/%s%04x.tmp", p[0] ? p : g_base_dir, pre, num);
        int fd = open(full, O_CREAT | O_EXCL | O_RDWR, 0666);
        if (fd >= 0) {
            close(fd);
            /* 调用方按 Windows 约定提供 MAX_PATH(260) 宽的缓冲区，此前固定写 1024 可能越界 */
            MultiByteToWideChar(CP_UTF8, 0, full, -1, outBuf, MAX_PATH);
            outBuf[MAX_PATH - 1] = 0;
            return (DWORD)(num ? num : 1);
        }
        if (errno != EEXIST) break;
    }
    SetLastError(ERROR_ACCESS_DENIED);
    return 0;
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
    struct timespec ts[2];
    ts[0].tv_sec = (time_t)x_ft_to_sec(w); ts[0].tv_nsec = 0;
    ts[1] = ts[0];
    return futimens(f->fd, ts) == 0 ? TRUE : FALSE;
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
    if (!in || !out) return FALSE;
    /* FILETIME 为 UTC，转换为本地时间：按该时刻所在时区偏移平移（含夏令时） */
    time_t t = (time_t)x_ft_to_sec(in);
    struct tm lt;
    localtime_r(&t, &lt);
    time_t ltAsUtc = timegm(&lt); /* localtime 分解字段按 UTC 解释 = t + 时区偏移 */
    long long off = (long long)ltAsUtc - (long long)t;
    unsigned long long v = (((unsigned long long)in->dwHighDateTime << 32) | in->dwLowDateTime);
    v = (unsigned long long)((long long)v + off * 10000000LL);
    out->dwLowDateTime = (DWORD)(v & 0xFFFFFFFFULL);
    out->dwHighDateTime = (DWORD)(v >> 32);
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
