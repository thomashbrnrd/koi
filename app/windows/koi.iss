; The installer, for the player alone: no administrator needed
[Setup]
AppName=Koï
AppVersion={#Version}
AppPublisher=Thomas Bernard
DefaultDirName={localappdata}\Programs\Koi
DisableProgramGroupPage=yes
DisableDirPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
SetupIconFile=..\..\build\koi.ico
UninstallDisplayIcon={app}\Koi.exe
OutputDir=..\..\build
OutputBaseFilename=Koi-Windows
WizardStyle=modern
[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"
Name: "fr"; MessagesFile: "compiler:Languages\French.isl"
[Files]
Source: "..\..\build\Koi\*"; DestDir: "{app}"; Flags: recursesubdirs
[Icons]
Name: "{autoprograms}\Koï"; Filename: "{app}\Koi.exe"
Name: "{autodesktop}\Koï"; Filename: "{app}\Koi.exe"
[Run]
Filename: "{app}\Koi.exe"; Description: "{cm:LaunchProgram,Koï}"; Flags: nowait postinstall skipifsilent
