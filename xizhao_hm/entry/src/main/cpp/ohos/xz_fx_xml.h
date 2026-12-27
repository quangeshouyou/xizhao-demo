/* 犀照·鸿蒙取证插件原生实现：最小 XML 解析器（UFDR / accounts.xml / plist XML 使用） */
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XzXmlAttr {
    char* name;
    char* value;
    struct XzXmlAttr* next;
} XzXmlAttr;

typedef struct XzXmlElem {
    char* tag;
    XzXmlAttr* attrs;
    XzXmlAttr* attrs_tail;
    char* text;           /* 直接文本（首个子元素之前） */
    size_t text_len;
    size_t text_cap;
    struct XzXmlElem** children;
    int nchild;
    int child_cap;
} XzXmlElem;

/* 解析 XML 字节流；失败返回 NULL 并写 err（不解析 DTD 实体） */
XzXmlElem* XzFxXmlParse(const unsigned char* data, size_t len, char* err, int ecap);
void XzFxXmlFree(XzXmlElem* e);
const char* XzFxXmlAttrGet(const XzXmlElem* e, const char* name);
/* 去除 {namespace} 前缀以及 prefix:，返回新分配字符串 */
char* XzFxLocalTagDup(const char* tag);

#ifdef __cplusplus
}
#endif
