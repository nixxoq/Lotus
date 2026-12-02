#ifndef AppVersion
  #define AppVersion "0.1.0"
#endif
#ifndef StageDir
  #define StageDir "..\..\build\windows-x64-release\stage"
#endif
#ifndef OutDir
  #define OutDir "..\..\build\windows-x64-release\dist"
#endif

[Setup]
AppId={{8E9D5C31-2B74-4E5F-A093-6E1F3A52C1B8}
AppName=Lotus
AppVersion={#AppVersion}
AppPublisher=Lotus
DefaultDirName={localappdata}\Programs\Lotus
DefaultGroupName=Lotus
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutDir}
OutputBaseFilename=Lotus-{#AppVersion}-windows-x64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\Lotus.exe
ChangesAssociations=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\Lotus"; Filename: "{app}\Lotus.exe"
Name: "{autodesktop}\Lotus"; Filename: "{app}\Lotus.exe"; Tasks: desktopicon

[Registry]
Root: HKCU; Subkey: "Software\Classes\lotus"; ValueType: string; ValueName: ""; ValueData: "URL:Lotus Protocol"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\lotus"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""
Root: HKCU; Subkey: "Software\Classes\lotus\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: """{app}\Lotus.exe"",0"
Root: HKCU; Subkey: "Software\Classes\lotus\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\Lotus.exe"" --join-url ""%1"""

[Run]
Filename: "{app}\Lotus.exe"; Description: "{cm:LaunchProgram,Lotus}"; Flags: nowait postinstall skipifsilent
