#define AppName "TrayWhite"
#define AppVersion "2.0.0"
#define AppExe "TrayWhite.exe"

[Setup]
AppId={{6D0B7A20-6D95-4F2E-9E80-8E3F2A9F2201}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher=TrayWhite
DefaultDirName={localappdata}\Programs\TrayWhite
DefaultGroupName={#AppName}
UninstallDisplayIcon={app}\{#AppExe}
OutputDir=..\dist
OutputBaseFilename=TrayWhite-Setup-x64
ArchitecturesInstallIn64BitMode=x64
PrivilegesRequired=lowest
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
SetupLogging=yes
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "chinesesimp"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Tasks]
Name: "desktopicon"; Description: "创建桌面快捷方式"; GroupDescription: "附加快捷方式："; Flags: unchecked

[Files]
Source: "..\build\Release\TrayWhite.exe"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\TrayWhite"; Filename: "{app}\{#AppExe}"
Name: "{autodesktop}\TrayWhite"; Filename: "{app}\{#AppExe}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#AppExe}"; Description: "启动 TrayWhite"; Flags: postinstall nowait skipifsilent
