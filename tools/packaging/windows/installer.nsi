Unicode true
!include "MUI2.nsh"
!include "LogicLib.nsh"

Name "ReXGlue SDK ${VERSION}"
OutFile "${OUTPUT}"
InstallDir "$LOCALAPPDATA\Programs\ReXGlue"
RequestExecutionLevel user
SetCompressor /SOLID lzma

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${STAGE}\licenses\LICENSE"
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Section "ReXGlue SDK"
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\*"
  File /oname=update-path.ps1 "${__FILEDIR__}\update-path.ps1"
  WriteRegStr HKCU "Software\Kitware\CMake\Packages\rexglue" "ReXGlueInstaller" "$INSTDIR"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\ReXGlueSDK" "DisplayName" "ReXGlue SDK"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\ReXGlueSDK" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\ReXGlueSDK" "UninstallString" '$"$INSTDIR\Uninstall.exe$"'
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\ReXGlueSDK" "NoModify" 1
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\ReXGlueSDK" "NoRepair" 1
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  ExecWait '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\update-path.ps1" -InstallDir "$INSTDIR" -Action Add' $0
  ${If} $0 != 0
    MessageBox MB_OK|MB_ICONEXCLAMATION "Could not update PATH. Add $INSTDIR\bin to your user PATH manually."
  ${EndIf}
SectionEnd

Section "Uninstall"
  ExecWait '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\update-path.ps1" -InstallDir "$INSTDIR" -Action Remove'
  ReadRegStr $0 HKCU "Software\Kitware\CMake\Packages\rexglue" "ReXGlueInstaller"
  StrCmp $0 $INSTDIR 0 +2
  DeleteRegValue HKCU "Software\Kitware\CMake\Packages\rexglue" "ReXGlueInstaller"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\ReXGlueSDK"
  RMDir /r "$INSTDIR"
SectionEnd
