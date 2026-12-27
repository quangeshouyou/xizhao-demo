# build.ps1 - DEPRECATED
# 旧版 PowerShell 构建脚本已过时（只编译 main.c/db.c/agents.c 等少量文件，缺少大量模块）。
# 请统一使用 build.bat 进行完整构建；此脚本仅保留为委托转发，避免误用。
$ErrorActionPreference = "Stop"
Write-Host "[deprecated] build.ps1 已过时，转调 build.bat ..."
& cmd /c "`"$PSScriptRoot\build.bat`""
if ($LASTEXITCODE -ne 0) {
    Write-Error "build.bat 构建失败（exit $LASTEXITCODE）"
    exit $LASTEXITCODE
}
Write-Host "build.bat 构建完成"
