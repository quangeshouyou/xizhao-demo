// 鸿蒙平台适配层（Win32 -> POSIX）占位实现：真实移植按模块逐步接入。
#include <string.h>
#include <pthread.h>

static volatile int g_started = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

int XizhaoBackendStart(const char* dataDir) {
    (void)dataDir;
    pthread_mutex_lock(&g_lock);
    g_started = 1;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int XizhaoBackendStop(void) {
    pthread_mutex_lock(&g_lock);
    g_started = 0;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

const char* XizhaoBackendVersion(void) {
    return "7.0.0-harmony";
}
