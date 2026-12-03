; QQ (Qt6 build) NSIS installer.
; Usage: makensis -DAPP_VERSION=1.0.0 -DDEPLOY_DIR=... -DOUT_FILE=... qq.nsi

Unicode true
Name "QQ"
OutFile "${OUT_FILE}"
InstallDir "$LOCALAPPDATA\Programs\QQ"
RequestExecutionLevel user
SetCompressor /SOLID lzma

!include "MUI2.nsh"
!define MUI_ABORTWARNING

!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"

Section "Install"
  SetOutPath "$INSTDIR"
  File /r "${DEPLOY_DIR}\*"
  CreateShortcut "$SMPROGRAMS\QQ.lnk" "$INSTDIR\qq.exe"
  CreateShortcut "$DESKTOP\QQ.lnk" "$INSTDIR\qq.exe"
  WriteUninstaller "$INSTDIR\uninstall.exe"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\QQ" "DisplayName" "QQ"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\QQ" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\QQ" "UninstallString" "$INSTDIR\uninstall.exe"
SectionEnd

Section "Uninstall"
  RMDir /r "$INSTDIR"
  Delete "$SMPROGRAMS\QQ.lnk"
  Delete "$DESKTOP\QQ.lnk"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\QQ"
SectionEnd
