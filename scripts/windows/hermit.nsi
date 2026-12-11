; Hermit per-user installer (no admin rights).
;   makensis -INPUTCHARSET UTF8 -DVERSION=1.2.6 -DSRCDIR=dist/windows-x86_64 -DOUTFILE=setup.exe hermit.nsi
; Installs the same files as the zip into %LOCALAPPDATA%\Programs\hermit,
; adds that folder to the user PATH and registers an uninstaller under HKCU.
Unicode true
SetCompressor /SOLID lzma
RequestExecutionLevel user

!ifndef VERSION
  !error "pass -DVERSION=x.y.z"
!endif
!ifndef SRCDIR
  !error "pass -DSRCDIR=<dist/windows-x86_64>"
!endif
!ifndef OUTFILE
  !define OUTFILE "hermit-${VERSION}-windows-x86_64-setup.exe"
!endif

!define APP "Hermit"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Hermit"

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"

Name "${APP} ${VERSION}"
OutFile "${OUTFILE}"
InstallDir "$LOCALAPPDATA\Programs\hermit"
InstallDirRegKey HKCU "${UNINST_KEY}" "InstallLocation"
BrandingText "${APP} ${VERSION}"

VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=1033 "ProductName" "${APP}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "FileVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "FileDescription" "${APP} installer"
VIAddVersionKey /LANG=1033 "LegalCopyright" "WHC"

!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_TEXT "$(RunApp)"
!define MUI_FINISHPAGE_RUN_FUNCTION LaunchApp

!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "SimpChinese"

LangString NeedX64 ${LANG_ENGLISH} "${APP} needs 64-bit Windows."
LangString NeedX64 ${LANG_SIMPCHINESE} "${APP} 需要 64 位 Windows。"
LangString NeedBuild ${LANG_ENGLISH} "${APP} needs Windows 10 1903 (build 18362) or newer; this is build $0."
LangString NeedBuild ${LANG_SIMPCHINESE} "${APP} 需要 Windows 10 1903（内部版本 18362）或更新版本，当前为 $0。"
LangString RunApp ${LANG_ENGLISH} "Start ${APP}"
LangString RunApp ${LANG_SIMPCHINESE} "启动 ${APP}"
LangString PathFail ${LANG_ENGLISH} "Could not add $INSTDIR to the user PATH; add it by hand."
LangString PathFail ${LANG_SIMPCHINESE} "未能把 $INSTDIR 加入用户 PATH，请手动添加。"

; PowerShell edits the user PATH: NSIS strings are capped at 1024 chars, and
; .NET broadcasts the change so new terminals see it. The folder is passed in
; the environment, so quotes in it cannot break the command.
!macro EditUserPath ACTION
  System::Call 'Kernel32::SetEnvironmentVariable(t "CST_INSTDIR", t "$INSTDIR")'
  nsExec::ExecToLog `powershell -NoProfile -ExecutionPolicy Bypass -Command "$$d = $$env:CST_INSTDIR.TrimEnd('\'); $$p = [Environment]::GetEnvironmentVariable('Path', 'User'); $$parts = @([string]$$p -split ';' | Where-Object { $$_ -and $$_.TrimEnd('\') -ine $$d }); if ('${ACTION}' -eq 'add') { $$parts += $$d }; [Environment]::SetEnvironmentVariable('Path', ($$parts -join ';'), 'User')"`
  Pop $0
!macroend

; A running exe cannot be overwritten but can be renamed out of the way.
!macro MoveAside NAME
  Delete "$INSTDIR\${NAME}.old"
  ClearErrors
  Delete "$INSTDIR\${NAME}"
  ${If} ${Errors}
    Rename "$INSTDIR\${NAME}" "$INSTDIR\${NAME}.old"
  ${EndIf}
!macroend

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "$(NeedX64)"
    Abort
  ${EndIf}
  SetRegView 64
  ReadRegStr $0 HKLM "SOFTWARE\Microsoft\Windows NT\CurrentVersion" "CurrentBuildNumber"
  ${If} $0 < 18362
    MessageBox MB_ICONSTOP "$(NeedBuild)"
    Abort
  ${EndIf}
FunctionEnd

; --app is the window; a machine without the WebView2 runtime falls back
; to the browser (`--app` says so and returns non-zero, so try --web next).
Function LaunchApp
  SetOutPath "$PROFILE"
  Exec '"$INSTDIR\hermit.exe" --app'
FunctionEnd

Section "Install"
  SetShellVarContext current
  SetOutPath "$INSTDIR"
  !insertmacro MoveAside "hermit.exe"
  !insertmacro MoveAside "lazybox.exe"
  !insertmacro MoveAside "busybox.exe"
  File "${SRCDIR}/hermit.exe"
  File "${SRCDIR}/WebView2Loader.dll"
  File "${SRCDIR}/LICENSE.WebView2.txt"
  File "${SRCDIR}/lazybox.exe"
  File "${SRCDIR}/LICENSE.lazybox"
  File "${SRCDIR}/LICENSE.txt"
  File "${SRCDIR}/README.md"
  File "${SRCDIR}/hermit-update.cmd"
  File "${SRCDIR}/install_windows.ps1"
  File "${SRCDIR}/VERSION"
  WriteUninstaller "$INSTDIR\uninstall.exe"

  !insertmacro EditUserPath "add"
  ${If} $0 != 0
    DetailPrint "$(PathFail)"
  ${EndIf}

  ; The app window's workspace is the shortcut's start folder.
  SetOutPath "$PROFILE"
  CreateShortCut "$SMPROGRAMS\${APP}.lnk" "$INSTDIR\hermit.exe" "--app" "$INSTDIR\hermit.exe" 0
  SetOutPath "$INSTDIR"

  WriteRegStr HKCU "${UNINST_KEY}" "DisplayName" "${APP}"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${UNINST_KEY}" "Publisher" "WHC"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\hermit.exe"
  WriteRegStr HKCU "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINST_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKCU "${UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegStr HKCU "${UNINST_KEY}" "URLInfoAbout" "https://github.com/WHC2006/hermit"
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1
SectionEnd

Section "Uninstall"
  SetShellVarContext current
  !insertmacro EditUserPath "remove"
  Delete "$SMPROGRAMS\${APP}.lnk"
  Delete "$SMPROGRAMS\${APP} WebUI.lnk" # 1.2.6 and earlier
  Delete "$INSTDIR\hermit.exe"
  Delete "$INSTDIR\hermit.exe.old"
  Delete "$INSTDIR\WebView2Loader.dll"
  Delete "$INSTDIR\LICENSE.WebView2.txt"
  Delete "$INSTDIR\lazybox.exe"
  Delete "$INSTDIR\lazybox.exe.old"
  Delete "$INSTDIR\LICENSE.lazybox"
  ; 1.3.0 and earlier shipped busybox.exe instead.
  Delete "$INSTDIR\busybox.exe"
  Delete "$INSTDIR\busybox.exe.old"
  Delete "$INSTDIR\LICENSE.busybox"
  Delete "$INSTDIR\LICENSE.txt"
  Delete "$INSTDIR\README.md"
  Delete "$INSTDIR\hermit-update.cmd"
  Delete "$INSTDIR\install_windows.ps1"
  Delete "$INSTDIR\VERSION"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"
  DeleteRegKey HKCU "${UNINST_KEY}"
SectionEnd
