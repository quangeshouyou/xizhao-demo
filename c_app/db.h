#pragma once
#include <windows.h>
#include "sqlite_dyn.h"

extern sqlite3* g_db;
extern wchar_t g_dataDir[MAX_PATH];

/* 全局进程级 SQLite 锁：所有服务(8765-8768)与 UI 线程共享同一把锁，
 * 配合 SQLITE_THREADSAFE=0 的单连接模型使用 */
CRITICAL_SECTION* DbGlobalLock(void);
void DbLock(void);
void DbUnlock(void);

int  DbOpen(void);
void DbClose(void);
/* 数据库结构版本与顺序迁移（升级前自动备份到 data\exports\pre_migrate_v<N>_<ts>.db） */
int  DbVersion(void);
int  DbMigrate(void);
/* SQLite Online Backup API：把当前 g_db 完整备份到 destPath（宽字符路径）。成功返回 1 */
int  DbBackupTo(const wchar_t* destPath, char* err, int ecap);
int  DbRun(const char* sql, const char* params[], int n);
int  DbRunEx(const char* sql, const char* params[], int n, int* changes_out);
char* DbScalar(const char* sql, const char* params[], int n);
int  DbInt(const char* sql, const char* params[], int n);
char* DbScalar2(const char* sql, const char* p1, const char* p2);
void SqlEscape(const char* in, char* out, int cap);
void NewId(const char* prefix, char* out, int cap);
void NowStr(char* out, int cap);
int  VerifyLogin(const char* account, const char* password);
int  ChangePassword(const char* account, const char* oldp, const char* newp);
int  UserMustChangePwd(const char* account);
/* ---- RBAC：多角色用户与会话 ---- */
/* 角色规范化：admin/operator/viewer（识别大小写与旧值 ADMIN 等，未知值返回 viewer） */
void UserRoleNorm(const char* in, char* out, int cap);
int  UserRoleValid(const char* role); /* 1 = admin/operator/viewer（大小写不敏感） */
/* 查询用户信息：返回 1 存在 / 0 不存在；role/display 长度不足时截断；disabled 可为 NULL */
int  UserGet(const char* account, char* role, int rcap, char* display, int dcap, int* disabled);
/* PBKDF2-SHA256 加盐哈希（120000 轮，复用登录校验同一算法）；输出 salt 32hex / hash 64hex */
void DbPasswordHash(const char* password, char* saltHex, int scap, char* hashHex, int hcap);
/* 直接重置账号密码（新建用户/管理员重置）；成功返回 1 */
int  UserSetPassword(const char* account, const char* newp);
/* 会话令牌（auth_sessions，12 小时有效）：创建返回 1；校验有效返回 1 并输出账号与角色 */
int  AuthSessionCreate(const char* account, const char* role, const char* display,
                       char* tok, int tcap, char* exp, int ecap);
int  AuthSessionCheck(const char* token, char* account, int acap, char* role, int rcap);
int  AuthSessionDelete(const char* token);
int  AuthSessionDeleteByAccount(const char* account);
/* 同步令牌校验：除 /ping 外所有接口（含回环）都必须匹配 app_settings.sync_token
 * （恒定时间比较；token 为空时一律拒绝；loopback 参数保留兼容但不再豁免）。返回 1 通过 / 0 拒绝。 */
int  SyncTokenCheck(const char* hdr_token, int loopback);
int  Audit(const char* actor, const char* action, const char* resource, const char* id, const char* detail);
int  AuditVerify(char* out, int cap);
/* 审计哈希链修复：DbLock + BEGIN IMMEDIATE 内按 seq 升序重链 prev_hash/hash，
 * 缺失 seq 保留原值不重排，仅更新与原值不同处；修复记录写入独立表 audit_repairs；
 * 失败整体 ROLLBACK。成功且修复后校验通过返回 1，并在 *report_json 返回
 * {ok,before:{verify_ok,message},after:{verify_ok,message},updated_rows,repaired_at,...}。 */
int  AuditRepairChain(char** report_json);
char* U82W_Alloc(const char* s);
char* W2U8_Alloc(const wchar_t* s);
void Sha256Hex(const char* data, char out[65]);
void RandomHex(int bytes, char* out, int cap);
/* DPAPI 加密失败返回 NULL；UnprotectHex 仅接受合法十六进制密文，解密失败返回 NULL。 */
char* ProtectHex(const char* plain);
char* UnprotectHex(const char* hex);
