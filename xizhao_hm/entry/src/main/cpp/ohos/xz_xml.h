/* xz_xml.h - 轻量 XML DOM 解析（支持命名空间本地名、实体解码、CDATA、属性） */
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XzXmlNode XzXmlNode;
struct XzXmlNode {
    int is_text;                 /* 1=文本节点 */
    char* text;                  /* 文本节点内容（实体已解码） */
    char* name;                  /* 元素本地名（冒号后半部分） */
    char* raw_name;              /* 原始限定名 */
    char** attr_raw;             /* 属性原始名 */
    char** attr_local;           /* 属性本地名 */
    char** attr_val;             /* 属性值（实体已解码） */
    int nattr, acap;
    XzXmlNode** kids;            /* 子节点（文本节点与元素节点按文档顺序） */
    int nkids, kcap;
};

/* 解析 XML，成功返回根元素节点，失败返回 NULL。 */
XzXmlNode* xz_xml_parse(const unsigned char* data, size_t len, char* err, size_t ecap);
void xz_xml_free(XzXmlNode* node);
/* 元素的直接前导文本（对应 ElementTree 的 e.text），无则返回 "" */
const char* xz_xml_text(const XzXmlNode* node);
/* 按本地属性名查找属性值，未找到返回 NULL */
const char* xz_xml_attr(const XzXmlNode* node, const char* local_name);
/* 文档顺序查找第一个本地名为 name 的元素（深度优先，含 root） */
XzXmlNode* xz_xml_find_first(XzXmlNode* root, const char* name);

#ifdef __cplusplus
}
#endif
