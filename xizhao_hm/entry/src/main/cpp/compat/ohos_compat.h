/* 鸿蒙（OHOS NDK, musl libc）下的 Win32 兼容层：使犀照 C 后端可以不改源码地编译运行。
 * 说明：OHOS 的 wchar_t 为 32 位 UTF-32；本兼容层的宽字符 API 按 Windows 语义实现。 */
#pragma once
#ifndef OHOS_COMPAT_H
#define OHOS_COMPAT_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <sys/time.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 基础类型 ---------------- */
typedef int BOOL;
typedef unsigned char BYTE;
typedef unsigned char UCHAR;
typedef unsigned short WORD;
typedef unsigned short USHORT;
typedef uint32_t DWORD;
typedef uint32_t ULONG;
typedef uint32_t UINT;
typedef int32_t LONG;
typedef int32_t INT;
typedef int16_t SHORT;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef uint64_t DWORD64;
typedef wchar_t WCHAR;
typedef char CHAR;
typedef wchar_t TCHAR;
typedef void* HANDLE;
typedef void* LPVOID;
typedef const void* LPCVOID;
typedef char* LPSTR;
typedef const char* LPCSTR;
typedef wchar_t* LPWSTR;
typedef const wchar_t* LPCWSTR;
typedef BYTE* LPBYTE;
typedef intptr_t INT_PTR;
typedef uintptr_t UINT_PTR;
typedef intptr_t LPARAM;
typedef uintptr_t WPARAM;
typedef intptr_t LRESULT;
typedef int32_t HRESULT;
typedef int32_t NTSTATUS;
typedef void* HMODULE;
typedef void* HINSTANCE;
typedef void* HWND;
typedef void* HICON;
typedef void* HDC;
typedef void* HBITMAP;
typedef void* HBRUSH;
typedef void* HMENU;
typedef void* HFONT;
typedef void* HCURSOR;
typedef void* HKEY;
typedef int errno_t;
typedef uintptr_t DWORD_PTR;
typedef ULONG* PULONG;
typedef LONG* PLONG;
typedef DWORD* PDWORD;
typedef WORD* PWORD;
typedef DWORD* LPDWORD;
typedef void* PVOID_;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef INVALID_HANDLE_VALUE
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
#define WINAPI
#define CALLBACK
#define __stdcall
#define __cdecl

#ifndef UNICODE
#define UNICODE 1
#endif
#ifndef _UNICODE
#define _UNICODE 1
#endif

/* ---------------- 错误码 / 常量 ---------------- */
#define ERROR_SUCCESS 0
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_NO_MORE_FILES 18
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_ALREADY_EXISTS 183
#define ERROR_MORE_DATA 234
#define ERROR_INVALID_PARAMETER 87
#define ERROR_NOT_SUPPORTED 50
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define FILE_ATTRIBUTE_READONLY 0x1
#define FILE_ATTRIBUTE_HIDDEN 0x2
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_ARCHIVE 0x20
#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_ATTRIBUTE_TEMPORARY 0x100
#define CP_ACP 0
#define CP_UTF8 65001
#define INFINITE 0xFFFFFFFFu
#define WAIT_OBJECT_0 0
#define WAIT_TIMEOUT 258
#define WAIT_FAILED 0xFFFFFFFFu
#define STILL_ACTIVE 259
#define CREATE_NO_WINDOW 0x08000000
#define STARTF_USESTDHANDLES 0x00000100
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define OPEN_EXISTING 3
#define CREATE_ALWAYS 2
#define OPEN_ALWAYS 4
#define CREATE_NEW 1
#define TRUNCATE_EXISTING 5
#define FILE_SHARE_READ 1
#define FILE_SHARE_WRITE 2
#define FSCTL_SET_SPARSE 0x000900C4
#define MOVEFILE_REPLACE_EXISTING 0x1
#define MOVEFILE_WRITE_THROUGH 0x8
#define MOVEFILE_COPY_ALLOWED 0x2
#define MEM_COMMIT 0x1000
#define MEM_RESERVE 0x2000
#define MEM_RELEASE 0x8000
#define PAGE_READWRITE 0x04
#define FILE_APPEND_DATA 0x0004
#define INVALID_FILE_SIZE ((DWORD)0xFFFFFFFF)
#define FILE_BEGIN 0
#define FILE_CURRENT 1
#define FILE_END 2
#define SW_HIDE 0
#define SW_SHOW 5
#define SW_SHOWNORMAL 1
#define MB_OK 0
#define WM_QUIT 0x0012
#define WM_USER 0x0400

typedef struct _FILETIME { DWORD dwLowDateTime; DWORD dwHighDateTime; } FILETIME;
typedef struct _SYSTEMTIME {
    WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds;
} SYSTEMTIME;
typedef union _LARGE_INTEGER {
    struct { DWORD LowPart; LONG HighPart; };
    long long QuadPart;
} LARGE_INTEGER;
typedef union _ULARGE_INTEGER {
    struct { DWORD LowPart; DWORD HighPart; };
    unsigned long long QuadPart;
} ULARGE_INTEGER;

typedef struct _WIN32_FIND_DATAW {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime;
    FILETIME ftLastAccessTime;
    FILETIME ftLastWriteTime;
    DWORD nFileSizeHigh;
    DWORD nFileSizeLow;
    DWORD dwReserved0;
    DWORD dwReserved1;
    WCHAR cFileName[MAX_PATH];
    WCHAR cAlternateFileName[14];
} WIN32_FIND_DATAW;
typedef WIN32_FIND_DATAW WIN32_FIND_DATA;

/* ---------------- 线程 / 锁 ---------------- */
typedef struct { pthread_mutex_t m; } CRITICAL_SECTION;
typedef CRITICAL_SECTION* LPCRITICAL_SECTION;
void InitializeCriticalSection(CRITICAL_SECTION* cs);
void DeleteCriticalSection(CRITICAL_SECTION* cs);
void EnterCriticalSection(CRITICAL_SECTION* cs);
void LeaveCriticalSection(CRITICAL_SECTION* cs);
BOOL TryEnterCriticalSection(CRITICAL_SECTION* cs);

typedef struct { pthread_mutex_t m; int done; } INIT_ONCE;
#define INIT_ONCE_STATIC_INIT { PTHREAD_MUTEX_INITIALIZER, 0 }
typedef INIT_ONCE* PINIT_ONCE;
typedef void* PVOID;
BOOL InitOnceExecuteOnce(INIT_ONCE* once, BOOL (*cb)(void*, void*, void**), void* param, void** ctx);

typedef DWORD (*LPTHREAD_START_ROUTINE)(LPVOID);
HANDLE CreateThread(LPVOID sa, size_t stack, LPTHREAD_START_ROUTINE fn, LPVOID param, DWORD flags, DWORD* tid);
DWORD WaitForSingleObject(HANDLE h, DWORD ms);
BOOL CloseHandle(HANDLE h);
BOOL GetExitCodeThread(HANDLE h, DWORD* code);
BOOL TerminateThread(HANDLE h, DWORD code);
DWORD GetCurrentThreadId(void);
void ExitThread(DWORD code);
LONG InterlockedIncrement(LONG* p);
LONG InterlockedDecrement(LONG* p);
LONG InterlockedExchange(LONG* p, LONG v);
LONG InterlockedCompareExchange(LONG* p, LONG exch, LONG comp);
void Sleep(DWORD ms);
DWORD GetTickCount(void);
ULONGLONG GetTickCount64(void);
int64_t QueryPerformanceCounter_int64(void);
DWORD GetLastError(void);
void SetLastError(DWORD e);
BOOL QueryPerformanceCounter(LARGE_INTEGER* li);
BOOL QueryPerformanceFrequency(LARGE_INTEGER* li);

/* ---------------- 字符串（宽字符按 Windows 语义） ---------------- */
int MultiByteToWideChar(UINT cp, DWORD flags, const char* src, int srclen, wchar_t* dst, int dstcap);
int WideCharToMultiByte(UINT cp, DWORD flags, const wchar_t* src, int srclen, char* dst, int dstcap, const char* def, BOOL* used);
int X_Snwprintf(wchar_t* buf, size_t count, const wchar_t* fmt, ...);
int X_Vsnwprintf(wchar_t* buf, size_t count, const wchar_t* fmt, va_list ap);
FILE* X_wfopen(const wchar_t* path, const wchar_t* mode);
errno_t X_wfopen_s(FILE** f, const wchar_t* path, const wchar_t* mode);
errno_t X_fopen_s(FILE** f, const char* path, const char* mode);
int X_wcsicmp(const wchar_t* a, const wchar_t* b);
int X_wcsnicmp(const wchar_t* a, const wchar_t* b, size_t n);
errno_t X_wcscpy_s(wchar_t* dst, size_t dstsz, const wchar_t* src);
errno_t X_wcsncpy_s(wchar_t* dst, size_t dstsz, const wchar_t* src, size_t count);
errno_t X_wcscat_s(wchar_t* dst, size_t dstsz, const wchar_t* src);
errno_t X_strcpy_s(char* dst, size_t dstsz, const char* src);
errno_t X_strncpy_s(char* dst, size_t dstsz, const char* src, size_t count);
errno_t X_strcat_s(char* dst, size_t dstsz, const char* src);
errno_t X_localtime_s(struct tm* tm, const time_t* t);
errno_t X_gmtime_s(struct tm* tm, const time_t* t);
int X_swprintf(wchar_t* buf, size_t count, const wchar_t* fmt, ...);

#define _snprintf snprintf
#define _vsnprintf vsnprintf
#define _snscanf sscanf
#define _snwprintf X_Snwprintf
#define _vsnwprintf X_Vsnwprintf
#define swprintf X_swprintf
#define _swprintf X_Snwprintf
#define _strdup strdup
#define _wcsdup wcsdup
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#define _wcsicmp X_wcsicmp
#define _wcsnicmp X_wcsnicmp
#define _wfopen X_wfopen
#define _wfopen_s X_wfopen_s
#define fopen_s X_fopen_s
#define wcscpy_s X_wcscpy_s
#define wcsncpy_s X_wcsncpy_s
#define wcscat_s X_wcscat_s
#define strcpy_s X_strcpy_s
#define strncpy_s X_strncpy_s
#define strcat_s X_strcat_s
#define localtime_s X_localtime_s
#define gmtime_s X_gmtime_s
#define strtok_s strtok_r
#define sprintf_s snprintf
#define _itow X_itow
#define _wtoi X_wtoi
#define _wtol(w) ((long)X_wtoi(w))
wchar_t* X_itow(int v, wchar_t* buf, int radix);
int X_wtoi(const wchar_t* s);
size_t X_wcslen(const wchar_t* s);
void* LocalFree(void* p);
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
#ifndef _TRUNCATE
#define _TRUNCATE ((size_t)-1)
#endif
#ifndef CREATE_UNICODE_ENVIRONMENT
#define CREATE_UNICODE_ENVIRONMENT 0x00000400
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

#ifndef SecureZeroMemory
#define SecureZeroMemory(p, n) memset((p), 0, (n))
#endif
#ifndef ZeroMemory
#define ZeroMemory(p, n) memset((p), 0, (n))
#endif
#ifndef RtlZeroMemory
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#endif
#ifndef CopyMemory
#define CopyMemory(d, s, n) memcpy((d), (s), (n))
#endif

/* ---------------- 文件 / 路径 ---------------- */
HANDLE CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPVOID sa, DWORD disp, DWORD flags, HANDLE templ);
BOOL ReadFile(HANDLE h, LPVOID buf, DWORD n, DWORD* rd, LPVOID ov);
BOOL WriteFile(HANDLE h, LPCVOID buf, DWORD n, DWORD* wr, LPVOID ov);
BOOL GetFileSizeEx(HANDLE h, LARGE_INTEGER* out);
BOOL DeleteFileW(LPCWSTR path);
BOOL MoveFileExW(LPCWSTR src, LPCWSTR dst, DWORD flags);
BOOL CopyFileW(LPCWSTR src, LPCWSTR dst, BOOL fail_if_exists);
BOOL CreateDirectoryW(LPCWSTR path, LPVOID sa);
BOOL RemoveDirectoryW(LPCWSTR path);
DWORD GetFileAttributesW(LPCWSTR path);
BOOL SetFileAttributesW(LPCWSTR path, DWORD attrs);
typedef unsigned char* PUCHAR;
typedef char* PCHAR;
typedef void* PVOID_;
#ifndef CREATE_SUSPENDED
#define CREATE_SUSPENDED 0x00000004
#endif
#ifndef FILE_ATTRIBUTE_REPARSE_POINT
#define FILE_ATTRIBUTE_REPARSE_POINT 0x400
#endif
#ifndef FILE_SHARE_DELETE
#define FILE_SHARE_DELETE 4
#endif
#ifndef FILE_FLAG_BACKUP_SEMANTICS
#define FILE_FLAG_BACKUP_SEMANTICS 0x02000000
#endif
#ifndef FILE_NAME_NORMALIZED
#define FILE_NAME_NORMALIZED 0
#endif
#ifndef VOLUME_NAME_DOS
#define VOLUME_NAME_DOS 0
#endif
#ifndef GetFileExInfoStandard
#define GetFileExInfoStandard 0
#endif
typedef struct _WIN32_FILE_ATTRIBUTE_DATA {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime;
    FILETIME ftLastAccessTime;
    FILETIME ftLastWriteTime;
    DWORD nFileSizeHigh;
    DWORD nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA;
DWORD GetFullPathNameW(LPCWSTR path, DWORD nBufferLength, LPWSTR buffer, LPWSTR* filePart);
DWORD GetFinalPathNameByHandleW(HANDLE h, LPWSTR out, DWORD cap, DWORD flags);
BOOL GetFileAttributesExW(LPCWSTR path, int infoLevel, LPVOID data);

HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW* data);
BOOL FindNextFileW(HANDLE h, WIN32_FIND_DATAW* data);
BOOL FindClose(HANDLE h);
DWORD GetModuleFileNameW(HMODULE mod, LPWSTR buf, DWORD size);
DWORD GetTempPathW(DWORD size, LPWSTR buf);
DWORD GetEnvironmentVariableW(LPCWSTR name, LPWSTR buf, DWORD size);
BOOL CreateProcessW(LPCWSTR app, LPWSTR cmdline, LPVOID pa, LPVOID ta, BOOL inherit,
                    DWORD flags, LPVOID env, LPCWSTR cwd, LPVOID si, LPVOID pi);
BOOL GetLocalTime_(SYSTEMTIME* st);
void GetSystemTimeAsFileTime_(FILETIME* ft);

/* 基础目录（由 XizhaoBackendStart 设置）：替代 Windows 中 exe 所在目录 */
void XizhaoSetBaseDir(const char* utf8dir);
const char* XizhaoGetBaseDir(void);
char* X_U82W_Alloc(const char* s);   /* 返回 wchar_t*（以 char* 形式声明以兼容原代码） */
char* X_W2U8_Alloc(const wchar_t* s);

#ifdef __cplusplus
}
#endif
#endif /* OHOS_COMPAT_H */
