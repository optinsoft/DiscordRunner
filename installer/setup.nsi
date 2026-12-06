; =============================================================
; DiscordRunner - NSIS installer script
;
; Build the app first, then compile this script:
;   1. cmake -B build -A x64 -DWINTUN_DIR=C:/Projects/wintun
;      cmake --build build --config Release
;   2. makensis installer\setup.nsi
; Result: installer\Output\DiscordRunner-1.0.1-x64-setup.exe
;
; Per-user install (like modern Electron apps: Discord, VS Code):
;   - installs to %LOCALAPPDATA%\DiscordRunner
;   - no UAC during install/uninstall
;   - the app itself elevates on demand when the tunnel starts
; =============================================================

!define PRODUCT_NAME      "DiscordRunner"
!define PRODUCT_VERSION   "1.0.1"
!define NSIS_ARCH         "x64"   ; the app is built x64-only (cmake -A x64)
!define PRODUCT_PUBLISHER "DiscordRunner"

Name "${PRODUCT_NAME} ${PRODUCT_VERSION} (${NSIS_ARCH})"
OutFile "Output\DiscordRunner-${PRODUCT_VERSION}-${NSIS_ARCH}-setup.exe"

!system 'if not exist Output mkdir Output'   ; NSIS does not create the output dir itself

InstallDir "$LOCALAPPDATA\${PRODUCT_NAME}"
RequestExecutionLevel user                   ; no UAC for install/uninstall

Unicode true                      ; NSIS 3: force the Unicode build & UTF-8 script
ShowInstDetails show
ShowUnInstDetails show

; Modern UI 2
!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "Sections.nsh"
!include "x64.nsh"
!define MUI_ABORTWARNING

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "Russian"

InstType "Full"
InstType "Minimal"

; ------------------------------------------------------------
; Files
; ------------------------------------------------------------
Section "DiscordRunner" SEC_APP
    SectionIn RO 1 2
    SetOutPath "$INSTDIR"
    File "..\build\Release\DiscordRunner.exe"
    File "..\build\Release\wintun.dll"
    WriteUninstaller "$INSTDIR\uninstall.exe"

    ; "Apps & features" entry (per-user registry, no admin needed)
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_NAME}" \
        "DisplayName" "${PRODUCT_NAME} ${PRODUCT_VERSION}"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_NAME}" \
        "UninstallString" "$INSTDIR\uninstall.exe"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_NAME}" \
        "DisplayIcon" "$INSTDIR\${PRODUCT_NAME}.exe"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_NAME}" \
        "Publisher" "${PRODUCT_PUBLISHER}"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_NAME}" \
        "DisplayVersion" "${PRODUCT_VERSION}"
SectionEnd

Section "Start Menu shortcuts" SEC_SHORTCUTS
    SectionIn 1 2
    CreateDirectory "$SMPROGRAMS\${PRODUCT_NAME}"
    CreateShortcut "$SMPROGRAMS\${PRODUCT_NAME}\${PRODUCT_NAME}.lnk" \
        "$INSTDIR\${PRODUCT_NAME}.exe"
SectionEnd

; Registering the task requires elevation once: the app re-launches itself
; elevated (a single UAC prompt appears at this step of the installation).
; The desktop shortcut runs the task (elevated, no UAC) - it is meaningless
; without the task, so both live in this single section.
Section "Desktop shortcut + scheduled task" SEC_TASK
    SectionIn 1
    ExecWait '"$INSTDIR\${PRODUCT_NAME}.exe" --install-task --task-manual --no-wait' $0
    ${If} $0 != 0
        MessageBox MB_ICONEXCLAMATION "$(MSG_TASK_FAIL)"
    ${EndIf}
    CreateShortcut "$DESKTOP\${PRODUCT_NAME}.lnk" \
        "$WINDIR\System32\schtasks.exe" '/run /tn DiscordRunner' \
        "$INSTDIR\${PRODUCT_NAME}.exe" 0 SW_SHOWNORMAL "" "DiscordRunner"
SectionEnd

; Switches the task to the logon-trigger mode. Unchecked by default; requires
; the task section above (the .onSelChange callback enforces the dependency).
Section "Auto-start at logon" SEC_AUTOSTART
    ExecWait '"$INSTDIR\${PRODUCT_NAME}.exe" --install-task --no-wait' $0
    ${If} $0 != 0
        MessageBox MB_ICONEXCLAMATION "$(MSG_TASK_FAIL)"
    ${EndIf}
SectionEnd

Section "Uninstall"
    ; stop a running instance (best effort)
    ExecWait '"$WINDIR\System32\taskkill.exe" /F /IM ${PRODUCT_NAME}.exe'

    ; remove the scheduled task: try without elevation first; if access is denied,
    ; ask the app to remove it - it re-launches itself elevated (a UAC prompt may
    ; appear once) and the task is deleted for sure
    ExecWait '"$WINDIR\System32\schtasks.exe" /Delete /TN DiscordRunner /F' $0
    ${If} $0 != 0
        ExecWait '"$INSTDIR\${PRODUCT_NAME}.exe" --remove-task --no-wait' $0
    ${EndIf}
    Delete "$INSTDIR\${PRODUCT_NAME}.exe"
    Delete "$INSTDIR\wintun.dll"
    Delete "$INSTDIR\uninstall.exe"
    RMDir "$INSTDIR"
    Delete "$SMPROGRAMS\${PRODUCT_NAME}\${PRODUCT_NAME}.lnk"
    Delete "$DESKTOP\${PRODUCT_NAME}.lnk"
    RMDir "$SMPROGRAMS\${PRODUCT_NAME}"
    DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_NAME}"

    ; double-check: the task must be gone
    ExecWait '"$WINDIR\System32\schtasks.exe" /Query /TN DiscordRunner' $0
    ${If} $0 == 0
        MessageBox MB_ICONEXCLAMATION "The scheduled task $\"DiscordRunner$\" could not be removed automatically.$\nRemove it manually: Task Scheduler (taskschd.msc) or:$\n  schtasks /Delete /TN DiscordRunner /F"
    ${EndIf}
    ; per-user data (%LOCALAPPDATA%\DiscordRunner: config + log) is kept on purpose
SectionEnd

LangString DESC_APP ${LANG_ENGLISH} "The utility itself (required)."
LangString DESC_APP ${LANG_RUSSIAN} "Сама утилита (обязательно)."
LangString DESC_SHORTCUTS ${LANG_ENGLISH} "Start Menu shortcuts."
LangString DESC_SHORTCUTS ${LANG_RUSSIAN} "Ярлыки в меню Пуск."
LangString DESC_TASK ${LANG_ENGLISH} "Desktop shortcut that starts the task + a scheduled task registered in manual mode (elevated, no UAC): launch it with the shortcut, the Windows Scheduler or: schtasks /run /tn DiscordRunner"
LangString DESC_TASK ${LANG_RUSSIAN} "Ярлык на рабочем столе для запуска задания + назначенное задание в ручном режиме (с полными правами, без UAC): запускайте через ярлык, Планировщик Windows или: schtasks /run /tn DiscordRunner"
LangString DESC_AUTOSTART ${LANG_ENGLISH} "Switch the task to auto-start mode: the tunnel starts automatically at user logon. One UAC confirmation may appear right here. Requires the task above."
LangString DESC_AUTOSTART ${LANG_RUSSIAN} "Переключить задание в режим автостарта: туннель стартует автоматически при входе пользователя. Возможно одно подтверждение UAC прямо сейчас. Требует задания выше."
LangString MSG_TASK_FAIL ${LANG_ENGLISH} "The scheduled task was NOT registered."
LangString MSG_TASK_FAIL ${LANG_RUSSIAN} "Задание НЕ зарегистрировано."

Function .onInit
    ; the app is built x64-only (cmake -A x64), so a 64-bit OS is required
    ${IfNot} ${RunningX64}
        MessageBox MB_ICONSTOP \
            "${PRODUCT_NAME} requires a 64-bit version of Windows.$\nThe 32-bit edition is not supported."
        Abort
    ${EndIf}
FunctionEnd

Function .onSelChange
    ; "Auto-start at logon" requires the task to exist:
    ;   - enabling it auto-enables the task section;
    ;   - disabling the task auto-disables auto-start.
    SectionGetFlags ${SEC_AUTOSTART} $0
    IntOp $0 $0 & ${SF_SELECTED}
    SectionGetFlags ${SEC_TASK} $1
    IntOp $1 $1 & ${SF_SELECTED}
    ${If} $0 == ${SF_SELECTED}
    ${AndIf} $1 != ${SF_SELECTED}
        IntOp $1 $1 | ${SF_SELECTED}
        SectionSetFlags ${SEC_TASK} $1
    ${EndIf}
    ${If} $0 != ${SF_SELECTED}
    ${AndIf} $1 == ${SF_SELECTED}
        SectionGetFlags ${SEC_AUTOSTART} $0
        IntOp $0 $0 & 0xFFFFFFFE          ; clear the SF_SELECTED bit
        SectionSetFlags ${SEC_AUTOSTART} $0
    ${EndIf}
FunctionEnd

Function un.onInit
  ; advice: a non-elevated uninstaller cannot kill an elevated instance
  MessageBox MB_OKCANCEL|MB_ICONEXCLAMATION \
      "If DiscordRunner is currently running, exit it via the tray icon first (otherwise the uninstall may not remove everything). Continue?" \
      IDOK un_continue
  Abort
un_continue:
FunctionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
    !insertmacro MUI_DESCRIPTION_TEXT ${SEC_APP} $(DESC_APP)
    !insertmacro MUI_DESCRIPTION_TEXT ${SEC_SHORTCUTS} $(DESC_SHORTCUTS)
    !insertmacro MUI_DESCRIPTION_TEXT ${SEC_TASK} $(DESC_TASK)
    !insertmacro MUI_DESCRIPTION_TEXT ${SEC_AUTOSTART} $(DESC_AUTOSTART)
!insertmacro MUI_FUNCTION_DESCRIPTION_END
