#pragma once
/* 视觉能力模块：图片场景理解、OCR、人脸可见特征描述、文书识别，
 * 以及人脸属性分析/比对服务客户端。
 * 说明：所有能力都依赖外部视觉服务配置；未配置时明确返回失败，
 * 绝不使用文本模型或本地规则伪造结果。 */

#ifdef __cplusplus
extern "C" {
#endif

/* 视觉理解。mode: scene/ocr/face/document。成功返回 1，out 为模型文本 */
int VisionAnalyze(const char* image_b64, const char* mime, const char* mode,
                  char* out, int cap, char* err, int ecap);

/* 将分析结果写入 evidence_analysis；成功 1 */
int VisionStoreAnalysis(const char* evidence_id, const char* kind, const char* result,
                        char* err, int ecap);

/* 返回某证据全部分析的 malloc JSON 数组字符串；无则返回 "[]" */
char* VisionAnalysesJson(const char* evidence_id);

/* 人脸服务：分析属性或比对。payload_json 由调用方传 {"image":"base64","mime":"image/jpeg","compare_image":"..."} 等 */
int FaceServiceCall(const char* payload_json, char* out, int cap, char* err, int ecap);

#ifdef __cplusplus
}
#endif
