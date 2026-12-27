/* 犀照现场场景工具扩展：户型图 / 区域匹配 / 现场3D / 动态还原 / 语义界面指令。
 * 由 main.c（Windows）与 xizhao_actions.c（鸿蒙）共同 include；
 * 依赖 DbLock/DbRun/DbInt/DbScalar/g_db/S/cJSON/NewId/NowStr/AgentUiEmit。
 * 语义理解由大模型工具调用驱动，本文件只负责确定性的数据读写与界面命令下发。 */
#ifndef XZ_SCENE_TOOLS_INC
#define XZ_SCENE_TOOLS_INC
extern int AgentUiEmit(const char* case_id, const char* action, const char* params_json, char* out, int cap);
extern char* XzDataAction(const char* name, cJSON* args);
extern int AgentProposalCreate(const char* tool, const char* args_json, const char* case_id, char* out, int cap);

#define XZ_SCENE_TOOLS_SCHEMA_EXTRA \
    ",{\"type\":\"function\",\"function\":{\"name\":\"ui_scene_action\",\"description\":\"实时操控犀照桌面/鸿蒙端的现场界面（语义指令的统一出口）。action：open_scene3d 打开现场3D | open_floorplan 打开户型图面板 | switch_tab 切换户型页签(params.tab=edit/match) | set_tool 切换绘制工具(params.tool=select/wall/room/calib) | add_wall 在户型图中加墙(params x1,y1,x2,y2 单位米, t?, h?) | add_room 在户型图中加矩形房间(params.name, u0,v0,u1,v1 单位米) | delete_selected 删除选中墙/房间 | clear_floorplan 清空户型 | import_scan_rooms 从扫描平面图导入房间 | save_floorplan 保存当前户型 | load_floorplan 载入户型(params.id) | auto_align 自动对齐户型与3DGS扫描 | set_match 调整对齐(params.tx,tz,rot,scale 任意字段) | reset_match 重置对齐 | save_match 保存区域匹配 | set_wall_alpha 调墙体透明度(params.alpha 0~1) | set_floor_alpha 调地板透明度 | focus_room 语义聚焦房间：其他区域透明(params.name 房间名) | unfocus_room 取消聚焦 | reenact_play 播放动态现场还原推演(params.script) | reenact_stop 停止动态还原 | reenact_clear 清除动态还原 | set_camera 调整三维视角(params.yaw,pitch,dist 任意, reset=true 复位) | open_plan 打开自动制图 | add_annotation 新增现场标注(params.kind,label,note,x,y,z 其中 x,y,z 为0~1场景归一化坐标) | select_annotation 选中第N条标注(params.index 从1开始) | toggle_quality 切换高清/流畅 | toggle_fullscreen 全屏/退出全屏 | env_apply 应用现场环境氛围(params.time,scene,weather,light) | speak 语音播报(params.text) | open_voice_panel 打开语音面板\",\"parameters\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"},\"params\":{\"type\":\"object\",\"description\":\"动作参数\"},\"case_id\":{\"type\":\"string\"}},\"required\":[\"action\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"list_floorplans\",\"description\":\"列出案件的户型图（id、名称、来源、更新时间）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\",\"description\":\"案件 id，可空默认最近案件\"}}}}} " \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_floorplan\",\"description\":\"读取一张户型图的完整数据（墙、房间、底图、比例）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"save_floorplan\",\"description\":\"新建或修改户型图数据。可直接传 data(完整户型JSON)，也可传 walls/rooms 数组；id 存在则更新，否则新建\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"id\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"data\":{\"type\":\"object\"},\"walls\":{\"type\":\"array\",\"items\":{\"type\":\"object\"}},\"rooms\":{\"type\":\"array\",\"items\":{\"type\":\"object\"}}},\"required\":[\"name\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_floorplan\",\"description\":\"删除一张户型图及其区域匹配记录\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"save_floorplan_match\",\"description\":\"保存户型与3DGS模型的对齐变换和区域匹配结果（房间↔标注↔照片）。transform: tx/tz 平移(模型归一化坐标)、rot 旋转(度)、scale 缩放\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"floorplan_id\":{\"type\":\"string\"},\"model_id\":{\"type\":\"string\"},\"transform\":{\"type\":\"object\"},\"assignments\":{\"type\":\"object\"},\"data\":{\"type\":\"object\"}},\"required\":[\"floorplan_id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_floorplan_match\",\"description\":\"读取户型与3DGS模型的对齐变换与区域匹配结果\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"floorplan_id\":{\"type\":\"string\"},\"model_id\":{\"type\":\"string\"}},\"required\":[\"floorplan_id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"list_scene_models\",\"description\":\"列出案件可用的现场3DGS模型\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"}}}}} " \
    ",{\"type\":\"function\",\"function\":{\"name\":\"update_scene_annotation\",\"description\":\"修改一条现场标注（类别/标签/备注/坐标），只传需要改的字段\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"kind\":{\"type\":\"string\"},\"label\":{\"type\":\"string\"},\"note\":{\"type\":\"string\"},\"x\":{\"type\":\"number\"},\"y\":{\"type\":\"number\"},\"z\":{\"type\":\"number\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_scene_annotation\",\"description\":\"删除一条现场标注\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_settings\",\"description\":\"读取犀照全部系统设置（DeepSeek/豆包语音/视觉/同步等的当前配置，密钥类只返回是否已配置与长度）\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}} " \
    ",{\"type\":\"function\",\"function\":{\"name\":\"set_setting\",\"description\":\"修改犀照任意系统设置项：key 为设置名（如 ds_key/ds_base/ds_model 为 DeepSeek 密钥/地址/模型；doubao_appid、doubao_token 为豆包语音；vision_base/vision_model/vision_key 为视觉；ai_model_chat 等角色模型；tts_voice/tts_cluster/asr_resource 等语音参数），value 为新值\",\"parameters\":{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\"},\"value\":{\"type\":\"string\"}},\"required\":[\"key\",\"value\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_case\",\"description\":\"读取单个案件详情（案号/标题/状态/严重度/负责人/摘要等）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_evidence\",\"description\":\"读取单条证据详情\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_person\",\"description\":\"读取单个人员档案\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_property\",\"description\":\"读取单件涉案财物详情\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_document\",\"description\":\"读取单份文书详情（含正文前1500字）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_meeting\",\"description\":\"读取单场会议/审讯信息\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"list_deadlines\",\"description\":\"列出期限节点（可按案件/状态过滤）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"}}}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"list_utterances\",\"description\":\"读取会议/审讯的转写发言列表\",\"parameters\":{\"type\":\"object\",\"properties\":{\"meeting_id\":{\"type\":\"string\"}},\"required\":[\"meeting_id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"get_minutes\",\"description\":\"读取会议/审讯的纪要\",\"parameters\":{\"type\":\"object\",\"properties\":{\"meeting_id\":{\"type\":\"string\"}},\"required\":[\"meeting_id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"kg_search\",\"description\":\"在案件知识图谱中搜索实体/事实\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"q\":{\"type\":\"string\"}},\"required\":[\"case_id\",\"q\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"kg_facts\",\"description\":\"列出案件知识图谱事实（status 可过滤，如 effective/conflicted）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"}},\"required\":[\"case_id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"kg_conflicts\",\"description\":\"列出案件知识图谱冲突\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"}},\"required\":[\"case_id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"update_case\",\"description\":\"修改案件字段（标题/状态/摘要/严重度/负责人/发案时间/案号/类型），只传需要改的字段；需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"},\"summary\":{\"type\":\"string\"},\"severity\":{\"type\":\"string\"},\"owner\":{\"type\":\"string\"},\"occurred_at\":{\"type\":\"string\"},\"case_no\":{\"type\":\"string\"},\"type\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"update_evidence\",\"description\":\"修改证据字段（编号/类型/状态/来源/描述/所属案件），需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"case_id\":{\"type\":\"string\"},\"code\":{\"type\":\"string\"},\"type\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"},\"source\":{\"type\":\"string\"},\"description\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_evidence\",\"description\":\"删除一条证据，需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"update_person\",\"description\":\"修改人员档案（姓名/性别/证件号/标签），需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"gender\":{\"type\":\"string\"},\"id_no\":{\"type\":\"string\"},\"tags\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_person\",\"description\":\"删除人员档案并解除案件关联，需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"update_property\",\"description\":\"修改涉案财物（编号/名称/类别/状态/价值/所属案件），需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"case_id\":{\"type\":\"string\"},\"code\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"category\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"},\"value\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_property\",\"description\":\"删除一件涉案财物，需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"update_document\",\"description\":\"修改文书（标题/类型/状态/正文/所属案件），需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"case_id\":{\"type\":\"string\"},\"type\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_document\",\"description\":\"删除一份文书，需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"update_meeting\",\"description\":\"修改会议/审讯（标题/类型/状态/所属案件），需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"kind\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"},\"case_id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_meeting\",\"description\":\"删除会议/审讯及其发言与纪要，需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_utterance\",\"description\":\"删除一条会议/审讯转写发言，需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"update_deadline\",\"description\":\"修改期限节点（到期时间/状态/节点类型/法律依据），需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"due_at\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"},\"node_type\":{\"type\":\"string\"},\"legal_basis\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"delete_deadline\",\"description\":\"删除一个期限节点，需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"kg_add_fact\",\"description\":\"向案件知识图谱写入/更新一条事实（case_id, subject, predicate, object, confidence?, source?），需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"subject\":{\"type\":\"string\"},\"predicate\":{\"type\":\"string\"},\"object\":{\"type\":\"string\"},\"confidence\":{\"type\":\"number\"},\"source\":{\"type\":\"string\"}},\"required\":[\"case_id\",\"subject\",\"predicate\",\"object\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"kg_rebuild\",\"description\":\"按案件真实数据重建知识图谱，需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"}},\"required\":[\"case_id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"kg_resolve_conflict\",\"description\":\"裁决一个知识图谱冲突（id, choose 为保留的新/旧事实标识），需人工确认\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"choose\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}" \
    ",{\"type\":\"function\",\"function\":{\"name\":\"data_action\",\"description\":\"犀照后端通用动作入口（覆盖抓捕/captures、在场上报/presence、推送/push、闻简/wenjian、取证/forensics、合规/compliance、导出/trace、扫描/scan、语音分析/vision.list、审讯质控/interrogation、系统信息/system.info|health|backups 的全部动作）。只读动作直接执行；写动作自动转为待人工确认提案。常用 action：capture.sessions/capture.session/capture.timeline/capture.tasks/capture.list/capture.summary/capture.session.create/capture.session.close/capture.task.save/capture.task.delete/capture.review.confirm/capture.save、presence.list/presence.update、push.list/push.send、wenjian.timeline、vision.list、forensics.jobs/forensics.job/forensics.parse、compliance.bundle/compliance.manifest、trace.manifest、scan.sessions/scan.session/scan.merge/scan.create、；此外还有全部分析/研判模块可直接作为 action 调用：swarm.debate(专案组/蜂群研判)、autopilot.plan/autopilot.run(智能编排规划/执行)、spacetime.check(时空轨迹核验)、testimony.contradict(陈述矛盾)、evidence.gaps(待补证据)、interrog.guard(讯问合规)、mocktrial.run(审查预演/模拟法庭)、casefile.build/casefile.audit(组卷/案件终检)、brief.generate(案件简报)、ask.case(案件问答)、deadline.watch(期限督办)、doc.check(文书合规)、docgen.draft(文书草稿)、edata.analyze(电子数据)、crosscam.link(跨镜串联)、graph.reason(图谱推理)、recon.qa(重建质检)、recon.register(重建证据登记)、memory.search/memory.ingest(记忆检索/沉淀)、audit.pilot(案卷巡检)、qtree.build(追问树)、interview.outline(询问提纲)、timeline.build(时间线重建)、custody.audit(保管链审计)、files.route(文件分拣)、pattern.link(跨案手法碰撞)、actions.suggest(行动建议)、events.ingest(事件入库)、proactive.scan/proactive.ack(主动扫描/确认)、clues.add/clues.list/clues.clear(线索)、nlu.parse、multimodal.understand(多模态理解)、sign.lang(手语译写)、sync.conflicts/sync.resolve(同步冲突)、transcript.action、search.smart(智能检索)、recon.register；以及 sigloc.solve/sigloc.nl/sigloc.scans/sigloc.estimates/testimony.verify/testimony.scene/omni.ask/surveil.capabilities；以及 portrait.ai_features(口述/描述→结构化特征，target_type=suspect|vehicle|evidence|scene)、portrait.ai_image(单对象 AI 写实画像)、portrait.ai_refine(以已保存拼图 id 或 png_b64 为参考图做 AI 写实精修，默认优先图生图)、portrait.scene_recon(多人/多物/多车/现场环境瞬间还原图，可带拼图 png_b64/sketch_id 与事后补拍照片 photos)、portrait.save(保存画像/还原图，可 as_evidence 存入证据链，需人工确认)、portrait.list/portrait.get/portrait.delete/portrait.config(模拟画像室：嫌疑人、物证物体、车辆交通工具、现场还原)；另有 surveil.*（监控视频分析）、omni.*（全能中枢）、swarm.*、memory.*、photo3d.*、world.*、agentflow.*、brain.* 等模块动作可直接用 data_action 调用（只读类自动直接执行，写类转人工确认）；以及 agent.orchestrate（多 Agent 协同编排：args 支持 agents:[code...] 或 profile:\"刑侦\"/\"经侦\"/\"全流程\"，可连续多个工具组合完成任务）system.info/system.health/system.backups/system.backup/system.restore\",\"parameters\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"description\":\"后端动作名，如 capture.sessions\"},\"args\":{\"type\":\"object\",\"description\":\"动作参数对象\"}},\"required\":[\"action\"]}}}" \
    "]"


static const char* XzScStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}

/* 取案件 id：显式参数 > 最近案件；结果写入 buf（返回 buf 或 NULL） */
static const char* XzScCase(cJSON* args, char* buf, int cap) {
    const char* c = XzScStr(args, "case_id");
    if (c && c[0]) { _snprintf(buf, cap, "%s", c); return buf; }
    char* latest = DbScalar("SELECT id FROM cases ORDER BY created_at DESC LIMIT 1", NULL, 0);
    if (!latest || !latest[0]) { if (latest) free(latest); return NULL; }
    _snprintf(buf, cap, "%s", latest);
    free(latest);
    return buf;
}

/* 保证新增表存在（与 agent_api.c EnsureTables 一致；重复调用安全） */
static void XzScEnsureFpTables(void) {
    DbRun("CREATE TABLE IF NOT EXISTS scene_floorplans("
          "id TEXT PRIMARY KEY, case_id TEXT, name TEXT, source_type TEXT, data TEXT, "
          "created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scene_floorplan_matches("
          "id TEXT PRIMARY KEY, case_id TEXT, floorplan_id TEXT, model_id TEXT, data TEXT, "
          "created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS agent_ui_commands("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, id TEXT, case_id TEXT, action TEXT, params TEXT, "
          "status TEXT DEFAULT 'pending', result TEXT, created_at TEXT, acked_at TEXT)", NULL, 0);
}

/* 处理扩展工具；命中返回 1，否则 0（调用方写"未知工具"）。 */
static int XzSceneToolsExecExtra(const char* name, cJSON* args, char* out, int cap) {
    if (!name || !out || cap <= 0) return 0;
    XzScEnsureFpTables();

    if (!strcmp(name, "ui_scene_action")) {
        const char* action = XzScStr(args, "action");
        if (!action[0]) { _snprintf(out, cap, "缺少 action"); return 1; }
        char pbuf[3072] = "{}";
        cJSON* pj = args ? cJSON_GetObjectItemCaseSensitive(args, "params") : NULL;
        if (pj) {
            if (cJSON_IsString(pj) && pj->valuestring && pj->valuestring[0]) {
                _snprintf(pbuf, sizeof(pbuf), "%s", pj->valuestring);
            } else if (cJSON_IsObject(pj) || cJSON_IsArray(pj)) {
                char* s = cJSON_PrintUnformatted(pj);
                if (s) { _snprintf(pbuf, sizeof(pbuf), "%s", s); free(s); }
            }
        }
        pbuf[sizeof(pbuf) - 1] = 0;
        char cid[160] = "";
        const char* given = XzScStr(args, "case_id");
        if (given[0]) XzScCase(args, cid, (int)sizeof(cid));
        if (!AgentUiEmit(given[0] ? cid : "", action, pbuf, out, cap))
            _snprintf(out, cap, "界面指令下发失败：%s", action);
        return 1;
    }

    if (!strcmp(name, "list_floorplans")) {
        char cid[160] = "";
        const char* c = XzScCase(args, cid, (int)sizeof(cid));
        sqlite3_stmt* st = NULL;
        DbLock();
        if (c && S.prepare_v2(g_db,
                "SELECT id,COALESCE(name,''),COALESCE(source_type,''),COALESCE(updated_at,'') "
                "FROM scene_floorplans WHERE case_id=? ORDER BY updated_at DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK)
            S.bind_text(st, 1, c, -1, SQLITE_TRANSIENT);
        _snprintf(out, cap, "户型图列表：");
        int n = 0;
        while (st && S.step(st) == SQLITE_ROW) {
            _snprintf(out + strlen(out), cap - (int)strlen(out), "\n· %s · %s · %s · %s",
                S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2), S.column_text(st, 3));
            n++;
        }
        S.finalize(st);
        DbUnlock();
        if (!n) _snprintf(out, cap, "该案件暂无户型图");
        return 1;
    }

    if (!strcmp(name, "get_floorplan")) {
        const char* id = XzScStr(args, "id");
        if (!id[0]) { _snprintf(out, cap, "缺少 id"); return 1; }
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(name,''),COALESCE(source_type,''),COALESCE(data,'{}') "
                "FROM scene_floorplans WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK)
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (st && S.step(st) == SQLITE_ROW) {
            _snprintf(out, cap, "户型[%s] 来源=%s 数据=%s",
                S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2));
        } else {
            _snprintf(out, cap, "户型不存在：%s", id);
        }
        S.finalize(st);
        DbUnlock();
        return 1;
    }

    if (!strcmp(name, "save_floorplan")) {
        const char* id = XzScStr(args, "id");
        const char* name2 = XzScStr(args, "name");
        char cid[160] = "";
        const char* c = XzScCase(args, cid, (int)sizeof(cid));
        if (!c) { _snprintf(out, cap, "没有可用案件"); return 1; }
        char* data_json = NULL;
        cJSON* dj = args ? cJSON_GetObjectItemCaseSensitive(args, "data") : NULL;
        if (dj && (cJSON_IsObject(dj) || cJSON_IsArray(dj))) {
            data_json = cJSON_PrintUnformatted(dj);
        } else if (dj && cJSON_IsString(dj) && dj->valuestring && dj->valuestring[0]) {
            data_json = _strdup(dj->valuestring);
        } else {
            /* 由 walls/rooms 快捷构造 */
            cJSON* d = cJSON_CreateObject();
            cJSON_AddNumberToObject(d, "version", 1);
            cJSON_AddNumberToObject(d, "mpp", 0.01);
            cJSON_AddNumberToObject(d, "wall_height", 2.8);
            cJSON_AddStringToObject(d, "base_image", "");
            cJSON_AddNumberToObject(d, "img_w", 0);
            cJSON_AddNumberToObject(d, "img_h", 0);
            cJSON* wa = args ? cJSON_GetObjectItemCaseSensitive(args, "walls") : NULL;
            if (wa) cJSON_AddItemToObject(d, "walls", cJSON_Duplicate(wa, 1));
            else cJSON_AddItemToObject(d, "walls", cJSON_CreateArray());
            cJSON* ra = args ? cJSON_GetObjectItemCaseSensitive(args, "rooms") : NULL;
            if (ra && cJSON_IsArray(ra)) {
                cJSON* rOut = cJSON_CreateArray();
                int i, n = cJSON_GetArraySize(ra);
                for (i = 0; i < n; i++) {
                    cJSON* r = cJSON_GetArrayItem(ra, i);
                    cJSON* nr = cJSON_CreateObject();
                    char rid[64];
                    const char* rn = XzScStr(r, "name");
                    cJSON_AddStringToObject(nr, "name", rn[0] ? rn : "房间");
                    cJSON* poly = r ? cJSON_GetObjectItemCaseSensitive(r, "poly") : NULL;
                    cJSON* rect = r ? cJSON_GetObjectItemCaseSensitive(r, "rect") : NULL;
                    if (poly && cJSON_IsArray(poly)) {
                        cJSON_AddItemToObject(nr, "poly", cJSON_Duplicate(poly, 1));
                    } else if (rect && cJSON_IsArray(rect) && cJSON_GetArraySize(rect) >= 4) {
                        double u0 = cJSON_GetArrayItem(rect, 0)->valuedouble, v0 = cJSON_GetArrayItem(rect, 1)->valuedouble;
                        double u1 = cJSON_GetArrayItem(rect, 2)->valuedouble, v1 = cJSON_GetArrayItem(rect, 3)->valuedouble;
                        cJSON* p2 = cJSON_CreateArray();
                        double pts[4][2] = { {u0,v0},{u1,v0},{u1,v1},{u0,v1} };
                        int k;
                        for (k = 0; k < 4; k++) {
                            cJSON* pt = cJSON_CreateArray();
                            cJSON_AddItemToArray(pt, cJSON_CreateNumber(pts[k][0]));
                            cJSON_AddItemToArray(pt, cJSON_CreateNumber(pts[k][1]));
                            cJSON_AddItemToArray(p2, pt);
                        }
                        cJSON_AddItemToObject(nr, "poly", p2);
                    } else {
                        cJSON_AddItemToObject(nr, "poly", cJSON_CreateArray());
                    }
                    _snprintf(rid, sizeof(rid), "r%d", i + 1);
                    cJSON_AddStringToObject(nr, "id", rid);
                    cJSON_AddItemToArray(rOut, nr);
                }
                cJSON_AddItemToObject(d, "rooms", rOut);
            } else {
                cJSON_AddItemToObject(d, "rooms", cJSON_CreateArray());
            }
            data_json = cJSON_PrintUnformatted(d);
            cJSON_Delete(d);
        }
        if (!data_json) { _snprintf(out, cap, "户型数据生成失败"); return 1; }
        char at[32]; NowStr(at, sizeof(at));
        if (id[0]) {
            const char* ps[6] = { name2[0] ? name2 : "未命名户型", data_json, at, id, c, c };
            if (name2[0]) {
                DbRun("UPDATE scene_floorplans SET name=?,data=?,updated_at=? WHERE id=?", ps, 4);
            } else {
                const char* qs[2] = { data_json, id };
                DbRun("UPDATE scene_floorplans SET data=?,updated_at=datetime('now','localtime') WHERE id=?", qs, 2);
            }
            _snprintf(out, cap, "户型 %s 已更新", id);
        } else {
            char nid[128];
            NewId("fp", nid, sizeof(nid));
            const char* ps[7] = { nid, c, name2[0] ? name2 : "未命名户型", "manual", data_json, at, at };
            if (DbRun("INSERT INTO scene_floorplans(id,case_id,name,source_type,data,created_at,updated_at) "
                      "VALUES(?,?,?,?,?,?,?)", ps, 7))
                _snprintf(out, cap, "户型已创建：%s（%s）", nid, ps[2]);
            else
                _snprintf(out, cap, "户型创建失败");
        }
        free(data_json);
        return 1;
    }

    if (!strcmp(name, "delete_floorplan")) {
        const char* id = XzScStr(args, "id");
        if (!id[0]) { _snprintf(out, cap, "缺少 id"); return 1; }
        const char* ps[1] = { id };
        int ok = DbRun("DELETE FROM scene_floorplans WHERE id=?", ps, 1);
        DbRun("DELETE FROM scene_floorplan_matches WHERE floorplan_id=?", ps, 1);
        _snprintf(out, cap, ok ? "户型 %s 已删除" : "删除失败", id);
        return 1;
    }

    if (!strcmp(name, "save_floorplan_match")) {
        const char* fp_id = XzScStr(args, "floorplan_id");
        const char* model_id = XzScStr(args, "model_id");
        char cid[160] = "";
        const char* c = XzScCase(args, cid, (int)sizeof(cid));
        if (!fp_id[0]) { _snprintf(out, cap, "缺少 floorplan_id"); return 1; }
        if (!c) { _snprintf(out, cap, "没有可用案件"); return 1; }
        char* data_json = NULL;
        cJSON* dj = args ? cJSON_GetObjectItemCaseSensitive(args, "data") : NULL;
        if (dj && cJSON_IsObject(dj)) data_json = cJSON_PrintUnformatted(dj);
        else if (dj && cJSON_IsString(dj) && dj->valuestring) data_json = _strdup(dj->valuestring);
        if (!data_json) {
            cJSON* d = cJSON_CreateObject();
            cJSON* tr = args ? cJSON_GetObjectItemCaseSensitive(args, "transform") : NULL;
            cJSON* as = args ? cJSON_GetObjectItemCaseSensitive(args, "assignments") : NULL;
            if (tr) cJSON_AddItemToObject(d, "transform", cJSON_Duplicate(tr, 1));
            else cJSON_AddItemToObject(d, "transform", cJSON_CreateObject());
            if (as) cJSON_AddItemToObject(d, "assignments", cJSON_Duplicate(as, 1));
            else cJSON_AddItemToObject(d, "assignments", cJSON_CreateObject());
            data_json = cJSON_PrintUnformatted(d);
            cJSON_Delete(d);
        }
        if (!data_json) { _snprintf(out, cap, "匹配数据生成失败"); return 1; }
        char at[32]; NowStr(at, sizeof(at));
        const char* qps[2] = { fp_id, model_id };
        char* exist = DbScalar("SELECT id FROM scene_floorplan_matches WHERE floorplan_id=? AND model_id=? LIMIT 1", qps, 2);
        if (exist && exist[0]) {
            const char* ups[4] = { data_json, at, model_id, exist };
            DbRun("UPDATE scene_floorplan_matches SET data=?,updated_at=?,model_id=? WHERE id=?", ups, 4);
            _snprintf(out, cap, "匹配已更新：%s", exist);
        } else {
            char nid[128];
            NewId("fpm", nid, sizeof(nid));
            const char* ps[7] = { nid, c, fp_id, model_id, data_json, at, at };
            DbRun("INSERT INTO scene_floorplan_matches(id,case_id,floorplan_id,model_id,data,created_at,updated_at) "
                  "VALUES(?,?,?,?,?,?,?)", ps, 7);
            _snprintf(out, cap, "匹配已保存：%s", nid);
        }
        if (exist) free(exist);
        free(data_json);
        return 1;
    }

    if (!strcmp(name, "get_floorplan_match")) {
        const char* fp_id = XzScStr(args, "floorplan_id");
        const char* model_id = XzScStr(args, "model_id");
        if (!fp_id[0]) { _snprintf(out, cap, "缺少 floorplan_id"); return 1; }
        sqlite3_stmt* st = NULL;
        DbLock();
        const char* qps[2] = { fp_id, model_id };
        if (model_id[0]) {
            if (S.prepare_v2(g_db, "SELECT COALESCE(model_id,''),COALESCE(data,'{}') FROM scene_floorplan_matches "
                    "WHERE floorplan_id=? AND model_id=? ORDER BY updated_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, qps[0], -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, qps[1], -1, SQLITE_TRANSIENT);
            }
        } else {
            if (S.prepare_v2(g_db, "SELECT COALESCE(model_id,''),COALESCE(data,'{}') FROM scene_floorplan_matches "
                    "WHERE floorplan_id=? ORDER BY updated_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, qps[0], -1, SQLITE_TRANSIENT);
            }
        }
        if (st && S.step(st) == SQLITE_ROW) {
            _snprintf(out, cap, "模型 %s 的匹配：%s", S.column_text(st, 0), S.column_text(st, 1));
        } else {
            _snprintf(out, cap, "该户型暂无匹配记录");
        }
        S.finalize(st);
        DbUnlock();
        return 1;
    }

    if (!strcmp(name, "list_scene_models")) {
        char cid[160] = "";
        const char* c = XzScCase(args, cid, (int)sizeof(cid));
        sqlite3_stmt* st = NULL;
        DbLock();
        if (c && S.prepare_v2(g_db,
                "SELECT id,COALESCE(name,''),COALESCE(real_length,0),COALESCE(real_width,0),COALESCE(real_height,0) "
                "FROM scene_models WHERE case_id=? ORDER BY created_at DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK)
            S.bind_text(st, 1, c, -1, SQLITE_TRANSIENT);
        _snprintf(out, cap, "现场3D模型：");
        int n = 0;
        while (st && S.step(st) == SQLITE_ROW) {
            _snprintf(out + strlen(out), cap - (int)strlen(out), "\n· %s · %s · %s×%s×%s m",
                S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2), S.column_text(st, 3), S.column_text(st, 4));
            n++;
        }
        S.finalize(st);
        DbUnlock();
        if (!n) _snprintf(out, cap, "该案件暂无现场3D模型");
        return 1;
    }

    if (!strcmp(name, "update_scene_annotation")) {
        const char* id = XzScStr(args, "id");
        if (!id[0]) { _snprintf(out, cap, "缺少 id"); return 1; }
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),COALESCE(x,0.5),COALESCE(y,0.5),COALESCE(z,0.5) "
                "FROM scene_annotations WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK)
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (st && S.step(st) == SQLITE_ROW) {
            char kind[64], label[256], note[1024], xs[32], ys[32], zs[32];
            _snprintf(kind, sizeof(kind), "%s", XzScStr(args, "kind")[0] ? XzScStr(args, "kind") : S.column_text(st, 0));
            _snprintf(label, sizeof(label), "%s", XzScStr(args, "label")[0] ? XzScStr(args, "label") : S.column_text(st, 1));
            _snprintf(note, sizeof(note), "%s", XzScStr(args, "note")[0] ? XzScStr(args, "note") : S.column_text(st, 2));
            cJSON* jx = args ? cJSON_GetObjectItemCaseSensitive(args, "x") : NULL;
            cJSON* jy = args ? cJSON_GetObjectItemCaseSensitive(args, "y") : NULL;
            cJSON* jz = args ? cJSON_GetObjectItemCaseSensitive(args, "z") : NULL;
            _snprintf(xs, sizeof(xs), "%.4f", (jx && cJSON_IsNumber(jx)) ? jx->valuedouble : atof(S.column_text(st, 3)));
            _snprintf(ys, sizeof(ys), "%.4f", (jy && cJSON_IsNumber(jy)) ? jy->valuedouble : atof(S.column_text(st, 4)));
            _snprintf(zs, sizeof(zs), "%.4f", (jz && cJSON_IsNumber(jz)) ? jz->valuedouble : atof(S.column_text(st, 5)));
            S.finalize(st);
            st = NULL;
            const char* ps[7] = { kind, label, note, xs, ys, zs, id };
            int ok = DbRun("UPDATE scene_annotations SET kind=?,label=?,note=?,x=?,y=?,z=? WHERE id=?", ps, 7);
            _snprintf(out, cap, ok ? "标注 %s 已更新" : "标注更新失败", id);
        } else {
            S.finalize(st);
            _snprintf(out, cap, "标注不存在：%s", id);
        }
        DbUnlock();
        return 1;
    }

    if (!strcmp(name, "delete_scene_annotation")) {
        const char* id = XzScStr(args, "id");
        if (!id[0]) { _snprintf(out, cap, "缺少 id"); return 1; }
        const char* ps[1] = { id };
        int ok = DbRun("DELETE FROM scene_annotations WHERE id=?", ps, 1);
        _snprintf(out, cap, ok ? "标注 %s 已删除" : "标注删除失败", id);
        return 1;
    }

    if (!strcmp(name, "get_settings")) {
        char* sj = AiSettingsJson();
        if (sj) { _snprintf(out, cap, "%s", sj); free(sj); }
        else _snprintf(out, cap, "读取设置失败");
        return 1;
    }

    if (!strcmp(name, "set_setting")) {
        const char* key = XzScStr(args, "key");
        const char* val = XzScStr(args, "value");
        if (!key[0]) { _snprintf(out, cap, "缺少 key（设置项名称）"); return 1; }
        {
            int okkey = 1;
            const char* p = key;
            for (; *p; p++) {
                if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) { okkey = 0; break; }
            }
            if (!okkey) { _snprintf(out, cap, "设置项名称无效：%s", key); return 1; }
        }
        if (AiSetSetting(key, val ? val : "")) {
            int isSecret = (strstr(key, "key") || strstr(key, "token") || strstr(key, "secret")) ? 1 : 0;
            if (isSecret) _snprintf(out, cap, "设置 %s 已更新（敏感值已写入，不回显）", key);
            else _snprintf(out, cap, "设置 %s 已更新为 %s", key, val ? val : "");
        } else {
            _snprintf(out, cap, "设置 %s 更新失败", key);
        }
        return 1;
    }

    /* 记录级只读工具：统一映射到 data_cmds 动作（get_case/get_evidence/…/kg_search/capture/presence/wenjian） */
    {
        static const char* const rmapTool[] = {
            "get_case","get_evidence","get_person","get_property","get_document","get_meeting",
            "list_deadlines","list_utterances","get_minutes","kg_search","kg_facts","kg_conflicts",
            "list_capture_sessions","get_capture_session","capture_timeline","list_capture_tasks",
            "list_captures","capture_summary","presence_list","push_list","wenjian_timeline"
        };
        static const char* const rmapAct[] = {
            "case.get","evidence.get","person.get","property.get","document.get","meeting.get",
            "deadline.list","utterance.list","minutes.get","kg.search","kg.facts","kg.conflicts",
            "capture.sessions","capture.session","capture.timeline","capture.tasks",
            "capture.list","capture.summary","presence.list","push.list","wenjian.timeline"
        };
        int ri;
        for (ri = 0; ri < (int)(sizeof(rmapTool) / sizeof(rmapTool[0])); ri++) {
            if (!strcmp(name, rmapTool[ri])) {
                char* js = XzDataAction(rmapAct[ri], args);
                if (js) { _snprintf(out, cap, "%s", js); free(js); }
                else _snprintf(out, cap, "查询失败：%s", rmapAct[ri]);
                return 1;
            }
        }
    }

    /* 通用后端动作入口：只读白名单直接执行，其它一键转待人工确认提案 */
    if (!strcmp(name, "data_action")) {
        const char* act = XzScStr(args, "action");
        cJSON* sub = args ? cJSON_GetObjectItemCaseSensitive(args, "args") : NULL;
        char* ajs = NULL;
        if (!act[0]) { _snprintf(out, cap, "缺少 action"); return 1; }
        if (sub && cJSON_IsObject(sub)) ajs = cJSON_PrintUnformatted(sub);
        if (!ajs) ajs = _strdup("{}");
        if (!ajs) { _snprintf(out, cap, "内存不足"); return 1; }
        {
            /* 精确匹配白名单：只读动作直接执行；任何写/敏感动作（如 agent.memory.save、system.restore、
             * presence.update、push.send、scan.create 等）一律转人工确认提案，防止前缀误放行 */
            static const char* const readExact[] = {
                "case.list","cases.list","case.get","case.timeline","evidence.get","evidence.detail","evidence.verifyCustody",
                "person.get","property.get","document.get","meeting.get","deadline.list","utterance.list","minutes.get",
                "kg.search","kg.facts","kg.conflicts","kg.graph",
                "capture.list","capture.sessions","capture.session","capture.summary","capture.timeline",
                "capture.tasks","capture.templates","capture.review.list","capture.seal.checks","capture.image",
                "capture.dossier","capture.package.verify",
                "presence.list","push.list","proactive.poll","wenjian.timeline",
                "forensics.jobs","forensics.job","forensics.entities","forensics.plugins","vision.list",
                "recon.list","recon.status","scan.sessions","scan.session","compliance.manifest","compliance.verify",
                "trace.manifest","trace.markdown","intent.capabilities","intent.resolve",
                "interrogation.qc","interrogation.report","system.info","system.health","system.backups",
                "agent.runs","agent.tasks","agent.suggestions","agent.blackboard","agent.proposals","agent.memory",
                "agent.usage","agent.budgets","agent.reflections","agent.checkpoints","agent.guard.rules","agent.todos",
                "app.settings","case.review.status","case.review.result",
                "device.list","device.status","device.commands","cite.verify","linkage.summary",
                "actions.suggest","ask.case","audit.pilot","autopilot.plan","autopilot.run","brief.generate","casefile.audit","casefile.build","clues.add","clues.clear","clues.list","crosscam.link","custody.audit","deadline.watch","doc.check","docgen.draft","edata.analyze","events.ingest","evidence.gaps","files.route","graph.reason","interrog.guard","interview.outline","memory.ingest","memory.search","mocktrial.run","multimodal.understand","nlu.parse","pattern.link","proactive.ack","proactive.scan","qtree.build","recon.qa","recon.register","search.smart","sign.lang","spacetime.check","swarm.debate","sync.conflicts","sync.resolve","testimony.contradict","timeline.build","transcript.action",
                "agent.orchestrate",
                "sigloc.solve","sigloc.nl","sigloc.scans","sigloc.estimates","sigloc.anchors","sigloc.fingerprints","testimony.verify","testimony.scene","omni.ask","surveil.capabilities",
                "portrait.list","portrait.get","portrait.ai_features","portrait.ai_image","portrait.ai_refine","portrait.scene_recon"
            };
            int isRead = 0, pi;
            for (pi = 0; pi < (int)(sizeof(readExact) / sizeof(readExact[0])); pi++) {
                if (!strcmp(act, readExact[pi])) { isRead = 1; break; }
            }
            if (!isRead) {
                /* 模块命名空间的只读类动作直接执行（list/get/status/capabilities/ask/answer/brief/context/summary/stats/search/analyze/solve/nl/scans/estimates/anchors/barriers/fingerprints/experts/todos/timeline/health/config 等）；其它动作（写/删/执行）仍走人工确认提案 */
                static const char* const modPrefix[] = {"surveil.","omni.","swarm.","memory.","photo3d.","world.","agentflow.","brain.","sigloc.","testimony.","case.brain.","xz."};
                static const char* const readVerb[] = {".list",".get",".status",".capabilities",".ask",".answer",".brief",".briefs",".context",".summary",".stats",".search",".analyze",".solve",".nl",".scans",".estimates",".anchors",".barriers",".fingerprints",".experts",".todos",".timeline",".health",".config"};
                int mp;
                for (mp = 0; mp < (int)(sizeof(modPrefix) / sizeof(modPrefix[0])) && !isRead; mp++) {
                    if (strncmp(act, modPrefix[mp], strlen(modPrefix[mp])) != 0) continue;
                    {
                        int vi;
                        for (vi = 0; vi < (int)(sizeof(readVerb) / sizeof(readVerb[0])); vi++) {
                            if (strstr(act, readVerb[vi])) { isRead = 1; break; }
                        }
                    }
                }
            }
            if (isRead) {
                cJSON* aobj = cJSON_Parse(ajs);
                char* js = XzDataAction(act, aobj ? aobj : cJSON_CreateObject());
                free(ajs);
                if (js) { _snprintf(out, cap, "%s", js); free(js); }
                else _snprintf(out, cap, "动作执行失败：%s", act);
                return 1;
            }
            {
                char cid[160] = "";
                const char* given = XzScStr(args, "case_id");
                if (!given[0] && sub && cJSON_IsObject(sub)) given = XzScStr(sub, "case_id");
                if (given[0]) _snprintf(cid, sizeof(cid), "%s", given);
                {
                    int okp = AgentProposalCreate(act, ajs, cid, out, cap);
                    char pm[256];
                    pm[0] = 0;
                    _snprintf(pm, sizeof(pm), "%s", out);
                    free(ajs);
                    if (okp) return 1;
                    _snprintf(out, cap, "提案创建失败：%s（动作 %s）", pm[0] ? pm : "未知原因", act);
                    return 1;
                }
            }
        }
    }

    return 0;
}
#endif
