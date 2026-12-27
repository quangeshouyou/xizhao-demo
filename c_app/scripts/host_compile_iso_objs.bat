@echo off
rem 隔离测试用：编译 xz_host.c 与 agent_api.c 到 _host_iso\obj（不触碰主构建对象）
setlocal
set "MSVC=C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Tools\MSVC\14.41.34120"
set "SDK=C:\Program Files (x86)\Windows Kits\10"
set "SDKVER=10.0.22621.0"
set "PATH=%MSVC%\bin\Hostx64\x64;%SDK%\bin\%SDKVER%\x64;%PATH%"
set "INCLUDE=%MSVC%\include;%SDK%\Include\%SDKVER%\ucrt;%SDK%\Include\%SDKVER%\um;%SDK%\Include\%SDKVER%\shared;%SDK%\Include\%SDKVER%\winrt;%SDK%\Include\%SDKVER%\cppwinrt"
set "LIB=%MSVC%\lib\x64;%SDK%\Lib\%SDKVER%\ucrt\x64;%SDK%\Lib\%SDKVER%\um\x64"
cd /d "E:\yixiang\c_app"
"%MSVC%\bin\Hostx64\x64\cl.exe" /nologo /MT /O2 /W3 /utf-8 /D_UNICODE /DUNICODE /DUSE_AMALGAMATION /DSQLITE_THREADSAFE=1 /DSQLITE_OMIT_LOAD_EXTENSION /c xz_host.c agent_api.c /Fo_host_iso\obj\ 2>&1
exit /b %errorlevel%
