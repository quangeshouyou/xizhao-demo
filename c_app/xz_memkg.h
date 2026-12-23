/* xz_memkg.h - 犀照「长期记忆 / 知识库沉淀」模块（C99 / 双端同源）
 *
 * 功能：把办案交互中沉淀的经验/教训/知识/事实/办案要点，真实写入真实表 case_memory，
 *       并提供只读关键词检索；写操作（add/update/delete）逐条写入 db.c Audit() 哈希链审计。
 *       所有读/写均参数化绑定（bound），防 SQL 注入；不新建/不修改任何表或列。
 *
 * 建议 HTTP 接入（主线程 agent_api.c，本模块不修改任何路由文件）：
 *   POST /memory/ingest   ★写操作 -> XzMemIngest（仅 operator/admin；绝不要对 viewer 放行）
 *   POST /memory/search   只读     -> XzMemSearch（viewer 只读账号可放行）
 *   调用方式与既有创新模块一致：HandleJsonComputeHttp(cs, body, blen, XzMemIngest, "记忆沉淀失败")
 *                              HandleJsonComputeHttp(cs, body, blen, XzMemSearch, "记忆检索失败")
 *
 * ======================== 真实表结构（c_app/data/xizhao.db 只读核对） ========================
 *   case_memory(id TEXT PRIMARY KEY, case_id TEXT NOT NULL, kind TEXT DEFAULT 'fact',
 *               title TEXT DEFAULT '', content TEXT DEFAULT '', source TEXT DEFAULT 'manual',
 *               ref_id TEXT DEFAULT '', importance REAL DEFAULT 0.5, tags TEXT DEFAULT '',
 *               created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '',
 *               access_count INTEGER DEFAULT 0, meta_json TEXT DEFAULT '{}')
 *   既有索引：ix_case_memory_case(case_id)、ix_case_memory_kind(case_id,kind)、
 *             ix_case_memory_src(case_id,source,ref_id)、ix_case_memory_imp(case_id,importance)。
 *   既有样本：id 形态 "mem_" + 24 hex；kind 既有 fact/preference/summary（也接受中文 经验/教训/知识/事实/办案要点）；
 *             importance 为 REAL，既有行取 0..1 比例（0.5~0.9）；tags 为逗号分隔文本（如 "现场勘查"、"复核,反思"）；
 *             created_at/updated_at 为 "YYYY-MM-DD HH:MM:SS"；meta_json 为 JSON 文本。
 *
 *   ---- 字段映射规则 ----
 *   id          : add 时用 NewId("mem", ...) 生成 "mem_<8hex 时间><16hex 随机>"（与既有行同形态），
 *                 并在事务前循环检查不与 case_memory 既有 id 冲突；update/delete 必须传既有 id。
 *   case_id     : 入参可为案件 id 或案号(case_no)，经 cases 表解析为真实案件 id 后落库；
 *                 案件不存在 -> CASE_NOT_FOUND。update/delete 的 case_id 可选：若提供则校验归属。
 *   kind        : 自由文本，归一（去首尾空白/控制字符）后截断至 32 字节；add 缺省 "经验"。
 *   title       : add 必填；归一后上限 240 字节，超出按 UTF-8 边界截断并写入 warnings。
 *   content     : add 必填；归一后上限 2000 字节，超出按 UTF-8 边界截断并写入 warnings。
 *                 输入中的换行/制表等控制字符归一为单个空格（与既有单段文本风格一致）。
 *   source      : 可选，默认 "人工"（如 人工/行动建议/简报/庭审预演/复盘）；上限 64 字节。
 *   ref_id      : 可选，来源引用（如 case:<id>/evidence:<id>/...）；上限 160 字节。
 *   importance  : 入参接受 1..5 数字/数字字符串 或 high|medium|low（大小写不敏感，另兼容 高|中|低），
 *                 归一为 1..5 级别（缺省 3；1=很低 2=低 3=中 4=高 5=很重要）。
 *                 落库：真实列 importance 为 REAL 0..1 比例，写入 level/5.00（3->0.60，5->1.00），
 *                 与既有 case_memory 行（0.65/0.7/0.85/0.9）及 xz_memory.c 的 0..1 语义保持一致。
 *                 若入参为 (0,1) 之间的小数则按比例 ×5 四舍五入为级别。
 *                 响应/检索的 item 同时给出：importance（真实列值，0..1）与 importance_level（1..5 级别；
 *                 旧行 <=1 按 ×5 换算，>1 视为已是 1..5 标度，均 clamp 到 1..5）。
 *   tags        : 入参可为字符串数组或逗号分隔字符串（兼容中文逗号），每项去空白、截断 40 字节、去重，
 *                 规范化为逗号分隔文本（无空格，如 "现场勘查,复核"），总上限 240 字节。
 *   created_at / updated_at : 写操作时 NowStr() 当前本地时间 "YYYY-MM-DD HH:MM:SS"。
 *   access_count: add 写 0；检索不修改 access_count（本模块只读检索，避免副作用）。
 *   meta_json   : add 写 {"module":"memkg","origin":"memory_ingest"}，若给 note 则附带 "note"；
 *                 update 若给 note 则合并更新既有 meta_json 的 note 字段。其余字段不触碰。
 *
 *   ---- 去重规则（add，dedup 默认 true） ----
 *   同一 case_id 下，把既有行与入参的 title、content 分别做“归一文本”：
 *   去首尾空白、连续空白折叠为单个空格、ASCII 大小写折叠（其余字节原样）；
 *   两者 title 归一相同 且 content 归一相同 -> 视为重复：不插入、不写审计，
 *   返回 deduped:true、id=既有行 id、item=既有真实行、audit:false。
 *   入参 dedup:false（或 "false"/0）则跳过去重直接插入。
 *
 * ======================== 入口 1（写）：XzMemIngest ========================
 * char* XzMemIngest(const char* req_json, char* err, int err_cap);
 * 请求 JSON：
 *   {"action":"add|update|delete（默认 add）",
 *    "case_id":"add 必填；update 可选（给则校验归属）；delete 可选（给则校验归属）；id 或案号",
 *    "id":"update/delete 必填：case_memory.id",
 *    "kind":"可选，默认 经验",
 *    "title":"add 必填；update 可选（给了就必须非空）",
 *    "content":"add 必填；update 可选（给了就必须非空）",
 *    "source":"可选，默认 人工（add）",
 *    "ref_id":"可选",
 *    "importance":"可选：1-5 或 high/medium/low，归一为 1..5，默认 3",
 *    "tags":"可选：字符串数组或逗号分隔字符串",
 *    "actor":"可选，审计经办人，默认 system",
 *    "note":"可选，记录到 meta_json.note",
 *    "dedup":true（可选，默认 true；仅 add）}
 * 行为：
 *   add    : 校验案件存在（CASE_NOT_FOUND）、title/content 非空（BAD_REQUEST）；
 *            去重检查 -> 未命中则在 BEGIN IMMEDIATE 事务内 INSERT case_memory（真实列映射见上），
 *            同事务内 Audit(actor,"MEMORY_INGEST","case_memory",id,detail)，COMMIT；任何一步失败 ROLLBACK。
 *   update : 读取既有行（不存在或不属于给定 case_id -> NOT_FOUND）；按提供字段
 *            title/content/kind/importance/tags/ref_id/source/note 更新 + updated_at；
 *            同事务内 Audit(actor,"MEMORY_UPDATE","case_memory",id,detail)；不存在 -> NOT_FOUND。
 *   delete : 读取既有行快照（不存在或不属于给定 case_id -> NOT_FOUND）；
 *            同事务内真实 DELETE FROM case_memory WHERE id=?（表无软删列，真删），
 *            Audit(actor,"MEMORY_DELETE","case_memory",id,detail)。
 * 成功响应（HTTP 200）：
 *   {"ok":true,"tool":"memory_ingest","action":"add|update|delete","id":"mem_...",
 *    "case_id":"真实案件id","case_no":"...","case_title":"...",
 *    "deduped":false（add 未命中为 false；命中为 true）/新增时必带,
 *    "item":{id,case_id,case_no,case_title,kind,title,content,source,ref_id,
 *            importance(0..1 真实列值),importance_level(1..5),tags,created_at,updated_at,access_count},
 *    "audit":true|false（deduped 命中时为 false，未写审计）,
 *    "audit_action":"MEMORY_INGEST|MEMORY_UPDATE|MEMORY_DELETE",
 *    "warnings":["截断/归一提示..."],"message":"中文说明"}
 *   说明：delete 的 item 为被删除前的真实行快照；update 的 item 为更新后的真实行。
 * 失败响应：
 *   {"ok":false,"tool":"memory_ingest","code":"BAD_REQUEST|NOT_FOUND|CASE_NOT_FOUND|DB_UNAVAILABLE|DB_ERROR",
 *    "message":"中文说明","error":"同 message"}，同时写 err（可为 NULL）。
 *   触发：请求空/JSON 非法/action 非法/缺 id 或缺 title/content/无更新字段 -> BAD_REQUEST；
 *         update/delete 的 id 不存在或 case_id 归属不符 -> NOT_FOUND；
 *         add 的 case_id 不存在或 update/delete 给定的 case_id 在 cases 表无此案 -> CASE_NOT_FOUND；
 *         g_db 为空 -> DB_UNAVAILABLE；表缺失/写入失败/审计失败/事务提交失败（含触发器 ABORT）-> DB_ERROR，整体回滚。
 *
 * ======================== 入口 2（只读）：XzMemSearch ========================
 * char* XzMemSearch(const char* req_json, char* err, int err_cap);
 * 请求 JSON（全部可选；空请求按 {} 处理）：
 *   {"q":"可选：关键词（空格/换行分词，最多 8 个词；多词按 AND：每个词都须命中）",
 *    "case_id":"可选：限定案件（id 或案号，解析为真实案件 id）",
 *    "kind":"可选：kind 精确匹配",
 *    "source":"可选：source 精确匹配",
 *    "limit":30（默认 30，clamp 到 1..200）}
 * 行为：
 *   - 只读 SELECT case_memory（参数化 bound）；不写库、不写审计、不改 access_count、不调用大模型。
 *   - q 的每个分词在 title / content / tags 三列中任意一列 LIKE 命中（LIKE 模式转义 \ % _，ESCAPE '\'；
 *     SQLite LIKE 对 ASCII 大小写不敏感，中文按原样匹配）；多词 AND。
 *   - 排序：COALESCE(updated_at,created_at,'') DESC, importance DESC, id ASC。
 *   - 返回 items 为真实行字段（含 LEFT JOIN cases 的 case_no/case_title）；无结果 items=[]、count=0 如实。
 * 成功响应：
 *   {"ok":true,"tool":"memory_search","q":"...","filters":{q,case_id,kind,source,limit},
 *    "case_id":"解析后的真实案件id（未限定为空）","case_no":"","case_title":"",
 *    "count":N（本次返回条数）,"total":T（满足条件的总数）,"truncated":bool,
 *    "items":[{id,case_id,case_no,case_title,kind,title,content,source,ref_id,
 *              importance(真实列值 0..1),importance_level(1..5),tags,created_at,updated_at,access_count}],
 *    "summary":"中文综述（基于真实统计）",
 *    "limits":{"limit":生效limit,"max_limit":200,"q_tokens":分词数,"match":"AND",
 *              "fields":["title","content","tags"],"ai_used":false,
 *              "note":"本模块检索为纯 SQL，不调用大模型；不提供 AI 归并总结"},
 *    "ai_used":false,"ai_summary":"","ai_enhanced":false,
 *    "requires_human_review":false}
 * 失败响应：
 *   {"ok":false,"tool":"memory_search","code":"BAD_REQUEST|DB_UNAVAILABLE|DB_ERROR",
 *    "message":"...","error":"..."}，同时写 err。
 *   触发：JSON 非法/非对象 -> BAD_REQUEST；g_db 为空 -> DB_UNAVAILABLE；
 *         case_memory 表缺失/结构不符/查询失败 -> DB_ERROR。
 *
 * ======================== 审计 ========================
 *   仅写操作审计（真实写入 audit_events 哈希链，与数据变更同一事务，失败整体回滚）：
 *     add    -> MEMORY_INGEST / resource "case_memory" / id = 新 id
 *     update -> MEMORY_UPDATE / resource "case_memory" / id = 被更新 id
 *     delete -> MEMORY_DELETE / resource "case_memory" / id = 被删除 id
 *   detail 含 case / kind / title 摘要 / 变更字段等；dedup 命中不重复审计；只读检索不写审计。
 *
 * ======================== 限制 ========================
 *   - 不新增表/列/索引；依赖既有 case_memory 与 cases 表。
 *   - 既有历史行的 importance 取 0..1 比例：直接原样返回在 importance，另给 importance_level(1..5) 便于展示；
 *     本模块新写入行同样落 0..1 比例（level/5）。
 *   - 单次 add/update/delete 一条记忆；批量请多次调用。
 *   - 检索为 SQL LIKE 子串匹配，非分词/向量语义检索；最多 8 个关键词、每个关键词上限 100 字节。
 *   - 不调用大模型（ai_used=false），不提供 AI 归并总结；无结果时如实返回空数组。
 *   - 不访问文件/网络；不读取 app_settings/users 等敏感表。
 *
 * 兼容：C99 / OHOS clang；无多字节字符常量（中文均为 UTF-8 字符串字面量）；
 *       不使用 Windows-only API 别名（snprintf / 标准 C 库）；除两个入口外全部辅助函数 static。
 */
#ifndef XIZHAO_MEMKG_H
#define XIZHAO_MEMKG_H

#ifdef __cplusplus
extern "C" {
#endif

/* 写操作（add/update/delete，真实写 case_memory + 审计；仅 operator/admin） */
char* XzMemIngest(const char* req_json, char* err, int err_cap);
/* 只读检索（参数化 SQL；viewer 可放行） */
char* XzMemSearch(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_MEMKG_H */
