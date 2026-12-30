; lattice.nsi - the Windows installer (tools/lattice-windows-package.sh)
;
; Copyright (C) 2026 Zach Podbielniak
; SPDX-License-Identifier: AGPL-3.0-or-later
;
; For one user, into their own programs folder: no administrator is asked
; for.  Removing lattice leaves accounts and settings
; (%LOCALAPPDATA%\lattice) alone: they hold the keys of encrypted rooms.

Unicode true
!include "MUI2.nsh"
!include "FileFunc.nsh"

!define UNINSTALL "Software\Microsoft\Windows\CurrentVersion\Uninstall\Lattice"

Name "Lattice"
OutFile "${OUTFILE}"
InstallDir "$LOCALAPPDATA\Programs\Lattice"
RequestExecutionLevel user
SetCompressor /SOLID lzma

VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "Lattice"
VIAddVersionKey "FileDescription" "Lattice installer"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "(C) 2026 Zach Podbielniak, AGPL-3.0-or-later"

!define MUI_ICON "${ICON}"
!define MUI_UNICON "${ICON}"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_FUNCTION RunLattice

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; "Run Lattice" on the last page.  The installer has the foreground and says
; that it may be taken (ASFW_ANY): else lattice opens behind other windows.
Function RunLattice
	System::Call 'user32::AllowSetForegroundWindow(i -1)'
	Exec '"$INSTDIR\bin\lattice.exe"'
FunctionEnd

; The folder is always lattice's own (there is no page to choose one), so
; taking it away whole can never take anything else.
!macro RemoveProgram
	RMDir /r "$INSTDIR\bin"
	RMDir /r "$INSTDIR\lib"
	RMDir /r "$INSTDIR\share"
	RMDir /r "$INSTDIR\etc"
	Delete "$INSTDIR\LICENSE.txt"
	Delete "$INSTDIR\uninstall.exe"
!macroend

; A running lattice.exe cannot be replaced: say so instead of half of it.
!macro WaitForExit un
Function ${un}WaitForExit
	again:
	IfFileExists "$INSTDIR\bin\lattice.exe" 0 free
	ClearErrors
	FileOpen $0 "$INSTDIR\bin\lattice.exe" a
	IfErrors 0 close
	MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "Lattice is running. Quit it first, then choose Retry." /SD IDCANCEL IDRETRY again
	Abort
	close:
	FileClose $0
	free:
FunctionEnd
!macroend
!insertmacro WaitForExit ""
!insertmacro WaitForExit "un."

Section "Lattice"
	StrCpy $INSTDIR "$LOCALAPPDATA\Programs\Lattice"
	Call WaitForExit
	!insertmacro RemoveProgram
	SetOutPath "$INSTDIR"
	File /r "${STAGE}/*"
	WriteUninstaller "$INSTDIR\uninstall.exe"
	SetOutPath "$INSTDIR\bin"
	CreateShortCut "$SMPROGRAMS\Lattice.lnk" "$INSTDIR\bin\lattice.exe"
	CreateShortCut "$DESKTOP\Lattice.lnk" "$INSTDIR\bin\lattice.exe"
	WriteRegStr HKCU "${UNINSTALL}" "DisplayName" "Lattice"
	WriteRegStr HKCU "${UNINSTALL}" "DisplayVersion" "${VERSION}"
	WriteRegStr HKCU "${UNINSTALL}" "DisplayIcon" "$INSTDIR\bin\lattice.exe"
	WriteRegStr HKCU "${UNINSTALL}" "UninstallString" '"$INSTDIR\uninstall.exe"'
	WriteRegStr HKCU "${UNINSTALL}" "InstallLocation" "$INSTDIR"
	WriteRegDWORD HKCU "${UNINSTALL}" "NoModify" 1
	WriteRegDWORD HKCU "${UNINSTALL}" "NoRepair" 1
	${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
	IntFmt $0 "0x%08X" $0
	WriteRegDWORD HKCU "${UNINSTALL}" "EstimatedSize" "$0"
SectionEnd

Section "Uninstall"
	Call un.WaitForExit
	!insertmacro RemoveProgram
	RMDir "$INSTDIR"
	Delete "$SMPROGRAMS\Lattice.lnk"
	Delete "$DESKTOP\Lattice.lnk"
	DeleteRegKey HKCU "${UNINSTALL}"
SectionEnd
