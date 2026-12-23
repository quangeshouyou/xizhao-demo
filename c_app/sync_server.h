#pragma once

/*
 * 犀照 · 局域网回传接收服务
 *
 * 供鸿蒙端把 3DGS 重建结果推送到桌面 Agent：
 *   GET  /ping        -> 200 "xizhao-sync ok"
 *   POST /recon/sync  -> 归档证据并写入案件时间线（HTTP 200 JSON）
 *
 * 服务绑定 0.0.0.0，默认端口 8765。可选令牌从 app_settings 的
 * sync_token 读取（空则不校验），请求头 X-Sync-Token 必须匹配。
 */

/* 启动/停止局域网回传服务；port<=0 用 8765。成功 1 */
int SyncServerStart(int port, char* err, int ecap);
void SyncServerStop(void);
int SyncServerRunning(void);
