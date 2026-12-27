/* 自动生成：全量语义模块动作表（数据源 agent_api.c 的 HandleJsonComputeHttp 模块） */
#ifndef XZ_MODULE_ACTIONS_INC
#define XZ_MODULE_ACTIONS_INC
typedef char* (*XzModFn)(const char*, char*, int);
typedef struct { const char* id; const char* label; XzModFn fn; } XzModEntry;
char* XzActionSuggest(const char* req_json, char* err, int err_cap);
char* XzCaseQa(const char* req_json, char* err, int err_cap);
char* XzAuditPilot(const char* req_json, char* err, int err_cap);
char* XzAutopilotPlan(const char* req_json, char* err, int err_cap);
char* XzAutopilotRun(const char* req_json, char* err, int err_cap);
char* XzCaseBrief(const char* req_json, char* err, int err_cap);
char* XzCaseAudit(const char* req_json, char* err, int err_cap);
char* XzCaseFile(const char* req_json, char* err, int err_cap);
char* XzCluesAdd(const char* req_json, char* err, int err_cap);
char* XzCluesClear(const char* req_json, char* err, int err_cap);
char* XzCluesList(const char* req_json, char* err, int err_cap);
char* XzCrosscamLink(const char* req_json, char* err, int err_cap);
char* XzCustodyAudit(const char* req_json, char* err, int err_cap);
char* XzDeadlineWatch(const char* req_json, char* err, int err_cap);
char* XzDocCheck(const char* req_json, char* err, int err_cap);
char* XzDocDraft(const char* req_json, char* err, int err_cap);
char* XzEdataAnalyze(const char* req_json, char* err, int err_cap);
char* XzEventIngest(const char* req_json, char* err, int err_cap);
char* XzEvidGaps(const char* req_json, char* err, int err_cap);
char* XzFileRoute(const char* req_json, char* err, int err_cap);
char* XzGraphReason(const char* req_json, char* err, int err_cap);
char* XzInterrogGuard(const char* req_json, char* err, int err_cap);
char* XzInterviewOutline(const char* req_json, char* err, int err_cap);
char* XzMemIngest(const char* req_json, char* err, int err_cap);
char* XzMemSearch(const char* req_json, char* err, int err_cap);
char* XzMockTrial(const char* req_json, char* err, int err_cap);
char* XzMultimodalUnderstand(const char* req_json, char* err, int err_cap);
char* XzNluParse(const char* req_json, char* err, int err_cap);
char* XzPatternLink(const char* req_json, char* err, int err_cap);
char* XzProactiveAck(const char* req_json, char* err, int err_cap);
char* XzProactiveScan(const char* req_json, char* err, int err_cap);
char* XzQuestionTree(const char* req_json, char* err, int err_cap);
char* XzReconQa(const char* req_json, char* err, int err_cap);
char* XzReconEvidence(const char* req_json, char* err, int err_cap);
char* XzSmartSearch(const char* req_json, char* err, int err_cap);
char* XzSignLang(const char* req_json, char* err, int err_cap);
char* XzSpacetimeCheck(const char* req_json, char* err, int err_cap);
char* XzSwarmDebate(const char* req_json, char* err, int err_cap);
char* XzSyncConflicts(const char* req_json, char* err, int err_cap);
char* XzSyncResolve(const char* req_json, char* err, int err_cap);
char* XzContradict(const char* req_json, char* err, int err_cap);
char* XzTimelineBuild(const char* req_json, char* err, int err_cap);
char* XzTranscriptAction(const char* req_json, char* err, int err_cap);
static const XzModEntry g_xz_module_actions[] = {
    {"actions.suggest", "下一步行动建议", XzActionSuggest},
    {"ask.case", "案件智能问答", XzCaseQa},
    {"audit.pilot", "案卷巡检（智能审查）", XzAuditPilot},
    {"autopilot.plan", "Auto-Pilot 智能编排规划", XzAutopilotPlan},
    {"autopilot.run", "Auto-Pilot 智能编排执行", XzAutopilotRun},
    {"brief.generate", "案件简报生成", XzCaseBrief},
    {"casefile.audit", "案件终检/卷宗终检", XzCaseAudit},
    {"casefile.build", "卷宗组卷", XzCaseFile},
    {"clues.add", "线索写入", XzCluesAdd},
    {"clues.clear", "线索清理", XzCluesClear},
    {"clues.list", "线索列表", XzCluesList},
    {"crosscam.link", "跨摄像头轨迹串联", XzCrosscamLink},
    {"custody.audit", "证据保管链审计", XzCustodyAudit},
    {"deadline.watch", "法定期限督办", XzDeadlineWatch},
    {"doc.check", "文书合规校验", XzDocCheck},
    {"docgen.draft", "文书草稿生成", XzDocDraft},
    {"edata.analyze", "电子数据分析", XzEdataAnalyze},
    {"events.ingest", "事件归集入库", XzEventIngest},
    {"evidence.gaps", "待补证据分析", XzEvidGaps},
    {"files.route", "文件智能分拣", XzFileRoute},
    {"graph.reason", "知识图谱推理", XzGraphReason},
    {"interrog.guard", "讯问合规检查", XzInterrogGuard},
    {"interview.outline", "询问/讯问提纲生成", XzInterviewOutline},
    {"memory.ingest", "记忆沉淀写入", XzMemIngest},
    {"memory.search", "长期记忆检索", XzMemSearch},
    {"mocktrial.run", "审查起诉预演（模拟法庭）", XzMockTrial},
    {"multimodal.understand", "多模态融合理解", XzMultimodalUnderstand},
    {"nlu.parse", "语义解析（NLU）", XzNluParse},
    {"pattern.link", "跨案手法碰撞", XzPatternLink},
    {"proactive.ack", "主动提醒确认", XzProactiveAck},
    {"proactive.scan", "主动提醒扫描", XzProactiveScan},
    {"qtree.build", "讯问追问树生成", XzQuestionTree},
    {"recon.qa", "三维重建质检", XzReconQa},
    {"recon.register", "重建证据登记", XzReconEvidence},
    {"search.smart", "智能检索", XzSmartSearch},
    {"sign.lang", "手语译写（文字→手语语序）", XzSignLang},
    {"spacetime.check", "时空轨迹可达性核验", XzSpacetimeCheck},
    {"swarm.debate", "蜂群多角色专案组研判", XzSwarmDebate},
    {"sync.conflicts", "同步冲突检测", XzSyncConflicts},
    {"sync.resolve", "同步冲突解决", XzSyncResolve},
    {"testimony.contradict", "陈述矛盾比对", XzContradict},
    {"timeline.build", "案件时间线重建", XzTimelineBuild},
    {"transcript.action", "询问记录操作", XzTranscriptAction},
};
#define XZ_MODULE_ACTION_COUNT ((int)(sizeof(g_xz_module_actions) / sizeof(g_xz_module_actions[0])))
#endif
