#ifndef AppVersion
  #error Pass the CMake project version with /DAppVersion=<version>.
#endif
#define ProjectRoot SourcePath + "..\..\"

[Setup]
AppId={{790DF926-7940-49CA-B1A8-94BC8DB880AD}
AppName=Archiver C++20
AppVersion={#AppVersion}
AppPublisher=Ke Sheng Da
AppPublisherURL=https://github.com/urfox101/archiver-cpp
VersionInfoVersion={#AppVersion}.0
VersionInfoProductName=Archiver C++20
VersionInfoDescription=Archiver C++20 per-user installer
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
DefaultDirName={localappdata}\Programs\Archiver C++20
DefaultGroupName=Archiver C++20
DisableProgramGroupPage=yes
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

[Icons]
Name: "{group}\Archiver C++20"; Filename: "{app}\archiver.exe"; WorkingDir: "{app}"
