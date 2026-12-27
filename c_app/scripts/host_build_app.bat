@echo off
cd /d "E:\yixiang\c_app"
echo CWD=%CD%
type build.bat | findstr /n "xz_host" | more
call "E:\yixiang\c_app\build.bat"
exit /b %errorlevel%
