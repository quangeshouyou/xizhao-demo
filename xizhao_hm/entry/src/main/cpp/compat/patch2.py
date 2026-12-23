# -*- coding: utf-8 -*-
"""兼容层第二批补丁：LARGE_INTEGER、进程/Job、网卡枚举、WinHTTP 常量、agents.c 字符字面量。"""
import os
D = os.path.dirname(os.path.abspath(__file__))

h = open(os.path.join(D, 'ohos_compat.h'), encoding='utf-8').read()
old = "typedef struct _LARGE_INTEGER { long long QuadPart; } LARGE_INTEGER;"
new = """typedef union _LARGE_INTEGER {
    struct { DWORD LowPart; LONG HighPart; };
    long long QuadPart;
} LARGE_INTEGER;
typedef union _ULARGE_INTEGER {
    struct { DWORD LowPart; DWORD HighPart; };
    unsigned long long QuadPart;
} ULARGE_INTEGER;"""
if old in h:
    h = h.replace(old, new)

add = r'''
typedef size_t SIZE_T;
typedef uintptr_t ULONG_PTR;
typedef struct _SECURITY_ATTRIBUTES { DWORD nLength; LPVOID lpSecurityDescriptor; BOOL bInheritHandle; } SECURITY_ATTRIBUTES;
typedef struct _STARTUPINFOW {
    DWORD cb; LPWSTR lpReserved; LPWSTR lpDesktop; LPWSTR lpTitle;
    DWORD dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute;
    DWORD dwFlags; WORD wShowWindow; WORD cbReserved2; LPBYTE lpReserved2;
    HANDLE hStdInput; HANDLE hStdOutput; HANDLE hStdError;
} STARTUPINFOW;
typedef STARTUPINFOW STARTUPINFO;
typedef struct _PROCESS_INFORMATION { HANDLE hProcess; HANDLE hThread; DWORD dwProcessId; DWORD dwThreadId; } PROCESS_INFORMATION;
#ifndef STARTF_USESHOWWINDOW
#define STARTF_USESHOWWINDOW 0x00000001
#endif
#ifndef HANDLE_FLAG_INHERIT
#define HANDLE_FLAG_INHERIT 0x00000001
#endif
#ifndef FILE_FLAG_OPEN_REPARSE_POINT
#define FILE_FLAG_OPEN_REPARSE_POINT 0x00200000
#endif
#ifndef FILE_FLAG_SEQUENTIAL_SCAN
#define FILE_FLAG_SEQUENTIAL_SCAN 0x08000000
#endif
#ifndef ERROR_BUFFER_OVERFLOW
#define ERROR_BUFFER_OVERFLOW 111
#endif
#ifndef NO_ERROR
#define NO_ERROR 0
#endif
#ifndef GAA_FLAG_SKIP_ANYCAST
#define GAA_FLAG_SKIP_ANYCAST 0x2
#define GAA_FLAG_SKIP_MULTICAST 0x4
#define GAA_FLAG_SKIP_DNS_SERVER 0x8
#endif
typedef struct _SOCKET_ADDRESS { struct sockaddr* lpSockaddr; int iSockaddrLength; } SOCKET_ADDRESS;
typedef struct _IP_ADAPTER_UNICAST_ADDRESS {
    struct _IP_ADAPTER_UNICAST_ADDRESS* Next;
    SOCKET_ADDRESS Address;
} IP_ADAPTER_UNICAST_ADDRESS;
typedef IP_ADAPTER_UNICAST_ADDRESS* PIP_ADAPTER_UNICAST_ADDRESS;
typedef struct _IP_ADAPTER_ADDRESSES {
    struct _IP_ADAPTER_ADDRESSES* Next;
    PIP_ADAPTER_UNICAST_ADDRESS FirstUnicastAddress;
    DWORD IfIndex;
} IP_ADAPTER_ADDRESSES;
typedef IP_ADAPTER_ADDRESSES* PIP_ADAPTER_ADDRESSES;
ULONG GetAdaptersAddresses(ULONG family, ULONG flags, PVOID reserved, PIP_ADAPTER_ADDRESSES addrs, PULONG size);
int InetPtonA(int family, const char* src, void* dst);
HMODULE LoadLibraryW(LPCWSTR name);
BOOL FreeLibrary(HMODULE h);
void* GetProcAddress(HMODULE h, const char* name);
BOOL TerminateProcess(HANDLE h, UINT code);
DWORD ResumeThread(HANDLE h);
BOOL GetExitCodeProcess(HANDLE h, DWORD* code);
HANDLE CreateJobObjectW(LPVOID sa, LPCWSTR name);
BOOL SetInformationJobObject(HANDLE job, int infoClass, LPVOID info, DWORD len);
BOOL AssignProcessToJobObject(HANDLE job, HANDLE proc);
BOOL TerminateJobObject(HANDLE job, UINT code);
#define JobObjectExtendedLimitInformation 9
#define JOB_OBJECT_LIMIT_ACTIVE_PROCESS 0x00000008
#define JOB_OBJECT_LIMIT_PROCESS_MEMORY 0x00000100
#define JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE 0x00002000
typedef struct _JOBOBJECT_BASIC_LIMIT_INFORMATION {
    LARGE_INTEGER PerProcessUserTimeLimit;
    LARGE_INTEGER PerJobUserTimeLimit;
    DWORD LimitFlags;
    SIZE_T MinimumWorkingSetSize;
    SIZE_T MaximumWorkingSetSize;
    DWORD ActiveProcessLimit;
    ULONG_PTR Affinity;
    DWORD PriorityClass;
    DWORD SchedulingClass;
} JOBOBJECT_BASIC_LIMIT_INFORMATION;
typedef struct _IO_COUNTERS {
    ULONGLONG ReadOperationCount, WriteOperationCount, OtherOperationCount;
    ULONGLONG ReadTransferCount, WriteTransferCount, OtherTransferCount;
} IO_COUNTERS;
typedef struct _JOBOBJECT_EXTENDED_LIMIT_INFORMATION {
    JOBOBJECT_BASIC_LIMIT_INFORMATION BasicLimitInformation;
    IO_COUNTERS IoInfo;
    SIZE_T ProcessMemoryLimit;
    SIZE_T JobMemoryLimit;
    SIZE_T PeakProcessMemoryUsed;
    SIZE_T PeakJobMemoryUsed;
} JOBOBJECT_EXTENDED_LIMIT_INFORMATION;
time_t X_mkgmtime(struct tm* tm);
#define _mkgmtime X_mkgmtime
'''
if 'GetAdaptersAddresses' not in h:
    h = h.replace('void* LocalFree(void* p);', 'void* LocalFree(void* p);' + add)
open(os.path.join(D, 'ohos_compat.h'), 'w', encoding='utf-8').write(h)

w = open(os.path.join(D, 'winhttp.h'), encoding='utf-8').read()
w = w.replace('DWORD WinHttpWebSocketCompleteUpgrade(HINTERNET request, DWORD_PTR ctx);',
              'HINTERNET WinHttpWebSocketCompleteUpgrade(HINTERNET request, DWORD_PTR ctx);')
if 'WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS' not in w:
    w = w.replace('#define ERROR_WINHTTP_TIMEOUT 12002',
                  '#define WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS 1000\n#define WINHTTP_NO_REQUEST_DATA NULL\n#define ERROR_WINHTTP_TIMEOUT 12002')
open(os.path.join(D, 'winhttp.h'), 'w', encoding='utf-8').write(w)

c = open(os.path.join(D, 'ohos_compat.c'), encoding='utf-8').read()
if 'GetAdaptersAddresses' not in c:
    c += r'''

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
    for (struct ifaddrs* it = ifa0; it; it = it->Next) {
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
    for (struct ifaddrs* it = ifa0; it; it = it->Next) {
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
'''
    open(os.path.join(D, 'ohos_compat.c'), 'w', encoding='utf-8').write(c)

# CloseHandle 识别 job 类型
c = open(os.path.join(D, 'ohos_compat.c'), encoding='utf-8').read()
old_ch = """        /* 仍在运行：不 join（避免阻塞），交给 WaitForSingleObject */
        return TRUE;
    }
    return TRUE;"""
new_ch = """        /* 仍在运行：不 join（避免阻塞），交给 WaitForSingleObject */
        return TRUE;
    }
    if (kind == 3) { free(h); return TRUE; }
    return TRUE;"""
if old_ch in c:
    c = c.replace(old_ch, new_ch)
    open(os.path.join(D, 'ohos_compat.c'), 'w', encoding='utf-8').write(c)

# agents.c 多字节字符字面量修正（clang 不接受 char 字面量放中文；strchr -> strstr 语义等价）
p = r'E:/yixiang/c_app/agents.c'
s = open(p, encoding='utf-8').read()
s2 = s.replace("strchr(gender, '男')", 'strstr(gender, "男")').replace("strchr(gender, '女')", 'strstr(gender, "女")')
if s2 != s:
    open(p, 'w', encoding='utf-8').write(s2)
    print('agents.c fixed')

# try_build 增加 -D_WIN32
tb = open(os.path.join(D, 'try_build.sh'), encoding='utf-8').read()
if '-D_WIN32' not in tb:
    tb = tb.replace('-O1 -c -w ', '-O1 -c -w -D_WIN32 ')
    open(os.path.join(D, 'try_build.sh'), 'w', encoding='utf-8').write(tb)
print('patch2 ok')
