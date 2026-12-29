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
Filename: "{app}\Koi.exe"; Flags: nowait; Check: Updating
[Code]
{ Koï updates itself: /OPEN=<its process>, to wait for, then to open again }
function OpenProcess(Access: DWORD; Inherit: BOOL; Id: DWORD): THandle;
external 'OpenProcess@kernel32.dll stdcall';
function WaitForSingleObject(Process: THandle; Time: DWORD): DWORD;
external 'WaitForSingleObject@kernel32.dll stdcall';
function Updating: Boolean;
begin
  Result := ExpandConstant('{param:OPEN|0}') <> '0';
end;
function InitializeSetup: Boolean;
var
  Process: THandle;
begin
  Process := OpenProcess($100000, False, StrToIntDef(ExpandConstant('{param:OPEN|0}'), 0));
  if Process <> 0 then
    WaitForSingleObject(Process, 10000);
  Result := True;
end;
