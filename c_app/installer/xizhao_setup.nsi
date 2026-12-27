Unicode true
SetCompressor /SOLID lzma
SetCompressorDictSize 64

!define PRODUCT_NAME "犀照 · 刑侦全流程 AI 办案中枢"
!define PRODUCT_SHORT "犀照"
!define PRODUCT_VERSION "7.0.2"
!define PRODUCT_PUBLISHER "犀照"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Xizhao"
VIProductVersion "7.0.2.0"
VIAddVersionKey /LANG=2052 "ProductName" "${PRODUCT_NAME}"
VIAddVersionKey /LANG=2052 "ProductVersion" "${PRODUCT_VERSION}"
VIAddVersionKey /LANG=2052 "FileVersion" "${PRODUCT_VERSION}"
VIAddVersionKey /LANG=2052 "CompanyName" "${PRODUCT_PUBLISHER}"
VIAddVersionKey /LANG=2052 "LegalCopyright" "犀照"

Name "${PRODUCT_NAME}"
OutFile "E:\yixiang\dist\犀照Setup-7.0.2-x64-20261224.exe"
InstallDir "$PROGRAMFILES64\Xizhao"
InstallDirRegKey HKLM "Software\Xizhao" "InstallDir"
RequestExecutionLevel admin
BrandingText "犀照 · 自包含完整安装包"

!include "MUI2.nsh"
!include "x64.nsh"

!define MUI_ICON "E:\yixiang\c_app\app.ico"
!define MUI_UNICON "E:\yixiang\c_app\app.ico"
!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TITLE "欢迎安装 ${PRODUCT_NAME} ${PRODUCT_VERSION}"
!define MUI_WELCOMEPAGE_TEXT "本安装包为自包含完整版：已内置 Python 与 WebView2 运行时，无需联网或额外安装依赖。$\r$\n$\r$\n点击“下一步”开始安装。"
!define MUI_FINISHPAGE_RUN "$INSTDIR\XizhaoC.exe"
!define MUI_FINISHPAGE_RUN_TEXT "立即运行犀照"
!define MUI_FINISHPAGE_TEXT "安装完成。$\r$\n$\r$\n默认管理员账号：admin$\r$\n默认密码：Admin@123456$\r$\n$\r$\nAI 相关的 DeepSeek / 豆包语音密钥可在程序“设置”中填写。"
!define MUI_UNCONFIRMPAGE_TEXT_TOP "卸载将删除程序目录及其中 data 子目录下的全部案件数据与配置，请确认已备份。"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "SimpChinese"

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "犀照仅支持 64 位 Windows 10 / 11。"
    Abort
  ${EndIf}
FunctionEnd

Section "程序文件" SecMain
  SetShellVarContext all
  SetOutPath "$INSTDIR"
  File /r "E:\yixiang\dist\Xizhao-Full\*.*"

  CreateShortCut "$DESKTOP\${PRODUCT_SHORT}.lnk" "$INSTDIR\XizhaoC.exe" "" "$INSTDIR\XizhaoC.exe" 0
  CreateDirectory "$SMPROGRAMS\${PRODUCT_SHORT}"
  CreateShortCut "$SMPROGRAMS\${PRODUCT_SHORT}\${PRODUCT_SHORT}.lnk" "$INSTDIR\XizhaoC.exe" "" "$INSTDIR\XizhaoC.exe" 0
  CreateShortCut "$SMPROGRAMS\${PRODUCT_SHORT}\卸载${PRODUCT_SHORT}.lnk" "$INSTDIR\卸载.exe"

  WriteUninstaller "$INSTDIR\卸载.exe"

  WriteRegStr HKLM "Software\Xizhao" "InstallDir" "$INSTDIR"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayName" "${PRODUCT_NAME}"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayVersion" "${PRODUCT_VERSION}"
  WriteRegStr HKLM "${UNINST_KEY}" "Publisher" "${PRODUCT_PUBLISHER}"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\XizhaoC.exe"
  WriteRegStr HKLM "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "${UNINST_KEY}" "UninstallString" '"$INSTDIR\卸载.exe"'
  WriteRegStr HKLM "${UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\卸载.exe" /S'
  WriteRegDWORD HKLM "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINST_KEY}" "NoRepair" 1
SectionEnd

Section "Uninstall"
  SetShellVarContext all
  Delete "$DESKTOP\${PRODUCT_SHORT}.lnk"
  Delete "$SMPROGRAMS\${PRODUCT_SHORT}\${PRODUCT_SHORT}.lnk"
  Delete "$SMPROGRAMS\${PRODUCT_SHORT}\卸载${PRODUCT_SHORT}.lnk"
  RMDir "$SMPROGRAMS\${PRODUCT_SHORT}"
  RMDir /r "$INSTDIR"
  DeleteRegKey HKLM "${UNINST_KEY}"
  DeleteRegKey HKLM "Software\Xizhao"
SectionEnd
