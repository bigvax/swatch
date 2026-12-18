#ifndef PayloadDir
  #define PayloadDir "..\dist\Swatch"
#endif

#ifndef AppVersion
  #define AppVersion "0.3.40"
#endif

[Setup]
AppId={{DFD2BBE1-518F-4552-A6A0-E674CC4E2C4C}
AppName=Swatch
AppVersion={#AppVersion}
DefaultDirName={localappdata}\Programs\Swatch
DefaultGroupName=Swatch
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
SetupArchitecture=x64
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
SetupIconFile=icons\Swatch.ico
UninstallDisplayIcon={app}\Swatch.ico
CloseApplications=yes
OutputDir=..\dist
OutputBaseFilename=swatch-{#AppVersion}-win-x64-setup
Compression=lzma2/fast
SolidCompression=yes
WizardStyle=modern

[Languages]
Name: "russian"; MessagesFile: "compiler:Languages\Russian.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"

[InstallDelete]
Type: files; Name: "{app}\runtime\icons\about.png"

[Files]
Source: "{#PayloadDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

Source: "icons\Swatch.ico"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\Swatch"; Filename: "{app}\Swatch-Tray.exe"; WorkingDir: "{app}"; IconFilename: "{app}\Swatch.ico"
Name: "{autodesktop}\Swatch"; Filename: "{app}\Swatch-Tray.exe"; WorkingDir: "{app}"; IconFilename: "{app}\Swatch.ico"; Tasks: desktopicon

[Run]
Filename: "{app}\Swatch-Tray.exe"; Description: "{cm:LaunchProgram,Swatch}"; Flags: nowait postinstall skipifsilent unchecked
