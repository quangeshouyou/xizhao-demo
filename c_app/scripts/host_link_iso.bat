@echo off
rem 隔离测试实例链接脚本：使用 _host_iso\obj 下的对象快照链接到 _host_iso\XizhaoC.exe
setlocal
set "MSVC=C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Tools\MSVC\14.41.34120"
set "SDK=C:\Program Files (x86)\Windows Kits\10"
set "SDKVER=10.0.22621.0"
set "WV=%USERPROFILE%\.nuget\packages\microsoft.web.webview2\1.0.3240.44"
set "PATH=%MSVC%\bin\Hostx64\x64;%SDK%\bin\%SDKVER%\x64;%PATH%"
set "LIB=%MSVC%\lib\x64;%SDK%\Lib\%SDKVER%\ucrt\x64;%SDK%\Lib\%SDKVER%\um\x64"
cd /d "E:\yixiang\c_app\_host_iso\obj"
"%MSVC%\bin\Hostx64\x64\cl.exe" /nologo /MT /Fe:..\XizhaoC.exe main.obj db.obj agents.obj tts.obj avatar.obj sqlite_dyn.obj sqlite3.obj ai.obj cJSON.obj realtime_tts.obj httpjson.obj vision_ai.obj interrogation_ai.obj recon3d.obj legal_rules.obj asr_rt.obj duplex_call.obj device_ops.obj sync_server.obj agent_api.obj ingest_api.obj voice_identity_api.obj compliance.obj kg.obj case_review.obj ocr_review.obj qc_rules.obj eval.obj trace_export.obj forensics.obj cite_verify.obj hypothesis.obj scan_fusion.obj scans.obj origin_guard.obj intent.obj captures.obj capture_platform.obj proactive_brain.obj presence.obj wenjian_activity.obj linkage.obj system_api.obj harness.obj care_mem.obj care_guard.obj care_reflect.obj xz_innov_reenact.obj xz_innov_anchor.obj xz_innov_correct.obj xz_world.obj xz_deictic.obj xz_photo3d.obj xz_agentflow.obj xz_surveil.obj xz_swarm.obj xz_memory.obj xz_health.obj xz_linker.obj xz_sandbox.obj xz_brain.obj xz_host.obj xz_p3native.obj webui.obj avatar.res /link /SUBSYSTEM:WINDOWS /ENTRY:wWinMainCRTStartup user32.lib gdi32.lib comctl32.lib shell32.lib bcrypt.lib crypt32.lib advapi32.lib ole32.lib oleaut32.lib sapi.lib msimg32.lib dwmapi.lib winhttp.lib ws2_32.lib version.lib shlwapi.lib "%WV%\build\native\x64\WebView2LoaderStatic.lib"
exit /b %errorlevel%
