; The Chameleon installer (R-35): the package tree, for the current user, without administrator rights.
;
;   makensis /DVERSION=0.1.0 /DSOURCE=<package tree> /DOUTFILE=<setup.exe> /DICON=<.ico> [/DSIGN] chameleon.nsi
;   /DSIGN signs the uninstaller with $%CML_SIGN_SCRIPT% (sign.ps1), run by $%CML_SIGN_HOST% (PowerShell): package.ps1 sets both.
;
;   chameleon-<version>-win64-setup.exe [/S] [/D=C:\path without quotes, last]     exit code 0 installed, 1 cancelled, 2 failed
;   uninstall.exe [/S]
;
; It writes: the install folder, two Start menu links, HKCU\Software\Chameleon, the Apps list entry, and CMake's user package
; registry entry, so that find_package(Chameleon) works without CMAKE_PREFIX_PATH. It does not change PATH. The licence key and the
; settings in %APPDATA%\Chameleon are the user's: neither installing nor uninstalling touches them.
Unicode true
SetCompressor /SOLID lzma
!include MUI2.nsh
!include LogicLib.nsh
!include x64.nsh
!include FileFunc.nsh

!ifndef VERSION | SOURCE | OUTFILE
  !error "define VERSION, SOURCE and OUTFILE"
!endif
!ifndef COMPANY
  !define COMPANY "Chameleon"
!endif
!define UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Chameleon"
!define CMAKE_KEY "Software\Kitware\CMake\Packages\Chameleon"

Name "Chameleon ${VERSION}"
OutFile "${OUTFILE}"
RequestExecutionLevel user
InstallDir "$LOCALAPPDATA\Programs\Chameleon"
InstallDirRegKey HKCU "Software\Chameleon" "InstallDir"
BrandingText "Chameleon ${VERSION}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "Chameleon"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "FileDescription" "Chameleon setup"
VIAddVersionKey "CompanyName" "${COMPANY}"
VIAddVersionKey "LegalCopyright" "Copyright (c) 2026 ${COMPANY}. All rights reserved."
!ifdef SIGN
  !uninstfinalize '"$%CML_SIGN_HOST%" -NoProfile -ExecutionPolicy Bypass -File "$%CML_SIGN_SCRIPT%" "%1"' = 0
!endif

!define MUI_ICON "${ICON}"
!define MUI_UNICON "${ICON}"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_NOAUTOCLOSE
!define MUI_FINISHPAGE_RUN "$INSTDIR\bin\cml_ui.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Start Chameleon"
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\docs\QUICKSTART.html"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "Open the quickstart"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${SOURCE}\LICENSE"
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; A running broker or UI, or a program with the agent loaded, holds the files open: say so before anything is changed.
!macro CheckNotInUse un
  Function ${un}CheckNotInUse
    StrCpy $0 ""
    ${ForEach} $1 1 3 + 1
      ${Select} $1
        ${Case} 1
          StrCpy $2 "cml_broker.exe"
        ${Case} 2
          StrCpy $2 "cml_ui.exe"
        ${Case} 3
          StrCpy $2 "cml_agent.dll"
      ${EndSelect}
      ${If} ${FileExists} "$INSTDIR\bin\$2"
        ClearErrors
        FileOpen $3 "$INSTDIR\bin\$2" a
        ${If} ${Errors}
          StrCpy $0 "$0$\r$\n  $2"
        ${Else}
          FileClose $3
        ${EndIf}
      ${EndIf}
    ${Next}
    ClearErrors
    ${If} $0 != ""
      MessageBox MB_OK|MB_ICONEXCLAMATION "These files of Chameleon are in use:$0$\r$\n$\r$\nClose Chameleon (also in the notification area) and the programs you reload with it, then try again." /SD IDOK
      SetErrorLevel 2
      Quit
    ${EndIf}
  FunctionEnd
!macroend
!insertmacro CheckNotInUse ""
!insertmacro CheckNotInUse "un."

; Removes what an installation wrote into $INSTDIR, by the names the package has: a folder the user chose may hold other things.
!macro RemoveTree
  RMDir /r "$INSTDIR\bin"
  RMDir /r "$INSTDIR\docs"
  RMDir /r "$INSTDIR\examples"
  RMDir /r "$INSTDIR\include"
  RMDir /r "$INSTDIR\integrations"
  RMDir /r "$INSTDIR\lib"
  RMDir /r "$INSTDIR\licenses"
  RMDir /r "$INSTDIR\scripts"
  Delete "$INSTDIR\LICENSE"
  Delete "$INSTDIR\MANIFEST.txt"
  Delete "$INSTDIR\README.txt"
!macroend

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "Chameleon needs 64-bit Windows." /SD IDOK
    SetErrorLevel 2
    Quit
  ${EndIf}
FunctionEnd

Section "Chameleon"
  Call CheckNotInUse
  ; Only over an earlier Chameleon: `bin` and `lib` of somebody else's folder are not ours to replace.
  ${If} ${FileExists} "$INSTDIR\bin\*.*"
  ${AndIfNot} ${FileExists} "$INSTDIR\bin\cml_broker.exe"
    MessageBox MB_OK|MB_ICONSTOP "$INSTDIR holds something other than Chameleon. Choose an empty folder." /SD IDOK
    SetErrorLevel 2
    Quit
  ${EndIf}
  !insertmacro RemoveTree
  ClearErrors
  SetOutPath "$INSTDIR"
  File /r "${SOURCE}\*.*"
  WriteUninstaller "$INSTDIR\uninstall.exe"
  ${If} ${Errors}
    MessageBox MB_OK|MB_ICONSTOP "The files could not be written to $INSTDIR." /SD IDOK
    SetErrorLevel 2
    Quit
  ${EndIf}

  WriteRegStr HKCU "Software\Chameleon" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "Software\Chameleon" "Version" "${VERSION}"
  WriteRegStr HKCU "${CMAKE_KEY}" "Installer" "$INSTDIR\lib\cmake\Chameleon"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayName" "Chameleon"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "Publisher" "${COMPANY}"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayIcon" "$INSTDIR\bin\cml_ui.exe"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKCU "${UNINSTALL_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "EstimatedSize" "$0"

  CreateDirectory "$SMPROGRAMS\Chameleon"
  CreateShortcut "$SMPROGRAMS\Chameleon\Chameleon.lnk" "$INSTDIR\bin\cml_ui.exe"
  CreateShortcut "$SMPROGRAMS\Chameleon\Quickstart.lnk" "$INSTDIR\docs\QUICKSTART.html"
SectionEnd

Section "Uninstall"
  Call un.CheckNotInUse
  !insertmacro RemoveTree
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"  ; only when nothing of the user's is left in it
  Delete "$SMPROGRAMS\Chameleon\Chameleon.lnk"
  Delete "$SMPROGRAMS\Chameleon\Quickstart.lnk"
  RMDir "$SMPROGRAMS\Chameleon"
  DeleteRegValue HKCU "${CMAKE_KEY}" "Installer"
  EnumRegValue $0 HKCU "${CMAKE_KEY}" 0  ; somebody's own build tree may be registered there too
  ${If} $0 == ""
    DeleteRegKey HKCU "${CMAKE_KEY}"
  ${EndIf}
  DeleteRegKey HKCU "${UNINSTALL_KEY}"
  DeleteRegKey HKCU "Software\Chameleon"
SectionEnd
