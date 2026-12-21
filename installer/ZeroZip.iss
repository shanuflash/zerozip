; ZeroZip installer. Build it with `build.bat setup` (needs Inno Setup 6.7 or newer).
; It packs ..\ZeroZip.exe, ..\build\ZeroZipShell.dll and ..\build\ZeroZip.msix, so those must be built
; first; `build.bat setup` does that, and `build.bat setup prebuilt` skips it, for files signed in CI.
; The version is read from ZeroZip.exe, so it only has to be raised in src\resource.h.

#define AppName "ZeroZip"
#define AppExe "ZeroZip.exe"
#define AppUrl "https://github.com/shanuflash/zerozip"
#define AppVersion GetStringFileInfo("..\ZeroZip.exe", PRODUCT_VERSION)

; Only for looking at the wizard without installing: `ISCC /DPreview /O<dir> installer\ZeroZip.iss` builds a
; setup that needs no elevation and has no mutexes, and /DWizStyle="modern dark windows11 hidebevels"
; (or any other WizardStyle) forces an appearance. Never ship a build made with these.
#ifndef WizStyle
#define WizStyle "modern dynamic windows11 hidebevels"
#endif

[Setup]
; The double brace is Inno's escape; the uninstall key is {25DF0DBC-E33E-4208-B769-5F26377CC0CC}_is1.
AppId={{25DF0DBC-E33E-4208-B769-5F26377CC0CC}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher=shanuflash
AppPublisherURL={#AppUrl}
AppSupportURL={#AppUrl}/issues
AppUpdatesURL={#AppUrl}/releases
VersionInfoVersion={#GetVersionNumbersString("..\ZeroZip.exe")}
VersionInfoProductVersion={#GetVersionNumbersString("..\ZeroZip.exe")}
VersionInfoProductTextVersion={#AppVersion}
VersionInfoProductName={#AppName}
VersionInfoDescription=ZeroZip setup
DefaultDirName={autopf}\{#AppName}
DisableProgramGroupPage=yes
#ifdef Preview
PrivilegesRequired=lowest
#else
PrivilegesRequired=admin
#endif
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; ZeroZip creates this mutex while it runs. The same name is in the [Code] below, where the silent
; self-update waits for it before Setup's own check (which would stop a silent setup) runs.
#ifndef Preview
AppMutex=ZeroZip.Running.{{25DF0DBC-E33E-4208-B769-5F26377CC0CC}
SetupMutex=ZeroZipSetup.{{25DF0DBC-E33E-4208-B769-5F26377CC0CC}
#endif
; ZeroZipShell.dll is loaded by Explorer's COM surrogate, not by an app Setup can close, so only
; look for running exes. The DLL is replaced at the next restart if it is still loaded.
CloseApplicationsFilter=*.exe
RestartApplications=no
OutputDir=..\build
OutputBaseFilename={#AppName}-{#AppVersion}-setup
SetupIconFile=..\assets\zerozip.ico
UninstallDisplayIcon={app}\{#AppExe}
Compression=lzma2
SolidCompression=yes
; The modern look in Windows 11 style, light or dark as Windows is set, with no bevel lines.
WizardStyle={#WizStyle}
; The logo on a transparent background, in the sizes Setup picks from for each display scaling
; (installer\make_wizard_images.py makes them), so it fits in light and dark.
; The same files for the dynamic dark look, since the built-in dark images would replace them otherwise.
; With no back color, the page's own shows through in both.
WizardSmallImageFile=wizard-small-*.png
WizardSmallImageFileDynamicDark=wizard-small-*.png
WizardImageFile=wizard-*x*.png
WizardImageFileDynamicDark=wizard-*x*.png
WizardImageBackColor=none
WizardImageBackColorDynamicDark=none
; No separate Ready page: the Tasks page's button is Install.
DisableReadyPage=yes
; Code signing comes later, in CI. Define a sign tool with `ISCC /Sname=command`, for example
; /Szerozip="signtool.exe sign /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 /a $f",
; then turn these two lines on. SignedUninstaller needs SignTool.
;SignTool=zerozip
;SignedUninstaller=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Messages]
WizardSelectTasks=Ready to install
SelectTasksDesc=ZeroZip {#AppVersion} goes to Program Files.
SelectTasksLabel2=Click Install to start.

[Tasks]
Name: "menu"; Description: "Add 'Extract with ZeroZip' to the right-click menu"

[Files]
Source: "..\ZeroZip.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\build\ZeroZipShell.dll"; DestDir: "{app}"; Flags: ignoreversion restartreplace uninsrestartdelete
Source: "..\build\ZeroZip.msix"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\README.md"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
; {autoprograms} is the all-users Start menu, since Setup runs as admin.
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExe}"

[Registry]
Root: HKLM; Subkey: "Software\ZeroZip"; ValueType: string; ValueName: "InstallDir"; ValueData: "{app}"; Flags: uninsdeletekey

[Run]
Filename: "{app}\{#AppExe}"; Description: "Open ZeroZip"; Flags: nowait postinstall skipifsilent

[Code]
const
  RunningMutex = 'ZeroZip.Running.{25DF0DBC-E33E-4208-B769-5F26377CC0CC}';
  OldPackageFamily = 'ZeroZip_mp2ctaras6ab2';
  MenuKeyPrefix = 'Software\Classes\SystemFileAssociations\';
  MenuKeySuffix = '\shell\ZeroZip';

var
  HadMenu: Boolean;          // the right-click entry was there before this setup started
  Relaunched: Boolean;       // ZeroZip has been started again after a self-update (once)
  OldPortableExe: String;    // the 1.x exe the registry pointed to, if it was somewhere else

// Setup runs elevated, and by another admin account's credentials if that is who approved the
// prompt. Everything per-user below (HKCU, %LOCALAPPDATA%, the user's Start menu, the Appx package
// registration) then belongs to that account, not the one who started Setup. That is accepted.

// ---- helpers ---------------------------------------------------------------------------

function RelaunchRequested: Boolean;
var
  I: Integer;
begin
  Result := False;
  for I := 1 to ParamCount do
    if SameText(ParamStr(I), '/ZZRELAUNCH') then
      Result := True;
end;

function IsWindows11: Boolean;
var
  V: TWindowsVersion;
begin
  GetWindowsVersionEx(V);
  Result := (V.Major > 10) or ((V.Major = 10) and (V.Build >= 22000));
end;

function PsQuote(const S: String): String;
var
  T: String;
  C: Integer;
begin
  T := S;
  StringChangeEx(T, '''', '''''', True);
  // PowerShell also reads U+2018 to U+201B as single quotes, so they are doubled too.
  for C := $2018 to $201B do
    StringChangeEx(T, Chr(C), Chr(C) + Chr(C), True);
  Result := '''' + T + '''';
end;

// Runs a Windows PowerShell script and returns its exit code, or -1 if it couldn't be started.
function RunPowerShell(const Script: String): Integer;
var
  Code: Integer;
begin
  if Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
          '-NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "' + Script + '"',
          '', SW_HIDE, ewWaitUntilTerminated, Code) then
    Result := Code
  else
    Result := -1;
end;

function PackageQuery: String;
begin
  Result := 'Get-AppxPackage -Name ZeroZip | Where-Object { $_.PackageFamilyName -eq ' + PsQuote(OldPackageFamily) + ' }';
end;

function ClassicVerbKey(const Ext: String): String;
begin
  Result := MenuKeyPrefix + Ext + MenuKeySuffix;
end;

function HasClassicVerbs: Boolean;
begin
  Result := RegKeyExists(HKEY_CURRENT_USER, ClassicVerbKey('.zip'));
end;

// The Windows 10 entries, for this user.
procedure RemoveClassicVerbs;
begin
  RegDeleteKeyIncludingSubkeys(HKEY_CURRENT_USER, ClassicVerbKey('.zip'));
  RegDeleteKeyIncludingSubkeys(HKEY_CURRENT_USER, ClassicVerbKey('.z01'));
  RegDeleteKeyIncludingSubkeys(HKEY_CURRENT_USER, ClassicVerbKey('.001'));
  RegDeleteKeyIncludingSubkeys(HKEY_CURRENT_USER, ClassicVerbKey('.rar'));
end;

function WantMenu: Boolean;
begin
  // A silent self-update keeps the menu as the user left it; otherwise the task decides.
  if RelaunchRequested then
    Result := HadMenu
  else
    Result := WizardIsTaskSelected('menu');
end;

// ---- start, finish -----------------------------------------------------------------------

function InitializeSetup: Boolean;
var
  Waited: Integer;
begin
  // The updater starts Setup (which elevates itself) and then closes ZeroZip and any other ZeroZip
  // windows, so give them a moment to go instead of letting the AppMutex check fail a silent setup.
  if RelaunchRequested then
  begin
    Waited := 0;
    while CheckForMutexes(RunningMutex) and (Waited < 30000) do
    begin
      Sleep(250);
      Waited := Waited + 250;
    end;
  end;
  Result := True;
end;

// Moves a portable 1.x install out of the way, and drops the menu so it can be put back
// against the new files. Runs before any file is copied.
procedure PrepareForInstall;
var
  OldPath, Shortcut: String;
begin
  HadMenu := HasClassicVerbs or (RunPowerShell('if (' + PackageQuery + ') { exit 0 } else { exit 3 }') = 0);

  // The old package family (same family as the new package, so it goes for any earlier version too).
  RunPowerShell(PackageQuery + ' | Remove-AppxPackage');
  RemoveClassicVerbs;
  // The 1.x DLL and exe copy. Not ZeroZip's own files in {app}, which is somewhere else.
  DelTree(ExpandConstant('{localappdata}\Programs\ZeroZip'), True, True, True);

  // Where the portable exe was, to tell the user once Setup is done. The file itself stays.
  OldPortableExe := '';
  if RegQueryStringValue(HKEY_CURRENT_USER, 'Software\ZeroZip', 'Path', OldPath) then
    if (OldPath <> '') and not SameText(OldPath, ExpandConstant('{app}\ZeroZip.exe')) and FileExists(OldPath) then
      OldPortableExe := OldPath;

  // A per-user Start menu shortcut to a ZeroZip.exe somewhere else would show up next to ours.
  Shortcut := ExpandConstant('{userprograms}\ZeroZip.lnk');
  if FileExists(Shortcut) then
    RunPowerShell('$p = ' + PsQuote(Shortcut) + '; $a = ' + PsQuote(ExpandConstant('{app}\ZeroZip.exe')) + '; ' +
      '$t = (New-Object -ComObject WScript.Shell).CreateShortcut($p).TargetPath; ' +
      'if ($t -like ''*\ZeroZip.exe'' -and $t -ne $a) { Remove-Item -LiteralPath $p }');
end;

procedure AddMenu;
var
  Exe, Dir, Msix: String;
  Code: Integer;
  Done: Boolean;
begin
  // ZeroZip.exe does the work, so there's one copy of it: the package on Windows 11, the
  // registry entries on Windows 10. Setup is already elevated, so there's no second prompt.
  Dir := ExpandConstant('{app}');
  Exe := Dir + '\ZeroZip.exe';
  Msix := Dir + '\ZeroZip.msix';
  Done := Exec(Exe, '--add-menu "' + Dir + '" "' + Msix + '"', '', SW_HIDE, ewWaitUntilTerminated, Code) and (Code = 0);
  if not Done then
  begin
    Log('--add-menu failed, code ' + IntToStr(Code));
    SuppressibleMsgBox('Setup could not add ZeroZip to the right-click menu. You can turn it on from the first screen of ZeroZip.',
      mbInformation, MB_OK, IDOK);
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssInstall then
    PrepareForInstall
  else if CurStep = ssPostInstall then
  begin
    // The old portable ZeroZip read this to find itself; the right-click DLL falls back on it.
    RegWriteStringValue(HKEY_CURRENT_USER, 'Software\ZeroZip', 'Path', ExpandConstant('{app}\ZeroZip.exe'));
    if WantMenu then
      AddMenu;
  end;
end;

// Where ZeroZip.exe is, or '' if it isn't there (an early or failed Setup may not have {app} yet).
function InstalledExe: String;
var
  Dir: String;
begin
  Result := '';
  try
    Dir := ExpandConstant('{app}');
  except
    Dir := '';
  end;
  if (Dir = '') or not FileExists(AddBackslash(Dir) + 'ZeroZip.exe') then
    if not RegQueryStringValue(HKEY_LOCAL_MACHINE, 'Software\ZeroZip', 'InstallDir', Dir) then
      Dir := '';
  if (Dir <> '') and FileExists(AddBackslash(Dir) + 'ZeroZip.exe') then
    Result := AddBackslash(Dir) + 'ZeroZip.exe';
end;

// After a silent self-update ZeroZip comes back as the user, not as the elevated Setup. This runs
// however Setup ends, so a setup that failed or gave up (another ZeroZip still open, say) still
// brings the old ZeroZip back, because the updater has already closed it.
procedure DeinitializeSetup;
var
  Exe: String;
  Code: Integer;
begin
  if RelaunchRequested and not Relaunched then
  begin
    Relaunched := True;
    Exe := InstalledExe;
    if Exe <> '' then
      ExecAsOriginalUser(Exe, '', '', SW_SHOWNORMAL, ewNoWait, Code);
  end;
end;

procedure CurPageChanged(CurPageID: Integer);
var
  Old, Moved: Integer;
begin
  // There is no Ready page, so the Tasks page is the last one before the install starts.
  if CurPageID = wpSelectTasks then
    WizardForm.NextButton.Caption := SetupMessage(msgButtonInstall);
  if (CurPageID = wpFinished) and (OldPortableExe <> '') then
  begin
    Old := WizardForm.RunList.Top;
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'The old portable ZeroZip.exe is still at ' + OldPortableExe + '. It is not needed any more, and you can delete it.';
    WizardForm.FinishedLabel.AdjustHeight;
    WizardForm.RunList.Top := WizardForm.FinishedLabel.Top + WizardForm.FinishedLabel.Height + ScaleY(12);
    Moved := WizardForm.RunList.Top - Old;
    if Moved > 0 then
      WizardForm.RunList.Height := WizardForm.RunList.Height - Moved;
  end;
end;

// ---- uninstall -----------------------------------------------------------------------------

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
  begin
    // Before the files go: the Windows 11 package, for every user it was registered for.
    RunPowerShell('Get-AppxPackage -AllUsers -Name ZeroZip | Where-Object { $_.PackageFamilyName -eq ' +
      PsQuote(OldPackageFamily) + ' } | Remove-AppxPackage -AllUsers');
    // The Windows 10 entries, and the settings and data of the user who runs the uninstaller
    // (other users' are theirs to remove). .zerozip resume files next to archives are left alone.
    RemoveClassicVerbs;
    RegDeleteKeyIncludingSubkeys(HKEY_CURRENT_USER, 'Software\ZeroZip');
    DelTree(ExpandConstant('{localappdata}\ZeroZip'), True, True, True);
    // HKLM\Software\ZeroZip is removed by its [Registry] entry.
  end;
end;
