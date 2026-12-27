@echo off
rem Unified test entry: delegates to scripts\run_all_tests.bat
call "%~dp0scripts\run_all_tests.bat" %*
exit /b %errorlevel%
