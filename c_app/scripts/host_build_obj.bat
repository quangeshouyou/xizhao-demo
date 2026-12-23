@echo off
setlocal
set "MSVC=C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Tools\MSVC\14.41.34120"
set "SDK=C:\Program Files (x86)\Windows Kits\10"
set "SDKVER=10.0.22621.0"
set "PATH=%MSVC%\bin\Hostx64\x64;%SDK%\bin\%SDKVER%\x64;%PATH%"
set "INCLUDE=%MSVC%\include;%SDK%\Include\%SDKVER%\ucrt;%SDK%\Include\%SDKVER%\um;%SDK%\Include\%SDKVER%\shared;%SDK%\Include\%SDKVER%\winrt;%SDK%\Include\%SDKVER%\cppwinrt"
set "LIB=%MSVC%\lib\x64;%SDK%\Lib\%SDKVER%\ucrt\x64;%SDK%\Lib\%SDKVER%\um\x64"
cd /d %~dp0..
"%MSVC%\bin\Hostx64\x64\cl.exe" /nologo /MT /O2 /W3 /utf-8 /D_UNICODE /DUNICODE /DUSE_AMALGAMATION /DSQLITE_THREADSAFE=1 /DSQLITE_OMIT_LOAD_EXTENSION /c xz_host.c
exit /b %errorlevel%
