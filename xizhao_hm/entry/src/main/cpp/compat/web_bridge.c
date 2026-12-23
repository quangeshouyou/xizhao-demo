/* 鸿蒙兼容层：Web*（网页自动化）桥 -> ArkWeb（loadUrl / runJavaScript）。
 * 复用 http_bridge 的任务队列（kind 5=导航 6=执行JS 7=CDP 事件仿真）。 */
#include "ohos_compat.h"
#include <stdlib.h>
#include <string.h>

int XizhaoWebCall(int kind, const char* a, const char* b, char** out);

int WebNavUtf8(const char* url) {
    return XizhaoWebCall(5, url ? url : "", NULL, NULL) == 1 ? 1 : 0;
}

int WebEvalJs(const char* js) {
    char* r = NULL;
    int ok = XizhaoWebCall(6, js ? js : "", NULL, &r);
    if (r) free(r);
    return ok == 1 ? 1 : 0;
}

int WebCdp(const char* method, const char* paramsJson) {
    char* r = NULL;
    int ok = XizhaoWebCall(7, method ? method : "", paramsJson ? paramsJson : "{}", &r);
    if (r) free(r);
    return ok == 1 ? 1 : 0;
}
