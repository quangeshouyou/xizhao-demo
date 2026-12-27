cmake_minimum_required(VERSION 3.5.0)
project(xizhao_core)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_C_STANDARD 11)

# 鸿蒙端架构：arm64-v8a（鸿蒙电脑真机）+ x86_64（2in1 模拟器）
set(XZ ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../c_app)
set(COMPAT ${CMAKE_CURRENT_SOURCE_DIR}/compat)

# 桌面端后端 C 源码（排除 Win32 窗口/WebView2/SAPI 语音的 main.c、avatar.c、tts.c）
set(XZ_C
    ${XZ}/sqlite_dyn.c ${XZ}/sqlite3.c ${XZ}/db.c ${XZ}/agents.c ${XZ}/ai.c ${XZ}/cJSON.c
    ${XZ}/realtime_tts.c ${XZ}/httpjson.c ${XZ}/vision_ai.c ${XZ}/interrogation_ai.c
    ${XZ}/recon3d.c ${XZ}/legal_rules.c ${XZ}/asr_rt.c ${XZ}/duplex_call.c ${XZ}/device_ops.c ${XZ}/sync_server.c
    ${XZ}/agent_api.c ${XZ}/ingest_api.c ${XZ}/voice_identity_api.c ${XZ}/compliance.c
    ${XZ}/kg.c ${XZ}/case_review.c ${XZ}/ocr_review.c ${XZ}/qc_rules.c ${XZ}/eval.c
    ${XZ}/trace_export.c ${XZ}/forensics.c ${XZ}/cite_verify.c ${XZ}/hypothesis.c
    ${XZ}/scan_fusion.c ${XZ}/scans.c ${XZ}/origin_guard.c ${XZ}/intent.c ${XZ}/captures.c
    ${XZ}/capture_platform.c ${XZ}/proactive_brain.c ${XZ}/presence.c ${XZ}/wenjian_activity.c ${XZ}/linkage.c
    ${XZ}/system_api.c ${XZ}/harness.c ${XZ}/care_mem.c ${XZ}/care_guard.c ${XZ}/care_reflect.c
    ${XZ}/xz_memory.c ${XZ}/xz_innov_reenact.c ${XZ}/xz_innov_anchor.c ${XZ}/xz_innov_correct.c ${XZ}/xz_world.c ${XZ}/xz_deictic.c ${XZ}/xz_photo3d.c ${XZ}/xz_p3native.c ${XZ}/xz_agentflow.c ${XZ}/xz_surveil.c ${XZ}/xz_swarm.c ${XZ}/xz_health.c ${XZ}/xz_linker.c ${XZ}/xz_sandbox.c ${XZ}/xz_brain.c ${XZ}/xz_omni.c ${XZ}/xz_testimony.c ${XZ}/xz_nlu.c ${XZ}/xz_multimodal.c ${XZ}/xz_clues.c ${XZ}/xz_interview.c ${XZ}/xz_smartsearch.c ${XZ}/xz_caseqa.c ${XZ}/xz_auditpilot.c ${XZ}/xz_docgen.c ${XZ}/xz_timeline.c ${XZ}/xz_custody.c ${XZ}/xz_qtree.c ${XZ}/xz_transcript.c ${XZ}/xz_fileroute.c ${XZ}/xz_patternlink.c ${XZ}/xz_actionsuggest.c ${XZ}/xz_reconevidence.c ${XZ}/xz_spacetime.c ${XZ}/xz_deadlinewatch.c ${XZ}/xz_eventingest.c ${XZ}/xz_casebrief.c ${XZ}/xz_swarmpanel.c ${XZ}/xz_interroguard.c ${XZ}/xz_contradict.c ${XZ}/xz_evidgaps.c ${XZ}/xz_edata.c ${XZ}/xz_crosscam.c ${XZ}/xz_graphreason.c ${XZ}/xz_mocktrial.c ${XZ}/xz_signlang.c ${XZ}/xz_syncconflict.c ${XZ}/xz_casefile.c ${XZ}/xz_caseaudit.c ${XZ}/xz_proactive.c ${XZ}/xz_reconqa.c ${XZ}/xz_memkg.c ${XZ}/xz_autopilot.c ${XZ}/xz_doccheck.c ${XZ}/xz_sigloc.c
    ${XZ}/xz_equip.c ${XZ}/xz_portrait.c
    ${XZ}/xizhao_actions.c
)

set(COMPAT_C
    ${COMPAT}/ohos_compat.c ${COMPAT}/win_crypto.c ${COMPAT}/http_bridge.c ${COMPAT}/winhttp.c
    ${COMPAT}/hm_main.c ${COMPAT}/web_bridge.c
)

# 说明：桌面端 c_app/xz_host.c 为 Win32 专属实现，不参与鸿蒙构建；
# 鸿蒙宿主操控由 entry/src/main/ets/host/*.ets 原生实现，C 侧符号 XzHostActionEx 由 ohos/xz_host_ohos.c 提供占位。
# 鸿蒙原生重写模块（Python 脚本功能的 C 版本：OCR/入库解析/取证插件/声纹分析等）
file(GLOB XZ_OHOS_C CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ohos/*.c)
file(GLOB XZ_OHOS_CPP CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ohos/*.cpp)

add_library(xizhao SHARED napi_init.cpp ${COMPAT_C} ${XZ_C} ${XZ_OHOS_C} ${XZ_OHOS_CPP})

target_include_directories(xizhao PRIVATE ${COMPAT} ${XZ} ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/ohos)

# 这些源文件按 Windows 风格源码编译（由 compat 层把 Win32 API 映射到 POSIX/OHOS 实现）
set_source_files_properties(${XZ_C} ${COMPAT_C} ${XZ_OHOS_C} PROPERTIES
    COMPILE_DEFINITIONS "_WIN32;XIZHAO_OHOS;USE_AMALGAMATION;SQLITE_THREADSAFE=1;SQLITE_OMIT_LOAD_EXTENSION")
# sqlite3.c 必须走 POSIX 分支（不能带 _WIN32）
set_source_files_properties(${XZ}/sqlite3.c PROPERTIES
    COMPILE_DEFINITIONS "USE_AMALGAMATION;SQLITE_THREADSAFE=1;SQLITE_OMIT_LOAD_EXTENSION")

target_compile_options(xizhao PRIVATE -O2 -fdeclspec)
target_link_options(xizhao PRIVATE -Wl,--error-limit=0)

find_library(napi-lib libace_napi.z.so)
find_library(hilog-lib libhilog_ndk.z.so)
# 鸿蒙本机视频解析/抽帧所需系统媒体与图像能力（xz_video.c）
find_library(avsource-lib libnative_media_avsource.so)
find_library(avcore-lib libnative_media_core.so)
find_library(avcodecbase-lib libnative_media_codecbase.so)
find_library(avimagegen-lib libavimage_generator.so)
find_library(imagepacker-lib libimage_packer.so)
find_library(pixelmap-lib libpixelmap.so)
# 密钥安全存储：HUKS 通用密钥库（DPAPI 等价主密钥派生）
find_library(huks-lib libhuks_ndk.z.so)
# 全局输入注入（OH_Input_RequestInjection / OH_Input_InjectKeyEvent / InjectMouseEventGlobal，运行时用户授权）
find_library(ohinput-lib libohinput.so)
target_link_libraries(xizhao PUBLIC ${napi-lib} ${hilog-lib}
    ${avsource-lib} ${avcore-lib} ${avcodecbase-lib} ${avimagegen-lib} ${imagepacker-lib} ${pixelmap-lib} ${huks-lib} ${ohinput-lib} m)
