; Beautype installation script
; 所有文件路径均为相对本脚本目录（${__FILEDIR__}，NSIS 3.0+），克隆后无需改路径；
; 打包前按 README 产物映射把构建产物放入 packaging\Beautype\ 对应位置即可。
!include FileFunc.nsh
!include LogicLib.nsh
!include MUI2.nsh
!include x64.nsh
!include winVer.nsh

Unicode true

!define BEAUTYPE_VERSION 1.1.2
!define REG_UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Beautype"
; 出厂默认桌宠皮肤文件名（与 src 三处 kDefaultRivName 约定一致；换默认动画时
; 把新 .riv 命名为 beautype_pet.riv 替换 packaging\Beautype\pet\ 下同名文件即可）
!define DEFAULT_RIV "beautype_pet.riv"

Name "Beautype ${BEAUTYPE_VERSION}"
OutFile "${__FILEDIR__}\..\..\dist\BeautypeSetup.exe"

InstallDir "$PROGRAMFILES\Beautype"
InstallDirRegKey HKLM "Software\Beautype" "InstallDir"

VIProductVersion "${BEAUTYPE_VERSION}.0"
VIAddVersionKey /LANG=2052 "ProductName" "Beautype"
VIAddVersionKey /LANG=2052 "Comments" "Beautype IME"
VIAddVersionKey /LANG=2052 "CompanyName" "Beautype"
VIAddVersionKey /LANG=2052 "LegalCopyright" "Copyright (C) 2026 Beautype"
VIAddVersionKey /LANG=2052 "FileDescription" "Beautype IME"
VIAddVersionKey /LANG=2052 "FileVersion" "${BEAUTYPE_VERSION}"

SetCompressor /SOLID lzma
RequestExecutionLevel admin

!define MUI_ICON "beautype-logo.ico"

!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_NOAUTOCLOSE
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!define MUI_ABORTWARNING

!insertmacro MUI_LANGUAGE "SimpChinese"

Function .onInit
  ReadRegStr $R0 HKLM "${REG_UNINST_KEY}" "UninstallString"
  StrCmp $R0 "" done

  StrCpy $0 "Upgrade"
  IfSilent uninst 0
  MessageBox MB_OKCANCEL|MB_ICONINFORMATION "安装前，请先卸载旧版本的 Beautype。$\n$\n点击「确定」移除旧版本，或点击「取消」放弃本次安装。" IDOK uninst
  Abort

uninst:
  ; Backup data directory from previous installation, user files may exist
  ReadRegStr $R1 HKLM "Software\Beautype" "InstallDir"
  StrCmp $R1 "" call_uninstaller
  IfFileExists $R1\data\rime\*.* 0 call_uninstaller
  CreateDirectory $TEMP\beautype-backup
  CopyFiles $R1\data\rime\*.* $TEMP\beautype-backup

call_uninstaller:
  IfFileExists "$R1\BeautypeServer.exe" 0 +2
  Exec '"$R1\BeautypeServer.exe" /quit'
  IfFileExists "$R1\rime_server.exe" 0 +2
  Exec '"$R1\rime_server.exe" /quit'
  Sleep 2000
  nsExec::Exec 'taskkill /f /im BeautypeServer.exe'
  nsExec::Exec 'taskkill /f /im rime_server.exe'
  nsExec::Exec 'taskkill /f /im BeautypeDeployer.exe'
  Sleep 500
  nsExec::Exec 'taskkill /f /im pet_preview.exe'
  Sleep 1000  ; 等 pet_preview.exe 文件锁释放（否则下方 RMDir /r "$R1\pet" 静默失败）
  ExecWait '"$R1\register_tip.exe" /u'
  ; Remove registry keys
  DeleteRegKey HKLM "Software\Beautype"
  DeleteRegKey HKLM "${REG_UNINST_KEY}"
  ; don't redirect on 64 bit system for auto run setting
  ${If} ${IsNativeARM64}
    SetRegView 64
  ${ElseIf} ${IsNativeAMD64}
    SetRegView 64
  ${Endif}
  DeleteRegValue HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "BeautypeServer"
  ; recover back to 32bit view
  SetRegView 32
  RMDir /r "$R1\data"
  RMDir /r "$R1\pet"   ; 桌宠组件（pet_preview.exe + ${DEFAULT_RIV}），与卸载段处理一致
  Delete "$R1\x86\*.*"
  RMDir "$R1\x86"
  Delete "$R1\*.*"
  RMDir "$R1"
  SetShellVarContext all
  Delete "$SMPROGRAMS\Beautype\*.*"
  RMDir "$SMPROGRAMS\Beautype"
  ; Prompt reboot
  SetRebootFlag true
  Sleep 800

done:
FunctionEnd

Section "Beautype"
  SectionIn RO

  WriteRegStr HKLM "Software\Beautype" "InstallDir" "$INSTDIR"

  ; 退出并结束服务进程：新名 BeautypeServer.exe 优先，兼容旧名 rime_server.exe
  IfFileExists "$INSTDIR\BeautypeServer.exe" 0 +2
  Exec '"$INSTDIR\BeautypeServer.exe" /quit'
  IfFileExists "$INSTDIR\rime_server.exe" 0 +2
  Exec '"$INSTDIR\rime_server.exe" /quit'
  Sleep 2000
  nsExec::Exec 'taskkill /f /im BeautypeServer.exe'
  nsExec::Exec 'taskkill /f /im rime_server.exe'
  nsExec::Exec 'taskkill /f /im BeautypeDeployer.exe'
  Sleep 500

  SetOverwrite try
  SetOutPath $INSTDIR

  IfFileExists $TEMP\beautype-backup\*.* 0 program_files
  CreateDirectory "$INSTDIR\data\rime"
  CopyFiles $TEMP\beautype-backup\*.* "$INSTDIR\data\rime"
  RMDir /r $TEMP\beautype-backup

program_files:
  Delete "$INSTDIR\rime_server.exe"
  File "${__FILEDIR__}\beautype_tsf.dll"
  File "${__FILEDIR__}\BeautypeServer.exe"
  File "${__FILEDIR__}\register_tip.exe"
  File "${__FILEDIR__}\BeautypeDeployer.exe"

  ; M4：桌宠组件（pet_preview.exe 单文件依赖系统 DLL + ${DEFAULT_RIV} 动画素材）。
  ; rime_server 启动后从注册表 InstallDir 拉起 pet\pet_preview.exe（见 server_main.cpp LaunchPetIfInstalled）。
  SetOutPath "$INSTDIR\pet"
  File "${__FILEDIR__}\pet\pet_preview.exe"
  File "${__FILEDIR__}\pet\${DEFAULT_RIV}"

  SetOutPath "$INSTDIR\x86"
  File "${__FILEDIR__}\x86\beautype_tsf.dll"

  SetOutPath "$INSTDIR\data\rime"
  File /r "${__FILEDIR__}\data\rime\*.*"

  SetOutPath $INSTDIR

  ; 默认 /i；安装器带 /S → /s；带 /T → /t）
  StrCpy $R2 "/i"
  ${GetParameters} $R0
  ClearErrors
  ${GetOptions} $R0 "/S" $R1
  IfErrors +2 0
  StrCpy $R2 "/s"
  ${GetOptions} $R0 "/T" $R1
  IfErrors +2 0
  StrCpy $R2 "/t"

  ; NSIS 无 $? 变量：用 nsExec::Exec 等待并弹出退出码（官方用 ExecWait 但不需要
  ; 检查结果；本注册器失败以退出码传播，故必须取码）。register_tip 为 GUI 子系统
  ; 无窗口，隐藏运行无行为差异。
  nsExec::Exec '"$INSTDIR\register_tip.exe" $R2'
  Pop $0

  IntCmp $0 0 reg_ok reg_fail reg_fail
reg_fail:
  IfSilent abort_install
  MessageBox MB_OK|MB_ICONSTOP "Beautype 输入法注册失败。$\n$\n请打开安装目录下的 register_tip.log 查看失败原因。$\n常见原因与处理：$\n1. 杀毒软件拦截了系统目录写入（err=5）——请关闭实时防护或添加白名单后重试；$\n2. 旧版文件被占用（err=32）——请重启电脑后再装；$\n3. 未以管理员权限运行——请右键安装包选择「以管理员身份运行」。$\n$\n安装已中止。"
abort_install:
  Abort
reg_ok:

  IfSilent deploy_silently
  ExecWait '"$INSTDIR\BeautypeDeployer.exe" /install'
  GoTo deploy_done

  deploy_silently:
  ExecWait '"$INSTDIR\BeautypeDeployer.exe" /deploy'

  deploy_done:

  WriteRegStr HKLM "${REG_UNINST_KEY}" "DisplayName" "Beautype"
  WriteRegStr HKLM "${REG_UNINST_KEY}" "DisplayIcon" '"$INSTDIR\BeautypeServer.exe"'
  WriteRegStr HKLM "${REG_UNINST_KEY}" "DisplayVersion" "${BEAUTYPE_VERSION}"
  WriteRegStr HKLM "${REG_UNINST_KEY}" "UninstallString" '"$INSTDIR\uninst.exe"'
  WriteRegStr HKLM "${REG_UNINST_KEY}" "Publisher" "Beautype"
  WriteRegDWORD HKLM "${REG_UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${REG_UNINST_KEY}" "NoRepair" 1
  WriteUninstaller "$INSTDIR\uninst.exe"

  ; 重启电脑后 rime_server 自动启动）+ 启动服务
  ${If} ${IsNativeARM64}
    SetRegView 64
  ${ElseIf} ${IsNativeAMD64}
    SetRegView 64
  ${Endif}
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "BeautypeServer" "$INSTDIR\BeautypeServer.exe"
  Exec '"$INSTDIR\BeautypeServer.exe"'

  StrCmp $0 "Upgrade" 0 +2
  SetRebootFlag true

SectionEnd

Section "开始菜单快捷方式"
  SetShellVarContext all
  CreateDirectory "$SMPROGRAMS\Beautype"
  CreateShortCut "$SMPROGRAMS\Beautype\【Beautype】用户文件夹.lnk" "$INSTDIR\BeautypeServer.exe" "/userdir" "$SYSDIR\shell32.dll" 126
  CreateShortCut "$SMPROGRAMS\Beautype\卸载 Beautype.lnk" "$INSTDIR\uninst.exe" "" "$INSTDIR\uninst.exe" 0
SectionEnd

Section "Uninstall"

  ; 退出并结束服务进程：新名 BeautypeServer.exe 优先，兼容旧名 rime_server.exe
  IfFileExists "$INSTDIR\BeautypeServer.exe" 0 +2
  Exec '"$INSTDIR\BeautypeServer.exe" /quit'
  IfFileExists "$INSTDIR\rime_server.exe" 0 +2
  Exec '"$INSTDIR\rime_server.exe" /quit'
  Sleep 2000
  nsExec::Exec 'taskkill /f /im BeautypeServer.exe'
  nsExec::Exec 'taskkill /f /im rime_server.exe'
  nsExec::Exec 'taskkill /f /im BeautypeDeployer.exe'
  Sleep 500
  nsExec::Exec 'taskkill /f /im pet_preview.exe'
  Sleep 1000  ; 等 pet_preview.exe 文件锁释放（taskkill 后 OS 释放句柄有延迟，
              ; 否则 RMDir /r "$INSTDIR\pet" 静默失败留 exe+riv 残留）

  ExecWait '"$INSTDIR\register_tip.exe" /u'

  RMDir /r "$INSTDIR\data"
  RMDir /r "$INSTDIR\pet"   ; M4：桌宠组件（pet_preview.exe + ${DEFAULT_RIV}）
  Delete "$INSTDIR\x86\*.*"
  RMDir "$INSTDIR\x86"
  Delete "$INSTDIR\*.*"
  RMDir "$INSTDIR"

  ${If} ${IsNativeARM64}
    SetRegView 64
  ${ElseIf} ${IsNativeAMD64}
    SetRegView 64
  ${Endif}
  DeleteRegValue HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "BeautypeServer"
  SetRegView 32

  DeleteRegKey HKLM "${REG_UNINST_KEY}"
  DeleteRegKey HKLM "Software\Beautype"

  SetShellVarContext all
  Delete "$SMPROGRAMS\Beautype\*.*"
  RMDir "$SMPROGRAMS\Beautype"

  SetRebootFlag true

SectionEnd
