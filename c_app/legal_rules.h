#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 从 start 起增加 workdays 个工作日（跳过周末和法定节假日；调休上班日计入）。
   成功 1，out 为 "YYYY-MM-DD HH:MM:SS"（保留 start 的时分秒） */
int LegalAddWorkdays(const char* start, int workdays, char* out, int cap);

/* 按强制措施类型计算法定期限。type 支持：传唤/拘传/刑事拘留/拘留/逮捕/取保候审/监视居住/行政拘留。
   成功 1，due 为到期时间，basis 为法条 */
int LegalMeasureDeadline(const char* type, const char* start, char* due, int cap,
                         char* basis, int bcap);

/* 校验延期是否超过法定上限。current_days/add_days 为自然日。允许 1，不允许 0 并写 msg */
int LegalCanExtend(const char* type, int current_days, int add_days, char* msg, int cap);

/* 导入节假日/调休文件。每行：
   "2026-02-17 春节" 表示法定节假日；
   "work 2026-02-14 调休上班" 表示调休工作日。成功 1 */
int LegalHolidayImport(const char* file_path, char* err, int ecap);

#ifdef __cplusplus
}
#endif
