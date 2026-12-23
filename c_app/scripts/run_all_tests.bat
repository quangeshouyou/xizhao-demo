@echo off
setlocal
set "SCRIPT_DIR=%~dp0"
set "PY=python"
where python >nul 2>nul
if errorlevel 1 (
    where py >nul 2>nul
    if errorlevel 1 (
        echo [run_all_tests] python not found in PATH
        exit /b 1
    )
    py -3 "%SCRIPT_DIR%run_all_tests.py" %*
    exit /b %errorlevel%
)
"%PY%" "%SCRIPT_DIR%run_all_tests.py" %*
exit /b %errorlevel%
