#ifndef AppVersion
  #error Pass the CMake project version with /DAppVersion=<version>.
#endif
#define ProjectRoot SourcePath + "..\..\"
#define AppGuid "{790DF926-7940-49CA-B1A8-94BC8DB880AD}"

[Setup]
AppId={{#AppGuid}
AppName=Archiver
AppVersion={#AppVersion}
AppPublisher=Ke Sheng Da
AppPublisherURL=https://github.com/urfox101/archiver-cpp
VersionInfoVersion={#AppVersion}.0
VersionInfoProductName=Archiver
VersionInfoDescription=Archiver per-user installer
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
DefaultDirName={localappdata}\Programs\archiver
UsePreviousAppDir=no
DefaultGroupName=Archiver
UsePreviousGroup=no
ChangesAssociations=yes
DisableProgramGroupPage=yes
SetupIconFile={#ProjectRoot}assets\icons\default\app.ico
UninstallDisplayIcon={app}\archiver.exe
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
OutputDir={#ProjectRoot}dist
OutputBaseFilename=archiver-cpp-{#AppVersion}-windows-x64-setup

[Files]
Source: "{#ProjectRoot}build\windows\archiver.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#ProjectRoot}build\windows\rarc.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#ProjectRoot}LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#ProjectRoot}third_party\zlib\LICENSE"; DestDir: "{app}\licenses\zlib"; Flags: ignoreversion
Source: "{#ProjectRoot}third_party\bzip2\LICENSE"; DestDir: "{app}\licenses\bzip2"; Flags: ignoreversion
Source: "{#ProjectRoot}third_party\zstd\LICENSE"; DestDir: "{app}\licenses\zstd"; Flags: ignoreversion
Source: "{#ProjectRoot}assets\icons\default\*.svg"; DestDir: "{app}\themes\default"; Flags: ignoreversion
Source: "{#ProjectRoot}assets\icons\default\*.png"; DestDir: "{app}\themes\default"; Flags: ignoreversion
Source: "{#ProjectRoot}assets\icons\default\pack.json"; DestDir: "{app}\themes\default"; Flags: ignoreversion
Source: "{#ProjectRoot}assets\icons\default\app.ico"; DestDir: "{app}\themes\default"; Flags: ignoreversion

[Icons]
Name: "{group}\Archiver"; Filename: "{app}\archiver.exe"; WorkingDir: "{app}"

[Code]
const
  UninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\';
  CurrentAppKey = UninstallKey + '{#AppGuid}_is1';
  LegacyAppKey = UninstallKey + '{E9391B8B-3BDD-4E60-887C-A7FC10B785B1}_is1';
  UninstallArgs = '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG';
  TokenQuery = $0008;
  TokenElevationType = 18;
  TokenElevationTypeFull = 2;

var
  RegistrationError: String;

function OpenProcessToken(Process: THandle; Access: Cardinal; var Token: THandle): BOOL;
  external 'OpenProcessToken@advapi32.dll stdcall';
function GetTokenInformation(Token: THandle; InfoClass: Cardinal; var Info: Cardinal;
  Size: Cardinal; var Returned: Cardinal): BOOL;
  external 'GetTokenInformation@advapi32.dll stdcall';
function CloseHandle(Handle: THandle): BOOL;
  external 'CloseHandle@kernel32.dll stdcall';

function CheckSetupToken: String;
var
  Token: THandle;
  Elevation, Returned: Cardinal;
begin
  Result := 'Could not check Windows account privileges. Close setup and open it again normally.';
  if not OpenProcessToken(THandle(-1), TokenQuery, Token) then exit;
  try
    if not GetTokenInformation(Token, TokenElevationType, Elevation, SizeOf(Elevation), Returned) then exit;
    if Elevation = TokenElevationTypeFull then
      Result := 'Archiver installs for the current user. Close setup and open it without Run as administrator.'
    else
      Result := '';
  finally
    CloseHandle(Token);
  end;
end;

function IsInnoUninstaller(const Filename: String): Boolean;
var
  Name: String;
begin
  Name := Lowercase(ExtractFileName(Filename));
  Result := False;
  if Length(Name) <> 12 then exit;
  Result := (Copy(Name, 1, 5) = 'unins') and (Copy(Name, 9, 4) = '.exe') and
    (Pos(Name[6], '0123456789') > 0) and (Pos(Name[7], '0123456789') > 0) and
    (Pos(Name[8], '0123456789') > 0);
end;

procedure RemoveLegacyMenu(const ClassName, Exe: String);
var
  Root, Shell, Verb, Icon, Command, Prefix: String;
  Names, Metadata: TArrayOfString;
  I, J: Integer;
begin
  Root := 'Software\Classes\' + ClassName + '\shell\Archiver';
  Shell := Root + '\shell';
  Prefix := '"' + Exe + '"';
  if not RegQueryStringValue(HKCU64, Root, 'Icon', Icon) or
     (CompareText(Icon, Prefix + ',0') <> 0) or
     not RegGetSubkeyNames(HKCU64, Shell, Names) then exit;
  Metadata := ['MUIVerb', 'Icon', 'MultiSelectModel', 'CommandFlags'];
  for I := 0 to GetArrayLength(Names) - 1 do begin
    if Pos('|' + Lowercase(Names[I]) + '|',
       '|01open|02extracthere|03extractto|04compress|05extractdest|06test|07compresszip|08compress7z|') = 0 then continue;
    Verb := Shell + '\' + Names[I];
    if not RegQueryStringValue(HKCU64, Verb + '\command', '', Command) or
       (CompareText(Copy(Command, 1, Length(Prefix) + 1), Prefix + ' ') <> 0) then continue;
    RegDeleteValue(HKCU64, Verb + '\command', '');
    if not RegDeleteKeyIfEmpty(HKCU64, Verb + '\command') then continue;
    for J := 0 to GetArrayLength(Metadata) - 1 do RegDeleteValue(HKCU64, Verb, Metadata[J]);
    RegDeleteKeyIfEmpty(HKCU64, Verb);
  end;
  if not RegDeleteKeyIfEmpty(HKCU64, Shell) then exit;
  Metadata := ['MUIVerb', 'Icon', 'MultiSelectModel', 'SubCommands', 'AppliesTo'];
  for J := 0 to GetArrayLength(Metadata) - 1 do RegDeleteValue(HKCU64, Root, Metadata[J]);
  RegDeleteKeyIfEmpty(HKCU64, Root);
end;

procedure RemoveLegacyUserMenus(const Directory: String);
var
  Classes: TArrayOfString;
  I: Integer;
  Exe: String;
begin
  { Over-the-shoulder UAC can run the machine uninstaller in another account.
    Clean only that removed executable's known verbs in the installing account. }
  Exe := AddBackslash(Directory) + 'archiver.exe';
  RemoveLegacyMenu('*', Exe);
  RemoveLegacyMenu('Directory', Exe);
  Classes := ['.7z', '.bz2', '.gz', '.jar', '.rar', '.tar', '.tbz', '.tbz2',
              '.tgz', '.txz', '.tzst', '.xz', '.zip', '.zst'];
  for I := 0 to GetArrayLength(Classes) - 1 do
    RemoveLegacyMenu('SystemFileAssociations\' + Classes[I], Exe);
end;

function CheckOrRemovePrevious(Root: Integer; const Key: String; Machine, Remove: Boolean): String;
var
  Directory, Uninstaller, Publisher, VersionText: String;
  InstalledVersion, SetupVersion: Int64;
  Started: Boolean;
  ExitCode: Integer;
begin
  Result := '';
  if not RegKeyExists(Root, Key) then exit;

  Result := 'Could not verify the existing Archiver uninstaller. Remove Archiver from Windows Installed apps, then retry.';
  if not RegQueryStringValue(Root, Key, 'Publisher', Publisher) or
     (Publisher <> 'Ke Sheng Da') or
     not RegQueryStringValue(Root, Key, 'InstallLocation', Directory) or
     not RegQueryStringValue(Root, Key, 'UninstallString', Uninstaller) or
     not RegQueryStringValue(Root, Key, 'DisplayVersion', VersionText) or
     not StrToVersion(VersionText, InstalledVersion) or not StrToVersion('{#AppVersion}', SetupVersion) then exit;
  if ComparePackedVersion(InstalledVersion, SetupVersion) > 0 then begin
    Result := 'A newer Archiver version (' + VersionText + ') is already installed.';
    exit;
  end;
  Directory := RemoveBackslashUnlessRoot(Directory);
  Uninstaller := RemoveQuotes(Uninstaller);
  if (Directory = '') or not FileExists(Uninstaller) or
     not IsInnoUninstaller(Uninstaller) or
     (CompareText(ExtractFileDir(Uninstaller), Directory) <> 0) then exit;

  { Elevation is only appropriate for the legacy machine installation, in its
    protected Program Files directory. Never elevate a per-user uninstall command. }
  if Machine and (CompareText(Directory, ExpandConstant('{commonpf64}\Archiver')) <> 0) and
     (CompareText(Directory, ExpandConstant('{commonpf32}\Archiver')) <> 0) then exit;
  Result := '';
  if not Remove then exit;

  Log('Removing previous Archiver installation using ' + Uninstaller);
  if Machine then
    Started := ShellExec('runas', Uninstaller, UninstallArgs, Directory, SW_HIDE, ewWaitUntilTerminated, ExitCode)
  else
    Started := ExecAsOriginalUser(Uninstaller, UninstallArgs, Directory, SW_HIDE, ewWaitUntilTerminated, ExitCode);
  if not Started then
    Result := 'Could not start the Archiver uninstaller: ' + SysErrorMessage(ExitCode)
  else if (ExitCode <> 0) or RegKeyExists(Root, Key) or FileExists(AddBackslash(Directory) + 'archiver.exe') then
    Result := Format('Archiver removal did not finish in %s (exit %d). Close Archiver, complete removal, then retry.', [Directory, ExitCode])
  else begin
    if Machine then RemoveLegacyUserMenus(Directory);
    Result := '';
  end;
end;

function CheckInstallations(Remove: Boolean): String;
begin
  { Request any required UAC consent before removing the user's copy. }
  Result := CheckOrRemovePrevious(HKLM64, LegacyAppKey, True, Remove);
  if Result = '' then Result := CheckOrRemovePrevious(HKLM32, LegacyAppKey, True, Remove);
  if Result = '' then Result := CheckOrRemovePrevious(HKCU64, LegacyAppKey, False, Remove);
  if Result = '' then Result := CheckOrRemovePrevious(HKCU32, LegacyAppKey, False, Remove);
  if Result = '' then Result := CheckOrRemovePrevious(HKCU64, CurrentAppKey, False, Remove);
  if Result = '' then Result := CheckOrRemovePrevious(HKCU32, CurrentAppKey, False, Remove);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := CheckSetupToken;
  if Result = '' then Result := CheckInstallations(False);
  if Result = '' then Result := CheckInstallations(True);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ExitCode: Integer;
  Dir: String;
begin
  { At this step all files and the uninstall log are committed. Earlier setup
    cancellations or copy failures therefore cannot leave new Explorer entries. }
  if CurStep <> ssPostInstall then exit;
  Dir := ExpandConstant('{app}');
  if not Exec(AddBackslash(Dir) + 'archiver.exe', '--register-shell', Dir, SW_HIDE, ewWaitUntilTerminated, ExitCode) then
    RegistrationError := 'Could not register Archiver in Explorer: ' + SysErrorMessage(ExitCode)
  else if ExitCode <> 0 then
    RegistrationError := Format('Could not register Archiver in Explorer (exit %d).', [ExitCode]);

  if RegistrationError <> '' then begin
    { The new uninstaller also removes any partially registered Explorer entries. }
    if not Exec(ExpandConstant('{uninstallexe}'), UninstallArgs, ExpandConstant('{tmp}'), SW_HIDE, ewWaitUntilTerminated, ExitCode)
       or (ExitCode <> 0) or RegKeyExists(HKCU64, CurrentAppKey) then
      RegistrationError := RegistrationError + ' Remove the incomplete installation from Windows Installed apps before retrying.';
    Log(RegistrationError);
    SuppressibleMsgBox(RegistrationError, mbCriticalError, MB_OK, IDOK);
  end;
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  if (CurPageID = wpFinished) and (RegistrationError <> '') then begin
    WizardForm.FinishedHeadingLabel.Caption := 'Archiver setup failed';
    WizardForm.FinishedLabel.Caption := RegistrationError;
  end;
end;

procedure CurUninstallStepChanged(Step: TUninstallStep);
var
  Error, Exe: String;
  ExitCode: Integer;
begin
  if Step <> usUninstall then exit;
  Error := CheckSetupToken;
  if Error <> '' then RaiseException(Error);
  Exe := ExpandConstant('{app}\archiver.exe');
  if not FileExists(Exe) then exit;
  if not Exec(Exe, '--unregister-shell', ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, ExitCode) then
    RaiseException('Could not remove Explorer registration: ' + SysErrorMessage(ExitCode));
  if ExitCode <> 0 then RaiseException(Format('Could not remove Explorer registration (exit %d).', [ExitCode]));
end;

function GetCustomSetupExitCode: Integer;
begin
  if RegistrationError <> '' then Result := 10 else Result := 0;
end;
