#pragma once
/* 成功返回 malloc 的 JSON：{"ok":true,"message":"...","report":{...}}；失败也返回 JSON，ok=false */
char* InterrogationAnalyze(const char* meeting_id, const char* focus, char* err, int ecap);
/* 读取某会议最近一份报告，返回 malloc JSON；无报告返回 NULL */
char* InterrogationReportJson(const char* meeting_id);
