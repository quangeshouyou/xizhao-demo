#pragma once
/* 警用无人机 / 机器狗：设备注册、实时遥测、指令下发与回执（HTTP 与前端 action 共用） */
char* DeviceOpsHandle(const char* op, const char* args_json);
