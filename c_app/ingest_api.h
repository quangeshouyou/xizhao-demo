#pragma once
/* 犀照·闻简文件接收与智能入库服务。
 * 监听 0.0.0.0，默认端口 8767。
 * 真实保存原始字节、流式 SHA-256、调用解析脚本、AI 分类与自动关联；
 * 未配置或失败时如实返回错误，不伪造解析文本或分类结果。 */

#ifdef __cplusplus
extern "C" {
#endif

/* 启动服务。port<=0 使用 8767。成功返回 1；失败返回 0 并写 err。 */
int  IngestApiStart(int port, char* err, int ecap);

/* 停止服务；可重复调用。 */
void IngestApiStop(void);

/* 1 表示正在运行。 */
int  IngestApiRunning(void);

/* 生成手机拍照上传页 URL（JSON：{ok,ip,port,url}），成功返回 1。 */
int  IngestPhoneUploadUrl(const char* caseId, char* out, int cap);

#ifdef __cplusplus
}
#endif
