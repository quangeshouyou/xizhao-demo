/* xz_multimodal.h - 犀照「多模态语义融合中心」模块（双端同源）
 * 程序负责确定性的时间对齐与事件整理（timeline / modalities_present），
 * 语义理解（语义归类/跨模态冲突/关键词实体/无障碍应答/摘要）全部调用大模型完成；
 * 大模型未配置、调用失败或返回非法 JSON 时返回 ok:false + code + 中文 message（失败透明）。
 * 输出可供询问/笔录/线索使用（仅辅助，须人工复核）。
 * 约束：C99 + cJSON + ai.h；不读 DB、不读文件，模块内无全局可变状态。
 */
#ifndef XIZHAO_MULTIMODAL_H
#define XIZHAO_MULTIMODAL_H

#ifdef __cplusplus
extern "C" {
#endif

/* 多模态理解入口。
 * req_json: 请求 JSON 字符串（UTF-8）
 * err/err_cap: 出错时写入中文错误说明（可为 NULL/0）
 * 返回：malloc 的 UTF-8 JSON 字符串，调用方 free；绝不返回 NULL（异常时返回 ok:false JSON）。 */
char* XzMultimodalUnderstand(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_MULTIMODAL_H */
