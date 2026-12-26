; Inno Setup script for Better Apple Music (BetterAM)
; Standard-user install: zero admin privileges required, never touches Apple Music MSIX files.

#define AppName "Better Apple Music"
#define AppShortName "BetterAM"
#ifndef AppVersion
  #define AppVersion "1.0.0"
#endif
#define AppPublisher "XoreDev"
#define AppURL "https://github.com/XoreDev/BetterAM"

[Setup]
AppId={{8C9E54F2-4D1C-4B8F-9A63-2F1E0C8A4B11}
AppName={#AppName} ({#AppShortName})
AppVersion={#AppVersion}
AppPublisher={#AppPublisher}
AppPublisherURL={#AppURL}
AppSupportURL={#AppURL}/issues
AppUpdatesURL={#AppURL}/releases
DefaultDirName={%USERPROFILE}\.betteram\bin
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\dist
OutputBaseFilename=BetterAMSetup-{#AppVersion}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
SetupIconFile=..\assets\betteram.ico
UninstallDisplayIcon={app}\betteram-setup.exe
UninstallDisplayName={#AppName} ({#AppShortName})

[Files]
Source: "..\dist\staging\betteram-host.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\dist\staging\betteram-runtime.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\dist\staging\betteram.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\dist\staging\betteram-setup.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\dist\staging\sqlite3.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\dist\staging\onnxruntime.dll"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "..\dist\staging\DirectML.dll"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\THIRD_PARTY_NOTICES.md"; DestDir: "{app}"; Flags: ignoreversion

[Run]
Filename: "{app}\betteram-setup.exe"; Parameters: "--install"; StatusMsg: "Registering Better Apple Music auto-attach and sign-in persistence..."; Flags: runhidden waituntilterminated

[UninstallRun]
Filename: "{app}\betteram-setup.exe"; Parameters: "--uninstall --keep-data"; RunOnceId: "BetterAMUnregister"; Flags: runhidden waituntilterminated
