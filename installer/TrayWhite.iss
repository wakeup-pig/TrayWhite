#define AppName "TrayWhite"
#define AppVersion "0.3.0"
#define AppPublisher "TrayWhite"
#define AppExeName "TrayWhite.exe"

[Setup]
AppId={{B7B5A7D2-21EF-4A7C-8A40-123456789030}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher={#AppPublisher}
DefaultDirName={autopf}\TrayWhite
DefaultGroupName=TrayWhite
OutputDir=..\dist
OutputBaseFilename=TrayWhite_Setup
Compression=lzma2
SolidCompression=yes
ArchitecturesInstallIn64BitMode=x64
PrivilegesRequired=lowest
WizardStyle=modern
UninstallDisplayIcon={app}\{#AppExeName}

[Files]
Source: "..\dist\TrayWhite.exe"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\TrayWhite"; Filename: "{app}\{#AppExeName}"
Name: "{userstartup}\TrayWhite"; Filename: "{app}\{#AppExeName}"; Tasks: startup

[Tasks]
Name: "startup"; Description: "登录 Windows 时自动启动 TrayWhite"; Flags: checkedonce

[Run]
Filename: "{app}\{#AppExeName}"; Description: "启动 TrayWhite"; Flags: postinstall nowait skipifsilent

[UninstallDelete]
Type: filesandordirs; Name: "{localappdata}\TrayWhite"
