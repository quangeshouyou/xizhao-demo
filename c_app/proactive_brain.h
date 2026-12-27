#pragma once

/* 主动研判大脑：基于全局态势 + 桌面/摄像头/麦克风在场感知 + 闻简/警用设备状态的
 * LLM 自主决策引擎（决定沉默 / 提醒桌面用户 / 推送到闻简 / 触发 Agent / 下发只读设备动作）。 */
#include "cJSON.h"

void ProactiveEnsureTables(void);
void ProactiveBrainStart(void);
void ProactiveBrainStop(void);
/* 事件/感知触发唤醒大脑评估（trigger: presence/device/wenjian/case_event 等） */
void ProactiveBrainKick(const char* trigger);

/* 桌面端在场上报与消息收件箱（均由 data_cmds.inc 桥接 action 调用） */
char* ProactiveStoreReportJson(cJSON* args);
char* ProactiveInboxPollJson(long long since_seq);
char* ProactiveInboxAckJson(cJSON* args);
